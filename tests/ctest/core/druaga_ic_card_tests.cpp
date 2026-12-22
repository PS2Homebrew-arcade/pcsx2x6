// SPDX-FileCopyrightText: 2026 PCSX2x6 contributors
// SPDX-License-Identifier: GPL-3.0+

#include "DEV9/ACDruagaICCard.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>

using namespace ACDruagaICCard;

static u8 Bcc(const std::vector<u8>& frame, size_t end)
{
	u8 x = 0;
	for (size_t i = 1; i < end; i++)
		x ^= frame[i];
	return x;
}

static std::vector<u8> Frame(u8 cmd, const std::vector<u8>& payload)
{
	std::vector<u8> f = {0x02, cmd, static_cast<u8>(payload.size())};
	f.insert(f.end(), payload.begin(), payload.end());
	f.push_back(0x03);
	f.push_back(Bcc(f, f.size()));
	f.push_back(0x0d);
	f.push_back(0x0a);
	return f;
}

// Sends one request frame, checks the Feed() result, and returns the reply payload.
static std::vector<u8> Send(Reader& r, u8 cmd, const std::vector<u8>& payload, int expect)
{
	std::deque<u8> out;
	int got = NO_FRAME;
	for (u8 b : Frame(cmd, payload))
		got = r.Feed(b, out);
	EXPECT_EQ(got, expect);
	if (out.empty())
		return {};
	const std::vector<u8> reply(out.begin(), out.end());
	EXPECT_EQ(reply.size(), static_cast<size_t>(reply[2]) + 7);
	EXPECT_EQ(reply[0], 0x02);
	EXPECT_EQ(reply[1], cmd);
	EXPECT_EQ(reply[reply.size() - 4], 0x03);
	EXPECT_EQ(reply[reply.size() - 3], Bcc(reply, reply.size() - 3));
	EXPECT_EQ(reply[reply.size() - 2], 0x0d);
	EXPECT_EQ(reply[reply.size() - 1], 0x0a);
	return std::vector<u8>(reply.begin() + 3, reply.end() - 4);
}

static std::vector<u8> Send(Reader& r, u8 cmd, const std::vector<u8>& payload = {})
{
	return Send(r, cmd, payload, cmd);
}

static Image TestCard()
{
	Image card{};
	for (size_t i = 0; i < CARD_SIZE; i++)
		card[i] = static_cast<u8>(i * 7);
	// Generation 0x7ffffffe, its complement, and the copy.
	const u8 header[12] = {0xfe, 0xff, 0xff, 0x7f, 0x01, 0x00, 0x00, 0x80, 0xfe, 0xff, 0xff, 0x7f};
	std::copy(std::begin(header), std::end(header), card.begin() + 0x20);
	return card;
}

static void DrawIn(Reader& r)
{
	EXPECT_EQ(Send(r, POLL_STATUS), std::vector<u8>{1});
	EXPECT_EQ(Send(r, TRANSPORT_START, {'1'}), std::vector<u8>{'1'});
	EXPECT_EQ(Send(r, TRANSPORT_CONTINUE, {'1'}), std::vector<u8>{'1'});
	EXPECT_EQ(Send(r, POLL_STATUS), std::vector<u8>{2});
	EXPECT_EQ(r.phase, Phase::Ready);
}

TEST(DruagaICCard, InitializeWithoutCard)
{
	Reader r;
	EXPECT_EQ(Send(r, IDENTIFY), (std::vector<u8>{'3', '5', '0', '0'}));
	EXPECT_EQ(Send(r, INITIALIZE), (std::vector<u8>{0, 0}));
	EXPECT_EQ(Send(r, CONFIGURE, std::vector<u8>(13, 0xff)), (std::vector<u8>{0, 0}));
	EXPECT_EQ(Send(r, POLL_STATUS), std::vector<u8>{0});
	EXPECT_EQ(Send(r, PREPARE_ACCESS, {0, 0, 0, 0}), (std::vector<u8>{2, 0}));
	EXPECT_EQ(Send(r, READ48, {0})[0], 2);
}

