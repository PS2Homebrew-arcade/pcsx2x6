// SPDX-FileCopyrightText: 2026 PCSX2x6 contributors
// SPDX-License-Identifier: GPL-3.0+

#include "DEV9/ACNamcoICCard.h"

#include <gtest/gtest.h>

using namespace ACNamcoICCard;

// Sends one host packet (00 CMD LEN payload BCC) and returns the reader's reply.
static std::vector<u8> Send(Reader& r, u8 cmd, std::vector<u8> payload, bool corrupt = false)
{
	std::vector<u8> pkt = {0x00, cmd, static_cast<u8>(payload.size() >> 8), static_cast<u8>(payload.size())};
	pkt.insert(pkt.end(), payload.begin(), payload.end());
	pkt.push_back(Xor(pkt.data(), pkt.size()) ^ (corrupt ? 0xff : 0));
	std::deque<u8> out;
	int got = -1;
	for (u8 b : pkt)
		got = r.Feed(b, out);
	EXPECT_EQ(got, corrupt ? -2 : cmd);
	return {out.begin(), out.end()};
}

static u16 Status(const std::vector<u8>& reply)
{
	EXPECT_GE(reply.size(), 7u);
	EXPECT_EQ(Xor(reply.data(), reply.size()), 0); // MNCARDIF checks the whole reply XORs to 0
	return static_cast<u16>((reply[4] << 8) | reply[5]);
}

static const u8 UID[8] = {0x04, 1, 2, 3, 4, 5, 6, 7};

TEST(NamcoICCard, InitWithoutCard)
{
	Reader r;
	for (u8 cmd : {0x10, 0x14})
		EXPECT_EQ(Status(Send(r, cmd, {})), 0);
	EXPECT_EQ(Status(Send(r, 0x11, {0, 6, 0, 0, 0, 0, 0, 0})), 0);
	EXPECT_EQ(Status(Send(r, 0x20, std::vector<u8>(8))), 1); // REQUEST: no tag
	const std::vector<u8> anticoll = Send(r, 0x21, std::vector<u8>(16));
	EXPECT_EQ(anticoll.size(), 7u); // short FF 01 error form
	EXPECT_EQ(anticoll[0], 0xFF);
	EXPECT_EQ(Xor(anticoll.data(), anticoll.size()), 0);
}

TEST(NamcoICCard, ReadAndWriteJob)
{
	Reader r;
	r.card = NewBlank(UID, 12345678);

	EXPECT_EQ(Status(Send(r, 0x20, std::vector<u8>(8))), 0);
	const std::vector<u8> anticoll = Send(r, 0x21, std::vector<u8>(16));
	ASSERT_EQ(anticoll.size(), 15u);
	const std::vector<u8> uid(anticoll.begin() + 6, anticoll.begin() + 14);
	EXPECT_EQ(std::memcmp(uid.data(), UID, 8), 0);

	const std::vector<u8> sel = Send(r, 0x22, uid);
	ASSERT_EQ(sel.size(), 15u);
	EXPECT_EQ(Status(sel), 0);
	const u8 h0 = sel[6], h1 = sel[7];

	// The game's read job: pages 4-33, 34-63, 64-77.
	const std::vector<u8> rd = Send(r, 0x34, {h0, h1, 0, 4, 0, 30, 0, 0});
	ASSERT_EQ(rd.size(), 7u + 30 * PAGE);
	EXPECT_EQ(Status(rd), 0);
	EXPECT_EQ(rd[6], 0x95); // title signature at the start of page 4
	EXPECT_EQ(rd[7], 0x71);
	EXPECT_EQ(rd[6 + 2 * PAGE + 4], 12345678 >> 24); // serial, big-endian, page 6 bytes 4-7
	EXPECT_EQ(Send(r, 0x34, {h0, h1, 0, 64, 0, 14, 0, 0}).size(), 7u + 14 * PAGE);
	EXPECT_EQ(Send(r, 0x34, {h0, h1, 0, 64, 0, 15, 0, 0}).size(), 7u); // past the last page

	// Write job: game data from page 7 on; factory pages are refused.
	std::vector<u8> wr = {h0, h1, 0, 7, 0, 1};
	wr.insert(wr.end(), {1, 2, 3, 4, 5, 6, 7, 8, 0, 0});
	EXPECT_EQ(Status(Send(r, 0x35, wr)), 0);
	EXPECT_TRUE(r.dirty);
	EXPECT_EQ(r.card[7 * PAGE + 7], 8);
	wr[3] = 4;
	EXPECT_EQ(Status(Send(r, 0x35, wr)), 2);
	EXPECT_EQ(r.card[4 * PAGE], 0x95);

	// HALT deselects: page access needs a new SELECT.
	EXPECT_EQ(Status(Send(r, 0x27, {h0, h1, 0, 0, 0, 0, 0, 0})), 0);
	EXPECT_EQ(Send(r, 0x34, {h0, h1, 0, 4, 0, 1, 0, 0}).size(), 7u);
}

