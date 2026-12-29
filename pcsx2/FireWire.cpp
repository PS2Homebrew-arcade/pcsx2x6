// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// i.LINK (IEEE 1394) link controller at 0x1f808400 and a UDP "cable" to other PCSX2x6 instances.
//
// The register model based (based on what!?) on reliquary's FireWire core (DiscoStarslayer/pcsx2-reliquary) and was
// fitted to what Sony's iLINK_Driver v2.10 (Wangan Midnight R, Ridge Racer V Arcade Battle) does:
// - incoming requests and responses are read from UBUF RX after an URx interrupt;
// - self-ID packets (0xe1, one quad per node, 1) are read from DBUF R0 after PhyRst | DRFR;
// - block requests go through the PHT0 engine: headers in PHT_HDR0..2, byte count in PHT_COUNT0, write data
//   pushed into DBUF TX R0, read data drained from DBUF R0; done = count 0 + PBCntR, rcode in ctrl[3:0],
//   ack in ctrl[7:4], ctrl bit 0x400 for a stopped transfer.
// The driver byte-swaps payload quads it writes to the TX FIFOs and those it reads from UBUF RX, but not the
// PHT0 read data. Packets travel between instances as the quads the receiving controller presents, so two
// emulated controllers talk to each other the way two real ones do.
//
// Bus: each instance is one node. Live instances sorted by a random per-session key get PHY IDs 0..n-1 in a
// daisy chain, the last one is root. A change of that set, or a bus reset asked by any driver, makes every
// node go through bus reset and self-ID again. I (Keropon) made this because Dragon Chronicle Online (Japan) needs the 
// root to be the one that started first, and it also needs a bus reset after a new node joins. ( •̀ ω •́ )✧ Vroom vroom.

#include "FireWire.h"

#include "Host.h"
#include "IopDma.h"
#include "IopHw.h"
#include "R3000A.h"
#include "StateWrapper.h"

#include "common/Console.h"

#include "fmt/format.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

s8* fwregs;

namespace
{
	using Clock = std::chrono::steady_clock;

	// Register offsets from 0x1f808400.
	enum : u32
	{
		R_NODE_ID = 0x00,
		R_CTRL0 = 0x08,
		R_CTRL2 = 0x10,
		R_PHY_ACCESS = 0x14,
		R_INTR0 = 0x20,
		R_INTR0_MASK = 0x24,
		R_INTR1 = 0x28,
		R_INTR1_MASK = 0x2c,
		R_INTR2 = 0x30,
		R_INTR2_MASK = 0x34,
		R_ACK_STAT = 0x3c,
		R_UBUF_TX_NEXT = 0x40,
		R_UBUF_TX_LAST = 0x44,
		R_UBUF_TX_CLR = 0x48,
		R_UBUF_RX_CLR = 0x4c,
		R_UBUF_RX = 0x50,
		R_UBUF_RX_LVL = 0x54,
		R_GUID_LO = 0x70,
		R_GUID_STAT = 0x78,
		R_REG_7C = 0x7c,
		R_PHT_CTRL0 = 0x80,
		R_PHT_HDR0 = 0x88,
		R_PHT_HDR1 = 0x8c,
		R_PHT_HDR2 = 0x90,
		R_PHT_COUNT0 = 0xa4,
		R_DBUF_LVL0 = 0xc0,
		R_DBUF_TX0 = 0xc4,
		R_DBUF_RX0 = 0xc8,
		R_PHT_CTRL1 = 0x100,
	};

	constexpr u32 INTR0_DRFR = 1u << 0;
	constexpr u32 INTR0_PBCntR = 1u << 9;
	constexpr u32 INTR0_STO = 1u << 10;
	constexpr u32 INTR0_AckMiss = 1u << 13;
	constexpr u32 INTR0_AckRcvd = 1u << 14;
	constexpr u32 INTR0_URx = 1u << 22;
	constexpr u32 INTR0_PhyRst = 1u << 29;
	constexpr u32 INTR0_PhyRRx = 1u << 30;
	constexpr u32 INTR1_UTD = 1u << 1;

	constexpr u32 CTRL0_Root = 1u << 19;
	constexpr u32 CTRL0_SelfClear = (1u << 23) | (1u << 24) | (1u << 25); // BusIDRst, RxRst, TxRst

	constexpr u32 PHY_ACCESS_WRITE = 1u << 30;
	constexpr u32 PHY_ACCESS_READ = 1u << 31;
	constexpr u8 PHY_REG01_IBR = 0x40;
	constexpr u8 PHY_REG05_ISBR = 0x40;

	constexpr u32 PHT_Stopped = 1u << 10;
	constexpr u32 PHT_EWREQ = 1u << 16;
	constexpr u32 PHT_ERREQ = 1u << 17;
	constexpr u32 PHT_EPCNT = 1u << 20;
	constexpr u32 PHT_Reset = 1u << 21;

