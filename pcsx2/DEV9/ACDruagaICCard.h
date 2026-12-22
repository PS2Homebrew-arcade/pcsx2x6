// SPDX-FileCopyrightText: 2026 PCSX2x6 contributors
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <functional>
#include <optional>
#include <vector>

// IC card R/W of Druaga Online (NM00028), driven by the game's CAcIcCardICU class. Pure: bytes in,
// bytes out, no I/O.
//   Frame, both directions: 02 CMD LEN payload[LEN] 03 BCC 0D 0A   (BCC = XOR of CMD through 03)
// Card: one 0x300-byte image (MIFARE Classic 1K data blocks). The reader does not interpret it; the
// game validates the image and keeps a backup in SRAM.
// The reader has a card transport: it draws a card in (81 '1', then 82 '1') and gives it back
// (81 '6', then 82 '1').
namespace ACDruagaICCard
{
	static constexpr u32 CARD_SIZE = 0x300;
	static constexpr size_t MAX_FRAME = 64;

	enum Command : u8
	{
		PREPARE_ACCESS = 0x40,
		READ16 = 0x41,
		WRITE16 = 0x42,
		CONTROL = 0x44,
		FINISH_ACCESS = 0x47,
		READ48 = 0x48,
		WRITE48 = 0x49,
		CONFIGURE = 0x50,
		INITIALIZE = 0x56,
		POLL_STATUS = 0x80,
		TRANSPORT_START = 0x81,
		TRANSPORT_CONTINUE = 0x82,
		IDENTIFY = 0x83,
	};

	enum class Phase : u8
	{
		Absent,
		Offered, // in the slot, not drawn in yet
		Drawing, // the transport is drawing it in
		Ready, // inside the reader, readable
		Releasing, // the transport is giving it back
	};

	// Feed() results other than a handled command.
	static constexpr int NO_FRAME = -1; // the frame is not complete yet
	static constexpr int BAD_FRAME = -2; // bad delimiter, checksum or size: dropped, no reply
	static constexpr int BAD_LENGTH = -3; // the payload size does not fit the command: no reply
	static constexpr int UNKNOWN_COMMAND = -4; // no reply

	using Image = std::array<u8, CARD_SIZE>;

	struct Reader
	{
		Image card{};
		Phase phase = Phase::Absent;
		u8 last_command = 0; // the command of the last complete frame
		// Writes `card` to its file. The reader replies with an error when this fails.
		std::function<bool()> save;

		void Insert(const Image& image)
		{
			card = image;
			phase = Phase::Offered;
		}

		void Remove()
		{
			card.fill(0);
			phase = Phase::Absent;
		}

		void Reset()
		{
			m_rx.clear();
			Remove();
		}

		// One byte from the game. A complete request puts its reply in `out`.
		int Feed(u8 b, std::deque<u8>& out)
		{
			if (m_rx.empty() && b != 0x02)
				return NO_FRAME; // resync on garbage
			m_rx.push_back(b);
			if (m_rx.size() < 3)
				return NO_FRAME;
			const size_t size = static_cast<size_t>(m_rx[2]) + 7;
			if (size > MAX_FRAME)
			{
				m_rx.clear();
				return BAD_FRAME;
			}
			if (m_rx.size() < size)
				return NO_FRAME;

			const size_t etx = size - 4;
			const bool valid = m_rx[etx] == 0x03 && m_rx[etx + 1] == Bcc(m_rx.data() + 1, etx) &&
			                   m_rx[etx + 2] == 0x0d && m_rx[etx + 3] == 0x0a;
			if (!valid)
			{
				m_rx.clear();
				return BAD_FRAME;
			}
			const u8 cmd = m_rx[1];
			const std::vector<u8> payload(m_rx.begin() + 3, m_rx.begin() + etx);
			m_rx.clear();
			last_command = cmd;
			return Handle(cmd, payload, out);
		}

	private:
		std::vector<u8> m_rx;

		static u8 Bcc(const u8* p, size_t n)
		{
			u8 x = 0;
			for (size_t i = 0; i < n; i++)
				x ^= p[i];
			return x;
		}

		static void Reply(u8 cmd, const u8* payload, size_t n, std::deque<u8>& out)
		{
			std::vector<u8> frame = {0x02, cmd, static_cast<u8>(n)};
			frame.insert(frame.end(), payload, payload + n);
			frame.push_back(0x03);
			frame.push_back(Bcc(frame.data() + 1, frame.size() - 1));
			frame.push_back(0x0d);
			frame.push_back(0x0a);
			out.insert(out.end(), frame.begin(), frame.end());
		}

		template <size_t N>
		static void Reply(u8 cmd, const std::array<u8, N>& payload, std::deque<u8>& out)
		{
			Reply(cmd, payload.data(), N, out);
		}

		// Status byte 0x00 = done, 0x02 = failed; the second byte is not used.
		static void ReplyResult(u8 cmd, bool ok, std::deque<u8>& out)
		{
			Reply(cmd, std::array<u8, 2>{static_cast<u8>(ok ? 0x00 : 0x02), 0x00}, out);
		}

		bool Mounted() const { return phase != Phase::Absent; }

		template <size_t N>
		static std::optional<size_t> BlockOffset(u8 block)
		{
			const size_t offset = static_cast<size_t>(block) * N;
			return (offset + N <= CARD_SIZE) ? std::optional<size_t>(offset) : std::nullopt;
		}