TEST(NamcoICCard, Tekken5WritePage)
{
	Reader r;
	r.card = NewBlank(UID, 12345678, Title::Tekken5);
	Send(r, 0x20, std::vector<u8>(8));
	Send(r, 0x22, std::vector<u8>(UID, UID + 8));

	// Captured from Tekken 5 DR's CARD OPTIONS write/read test: random bytes to the last page.
	const std::vector<u8> wr = {0, 1, 0, 0, 0, 0x4D, 0x13, 0x9A, 0x90, 0x7E, 0xD7, 0x43, 0xBE, 0x69, 0, 0};
	EXPECT_EQ(Status(Send(r, 0x25, wr)), 0);
	EXPECT_TRUE(r.dirty);
	const std::vector<u8> rd = Send(r, 0x24, {0, 1, 0, 0x4D, 0, 0, 0, 0}); // and its read-back
	ASSERT_EQ(rd.size(), 7u + PAGE);
	EXPECT_EQ(Status(rd), 0);
	EXPECT_EQ(std::memcmp(&rd[6], &wr[6], PAGE), 0);
	EXPECT_EQ(Send(r, 0x24, {0, 1, 0, PAGES, 0, 0, 0, 0}).size(), 7u);

	std::vector<u8> factory = wr;
	factory[5] = 4;
	EXPECT_EQ(Status(Send(r, 0x25, factory)), 2);
	factory[5] = PAGES;
	EXPECT_EQ(Send(r, 0x25, factory).size(), 7u);
}

TEST(NamcoICCard, BadChecksumIsDropped)
{
	Reader r;
	EXPECT_TRUE(Send(r, 0x10, {}, true).empty());
	EXPECT_EQ(Status(Send(r, 0x10, {})), 0); // and the next packet still frames
}

TEST(NamcoICCard, Tekken5BlankCard)
{
	const std::vector<u8> img = NewBlank(UID, 12345678, Title::Tekken5);
	ASSERT_EQ(img.size(), CARD_SIZE);
	static constexpr u8 sig[4] = {0x76, 0x50, 0x99, 0x10};
	EXPECT_EQ(std::memcmp(&img[4 * PAGE], sig, 4), 0);
	EXPECT_EQ(img[6 * PAGE + 4], 0x00); // 12345678 = 0x00BC614E, big-endian
	EXPECT_EQ(img[6 * PAGE + 7], 0x4E);
	for (u32 i = 7 * PAGE; i < 23 * PAGE; i++) // pages 7-22 zero = blank
		EXPECT_EQ(img[i], 0) << i;

	// Check digit: sum of the hex digits of page 4 bytes 4-7, mod 10.
	EXPECT_EQ(Tekken5Signature(0x00000000), 0x76509910u);
	EXPECT_EQ(Tekken5Signature(0x12345678), 0x76509916u); // 36 % 10
	EXPECT_EQ(Tekken5Signature(0xFFFFFFFF), 0x76509910u); // 120 % 10

	// Export cabinets (dongle PS2AC02 tag EXP1/EXP2/EXP3) want their own region bits.
	EXPECT_EQ(Tekken5Signature(0x12345678, 1), 0x76509926u);
	EXPECT_EQ(Tekken5Signature(0, 2), 0x76509930u);
	EXPECT_EQ(Tekken5Signature(0, 3), 0x76509930u);
	EXPECT_EQ(Tekken5Region("NM00019 TE53, Ver.B2 a026051307467a.ps2"), 2);
	EXPECT_EQ(Tekken5Region("NM00019 TE51, Ver.B4 a026051314505a.ps2"), 0);
	EXPECT_EQ(NewBlank(UID, 1, Title::Tekken5, 2)[4 * PAGE + 3], 0x30);
}