	constexpr u32 TCODE_WRITEQ = 0, TCODE_WRITEB = 1, TCODE_WRITE_RESP = 2, TCODE_READQ_RESP = 6, TCODE_READB = 5,
				  TCODE_READB_RESP = 7, TCODE_LOCK_RESP = 0xb, TCODE_STREAM = 0xa, TCODE_PHY = 0xe;
	constexpr u32 ACK_COMPLETE = 1, ACK_PENDING = 2, ACK_BROADCAST = 0xf;
	constexpr u32 PHT_TLABEL = 0x3f;
	constexpr u32 BROADCAST_PHY = 0x3f;
	constexpr u32 TRAILER_S400 = 2u << 16; // every PS2 PHY is S400

	constexpr s32 POLL_CYCLES = 36864 / 4; // ~250 us of IOP time between network polls
	constexpr auto SPLIT_TIMEOUT = std::chrono::seconds(1);

	u32& Reg(u32 off) { return fwRu32(0x8400 + off); }

	u32 ByteSwap32(u32 v) { return (v >> 24) | ((v >> 8) & 0xff00) | ((v & 0xff00) << 8) | (v << 24); }

	bool IsResponse(u32 tcode)
	{
		return tcode == TCODE_WRITE_RESP || tcode == TCODE_READQ_RESP || tcode == TCODE_READB_RESP || tcode == TCODE_LOCK_RESP;
	}

	// ---- UDP link to the other instances ----
	namespace net
	{
#ifdef _WIN32
		using sock_t = SOCKET;
		constexpr sock_t BAD_SOCK = INVALID_SOCKET;
		void CloseSock(sock_t s) { closesocket(s); }
#else
		using sock_t = int;
		constexpr sock_t BAD_SOCK = -1;
		void CloseSock(sock_t s) { close(s); }
#endif
		// Datagram: magic "ILK1", type, 0, quad count (u16), sender key (u64), sender topology (u32), quads.
		constexpr u32 MAGIC = 0x314b4c49;
		constexpr size_t HDR = 20;
		constexpr size_t MAX_QUADS = 640;
		enum : u8
		{
			MSG_HELLO = 1,
			MSG_RESET = 2,
			MSG_PACKET = 3,
		};
		constexpr auto HELLO_EVERY = std::chrono::milliseconds(250);
		constexpr auto PEER_TIMEOUT = std::chrono::seconds(2);

		struct Peer
		{
			sockaddr_in addr{};
			u64 key = 0; // 0 until heard from
			Clock::time_point seen;
		};

		struct Packet
		{
			u32 topo;
			std::vector<u32> quads;
		};

		sock_t s_sock = BAD_SOCK;
		std::thread s_thread;
		std::atomic<bool> s_stop{false};
		std::atomic<bool> s_peers_changed{false};
		std::atomic<bool> s_reset_asked{false};
		std::mutex s_mutex; // s_peers, s_rx
		std::vector<Peer> s_peers;
		std::deque<Packet> s_rx;
		u64 s_key;