TEST(DruagaICCard, RejectsBadFrames)
{
	Reader r;
	std::deque<u8> out;
	std::vector<u8> frame = Frame(IDENTIFY, {});
	frame[4] ^= 0xff; // checksum
	int got = NO_FRAME;
	for (u8 b : frame)
		got = r.Feed(b, out);
	EXPECT_EQ(got, BAD_FRAME);
	EXPECT_TRUE(out.empty());

	// Bytes before STX are skipped; the next frame is still read.
	EXPECT_EQ(r.Feed(0x55, out), NO_FRAME);
	EXPECT_EQ(Send(r, IDENTIFY).size(), 4u);

	EXPECT_TRUE(Send(r, IDENTIFY, {1}, BAD_LENGTH).empty());
	EXPECT_TRUE(Send(r, 0x99, {}, UNKNOWN_COMMAND).empty());
}

TEST(DruagaICCard, ReadsAndWritesBlocks)
{
	Reader r;
	int saves = 0;
	r.save = [&saves]() { return ++saves > 0; };
	const Image card = TestCard();
	r.Insert(card);
	DrawIn(r);

	const std::vector<u8> block = Send(r, READ48, {2});
	ASSERT_EQ(block.size(), 50u);
	EXPECT_EQ(block[0], 0);
	EXPECT_TRUE(std::equal(block.begin() + 2, block.end(), card.begin() + 96));
	EXPECT_EQ(Send(r, READ48, {16})[0], 2); // past the end of the card

	std::vector<u8> write = {1};
	for (u8 i = 0; i < 16; i++)
		write.push_back(0xa0 + i);
	EXPECT_EQ(Send(r, WRITE16, write), (std::vector<u8>{0, 0}));
	EXPECT_EQ(saves, 1);
	const std::vector<u8> reread = Send(r, READ16, {1});
	EXPECT_TRUE(std::equal(reread.begin() + 2, reread.end(), write.begin() + 1));
}

TEST(DruagaICCard, FailedSaveKeepsCard)
{
	Reader r;
	r.save = []() { return false; };
	const Image card = TestCard();
	r.Insert(card);
	DrawIn(r);

	std::vector<u8> write(49, 0x11);
	write[0] = 3;
	EXPECT_EQ(Send(r, WRITE48, write), (std::vector<u8>{2, 0}));
	EXPECT_EQ(r.card, card);
	EXPECT_EQ(Send(r, CONTROL, {2, 1, 0, 0, 0}), (std::vector<u8>{2, 0}));
	EXPECT_EQ(r.card, card);
}

TEST(DruagaICCard, ControlUpdatesGeneration)
{
	Reader r;
	r.Insert(TestCard());
	DrawIn(r);

	EXPECT_EQ(Send(r, CONTROL, {2, 1, 0, 0, 0}), (std::vector<u8>{0, 0}));
	const u8 expected[12] = {0xfd, 0xff, 0xff, 0x7f, 0x02, 0x00, 0x00, 0x80, 0xfd, 0xff, 0xff, 0x7f};
	EXPECT_TRUE(std::equal(std::begin(expected), std::end(expected), r.card.begin() + 0x20));

	EXPECT_EQ(Send(r, CONTROL, {1, 1, 0, 0, 0}), (std::vector<u8>{2, 0})); // other selectors
	r.card[0x28] ^= 1;
	EXPECT_EQ(Send(r, CONTROL, {2, 1, 0, 0, 0}), (std::vector<u8>{2, 0})); // inconsistent copy
	EXPECT_EQ(Send(r, CONTROL, {2}, BAD_LENGTH), (std::vector<u8>{2, 0}));
}

TEST(DruagaICCard, GameReturnsCard)
{
	Reader r;
	r.Insert(TestCard());
	DrawIn(r);

	EXPECT_EQ(Send(r, TRANSPORT_START, {'6'}), std::vector<u8>{'1'});
	EXPECT_EQ(r.phase, Phase::Releasing);
	EXPECT_EQ(Send(r, POLL_STATUS), std::vector<u8>{2});
	EXPECT_EQ(Send(r, TRANSPORT_CONTINUE, {'1'}), std::vector<u8>{'1'});
	EXPECT_EQ(r.phase, Phase::Absent);
	EXPECT_EQ(Send(r, POLL_STATUS), std::vector<u8>{0});
	EXPECT_EQ(r.card, Image{});
}