		u32 CardU32(size_t offset) const
		{
			return card[offset] | (card[offset + 1] << 8) | (card[offset + 2] << 16) | (static_cast<u32>(card[offset + 3]) << 24);
		}

		// Changes `size` bytes at `offset` and saves the card. A failed save restores the old bytes.
		bool Store(size_t offset, const u8* data, size_t size)
		{
			std::vector<u8> old(card.begin() + offset, card.begin() + offset + size);
			std::memcpy(card.data() + offset, data, size);
			if (!save || save())
				return true;
			std::copy(old.begin(), old.end(), card.begin() + offset);
			return false;
		}

		// Payload: block number. Reply: status, unused byte, N bytes of data.
		template <size_t N>
		void ReadBlock(u8 cmd, const std::vector<u8>& p, std::deque<u8>& out)
		{
			std::array<u8, N + 2> reply{};
			const std::optional<size_t> offset = BlockOffset<N>(p[0]);
			if (!Mounted() || !offset)
				reply[0] = 0x02;
			else
				std::memcpy(reply.data() + 2, card.data() + *offset, N);
			Reply(cmd, reply, out);
		}

		// Payload: block number, N bytes of data.
		template <size_t N>
		void WriteBlock(u8 cmd, const std::vector<u8>& p, std::deque<u8>& out)
		{
			const std::optional<size_t> offset = BlockOffset<N>(p[0]);
			ReplyResult(cmd, Mounted() && offset && Store(*offset, p.data() + 1, N), out);
		}

		// Selector 2 subtracts a little-endian u32 from the card's generation. The generation is at
		// 0x20, its complement at 0x24, and a copy at 0x28. A card with inconsistent values is refused.
		bool Control(const std::vector<u8>& p)
		{
			if (!Mounted() || p[0] != 2)
				return false;
			const u32 amount = p[1] | (p[2] << 8) | (p[3] << 16) | (static_cast<u32>(p[4]) << 24);
			const u32 generation = CardU32(0x20);
			if (generation != CardU32(0x28) || generation != ~CardU32(0x24))
				return false;
			const u32 values[3] = {generation - amount, ~(generation - amount), generation - amount};
			u8 header[12];
			for (size_t i = 0; i < 12; i++)
				header[i] = static_cast<u8>(values[i / 4] >> ((i % 4) * 8));
			return Store(0x20, header, sizeof(header));
		}

		int Handle(u8 cmd, const std::vector<u8>& p, std::deque<u8>& out)
		{
			const auto length = [&p](size_t n) { return p.size() == n; };
			switch (cmd)
			{
				case IDENTIFY:
					if (!length(0))
						return BAD_LENGTH;
					Reply(cmd, std::array<u8, 4>{'3', '5', '0', '0'}, out);
					break;
				case INITIALIZE:
				case FINISH_ACCESS:
					if (!length(0))
						return BAD_LENGTH;
					ReplyResult(cmd, cmd == INITIALIZE || Mounted(), out);
					break;
				case CONFIGURE:
					if (!length(13))
						return BAD_LENGTH;
					ReplyResult(cmd, true, out);
					break;
				case POLL_STATUS:
				{
					if (!length(0))
						return BAD_LENGTH;
					// 0 = no card, 1 = card in the slot or moving, 2 = card ready
					const u8 status = !Mounted() ? 0 : (phase == Phase::Ready || phase == Phase::Releasing) ? 2 : 1;
					Reply(cmd, std::array<u8, 1>{status}, out);
					break;
				}
				case TRANSPORT_START:
					if (!length(1))
						return BAD_LENGTH;
					if (p[0] == '1' && phase == Phase::Offered)
						phase = Phase::Drawing;
					else if (p[0] == '6' && Mounted())
						phase = Phase::Releasing;
					Reply(cmd, std::array<u8, 1>{'1'}, out);
					break;
				case TRANSPORT_CONTINUE:
					if (!length(1))
						return BAD_LENGTH;
					if (p[0] == '1' && phase == Phase::Drawing)
						phase = Phase::Ready;
					else if (p[0] == '1' && phase == Phase::Releasing)
						Remove();
					Reply(cmd, std::array<u8, 1>{'1'}, out);
					break;
				case PREPARE_ACCESS:
					if (!length(4))
						return BAD_LENGTH;
					ReplyResult(cmd, Mounted(), out);
					break;
				case READ16:
				case READ48:
					if (!length(1))
						return BAD_LENGTH;
					(cmd == READ16) ? ReadBlock<16>(cmd, p, out) : ReadBlock<48>(cmd, p, out);
					break;
				case WRITE16:
					if (!length(17))
						return BAD_LENGTH;
					WriteBlock<16>(cmd, p, out);
					break;
				case WRITE48:
					if (!length(49))
						return BAD_LENGTH;
					WriteBlock<48>(cmd, p, out);
					break;
				case CONTROL:
					if (!length(5))
					{
						ReplyResult(cmd, false, out);
						return BAD_LENGTH;
					}
					ReplyResult(cmd, Control(p), out);
					break;
				default:
					return UNKNOWN_COMMAND;
			}
			return cmd;
		}
	};
} // namespace ACDruagaICCard