		std::string AddrStr(const sockaddr_in& a)
		{
			char ip[INET_ADDRSTRLEN] = {};
			inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip));
			return std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
		}

		bool SameAddr(const sockaddr_in& a, const sockaddr_in& b)
		{
			return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
		}

		void Send(const sockaddr_in& to, u8 type, u32 topo, const u32* quads, size_t count)
		{
			u8 buf[HDR + MAX_QUADS * 4];
			count = std::min(count, MAX_QUADS);
			const u16 count16 = static_cast<u16>(count);
			std::memcpy(buf, &MAGIC, 4);
			buf[4] = type;
			buf[5] = 0;
			std::memcpy(buf + 6, &count16, 2);
			std::memcpy(buf + 8, &s_key, 8);
			std::memcpy(buf + 16, &topo, 4);
			if (count)
				std::memcpy(buf + HDR, quads, count * 4);
			sendto(s_sock, reinterpret_cast<const char*>(buf), static_cast<int>(HDR + count * 4), 0,
				reinterpret_cast<const sockaddr*>(&to), sizeof(to));
		}

		void Receive(const u8* buf, size_t len, const sockaddr_in& from)
		{
			u32 magic, topo;
			u16 count;
			u64 key;
			if (len < HDR)
				return;
			std::memcpy(&magic, buf, 4);
			std::memcpy(&count, buf + 6, 2);
			std::memcpy(&key, buf + 8, 8);
			std::memcpy(&topo, buf + 16, 4);
			if (magic != MAGIC || key == 0 || key == s_key || HDR + count * 4u > len)
				return;

			std::lock_guard lock(s_mutex);
			auto it = std::find_if(s_peers.begin(), s_peers.end(), [&](const Peer& p) { return SameAddr(p.addr, from); });
			if (it == s_peers.end())
			{
				// warning: anyone who says hello on the port joins the bus; add an allow list if that ever matters.
				it = s_peers.insert(s_peers.end(), Peer{from});
				Console.WriteLn("iLink: peer %s joined", AddrStr(from).c_str());
			}
			if (it->key != key)
			{
				it->key = key;
				s_peers_changed = true;
			}
			it->seen = Clock::now();

			if (buf[4] == MSG_RESET)
				s_reset_asked = true;
			else if (buf[4] == MSG_PACKET && count >= 2)
			{
				Packet& p = s_rx.emplace_back();
				p.topo = topo;
				p.quads.resize(count);
				std::memcpy(p.quads.data(), buf + HDR, count * 4u);
			}
		}

		void ThreadMain()
		{
			Clock::time_point last_hello;
			std::vector<sockaddr_in> targets;
			u8 buf[HDR + MAX_QUADS * 4];
			while (!s_stop)
			{
				const Clock::time_point now = Clock::now();
				if (now - last_hello >= HELLO_EVERY)
				{
					last_hello = now;
					targets.clear();
					{
						std::lock_guard lock(s_mutex);
						for (Peer& p : s_peers)
						{
							targets.push_back(p.addr);
							if (p.key != 0 && now - p.seen > PEER_TIMEOUT)
							{
								Console.WriteLn("iLink: peer %s timed out", AddrStr(p.addr).c_str());
								p.key = 0;
								s_peers_changed = true;
							}
						}
					}
					for (const sockaddr_in& to : targets)
						Send(to, MSG_HELLO, 0, nullptr, 0);
				}

				fd_set fds;
				FD_ZERO(&fds);
				FD_SET(s_sock, &fds);
				timeval tv{0, 50000};
				if (select(static_cast<int>(s_sock + 1), &fds, nullptr, nullptr, &tv) <= 0)
					continue;
				sockaddr_in from{};
				socklen_t from_len = sizeof(from);
				const int len = recvfrom(s_sock, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &from_len);
				if (len > 0)
					Receive(buf, static_cast<size_t>(len), from);
			}
		}

		bool ParsePeer(const std::string& text, u16 default_port, sockaddr_in* out)
		{
			std::string host = text;
			std::string port = std::to_string(default_port);
			if (const size_t colon = text.rfind(':'); colon != std::string::npos)
			{
				host = text.substr(0, colon);
				port = text.substr(colon + 1);
			}
			addrinfo hints{};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_DGRAM;
			addrinfo* res = nullptr;
			if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res)
				return false;
			std::memcpy(out, res->ai_addr, sizeof(sockaddr_in));
			freeaddrinfo(res);
			return true;
		}

		bool Start(u16 port, const std::string& peers)
		{
#ifdef _WIN32
			WSADATA wsa;
			if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
				return false;
#endif
			s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s_sock == BAD_SOCK)
				return false;
			sockaddr_in local{};
			local.sin_family = AF_INET;
			local.sin_addr.s_addr = htonl(INADDR_ANY);
			local.sin_port = htons(port);
			if (bind(s_sock, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0)
			{
				Console.Error("iLink: cannot bind UDP port %u", port);
				CloseSock(s_sock);
				s_sock = BAD_SOCK;
				return false;
			}

			s_peers.clear();
			s_rx.clear();
			size_t start = 0;
			while (start <= peers.size())
			{
				size_t end = peers.find_first_of(", ;", start);
				if (end == std::string::npos)
					end = peers.size();
				const std::string item = peers.substr(start, end - start);
				sockaddr_in addr{};
				if (!item.empty())
				{
					if (ParsePeer(item, port, &addr))
						s_peers.push_back(Peer{addr});
					else
						Console.Error("iLink: cannot resolve peer '%s'", item.c_str());
				}
				start = end + 1;
			}

			s_stop = false;
			s_peers_changed = false;
			s_reset_asked = false;
			s_thread = std::thread(ThreadMain);
			Console.WriteLn("iLink: UDP port %u, %zu configured peer(s), node key %016llx", port, s_peers.size(), s_key);
			return true;
		}

		void Stop()
		{
			if (s_sock == BAD_SOCK)
				return;
			s_stop = true;
			if (s_thread.joinable())
				s_thread.join();
			CloseSock(s_sock);
			s_sock = BAD_SOCK;
#ifdef _WIN32
			WSACleanup();
#endif
		}

		bool Running() { return s_sock != BAD_SOCK; }

		std::vector<u64> LiveKeys()
		{
			std::vector<u64> keys;
			std::lock_guard lock(s_mutex);
			for (const Peer& p : s_peers)
				if (p.key != 0)
					keys.push_back(p.key);
			return keys;
		}

		// key 0 = every live peer
		void SendTo(u64 key, u8 type, u32 topo, const std::vector<u32>& quads)
		{
			std::vector<sockaddr_in> to;
			{
				std::lock_guard lock(s_mutex);
				for (const Peer& p : s_peers)
					if (p.key != 0 && (key == 0 || p.key == key))
						to.push_back(p.addr);
			}
			for (const sockaddr_in& addr : to)
				Send(addr, type, topo, quads.data(), quads.size());
		}

		bool PopPacket(Packet* out)
		{
			std::lock_guard lock(s_mutex);
			if (s_rx.empty())
				return false;
			*out = std::move(s_rx.front());
			s_rx.pop_front();
			return true;
		}
	} // namespace net

	// ---- controller state ----
	u8 s_phy[16];
	std::vector<u32> s_ubuf_tx;
	std::deque<u32> s_ubuf_rx;
	std::deque<u32> s_dbuf0_rx; // self-IDs and PHT0 read data

	bool s_link_enabled;
	bool s_log; // [iLink] Log: print every packet
	bool s_unified = true; // [iLink] UnifiedWrites: ack writes locally instead of waiting for the remote response

	void LogPacket(const char* dir, const std::vector<u32>& q)
	{
		if (!s_log)
			return;
		std::string s;
		for (size_t i = 0; i < q.size() && i < 12; i++)
			s += fmt::format(" {:08x}", q[i]);
		Console.WriteLn("iLink %s tcode %x (%zu quads):%s%s", dir, (q[0] >> 4) & 0xf, q.size(), s.c_str(), q.size() > 12 ? " ..." : "");
	}
	std::vector<u64> s_nodes; // node keys by PHY ID
	u32 s_local_phy;
	u32 s_topo; // hash of s_nodes; packets from another topology are dropped like packets cut by a bus reset

	// PHT0: the link's block request engine, one transfer at a time, split into packets of `chunk` bytes.
	struct Pht
	{
		bool active = false;
		bool write = false;
		bool waiting = false; // for the response to the packet in flight
		bool zero_length = false;
		u32 dest = 0;
		u64 offset = 0;
		u32 remaining = 0;
		u32 chunk = 0;
		u32 in_flight = 0;
		std::vector<u32> data; // write data as pushed into DBUF TX R0 (wire order)
		Clock::time_point deadline;
	} s_pht;

	u32 LocalNodeId() { return (Reg(R_NODE_ID) >> 16) & 0xffff; }

	void RaiseIntr0(u32 bits)
	{
		Reg(R_INTR0) |= bits;
		if (Reg(R_INTR0_MASK) & bits)
			fwIrq();
	}

	void RaiseIntr1(u32 bits)
	{
		Reg(R_INTR1) |= bits;
		if (Reg(R_INTR1_MASK) & bits)
			fwIrq();
	}

	void MaybeRaisePendingInterrupts()
	{
		if ((Reg(R_INTR0) & Reg(R_INTR0_MASK)) || (Reg(R_INTR1) & Reg(R_INTR1_MASK)) || (Reg(R_INTR2) & Reg(R_INTR2_MASK)))
			fwIrq();
	}

	void EnsurePolling()
	{
		if (s_link_enabled && !(psxRegs.interrupt & (1u << IopEvt_FW)))
			PSX_INT(IopEvt_FW, POLL_CYCLES);
	}

	void SendPacket(u32 dest_phy, std::vector<u32>& quads)
	{
		if (!net::Running())
			return;
		LogPacket("tx", quads);
		const u64 key = dest_phy == BROADCAST_PHY ? 0 : s_nodes[dest_phy];
		net::SendTo(key, net::MSG_PACKET, s_topo, quads);
	}

	bool NodeExists(u32 phy) { return phy < s_nodes.size() && phy != s_local_phy; }

	// ---- PHT0 ----
	void PhtFinish(u32 ack, u32 rcode, bool stopped)
	{
		Reg(R_PHT_COUNT0) = (Reg(R_PHT_COUNT0) & ~0xffffu) | (s_pht.remaining & 0xffff);
		Reg(R_PHT_CTRL0) = (Reg(R_PHT_CTRL0) & ~0x6ffu) | (ack << 4) | (rcode & 0xf) | (stopped ? PHT_Stopped : 0);
		s_pht.active = false;
		s_pht.waiting = false;
		RaiseIntr0(INTR0_PBCntR | (stopped ? INTR0_STO : 0));
	}

	void PhtPump()
	{
		while (s_pht.active && !s_pht.waiting)
		{
			const u32 dest_phy = s_pht.dest & 0x3f;
			if (dest_phy != BROADCAST_PHY && !NodeExists(dest_phy))
			{
				PhtFinish(0, 0, true);
				return;
			}
			if (s_pht.remaining == 0 && !s_pht.zero_length)
			{
				PhtFinish(dest_phy == BROADCAST_PHY ? ACK_BROADCAST : ACK_PENDING, 0, false);
				return;
			}

			const u32 len = std::min(s_pht.chunk, s_pht.remaining);
			const u32 quads = (len + 3) / 4;
			if (s_pht.write && s_pht.data.size() < quads)
				return; // wait for the driver to push the rest into DBUF TX R0

			const u32 tcode = s_pht.write ? TCODE_WRITEB : TCODE_READB;
			std::vector<u32> p = {
				(s_pht.dest << 16) | (PHT_TLABEL << 10) | (1u << 8) | (tcode << 4),
				(LocalNodeId() << 16) | static_cast<u32>((s_pht.offset >> 32) & 0xffff),
				static_cast<u32>(s_pht.offset),
				len << 16,
			};
			if (s_pht.write)
			{
				p.insert(p.end(), s_pht.data.begin(), s_pht.data.begin() + quads);
				s_pht.data.erase(s_pht.data.begin(), s_pht.data.begin() + quads);
			}
			p.push_back(TRAILER_S400);
			SendPacket(dest_phy, p);

			s_pht.zero_length = false;
			s_pht.in_flight = len;
			if (dest_phy == BROADCAST_PHY || (s_unified && s_pht.write)) // writes are unified, see TransmitUbuf
			{
				s_pht.remaining -= len;
				s_pht.offset += len;
				continue;
			}
			s_pht.waiting = true;
			s_pht.deadline = Clock::now() + SPLIT_TIMEOUT;
		}
	}

	void PhtResponse(const std::vector<u32>& q)
	{
		const u32 rcode = (q[1] >> 12) & 0xf;
		s_pht.waiting = false;
		if (rcode != 0)
		{
			PhtFinish(ACK_PENDING, rcode, false);
			return;
		}
		if (!s_pht.write && q.size() >= 4)
		{
			const u32 len = std::min(q[3] >> 16, s_pht.in_flight);
			for (u32 i = 0; i < (len + 3) / 4 && 4 + i < q.size(); i++)
				s_dbuf0_rx.push_back(ByteSwap32(q[4 + i]));
			RaiseIntr0(INTR0_DRFR);
		}
		s_pht.remaining -= s_pht.in_flight;
		s_pht.offset += s_pht.in_flight;
		Reg(R_PHT_COUNT0) = (Reg(R_PHT_COUNT0) & ~0xffffu) | (s_pht.remaining & 0xffff);
		PhtPump();
	}

	void PhtControl(u32 value)
	{
		if (value & PHT_Reset)
		{
			s_pht = {};
			Reg(R_PHT_CTRL0) = 0;
			return;
		}
		Reg(R_PHT_CTRL0) = value;
		if (!(value & (PHT_EWREQ | PHT_ERREQ)) || s_pht.active)
			return;

		const u32 hdr0 = Reg(R_PHT_HDR0);
		const u32 count = Reg(R_PHT_COUNT0) & 0xffff;
		s_pht = {};
		s_pht.active = true;
		s_pht.write = (value & PHT_EWREQ) != 0;
		s_pht.dest = hdr0 >> 16;
		s_pht.offset = (static_cast<u64>(hdr0 & 0xffff) << 32) | Reg(R_PHT_HDR1);
		s_pht.zero_length = (value & PHT_EPCNT) != 0; // packet-count mode is only used for empty transfers
		s_pht.remaining = s_pht.zero_length ? 0 : count;
		s_pht.chunk = Reg(R_PHT_HDR2) & 0xffff;
		if (s_pht.chunk == 0)
			s_pht.chunk = s_pht.remaining;
		PhtPump();
	}

	// ---- bus ----
	// Self-ID port state: 1 not connected, 2 parent, 3 child. Up to 4 nodes the root sits in the middle with every other
	// node on one of its ports (a Dragon Chronicle tower with its stations); more nodes make a daisy chain.
	u32 PortState(u32 phy, u32 port)
	{
		const u32 n = static_cast<u32>(s_nodes.size());
		if (n <= 4)
			return phy == n - 1 ? (port < n - 1 ? 3 : 1) : (port == 0 ? 2 : 1);
		if (port == 0)
			return phy > 0 ? 3 : 1;
		return port == 1 && phy + 1 < n ? 2 : 1;
	}

	u32 SelfIdQuad(u32 phy)
	{
		// link active, gap count 0x3f, S400, contender, power class 4
		return 0x80000000u | (phy << 24) | (1u << 22) | (0x3fu << 16) | (2u << 14) | (1u << 11) | (4u << 8) | (PortState(phy, 0) << 6) |
		       (PortState(phy, 1) << 4) | (PortState(phy, 2) << 2);
	}

	void ApplyTopology()
	{
		std::vector<u64> keys = s_link_enabled ? net::LiveKeys() : std::vector<u64>{};
		keys.push_back(net::s_key);
		std::sort(keys.begin(), keys.end());
		keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
		s_nodes = keys;
		s_local_phy = static_cast<u32>(std::find(keys.begin(), keys.end(), net::s_key) - keys.begin());
		u32 h = 2166136261u;
		for (u64 k : keys)
			for (int i = 0; i < 8; i++)
				h = (h ^ static_cast<u8>(k >> (i * 8))) * 16777619u;
		s_topo = h;
	}

	void BusReset(bool tell_peers)
	{
		const u32 n = static_cast<u32>(s_nodes.size());
		const bool root = s_local_phy == n - 1;
		s_phy[0] = static_cast<u8>((s_local_phy << 2) | (root ? 2 : 0) | 1);
		Reg(R_NODE_ID) = (Reg(R_NODE_ID) & 0xffc00000u) | (s_local_phy << 16) | 1u;
		Reg(R_CTRL0) = root ? (Reg(R_CTRL0) | CTRL0_Root) : (Reg(R_CTRL0) & ~CTRL0_Root);

		if (s_pht.active)
			PhtFinish(0, 0, true);
		s_ubuf_rx.clear();
		s_dbuf0_rx.clear();
		s_dbuf0_rx.push_back(0xe1);
		for (u32 i = 0; i < n; i++)
			s_dbuf0_rx.push_back(SelfIdQuad(i));
		s_dbuf0_rx.push_back(1);
		RaiseIntr0(INTR0_PhyRst | INTR0_DRFR);

		if (s_link_enabled)
			Console.WriteLn("iLink: bus reset, %u node(s), local PHY %u%s, intr0 mask %08x, intr1 mask %08x, ctrl0 %08x", n, s_local_phy, root ? " (root)" : "", Reg(R_INTR0_MASK), Reg(R_INTR1_MASK), Reg(R_CTRL0));
		if (tell_peers && net::Running())
			net::SendTo(0, net::MSG_RESET, s_topo, {});
	}

	void DeliverPacket(const net::Packet& pkt)
	{
		const std::vector<u32>& q = pkt.quads;
		LogPacket(pkt.topo == s_topo ? "rx" : "rx (other topology, dropped)", q);
		if (pkt.topo != s_topo)
			return;
		const u32 tcode = (q[0] >> 4) & 0xf;
		if (tcode != TCODE_STREAM)
		{
			const u32 dest_phy = (q[0] >> 16) & 0x3f;
			if (dest_phy != s_local_phy && dest_phy != BROADCAST_PHY)
				return;
			const u32 tlabel = (q[0] >> 10) & 0x3f;
			const u32 src_phy = (q[1] >> 16) & 0x3f;
			if (IsResponse(tcode) && tlabel == PHT_TLABEL && s_pht.active && s_pht.waiting && src_phy == (s_pht.dest & 0x3f))
			{
				PhtResponse(q);
				return;
			}
		}
		s_ubuf_rx.insert(s_ubuf_rx.end(), q.begin(), q.end());
		RaiseIntr0(INTR0_URx);
	}

	void TransmitUbuf()
	{
		std::vector<u32>& t = s_ubuf_tx;
		const u32 tcode = t.empty() ? TCODE_PHY : (t[0] >> 4) & 0xf;
		if (tcode == TCODE_PHY && !t.empty())
			LogPacket("tx PHY packet, dropped:", t);
		u32 ack = 0;
		if (tcode == TCODE_STREAM)
		{
			std::vector<u32> p(t);
			p.push_back(TRAILER_S400);
			SendPacket(BROADCAST_PHY, p);
		}
		else if (tcode != TCODE_PHY && t.size() >= 2)
		{
			// Transmit layout: q0 = [bus][speed][tl][rt][tcode], q1 = [destination ID][offset_high / rcode].
			// Receive layout:  q0 = [destination ID][tl][rt][tcode], q1 = [source ID][offset_high / rcode].
			const u32 dest = t[1] >> 16;
			const u32 dest_phy = dest & 0x3f;
			std::vector<u32> p(t);
			p[0] = (dest << 16) | (t[0] & 0xfff0);
			p[1] = (LocalNodeId() << 16) | (t[1] & 0xffff);
			p.push_back(TRAILER_S400);
			// Writes are unified: ack_complete right away, and the other side's write response is never sent.
			// A split write would wait for the remote emulator's IOP to answer (~one frame over UDP), capping a
			// link at ~50 writes/s; Time Crisis 3 sends three per frame and drops the link at mode select.
			// warning: the remote's rcode (4 = socket buffers full) is lost; data is dropped there instead.
			const bool write = s_unified && (tcode == TCODE_WRITEQ || tcode == TCODE_WRITEB);
			if (s_unified && tcode == TCODE_WRITE_RESP)
				ack = ACK_COMPLETE;
			else if (dest_phy == BROADCAST_PHY)
				SendPacket(BROADCAST_PHY, p);
			else if (NodeExists(dest_phy))
			{
				SendPacket(dest_phy, p);
				ack = (IsResponse(tcode) || write) ? ACK_COMPLETE : ACK_PENDING; // reads get split responses
			}
		}
		t.clear();
		Reg(R_ACK_STAT) = ack << 28;
		RaiseIntr0(ack ? INTR0_AckRcvd : INTR0_AckMiss);
		RaiseIntr1(INTR1_UTD);
	}

	void PhyRead()
	{
		u32& acc = Reg(R_PHY_ACCESS);
		const u8 reg = (acc >> 24) & 0xf;
		u8 value = s_phy[reg];
		if ((reg == 0x08 || reg == 0x09) && ((s_phy[0x07] >> 5) & 0x7) == 0) // port status page
		{
			const u8 port = s_phy[0x07] & 0xf;
			const bool connected = port < 3 && PortState(s_local_phy, port) != 1;
			value = reg == 0x08 ? (connected ? 0xae : 0x00) : (connected ? 0x40 : 0x00);
		}
		acc = (acc & ~(PHY_ACCESS_READ | 0xfffu)) | value | (reg << 8);
		RaiseIntr0(INTR0_PhyRRx);
	}

	void PhyWrite()
	{
		u32& acc = Reg(R_PHY_ACCESS);
		const u8 reg = (acc >> 24) & 0xf;
		const u8 data = (acc >> 16) & 0xff;
		const u8 old = s_phy[reg];
		s_phy[reg] = data;
		if (s_log)
			Console.WriteLn("iLink: PHY reg %u <- %02x", reg, data);
		bool reset = false;
		if (reg == 0x01 && (data & PHY_REG01_IBR))
		{
			s_phy[reg] &= ~PHY_REG01_IBR;
			reset = true;
		}
		else if (reg == 0x05 && (data & PHY_REG05_ISBR))
		{
			s_phy[reg] &= ~PHY_REG05_ISBR;
			reset = true;
		}
		else if (reg == 0x04 && (data & ~old & 0x80))
		{
			// LCtrl on: the link now answers, but the others only learn it from a new self-ID. iLINK_Driver does not
			// reset the bus itself here (Dragon Chronicle stations come up after the tower has scanned), so do it.
			// warning: always a bus reset; real PHYs may differ, revisit if a game minds the extra reset.
			reset = true;
		}
		const bool readback = (acc & PHY_ACCESS_READ) != 0;
		acc &= ~PHY_ACCESS_WRITE;
		if (reset)
			BusReset(true);
		if (readback)
			PhyRead();
	}

	void ResetController()
	{
		std::memset(s_phy, 0, sizeof(s_phy));
		s_phy[0x01] = 0x3f; // gap count
		s_phy[0x02] = 0x03; // three ports
		s_phy[0x03] = 0x40; // S400
		s_phy[0x04] = 0x80; // link active
		s_phy[0x05] = 0x03; // EN_ACCL | EN_MULTI
		s_ubuf_tx.clear();
		s_ubuf_rx.clear();
		s_dbuf0_rx.clear();
		s_pht = {};
		std::memset(fwregs, 0, 0x10000);
		Reg(R_NODE_ID) = (0x3ffu << 22) | (s_local_phy << 16) | 1u;
		Reg(R_CTRL2) = 0x8; // SOK
		s_phy[0x00] = static_cast<u8>((s_local_phy << 2) | (s_local_phy + 1 == s_nodes.size() ? 2 : 0) | 1);
	}

	template <typename T>
	void DoDeque(StateWrapper& sw, std::deque<T>& dq)
	{
		std::vector<T> v(dq.begin(), dq.end());
		sw.Do(&v);
		if (sw.IsReading())
			dq.assign(v.begin(), v.end());
	}
} // namespace

s32 FWopen()
{
	fwregs = static_cast<s8*>(std::calloc(0x10000, 1));
	if (!fwregs)
		return -1;

	net::s_key = (static_cast<u64>(std::random_device{}()) << 32) ^ std::random_device{}() ^
	             static_cast<u64>(Clock::now().time_since_epoch().count());
	if (net::s_key == 0)
		net::s_key = 1;

	s_link_enabled = Host::GetBoolSettingValue("iLink", "Enabled", false);
	// Nodes are numbered by key and the highest becomes root: [iLink] Root puts this one there (Dragon Chronicle's tower).
	net::s_key = Host::GetBoolSettingValue("iLink", "Root", false) ? (net::s_key | (1ull << 63)) : (net::s_key & ~(1ull << 63));
	s_log = Host::GetBoolSettingValue("iLink", "Log", false);
	s_unified = Host::GetBoolSettingValue("iLink", "UnifiedWrites", true);
	if (s_link_enabled)
	{
		const u16 port = static_cast<u16>(Host::GetIntSettingValue("iLink", "Port", 24800));
		if (!net::Start(port, Host::GetStringSettingValue("iLink", "Peers", "")))
			s_link_enabled = false;
	}

	ApplyTopology();
	ResetController();
	return 0;
}

void FWclose()
{
	net::Stop();
	s_link_enabled = false;
	psxRegs.interrupt &= ~(1u << IopEvt_FW);
	std::free(fwregs);
	fwregs = nullptr;
}

void FWreset()
{
	if (!fwregs)
		return;
	ApplyTopology();
	ResetController();
}

void FWinterrupt()
{
	if (!fwregs || !s_link_enabled)
		return;

	if (net::s_peers_changed.exchange(false))
	{
		const u32 old_topo = s_topo;
		ApplyTopology();
		if (s_topo != old_topo)
			BusReset(false);
	}
	if (net::s_reset_asked.exchange(false))
		BusReset(false);

	net::Packet pkt;
	while (net::PopPacket(&pkt))
		DeliverPacket(pkt);

	if (s_pht.active && s_pht.waiting && Clock::now() > s_pht.deadline)
		PhtFinish(0, 0, true);

	PSX_INT(IopEvt_FW, POLL_CYCLES);
}

u32 FWread32(u32 addr)
{
	EnsurePolling();
	const u32 off = addr - 0x1f808400;
	switch (off)
	{
		case R_UBUF_RX:
		{
			if (s_ubuf_rx.empty())
				return 0;
			const u32 v = s_ubuf_rx.front();
			s_ubuf_rx.pop_front();
			return v;
		}
		case R_UBUF_RX_LVL:
			return static_cast<u32>(s_ubuf_rx.size());
		case R_DBUF_LVL0:
			return static_cast<u32>((s_dbuf0_rx.size() * 4) << 16);
		case R_DBUF_RX0:
		{
			if (s_dbuf0_rx.empty())
				return 0;
			const u32 v = s_dbuf0_rx.front();
			s_dbuf0_rx.pop_front();
			return v;
		}
		// Serial ROM GUID: iLINK_Driver reads it when no CDVD driver is loaded (System 246/256) and builds its EUI-64
		// as 0x08004607 : this. Without it the driver uses a fixed "dummy" value, the same on every instance.
		case R_GUID_STAT:
			return s_link_enabled ? 1 : 0;
		case R_GUID_LO:
			return s_link_enabled ? 0xffff0000u | static_cast<u16>(net::s_key >> 16) : 0;
		case R_REG_7C:
			return 0x10000001;
		default:
			return Reg(off);
	}
}

void FWwrite32(u32 addr, u32 value)
{
	EnsurePolling();
	const u32 off = addr - 0x1f808400;
	switch (off)
	{
		case R_NODE_ID: // only the bus number is writable
			Reg(off) = (value & 0xffc00000u) | (s_local_phy << 16) | 1u;
			break;
		case R_PHY_ACCESS:
			Reg(off) = value;
			if (value & PHY_ACCESS_WRITE)
				PhyWrite();
			else if (value & PHY_ACCESS_READ)
				PhyRead();
			break;
		case R_CTRL0:
		{
			if (s_log && (value & CTRL0_SelfClear))
				Console.WriteLn("iLink: CTRL0 <- %08x", value);
			const bool root = s_local_phy + 1 == s_nodes.size();
			Reg(off) = (value & ~(CTRL0_SelfClear | CTRL0_Root)) | (root ? CTRL0_Root : 0);
			break;
		}
		case R_CTRL2:
			Reg(off) = 0x8 | (value & 0x2);
			break;
		case R_INTR0:
		case R_INTR1:
		case R_INTR2:
			Reg(off) &= ~value;
			break;
		case R_INTR0_MASK:
		case R_INTR1_MASK:
		case R_INTR2_MASK:
			// warning: reliquary always lets bus reset through once a mask is set; kept, no driver seen needing it off.
			Reg(off) = (off == R_INTR0_MASK && value != 0) ? (value | INTR0_PhyRst) : value;
			MaybeRaisePendingInterrupts();
			break;
		case R_UBUF_TX_NEXT:
			s_ubuf_tx.push_back(value);
			break;
		case R_UBUF_TX_LAST:
			s_ubuf_tx.push_back(value);
			TransmitUbuf();
			break;
		case R_UBUF_TX_CLR:
			s_ubuf_tx.clear();
			break;
		case R_UBUF_RX_CLR:
			s_ubuf_rx.clear();
			break;
		case R_DBUF_LVL0:
			if (value & 0x80000000u)
				s_dbuf0_rx.clear();
			if (value & 0x8000u)
				s_pht.data.clear();
			break;
		case R_DBUF_TX0:
			if (s_pht.active && s_pht.write)
			{
				s_pht.data.push_back(value);
				PhtPump();
			}
			break;
		case R_PHT_CTRL0:
			PhtControl(value);
			break;
		case R_PHT_CTRL1:
			Reg(off) = value & ~PHT_Reset;
			break;
		default:
			Reg(off) = value;
			break;
	}
}

void FWdmaChcrWrite(int channel)
{
	// warning: iLINK_Driver v2.10 feeds the PHT FIFOs by CPU, so the i.LINK DMA channels only complete at once.
	// Move data here once a driver that uses them shows up.
	u32& chcr = psxHu32(0x158c + channel * 0x20);
	if (chcr & 0x01000000)
	{
		DevCon.Warning("iLink: DMA %d started (chcr %08x), not emulated", 13 + channel, chcr);
		chcr &= ~0x01000000u;
	}
}

bool FWDoState(StateWrapper& sw)
{
	if (!sw.DoMarker("FW"))
	{
		if (sw.IsReading() && fwregs)
			FWreset(); // state from before the i.LINK model
		return true;
	}
	sw.DoBytes(s_phy, sizeof(s_phy));
	sw.DoBytes(fwregs, 0x10000);
	sw.Do(&s_ubuf_tx);
	DoDeque(sw, s_ubuf_rx);
	DoDeque(sw, s_dbuf0_rx);
	if (sw.IsReading())
	{
		s_pht = {}; // a transfer in flight cannot survive a load; the driver times it out
		if (s_link_enabled)
			net::s_reset_asked = true; // peers are elsewhere now: renumber the bus
		MaybeRaisePendingInterrupts();
	}
	return !sw.HasError();
}

void FWAdjustILinkID(u8* id)
{
	if (!s_link_enabled)
		return;
	// The EUI-64 the driver builds comes from this ID; linked instances need distinct ones.
	id[0] ^= static_cast<u8>(net::s_key);
	id[7] ^= static_cast<u8>(net::s_key >> 8);
}
