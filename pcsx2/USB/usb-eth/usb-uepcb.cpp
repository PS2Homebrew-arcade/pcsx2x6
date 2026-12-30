// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "USB/qemu-usb/qusb.h"
#include "USB/qemu-usb/desc.h"
#include "USB/qemu-usb/USBinternal.h"
#include "USB/usb-eth/usb-uepcb.h"
#include "USB/USB.h"
#include "common/Console.h"
#include "common/ScopedGuard.h"
#include "common/StringUtil.h"
#include "Host.h"
#include "StateWrapper.h"
#include "IopMem.h" // runtime IOP-side patches for the game's network stack (see patch_network_stack)

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>  // SIO_UDP_CONNRESET
#include <shellapi.h> // firewall rule elevation (ShellExecuteEx "runas")
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
using socket_t = SOCKET;
#define UEPCB_INVALID_SOCKET INVALID_SOCKET
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
using socket_t = int;
#define UEPCB_INVALID_SOCKET (-1)
#endif

namespace usb_uepcb
{
	// ---- UE PCB (ADMtek Pegasus / AN986) USB descriptors ----
	// VID 0x0B9A (Namco), PID 0x0500. EP1 IN bulk(0x81), EP2 OUT bulk(0x02),
	// EP3 IN interrupt(0x83). All bulk maxpkt 64. Values match a real UE PCB's
	// enumeration (originally ported from Play!'s HLE UsbUePcbDevice).
	static const u8 uepcb_dev_descriptor[] = {
		0x12, 0x01, 0x10, 0x01, 0xFF, 0x00, 0x00, 0x40,
		0x9A, 0x0B, 0x00, 0x05, 0x01, 0x02, 0x01, 0x02, 0x03, 0x01};

	static const u8 uepcb_config_descriptor[] = {
		// config (9): wTotalLength=0x27(39), 1 iface, self-powered, 100mA
		0x09, 0x02, 0x27, 0x00, 0x01, 0x01, 0x00, 0xC0, 0x32,
		// interface (9): 3 endpoints, vendor class
		0x09, 0x04, 0x00, 0x00, 0x03, 0xFF, 0x00, 0x00, 0x00,
		// EP1 IN bulk (7)
		0x07, 0x05, 0x81, 0x02, 0x40, 0x00, 0x00,
		// EP2 OUT bulk (7)
		0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00,
		// EP3 IN interrupt (7): maxpkt 8, interval 10
		0x07, 0x05, 0x83, 0x03, 0x08, 0x00, 0x0A};

	static const char* uepcb_strings[] = {
		"", "Namco", "UE PCB", ""};

	static constexpr int DEFAULT_PORT = 7500;
	static constexpr u32 IOP_RAM_SIZE = 0x800000; // System 246/256 IOP RAM
	static constexpr size_t IN_QUEUE_MAX = 4096;

	// UDP wire format. Every build with the UDP transport uses the same format, so they can play together.
	//   frame:     [0x00][flags][seq lo][seq hi][ethernet frame]  (flags bits 1-7 = sender id, see udp_sid)
	//   peer list: [0x01][your sender id][count][count x (IPv4 address 4 bytes, port 2 bytes)], network byte order
	//   keepalive: [0x55]
	static constexpr u8 UDP_FRAME = 0x00;
	static constexpr u8 UDP_PEERLIST = 0x01;
	static constexpr u8 UDP_KEEPALIVE = 0x55;
	static constexpr u8 HOST_SID = 127; // joins get 1-126 from the host

	// Per-sender receive state for the UDP transport: duplicate detection and statistics for the log.
	struct RxStream
	{
		std::vector<u32> ring; // the last 4096 sequence numbers, indexed by seq & 4095
		u32 first = 0;
		u32 last = 0;
		u32 highest = 0;
		u64 frames = 0;
		u64 dups = 0;
		u64 last_arrival_ms = 0;
		u32 max_gap_ms = 0;
	};

	typedef struct UePcbState
	{
		USBDevice dev{};
		USBDesc desc{};
		USBDescDevice desc_dev{};
		u32 usb_port = 0;

		// AN986 chip register shadow. Reg 0x10-0x15 = MAC address.
		u8 an986_regs[0x40] = {};
		u8 eeprom_word = 0; // last EEPROM word selected via reg 0x20 write
		u8 mii_phyaddr = 1; // PHY addr selected by the last reg 0x25 write
		u8 mii_reg = 1;     // MII register selected by the last reg 0x25 write
		bool init_done = false;       // reg 0x7C written = NIC setup complete
		bool link_event_sent = false; // link-up interrupt already delivered once

		// BULK OUT reassembly (see uepcb_handle_data).
		std::vector<u8> tx_accum;
		bool tx_skip = false; // bad length prefix: drop the rest of this transfer

		// IOP-side network stack fixes (see patch_network_stack).
		u32 token_count = 0;
		u32 netif_at = 0; // offset of the netif MTU field in IOP RAM, 0 = not located yet
		u8 netif_last_flags = 0xfe;
		bool link_check_patched = false;
		bool dispatch_gate_patched = false;

		// Connection settings ([USB1] UePcb_*). UpdateSettings reconnects when they change.
		struct NetConfig
		{
			std::string peer; // 1P's IP, empty = this PC is 1P
			std::string bind; // 1P's listen address
			int port = DEFAULT_PORT;
			bool udp = true;
			bool operator==(const NetConfig&) const = default;
		};
		NetConfig net_cfg;
		NetConfig net_cfg_rejected; // last config ignored for an invalid IP (warn once)

		// Netplay peer transport. Role: 1P = host (listens), 2P-4P = join
		// (connect to the host). The host also acts as an N-way hub, relaying
		// every frame to all other peers, which handles both 2-player and
		// 4-player games with one code path.
		bool is_host = false;
		bool udp = true;
		u8 mac[6] = {0x00, 0x90, 0x2E, 0x11, 0x22, 0x33}; // this instance's NIC MAC
		std::atomic<u64> game_mac{0}; // MAC the game actually sends from, see remember_game_mac
		int peer_port = DEFAULT_PORT;
		std::string peer_ip; // join: host address to connect to
		std::string bind_ip; // host: listen address
		std::mutex in_lock;
		std::deque<std::vector<u8>> in_q; // inbound frames (already BULK IN framed)
		std::thread peer_thread;
		std::atomic<bool> peer_stop{false};

		// TCP transport (UePcb_Udp = false).
		std::mutex sock_lock;
		socket_t listen_sock = UEPCB_INVALID_SOCKET;
		std::mutex peers_lock;
		std::vector<socket_t> peers; // host: all joined peers / join: 1 hub connection

		// UDP transport (default). Each ethernet frame goes in one datagram, so a lost
		// datagram costs only that frame, which the game's own TCP resends, as on a real
		// network. A TCP tunnel holds back every later frame until the lost one is resent.
		socket_t udp_sock = UEPCB_INVALID_SOCKET;
		sockaddr_in udp_host{}; // join: the host's address
		struct UdpPeer
		{
			sockaddr_in addr;
			u64 last_ms; // host: last datagram from this peer / join: first direct frame (0 = none yet)
			u8 sid;
		};
		std::mutex upeers_lock;
		std::vector<UdpPeer> upeers; // host: peers learned from incoming datagrams
		// Join: the other joins, from the host's peer list. Frames are also sent to them
		// directly (one hop instead of two through the host); the copy relayed by the host
		// is then dropped as a duplicate. Builds without this ignore the peer list.
		std::mutex mesh_lock;
		std::vector<UdpPeer> mesh_peers;
		std::atomic<u64> udp_last_tx_ms{0};
		u16 udp_seq = 0;
		// Sender id, sent in the flags byte and part of the duplicate-detection key: frames
		// with the same source MAC (broadcasts, or zero-MAC control frames) from different
		// senders must not be taken as duplicates of each other. The host assigns the ids so
		// they never collide.
		std::atomic<u8> udp_sid{0};
		u8 udp_next_sid = 1; // host: next id to assign
		std::map<u64, RxStream> rx_streams; // transport thread only
		u64 rx_last_log_ms = 0;
	} UePcbState;

	// ---------------- peer transport helpers ----------------
	static void wsa_ensure()
	{
#ifdef _WIN32
		static bool init = []() {
			WSADATA w;
			WSAStartup(MAKEWORD(2, 2), &w);
			return true;
		}();
		(void)init;
#endif
	}

	static void sock_close(socket_t x)
	{
#ifdef _WIN32
		closesocket(x);
#else
		close(x);
#endif
	}

	static u64 now_ms()
	{
		return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch())
									.count());
	}

	static bool is_ipv4(const std::string& ip)
	{
		in_addr a{};
		return inet_pton(AF_INET, ip.c_str(), &a) == 1;
	}

	// Role auto-detection: every PC enters the same "1P's IP" value; the PC
	// whose own (non-loopback) local IP matches becomes the host. Detected by
	// attempting to bind the address - bind succeeds only for local IPs.
	// 127.x is excluded so a second instance on the same PC joins instead.
	static bool ip_is_own(const std::string& ip)
	{
		if (ip.empty() || ip == "0.0.0.0" || ip.rfind("127.", 0) == 0)
			return false;
		wsa_ensure();
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_port = 0;
		if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1)
			return false;
		socket_t t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (t == UEPCB_INVALID_SOCKET)
			return false;
		const bool local = (bind(t, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
		sock_close(t);
		return local;
	}

	static bool udp_addr_eq(const sockaddr_in& a, const sockaddr_in& b)
	{
		return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
	}

	static bool recv_exact(socket_t c, u8* buf, int len)
	{
		int off = 0;
		while (off < len)
		{
			const int n = recv(c, reinterpret_cast<char*>(buf + off), len - off, 0);
			if (n <= 0)
				return false;
			off += n;
		}
		return true;
	}

	static bool send_exact(socket_t c, const u8* buf, int len)
	{
		int off = 0;
		while (off < len)
		{
			const int n = send(c, reinterpret_cast<const char*>(buf + off), len - off, 0);
			if (n <= 0)
				return false;
			off += n;
		}
		return true;
	}

	// AN986 MII register values, modeled on a real UE PCB. Only PHY address 1
	// exists; regs 2/3 are the PHY ID, which the game's driver validates.
	static u16 mii_val(u8 reg)
	{
		switch (reg)
		{
			case 0x00: return 0x3100; // BMCR
			case 0x01: return 0x786d; // BMSR: link-up + autoneg-complete
			case 0x02: return 0x001d; // PHY ID hi
			case 0x03: return 0x2411; // PHY ID lo
			case 0x04: return 0x05e1; // ANAR
			case 0x05: return 0x0001; // ANLPAR
			default: return 0x0000;
		}
	}

	// Generate the response for a vendor register read (bRequest 0xF0).
	// Output is `length` bytes, zero padded. handle_control applies further
	// overlays (MAC/EEPROM/link bits) on top of this afterwards.
	static void an986_read_local(UePcbState* s, int reg, int length, u8* data)
	{
		u8 tmp[8] = {};
		int n = 0;
		if (reg == 0x2B && s->init_done && !s->link_event_sent)
		{
			// Deliver a link-up interrupt event exactly once, right after the
			// driver finishes NIC setup. Without real PHY interrupts the
			// driver would otherwise never see the link come up.
			tmp[0] = 0x18; tmp[1] = 0x01; tmp[3] = 0x60; n = 5;
			s->link_event_sent = true;
		}
		else if (reg == 0x25)
		{
			const u16 val = (s->mii_phyaddr == 1) ? mii_val(s->mii_reg) : 0xFFFF;
			tmp[0] = s->mii_phyaddr;
			tmp[1] = val & 0xFF;
			tmp[2] = (val >> 8) & 0xFF;
			tmp[3] = 0x80 | (s->mii_reg & 0x1F);
			n = 4;
		}
		else if (reg == 0x28)
		{
			tmp[0] = 0x80 | (s->mii_reg & 0x1F);
			n = 2;
		}
		else if (reg == 0x2B)
		{
			tmp[3] = 0x60; n = 5; // idle, 100M link
		}
		else if (reg == 0x23)
		{
			tmp[0] = 0x04; n = 2; // EEPROM/PHY done bit
		}
		else if (reg == 0x21)
		{
			tmp[2] = 0x04; n = 3; // EEPROM data + done; words 0-2 carry the MAC
			if (s->eeprom_word < 3)
			{
				tmp[0] = s->mac[s->eeprom_word * 2];
				tmp[1] = s->mac[s->eeprom_word * 2 + 1];
			}
		}
		else if (reg == 0x10)
		{
			std::memcpy(tmp, s->mac, 6); n = 6;
		}
		else if (reg == 0x01)
		{
			n = 2;
		}
		else
		{
			n = length; // unknown register -> zeros
		}
		std::memset(data, 0, length);
		const int copy = std::min<int>(std::min<int>(length, n), (int)sizeof(tmp));
		if (copy > 0)
			std::memcpy(data, tmp, copy);
	}

	// Wrap an ethernet frame in the AN986 BULK IN (RX) format:
	// [2-byte LE length = frame length + 8][frame][8 zero bytes].
	static std::vector<u8> to_bulkin(const u8* eth, int len)
	{
		const int padded_len = std::max<int>(len, 60);
		std::vector<u8> v;
		v.reserve(2 + padded_len + 8);
		const int p = padded_len + 8;
		v.push_back(static_cast<u8>(p & 0xFF));
		v.push_back(static_cast<u8>((p >> 8) & 0xFF));
		v.insert(v.end(), eth, eth + len);
		v.insert(v.end(), padded_len - len, 0);
		v.insert(v.end(), 8, 0);
		return v;
	}

	static void push_in_q(UePcbState* s, std::vector<u8> v)
	{
		std::lock_guard<std::mutex> lk(s->in_lock);
		if (s->in_q.size() >= IN_QUEUE_MAX)
			s->in_q.pop_front(); // drop-oldest
		s->in_q.push_back(std::move(v));
	}

	static bool pop_in_q(UePcbState* s, std::vector<u8>& out)
	{
		std::lock_guard<std::mutex> lk(s->in_lock);
		if (s->in_q.empty())
			return false;
		out = std::move(s->in_q.front());
		s->in_q.pop_front();
		return true;
	}

	static u64 mac_key(const u8* m)
	{
		u64 k = 0;
		for (int i = 0; i < 6; i++)
			k = (k << 8) | m[i];
		return k;
	}

	// Our MAC: the one picked for this session, or the one the game actually uses (they
	// differ after loading a savestate made in an earlier session, see remember_game_mac).
	static bool is_my_mac(const UePcbState* s, const u8* m)
	{
		if (std::memcmp(m, s->mac, 6) == 0)
			return true;
		const u64 g = s->game_mac.load(std::memory_order_relaxed);
		return g != 0 && mac_key(m) == g;
	}

	// The MAC is picked at random for every session and is not part of the savestate, so after
	// loading a state from an earlier session the game keeps sending from the old MAC and the
	// other players address their frames to it. Remember the source MAC of the frames the game
	// sends so the RX filter accepts those frames. Only MACs this device can have handed out
	// (Namco OUI, or the OUI of a MacHex override) are taken, never a garbled frame's contents.
	static void remember_game_mac(UePcbState* s, const u8* eth)
	{
		static constexpr u8 namco_oui[3] = {0x00, 0x90, 0x2E};
		const u8* src = eth + 6;
		if (std::memcmp(src, namco_oui, 3) != 0 && std::memcmp(src, s->mac, 3) != 0)
			return;
		const u64 key = mac_key(src);
		if (s->game_mac.exchange(key, std::memory_order_relaxed) != key && std::memcmp(src, s->mac, 6) != 0)
		{
			Console.WriteLn("UePCB: the game uses MAC %02x:%02x:%02x:%02x:%02x:%02x (savestate from an earlier session), "
							"accepting frames sent to it",
				src[0], src[1], src[2], src[3], src[4], src[5]);
		}
	}

	// Hand a received frame to the game, filtered like a real NIC does: only frames sent to
	// our MAC, broadcast or multicast. The host relays every frame to every player, so with
	// 3-4 players most unicast frames are for someone else and would only load the game's
	// network stack.
	static void deliver_rx(UePcbState* s, const u8* eth, int len)
	{
		if (len >= 14 && ((eth[0] & 0x01) != 0 || is_my_mac(s, eth)))
			push_in_q(s, to_bulkin(eth, len));
	}

	// ---------------- TCP transport ----------------
	// Wire format: [4-byte BE length][raw ethernet frame].

	// Receive loop for one peer connection (join side).
	static void tcp_recv_loop(UePcbState* s, socket_t conn)
	{
		while (!s->peer_stop)
		{
			u8 hdr[4];
			if (!recv_exact(conn, hdr, 4))
				break;
			const u32 ln = (hdr[0] << 24) | (hdr[1] << 16) | (hdr[2] << 8) | hdr[3];
			if (ln < 14 || ln > 2048)
				break;
			std::vector<u8> eth(ln);
			if (!recv_exact(conn, eth.data(), ln))
				break;
			deliver_rx(s, eth.data(), static_cast<int>(eth.size()));
		}
	}

	// Send a raw ethernet frame to every connected peer, except `skip`.
	static void tcp_send_all(UePcbState* s, const u8* eth, int len, socket_t skip = UEPCB_INVALID_SOCKET)
	{
		const u8 hdr[4] = {static_cast<u8>((len >> 24) & 0xFF), static_cast<u8>((len >> 16) & 0xFF),
			static_cast<u8>((len >> 8) & 0xFF), static_cast<u8>(len & 0xFF)};
		std::lock_guard<std::mutex> lk(s->peers_lock);
		for (socket_t p : s->peers)
		{
			if (p != skip && p != UEPCB_INVALID_SOCKET)
			{
				send_exact(p, hdr, 4);
				send_exact(p, eth, len);
			}
		}
	}

	static void tcp_remove_peer(UePcbState* s, socket_t p)
	{
		std::lock_guard<std::mutex> lk(s->peers_lock);
		for (auto it = s->peers.begin(); it != s->peers.end(); ++it)
		{
			if (*it == p)
			{
				s->peers.erase(it);
				break;
			}
		}
		sock_close(p);
	}

	// Join side: keep one connection to the host, reconnecting every ~2s.
	static void tcp_join_loop(UePcbState* s)
	{
		while (!s->peer_stop)
		{
			socket_t conn = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (conn != UEPCB_INVALID_SOCKET)
			{
				sockaddr_in a{};
				a.sin_family = AF_INET;
				a.sin_port = htons(static_cast<u16>(s->peer_port));
				inet_pton(AF_INET, s->peer_ip.c_str(), &a.sin_addr);
				if (connect(conn, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0)
				{
					int nd = 1;
					setsockopt(conn, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd));
					{
						std::lock_guard<std::mutex> lk(s->peers_lock);
						s->peers.assign(1, conn);
					}
					{
						std::lock_guard<std::mutex> lk(s->in_lock);
						s->in_q.clear();
					}
					Console.WriteLn("UePCB: netplay (TCP) connected to %s:%d", s->peer_ip.c_str(), s->peer_port);
					tcp_recv_loop(s, conn);
					{
						std::lock_guard<std::mutex> lk(s->peers_lock);
						if (!s->peers.empty())
						{
							sock_close(s->peers[0]);
							s->peers.clear();
						}
					}
				}
				else
					sock_close(conn);
			}
			for (int i = 0; i < 20 && !s->peer_stop; i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}

	// Host side: select-based accept/receive loop. Every received frame goes
	// to our own inbound queue (the host is a player too) and is relayed to
	// all other peers.
	static void tcp_host_loop(UePcbState* s)
	{
		socket_t ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (ls == UEPCB_INVALID_SOCKET)
			return;
		int one = 1;
		setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_port = htons(static_cast<u16>(s->peer_port));
		inet_pton(AF_INET, s->bind_ip.c_str(), &a.sin_addr);
		if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
		{
			Console.Error("UePCB: netplay (TCP) host bind %s:%d FAILED", s->bind_ip.c_str(), s->peer_port);
			sock_close(ls);
			return;
		}
		listen(ls, 8);
		{
			std::lock_guard<std::mutex> lk(s->sock_lock);
			s->listen_sock = ls;
		}
		Console.WriteLn("UePCB: netplay (TCP) host listening on %s:%d", s->bind_ip.c_str(), s->peer_port);
		while (!s->peer_stop)
		{
			fd_set rf;
			FD_ZERO(&rf);
			FD_SET(ls, &rf);
			socket_t maxfd = ls;
			{
				std::lock_guard<std::mutex> lk(s->peers_lock);
				for (socket_t p : s->peers)
				{
					FD_SET(p, &rf);
					if (p > maxfd)
						maxfd = p;
				}
			}
			timeval tv{0, 500000};
			const int r = select(static_cast<int>(maxfd) + 1, &rf, nullptr, nullptr, &tv);
			if (s->peer_stop)
				break;
			if (r <= 0)
				continue;
			if (FD_ISSET(ls, &rf))
			{
				socket_t conn = accept(ls, nullptr, nullptr);
				if (conn != UEPCB_INVALID_SOCKET)
				{
					int nd = 1;
					setsockopt(conn, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd));
					size_t cnt;
					{
						std::lock_guard<std::mutex> lk(s->peers_lock);
						s->peers.push_back(conn);
						cnt = s->peers.size();
					}
					Console.WriteLn("UePCB: netplay (TCP) peer connected (%d total)", static_cast<int>(cnt));
				}
			}
			std::vector<socket_t> snap;
			{
				std::lock_guard<std::mutex> lk(s->peers_lock);
				snap = s->peers;
			}
			for (socket_t p : snap)
			{
				if (!FD_ISSET(p, &rf))
					continue;
				u8 hdr[4];
				if (!recv_exact(p, hdr, 4))
				{
					tcp_remove_peer(s, p);
					continue;
				}
				const u32 ln = (hdr[0] << 24) | (hdr[1] << 16) | (hdr[2] << 8) | hdr[3];
				if (ln < 14 || ln > 2048)
				{
					tcp_remove_peer(s, p);
					continue;
				}
				std::vector<u8> eth(ln);
				if (!recv_exact(p, eth.data(), ln))
				{
					tcp_remove_peer(s, p);
					continue;
				}
				deliver_rx(s, eth.data(), static_cast<int>(ln));      // our own RX
				tcp_send_all(s, eth.data(), static_cast<int>(ln), p); // relay to the others
			}
		}
		std::lock_guard<std::mutex> lk(s->peers_lock);
		for (socket_t p : s->peers)
			if (p != UEPCB_INVALID_SOCKET)
				sock_close(p);
		s->peers.clear();
	}

	static void tcp_thread_main(UePcbState* s)
	{
		wsa_ensure();
		if (s->is_host)
			tcp_host_loop(s);
		else
			tcp_join_loop(s);
	}

	// ---------------- UDP transport ----------------
	static void udp_send_to(socket_t us, const u8* buf, int len, const sockaddr_in& to)
	{
		sendto(us, reinterpret_cast<const char*>(buf), len, 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
	}

	// Send a frame the game transmitted: the host sends it to every peer, a join to the
	// host and directly to the other joins.
	static void udp_send_frame(UePcbState* s, const u8* eth, int len)
	{
		const socket_t us = s->udp_sock;
		if (us == UEPCB_INVALID_SOCKET)
			return;
		u8 pkt[2048];
		if (len + 4 > static_cast<int>(sizeof(pkt)))
			return;
		const u16 seq = s->udp_seq++;
		pkt[0] = UDP_FRAME;
		pkt[1] = static_cast<u8>(s->udp_sid.load(std::memory_order_relaxed) << 1);
		pkt[2] = static_cast<u8>(seq & 0xFF);
		pkt[3] = static_cast<u8>(seq >> 8);
		std::memcpy(pkt + 4, eth, len);
		if (s->is_host)
		{
			std::lock_guard<std::mutex> lk(s->upeers_lock);
			for (const auto& p : s->upeers)
				udp_send_to(us, pkt, len + 4, p.addr);
		}
		else
		{
			udp_send_to(us, pkt, len + 4, s->udp_host);
			std::lock_guard<std::mutex> lk(s->mesh_lock);
			for (const auto& p : s->mesh_peers)
				udp_send_to(us, pkt, len + 4, p.addr);
		}
		s->udp_last_tx_ms = now_ms();
	}

	// Track a received frame per sender. Returns true if it is a duplicate: a join gets the
	// frames of the other joins twice, directly and relayed by the host; only the first copy
	// goes to the game. Also logs gaps and a summary every 30 seconds (useful when a player
	// reports stutter: a gap shows which sender stopped and for how long).
	static bool udp_track_rx(UePcbState* s, const u8* eth, int len, u8 flags, u16 seq, u64 now)
	{
		if (len < 12)
			return false;
		u64 src = 0;
		std::memcpy(&src, eth + 6, 6);
		const u64 key = src | (static_cast<u64>((flags >> 1) & 0x7F) << 48);
		// Frames from a broadcast or zero source MAC are always delivered. A duplicate is
		// harmless to the game (it happens on real networks too); dropping a frame is not.
		const bool dedupable = (eth[6] & 1) == 0 && src != 0;
		auto [it, inserted] = s->rx_streams.try_emplace(key);
		RxStream& st = it->second;
		u32 vseq;
		if (inserted)
		{
			st.ring.assign(4096, 0xFFFFFFFFu);
			vseq = seq;
			st.first = st.highest = vseq;
		}
		else
		{
			vseq = st.last + static_cast<s16>(seq - static_cast<u16>(st.last)); // extend to 32 bits
			if (vseq > st.highest)
				st.highest = vseq;
		}
		st.last = vseq;

		bool dup = false;
		u32& slot = st.ring[vseq & 4095];
		if (slot == vseq)
		{
			st.dups++;
			dup = true;
		}
		else
		{
			slot = vseq;
			st.frames++;
			if (st.last_arrival_ms)
			{
				const u32 gap = static_cast<u32>(now - st.last_arrival_ms);
				if (gap > st.max_gap_ms)
					st.max_gap_ms = gap;
				// Between rounds the game itself sends only every ~100 ms, so 120 ms keeps
				// this quiet unless something actually stalled.
				if (gap > 120 && st.frames > 500)
					Console.WriteLn("UePCB: no frames from sender %u (MAC ..%02x:%02x) for %u ms",
						static_cast<unsigned>((key >> 48) & 0x7F), static_cast<unsigned>((key >> 32) & 0xFF),
						static_cast<unsigned>((key >> 40) & 0xFF), gap);
			}
			st.last_arrival_ms = now;
		}

		if (now - s->rx_last_log_ms > 30000)
		{
			s->rx_last_log_ms = now;
			for (auto& [k, v] : s->rx_streams)
			{
				const s64 lost = static_cast<s64>(v.highest - v.first + 1) - static_cast<s64>(v.frames);
				Console.WriteLn("UePCB: rx sender %u (MAC ..%02x:%02x): frames=%llu duplicates=%llu lost=%lld max gap=%u ms",
					static_cast<unsigned>((k >> 48) & 0x7F), static_cast<unsigned>((k >> 32) & 0xFF),
					static_cast<unsigned>((k >> 40) & 0xFF), v.frames, v.dups, lost, v.max_gap_ms);
				v.max_gap_ms = 0;
			}
		}
		return dup && dedupable;
	}

	// Host: send every join the list of the other peers, with the join's own sender id.
	static void udp_send_peerlists(UePcbState* s)
	{
		std::lock_guard<std::mutex> lk(s->upeers_lock);
		for (const auto& dst : s->upeers)
		{
			u8 pl[3 + 6 * 8];
			int cnt = 0;
			for (const auto& p : s->upeers)
			{
				if (cnt >= 8 || udp_addr_eq(p.addr, dst.addr))
					continue;
				std::memcpy(pl + 3 + cnt * 6, &p.addr.sin_addr.s_addr, 4);
				std::memcpy(pl + 3 + cnt * 6 + 4, &p.addr.sin_port, 2);
				cnt++;
			}
			pl[0] = UDP_PEERLIST;
			pl[1] = dst.sid;
			pl[2] = static_cast<u8>(cnt);
			udp_send_to(s->udp_sock, pl, 3 + cnt * 6, dst.addr);
		}
	}

	// Host: register the sender of a datagram. Returns true for a new peer.
	static bool udp_learn_peer(UePcbState* s, const sockaddr_in& src, u64 now)
	{
		std::lock_guard<std::mutex> lk(s->upeers_lock);
		bool known = false;
		for (auto& p : s->upeers)
		{
			if (udp_addr_eq(p.addr, src))
			{
				p.last_ms = now;
				known = true;
				break;
			}
		}
		if (!known)
		{
			const u8 sid = s->udp_next_sid;
			s->udp_next_sid = (s->udp_next_sid >= 126) ? 1 : (s->udp_next_sid + 1);
			s->upeers.push_back({src, now, sid});
			char ip[64] = {};
			inet_ntop(AF_INET, &src.sin_addr, ip, sizeof(ip));
			Console.WriteLn("UePCB: netplay (UDP) peer %s:%u joined (%d total), sender id %u", ip,
				static_cast<unsigned>(ntohs(src.sin_port)), static_cast<int>(s->upeers.size()),
				static_cast<unsigned>(sid));
		}
		// Forget peers silent for 60 s (a restarted join comes back from a new port).
		for (auto it = s->upeers.begin(); it != s->upeers.end();)
		{
			if (now - it->last_ms > 60000 && !udp_addr_eq(it->addr, src))
				it = s->upeers.erase(it);
			else
				++it;
		}
		return !known;
	}

	// Join: take the peer list from the host (it replaces the previous one).
	static void udp_take_peerlist(UePcbState* s, const u8* buf, int n)
	{
		if (buf[1] >= 1 && buf[1] <= 126 && s->udp_sid.load(std::memory_order_relaxed) != buf[1])
		{
			s->udp_sid = buf[1];
			Console.WriteLn("UePCB: netplay (UDP) sender id %u assigned by the host", static_cast<unsigned>(buf[1]));
		}
		const int cnt = std::min<int>(buf[2], (n - 3) / 6);
		std::lock_guard<std::mutex> lk(s->mesh_lock);
		bool changed = (cnt != static_cast<int>(s->mesh_peers.size()));
		std::vector<UePcbState::UdpPeer> list;
		for (int i = 0; i < cnt; i++)
		{
			sockaddr_in pa{};
			pa.sin_family = AF_INET;
			std::memcpy(&pa.sin_addr.s_addr, buf + 3 + i * 6, 4);
			std::memcpy(&pa.sin_port, buf + 3 + i * 6 + 4, 2);
			UePcbState::UdpPeer np{pa, 0, 0};
			bool exists = false;
			for (const auto& op : s->mesh_peers)
			{
				if (udp_addr_eq(op.addr, pa))
				{
					exists = true;
					np.last_ms = op.last_ms;
					break;
				}
			}
			changed |= !exists;
			list.push_back(np);
		}
		if (changed)
			Console.WriteLn("UePCB: netplay (UDP) %d other join(s) to send to directly", cnt);
		s->mesh_peers.swap(list);
	}

	// Join: the first frame that arrives directly from another join shows that the direct link works.
	static void udp_note_direct_rx(UePcbState* s, const sockaddr_in& src, u64 now)
	{
		std::lock_guard<std::mutex> lk(s->mesh_lock);
		for (auto& p : s->mesh_peers)
		{
			if (udp_addr_eq(p.addr, src) && p.last_ms == 0)
			{
				p.last_ms = now;
				char ip[64] = {};
				inet_ntop(AF_INET, &src.sin_addr, ip, sizeof(ip));
				Console.WriteLn("UePCB: netplay (UDP) direct link from %s:%u is up", ip,
					static_cast<unsigned>(ntohs(src.sin_port)));
				break;
			}
		}
	}

	// Join: keepalive to the host (keeps the host's peer entry and any NAT mapping alive) and to
	// the other joins (sending in both directions opens stateful firewalls/NAT for the direct link).
	static void udp_send_keepalives(UePcbState* s, u64 now)
	{
		const u8 ka = UDP_KEEPALIVE;
		udp_send_to(s->udp_sock, &ka, 1, s->udp_host);
		std::lock_guard<std::mutex> lk(s->mesh_lock);
		for (const auto& p : s->mesh_peers)
			udp_send_to(s->udp_sock, &ka, 1, p.addr);
		s->udp_last_tx_ms = now;
	}

	static void udp_thread_main(UePcbState* s)
	{
		const socket_t us = s->udp_sock;
		u8 buf[2048];
		u64 last_peerlist_ms = 0;
		while (!s->peer_stop)
		{
			sockaddr_in src{};
			socklen_t sl = sizeof(src);
			const int n = recvfrom(us, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&src), &sl);
			const u64 now = now_ms();
			if (!s->is_host && now - s->udp_last_tx_ms > 1000)
				udp_send_keepalives(s, now);
			if (n <= 0)
				continue; // timeout (500 ms, to check peer_stop) or a benign error

			if (s->is_host)
			{
				// Peer lists: right away for a new peer, then every 2 s (in case one is lost).
				if (udp_learn_peer(s, src, now) || now - last_peerlist_ms > 2000)
				{
					last_peerlist_ms = now;
					udp_send_peerlists(s);
				}
			}
			else if (buf[0] == UDP_PEERLIST && n >= 3)
			{
				udp_take_peerlist(s, buf, n);
				continue;
			}

			if (n < 4 + 14 || buf[0] != UDP_FRAME)
				continue; // keepalive or unknown
			const u8* eth = buf + 4;
			const int len = n - 4;
			const bool dup = udp_track_rx(s, eth, len, buf[1], static_cast<u16>(buf[2] | (buf[3] << 8)), now);
			if (!s->is_host && !udp_addr_eq(src, s->udp_host))
				udp_note_direct_rx(s, src, now);
			if (!dup)
				deliver_rx(s, eth, len);
			if (s->is_host)
			{
				// Relay to everyone but the sender, header included (the sender id stays).
				std::lock_guard<std::mutex> lk(s->upeers_lock);
				for (const auto& p : s->upeers)
				{
					if (!udp_addr_eq(p.addr, src))
						udp_send_to(us, buf, n, p.addr);
				}
			}
		}
	}

	static bool udp_open(UePcbState* s)
	{
		wsa_ensure();
		socket_t us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (us == UEPCB_INVALID_SOCKET)
			return false;
#ifdef _WIN32
		// Without this, recvfrom fails with WSAECONNRESET after a datagram to a closed port
		// (a peer that left), which would disturb the receive loop.
		BOOL report = FALSE;
		DWORD got = 0;
		WSAIoctl(us, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &got, nullptr, nullptr);
		DWORD timeout = 500;
#else
		timeval timeout{0, 500000};
#endif
		setsockopt(us, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
		// 4 MB buffers: with the default 64 KB, a short stall of the emulator thread (GS, shader
		// compiles) overflowed them and lost ~0.3% of the frames, each costing a game TCP resend.
		const int bufsz = 4 * 1024 * 1024;
		setsockopt(us, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufsz), sizeof(bufsz));
		setsockopt(us, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufsz), sizeof(bufsz));

		sockaddr_in a{};
		a.sin_family = AF_INET;
		if (s->is_host)
		{
			a.sin_port = htons(static_cast<u16>(s->peer_port));
			inet_pton(AF_INET, s->bind_ip.c_str(), &a.sin_addr);
			if (bind(us, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
			{
				Console.Error("UePCB: netplay (UDP) host bind %s:%d FAILED", s->bind_ip.c_str(), s->peer_port);
				sock_close(us);
				return false;
			}
		}
		else
		{
			bind(us, reinterpret_cast<sockaddr*>(&a), sizeof(a)); // any local port
			s->udp_host = {};
			s->udp_host.sin_family = AF_INET;
			s->udp_host.sin_port = htons(static_cast<u16>(s->peer_port));
			inet_pton(AF_INET, s->peer_ip.c_str(), &s->udp_host.sin_addr);
		}
		s->udp_sock = us;
		if (!s->is_host)
			udp_send_keepalives(s, now_ms()); // say hello right away
		return true;
	}

#ifdef _WIN32
	// Host side: allow the netplay port through Windows Firewall. Checks
	// for the rule first so the UAC prompt appears only once; the rule
	// persists across sessions.
	static bool fw_rule_exists(const char* rule)
	{
		std::string cmd = "netsh advfirewall firewall show rule name=\"" + std::string(rule) + "\"";
		STARTUPINFOA si{};
		si.cb = sizeof(si);
		si.dwFlags = STARTF_USESHOWWINDOW;
		si.wShowWindow = SW_HIDE;
		PROCESS_INFORMATION pi{};
		std::vector<char> c(cmd.begin(), cmd.end());
		c.push_back('\0');
		if (!CreateProcessA(nullptr, c.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
			return false;
		WaitForSingleObject(pi.hProcess, 5000);
		DWORD code = 1;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		return code == 0; // netsh exits 0 if the rule exists
	}

	static void open_firewall_port(int port, bool udp)
	{
		char rule[64];
		std::snprintf(rule, sizeof(rule), udp ? "uepcb-netplay-udp-%d" : "uepcb-netplay-%d", port);
		if (fw_rule_exists(rule))
			return;
		char params[256];
		std::snprintf(params, sizeof(params),
			"advfirewall firewall add rule name=\"%s\" dir=in action=allow protocol=%s localport=%d",
			rule, udp ? "UDP" : "TCP", port);
		SHELLEXECUTEINFOA sei{};
		sei.cbSize = sizeof(sei);
		sei.fMask = SEE_MASK_NOCLOSEPROCESS;
		sei.lpVerb = "runas"; // elevation (UAC)
		sei.lpFile = "netsh";
		sei.lpParameters = params;
		sei.nShow = SW_HIDE;
		if (ShellExecuteExA(&sei) && sei.hProcess)
		{
			WaitForSingleObject(sei.hProcess, 15000);
			CloseHandle(sei.hProcess);
			Console.WriteLn("UePCB: firewall inbound allow rule added for %s %d", udp ? "UDP" : "TCP", port);
		}
		else
			Console.Warning("UePCB: firewall rule declined/failed - allow %s %d manually if joins can't connect",
				udp ? "UDP" : "TCP", port);
	}

	// Windows 11 throttles background processes (EcoQoS) and ignores their timer resolution
	// requests. With two instances on one PC, the one without focus then sleeps ~100 ms in its
	// frame limiter now and then, and since the game waits for every player, all of them stall.
	// Opt this process out (no privileges needed).
	static void disable_power_throttling()
	{
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
		static bool done = false;
		if (done)
			return;
		done = true;
		PROCESS_POWER_THROTTLING_STATE pt{};
		pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
		pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
		pt.StateMask = 0;
		if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof(pt)))
			Console.Warning("UePCB: could not opt out of power throttling");
	}
#endif

	// ---------------- transport control ----------------
	static void send_frame(UePcbState* s, const u8* eth, int len)
	{
		if (s->udp)
			udp_send_frame(s, eth, len);
		else
			tcp_send_all(s, eth, len);
	}

	static void start_transport(UePcbState* s)
	{
		s->peer_stop = false;
		if (s->udp)
		{
			if (!udp_open(s))
				return;
			s->peer_thread = std::thread(udp_thread_main, s);
		}
		else
			s->peer_thread = std::thread(tcp_thread_main, s);
		Console.WriteLn("UePCB: netplay %s over %s, %s %s:%d, MAC %02x:%02x:%02x:%02x:%02x:%02x",
			s->is_host ? "1P (host)" : "2P-4P (join)", s->udp ? "UDP" : "TCP", s->is_host ? "listening on" : "1P at",
			s->is_host ? s->bind_ip.c_str() : s->peer_ip.c_str(), s->peer_port,
			s->mac[0], s->mac[1], s->mac[2], s->mac[3], s->mac[4], s->mac[5]);
	}

	static void stop_transport(UePcbState* s)
	{
		s->peer_stop = true;
		{
			// Close the TCP sockets to unblock accept/recv.
			std::lock_guard<std::mutex> lk(s->sock_lock);
			if (s->listen_sock != UEPCB_INVALID_SOCKET)
			{
				sock_close(s->listen_sock);
				s->listen_sock = UEPCB_INVALID_SOCKET;
			}
		}
		{
			std::lock_guard<std::mutex> lk(s->peers_lock);
			for (socket_t p : s->peers)
				if (p != UEPCB_INVALID_SOCKET)
					sock_close(p);
			s->peers.clear();
		}
		if (s->peer_thread.joinable())
			s->peer_thread.join(); // the UDP thread sees peer_stop within its 500 ms receive timeout
		if (s->udp_sock != UEPCB_INVALID_SOCKET)
		{
			sock_close(s->udp_sock);
			s->udp_sock = UEPCB_INVALID_SOCKET;
		}
	}

	// Read the connection settings. Whitespace around an IP (easily pasted in) is ignored.
	static UePcbState::NetConfig read_net_config(SettingsInterface& si, u32 port, const char* devname)
	{
		UePcbState::NetConfig c;
		c.peer = StringUtil::StripWhitespace(USB::GetConfigString(si, port, devname, "PeerIP", ""));
		if (c.peer == "0.0.0.0")
			c.peer.clear();
		c.bind = StringUtil::StripWhitespace(USB::GetConfigString(si, port, devname, "BindIP", "0.0.0.0"));
		c.port = USB::GetConfigInt(si, port, devname, "Port", DEFAULT_PORT);
		c.udp = USB::GetConfigBool(si, port, devname, "Udp", true);
		return c;
	}

	// Role: blank PeerIP (or our own IP, see ip_is_own) = 1P/host; anything else = 2P-4P/join.
	static void apply_net_config(UePcbState* s, const UePcbState::NetConfig& c)
	{
		s->net_cfg = c;
		s->udp = c.udp;
		s->peer_port = c.port;
		s->is_host = c.peer.empty() || ip_is_own(c.peer);
		if (s->is_host)
		{
			s->bind_ip = c.bind;
#ifdef _WIN32
			open_firewall_port(s->peer_port, s->udp);
#endif
		}
		else
			s->peer_ip = c.peer;
		// A join uses a random sender id until the host assigns one (right after connecting).
		static std::mt19937 rng(std::random_device{}());
		s->udp_sid = s->is_host ? HOST_SID : static_cast<u8>((rng() % 126) + 1);
	}

	// ---------------- IOP-side fixes for the game's network stack ----------------
	// The stock AVE-TCP/AN986 stack was written for real hardware and has a few behaviors that
	// break under emulation (verified against both a real cabinet and emu-vs-emu sessions).
	// Called every 64 USB tokens.
	static void patch_network_stack(UePcbState* s)
	{
		u8* m = iopMem->Main;

		// 1. avetcp's netif. Located by its layout around the MTU field (k): flags @-2,
		//    MTU 1500 @+0, IP 192.168.0.x @+2, broadcast @+6, net 192.168.0.0 @+10,
		//    mask 255.255.255.0 @+14, hwaddr length 6 @+20, MAC (Namco OUI 00:90:2e) @+22.
		//    Once found, the position is kept and only re-checked, so IOP RAM is not
		//    scanned again (a full scan takes several ms).
		const auto is_netif = [m](u32 k) {
			return m[k] == 0xdc && m[k + 1] == 0x05
				&& m[k + 2] == 0xc0 && m[k + 3] == 0xa8 && m[k + 4] == 0x00
				&& m[k + 10] == 0xc0 && m[k + 11] == 0xa8 && m[k + 12] == 0x00 && m[k + 13] == 0x00
				&& m[k + 14] == 0xff && m[k + 15] == 0xff && m[k + 16] == 0xff && m[k + 17] == 0x00
				&& m[k + 20] == 0x06 && m[k + 22] == 0x00 && m[k + 23] == 0x90 && m[k + 24] == 0x2e;
		};
		if (s->netif_at && !is_netif(s->netif_at))
			s->netif_at = 0; // gone (network re-init): look again
		if (!s->netif_at)
		{
			for (u32 k = 2; k + 28 <= IOP_RAM_SIZE; k++)
			{
				const u8* p = static_cast<const u8*>(std::memchr(m + k, 0xdc, IOP_RAM_SIZE - 28 - k));
				if (!p)
					break;
				k = static_cast<u32>(p - m);
				if (is_netif(k))
				{
					s->netif_at = k;
					Console.WriteLn("UePCB: netif 192.168.0.%u located @ IOP 0x%x", static_cast<unsigned>(m[k + 5]), k - 2);
					break;
				}
			}
		}
		// The fixes apply to the netif with IP 192.168.0.1 only. That is the cabinet the
		// other players connect to; the stack of the other cabinets works without them.
		if (s->netif_at && m[s->netif_at + 5] == 0x01)
		{
			const u32 k = s->netif_at;
			const u8 fl = m[k - 2];
			if (fl != s->netif_last_flags)
			{
				s->netif_last_flags = fl;
				Console.WriteLn("UePCB: netif flags=0x%02x %s", fl, (fl & 0x04) ? "LINK_UP" : "(no LINK_UP)");
			}
			// NETIF_FLAG_LINK_UP (0x04) never gets set, because the link-up event path relies
			// on real PHY interrupts. AVE-TCP checks this flag per received frame and silently
			// drops everything (including the peer's TCP SYN) while it's clear.
			if (!(fl & 0x04))
			{
				m[k - 2] |= 0x04;
				Console.WriteLn("UePCB: netif flags forced LINK_UP (0x%02x->0x%02x)", fl, m[k - 2]);
			}
			// avetcp leaves the netif broadcast address as 255.255.255.255. Its destination-IP
			// classifier tests (first_octet & 1), which misclassifies every unicast destination
			// as broadcast and drops inbound SYNs before the TCP state machine. Rewriting it to
			// the subnet broadcast (net | ~mask) fixes classification. (Play!'s Iop_NetDev
			// applied the same fix for the same IRX.)
			if (m[k + 6] == 0xff && m[k + 7] == 0xff && m[k + 8] == 0xff && m[k + 9] == 0xff)
			{
				u8 bc[4];
				for (int i = 0; i < 4; i++)
					bc[i] = m[k + 10 + i] | (u8)~m[k + 14 + i];
				if (!(bc[0] == 0xff && bc[1] == 0xff && bc[2] == 0xff && bc[3] == 0xff))
				{
					for (int i = 0; i < 4; i++)
						m[k + 6 + i] = bc[i];
					Console.WriteLn("UePCB: netif bcast fix 255.255.255.255 -> %u.%u.%u.%u", bc[0], bc[1], bc[2], bc[3]);
				}
			}
		}

		// Code patches, found by their instruction sequence (word aligned, as all MIPS code).
		const auto find_code = [m](const u8* pat, u32 len) -> u32 {
			u32 first;
			std::memcpy(&first, pat, 4);
			for (u32 k = 0; k + len <= IOP_RAM_SIZE; k += 4)
			{
				u32 w;
				std::memcpy(&w, m + k, 4);
				if (w == first && std::memcmp(m + k, pat, len) == 0)
					return k;
			}
			return 0;
		};

		// 2. AN986.IRX link check: the driver's link establishment routine SKIPS the "wait for
		//    link and mark device up" path when the BMSR link bit is already set at first read
		//    (it expects to observe a down->up transition on real hardware). Since our PHY
		//    reports link-up from the start, nop the branch so the driver still runs the
		//    establishment path and marks the device link-up.
		//      andi v0,v0,4 / bnez v0,+skip / addiu v0,zero,0xa
		if (!s->link_check_patched)
		{
			static const u8 pat[12] = {0x04, 0x00, 0x42, 0x30, 0x15, 0x00, 0x40, 0x14, 0x0a, 0x00, 0x02, 0x24};
			if (const u32 k = find_code(pat, sizeof(pat)))
			{
				std::memset(m + k + 4, 0, 4); // bnez -> nop
				s->link_check_patched = true;
				Console.WriteLn("UePCB: AN986 link-check patched @ IOP 0x%x", k);
			}
		}

		// 3. AVE-TCP RX dispatch gate: the RX dispatcher drops every frame unless the netif's
		//    state field equals 1, and the AN986 glue never reliably sets it under emulation.
		//    Nop the branch so frames always proceed to the ethertype dispatch
		//    (IP -> ip_input -> tcp_input). The branch offset is relative, so the match is
		//    load-address independent.
		if (!s->dispatch_gate_patched)
		{
			static const u8 pat[16] = {0x04, 0x1a, 0x63, 0x94, 0x01, 0x00, 0x02, 0x24,
				0x30, 0x00, 0xbf, 0xaf, 0x32, 0x00, 0x62, 0x14};
			if (const u32 k = find_code(pat, sizeof(pat)))
			{
				std::memset(m + k + 12, 0, 4); // bne -> nop
				s->dispatch_gate_patched = true;
				Console.WriteLn("UePCB: RX dispatch state-gate patched @ IOP 0x%x", k + 12);
			}
		}
	}

	// ---------------- USB handlers ----------------
	static void uepcb_handle_reset(USBDevice* dev)
	{
		UePcbState* s = USB_CONTAINER_OF(dev, UePcbState, dev);
		std::memset(s->an986_regs, 0, sizeof(s->an986_regs));
		std::memcpy(s->an986_regs + 0x10, s->mac, 6); // MAC regs
		s->tx_accum.clear();
		s->tx_skip = false;
	}

	static void uepcb_handle_control(USBDevice* dev, USBPacket* p, int request,
		int value, int index, int length, u8* data)
	{
		UePcbState* s = USB_CONTAINER_OF(dev, UePcbState, dev);
		if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0)
			return;

		const u8 bRequest = request & 0xFF;

		// AN986 vendor protocol: 0xF0 = read N bytes from chip reg at wIndex,
		// 0xF1 = write N bytes to chip reg at wIndex.
		if (bRequest == 0xF0 || bRequest == 0xF1)
		{
			if (s->an986_regs[0x10] == 0)
				std::memcpy(s->an986_regs + 0x10, s->mac, 6);

			if (bRequest == 0xF0) // IN: return register data
			{
				an986_read_local(s, index, length, data);

				// PHY link-up overlays. The real chip reports link-down while
				// the RJ-45 has no physical link; force the bits the driver
				// checks so AN986.IRX proceeds past PHY scan into bulk setup.
				if (index == 0x20 && length >= 2)
				{
					data[0] = 0x2D;
					data[1] = 0x78; // 0x782D = link-up, 100M-FDX, ANEG-done
				}
				else if (index == 0x25 && length >= 2)
				{
					// The driver requires (BMSR & 0x24) == 0x24 (link bit 2 +
					// autoneg-complete bit 5) before it accepts the link.
					data[1] |= 0x24;
				}
				else if (index == 0x2B && length >= 4)
				{
					// Byte 3 (= chip reg 0x2E) carries link/speed bits; the
					// driver's link check tests (byte3 & 0x6c).
					data[3] |= 0x60;
				}
				// MAC override (reg 0x10-0x15): the NIC must report OUR MAC so
				// inbound frames addressed to it are accepted by the driver.
				for (int i = 0; i < length; i++)
				{
					const int reg = index + i;
					if (reg >= 0x10 && reg < 0x16)
						data[i] = s->mac[reg - 0x10];
				}
				// EEPROM MAC override: the game reads the MAC from EEPROM
				// (reg 0x20 selects the word, reg 0x21 returns it) and then
				// writes it to reg 0x10 itself, so the EEPROM read has to
				// return the same MAC. Words 0/1/2 = MAC[0..5].
				if (index == 0x21 && length >= 2 && s->eeprom_word < 3)
				{
					data[0] = s->mac[s->eeprom_word * 2];
					data[1] = s->mac[s->eeprom_word * 2 + 1];
				}
				p->actual_length = length;
			}
			else // 0xF1 OUT: track chip state, stash write into the shadow
			{
				if (index == 0x25 && length >= 4)
				{
					// MII access setup: data[0] = PHY address, data[3] low
					// bits = MII register to read next.
					s->mii_phyaddr = data[0];
					s->mii_reg = data[3] & 0x1F;
				}
				else if (index == 0x7C)
					s->init_done = true; // NIC setup complete -> next reg 0x2B read delivers link-up

				for (int i = 0; i < length && (index + i) < (int)sizeof(s->an986_regs); i++)
					s->an986_regs[index + i] = data[i];
				// Reg 0x20 write selects the EEPROM word to read next.
				if (index == 0x20 && length >= 1)
					s->eeprom_word = data[0];
			}
			return;
		}
	}

	static void uepcb_handle_data(USBDevice* dev, USBPacket* p)
	{
		UePcbState* s = USB_CONTAINER_OF(dev, UePcbState, dev);
		const u8 ep = p->ep->nr;

		if ((s->token_count++ % 64) == 0)
			patch_network_stack(s);

		switch (p->pid)
		{
			case USB_TOKEN_OUT:
			{
				// BULK OUT (EP2): a frame the game is transmitting, as [2-byte LE
				// length][ethernet frame]. The AN986 driver splits it across 64-byte
				// USB packets, so collect them and forward each frame once complete.
				// A transfer ends with a packet shorter than 64 bytes: when 2 + length
				// is a multiple of 64, AN986.IRX sends one extra byte. That byte must
				// not be taken as the start of the next frame, so whatever is left at
				// the end of a transfer is dropped.
				u8 pkt[2048];
				const int np = std::min<int>(p->buffer_size, (int)sizeof(pkt));
				usb_packet_copy(p, pkt, np);
				const bool transfer_end = (np % 64) != 0 || np == 0;
				if (!s->tx_skip)
					s->tx_accum.insert(s->tx_accum.end(), pkt, pkt + np);
				ScopedGuard end_of_transfer = [s, transfer_end]() {
					if (!transfer_end)
						return;
					s->tx_accum.clear();
					s->tx_skip = false;
				};
				if (s->tx_accum.size() > 8192)
				{
					s->tx_accum.clear(); // runaway safety
					s->tx_skip = true;
				}
				while (s->tx_accum.size() >= 2)
				{
					const int ethlen = s->tx_accum[0] | (s->tx_accum[1] << 8);
					if (ethlen < 14 || ethlen > 1600)
					{
						s->tx_accum.clear(); // bad prefix: drop the rest of this transfer
						s->tx_skip = true;
						break;
					}
					if (static_cast<int>(s->tx_accum.size()) < 2 + ethlen)
						break; // wait for the rest of this frame
					const u8* eth = s->tx_accum.data() + 2;
					remember_game_mac(s, eth);
					send_frame(s, eth, ethlen);
					static int s_out_count = 0;
					if (s_out_count++ < 20)
						Console.WriteLn("UePCB: OUT->peer %dB ethertype=%02x%02x src=..%02x:%02x",
							ethlen, eth[12], eth[13], eth[10], eth[11]);
					s->tx_accum.erase(s->tx_accum.begin(), s->tx_accum.begin() + 2 + ethlen);
				}
				break;
			}
			case USB_TOKEN_IN:
			{
				// BULK IN (EP1) / INT IN (EP3): deliver one queued inbound
				// frame if available.
				std::vector<u8> frame;
				if (pop_in_q(s, frame) && !frame.empty())
				{
					const int copyLen = std::min<int>(p->buffer_size, (int)frame.size());
					usb_packet_copy(p, frame.data(), copyLen);
					static int s_in_count = 0;
					if (s_in_count++ < 20)
						Console.WriteLn("UePCB: IN<-peer %dB", copyLen);
				}
				else if (ep == 3)
				{
					u8 ready = 0x40; // INT IN status: "ready"
					usb_packet_copy(p, &ready, 1);
				}
				else
					p->status = USB_RET_NAK; // no RX frame yet -> retry
				break;
			}
			default:
				p->status = USB_RET_STALL;
				break;
		}
	}

	static void uepcb_handle_destroy(USBDevice* dev)
	{
		UePcbState* s = USB_CONTAINER_OF(dev, UePcbState, dev);
		stop_transport(s);
		delete s;
	}

	// ---------------- DeviceProxy ----------------
	USBDevice* UePcbDevice::CreateDevice(SettingsInterface& si, u32 port, u32 subtype) const
	{
		UePcbState* s = new UePcbState();
		s->usb_port = port;
#ifdef _WIN32
		disable_power_throttling();
#endif
		apply_net_config(s, read_net_config(si, port, TypeName()));

		// MAC: optional fixed override via MacHex, otherwise auto-generate
		// a unique one (Namco OUI 00:90:2e + 3 random bytes). Distinct
		// MACs per instance are required - the hub relays every frame to
		// everyone, and a duplicate MAC would alias two players.
		const std::string mh = USB::GetConfigString(si, port, TypeName(), "MacHex", "");
		if (mh.size() >= 12)
		{
			const auto hx = [](char c) -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return c - 'a' + 10;
				if (c >= 'A' && c <= 'F') return c - 'A' + 10;
				return 0;
			};
			for (int i = 0; i < 6; i++)
				s->mac[i] = static_cast<u8>((hx(mh[i * 2]) << 4) | hx(mh[i * 2 + 1]));
		}
		else
		{
			static std::mt19937 rng(std::random_device{}());
			const u32 r = rng();
			s->mac[0] = 0x00; s->mac[1] = 0x90; s->mac[2] = 0x2E;
			s->mac[3] = static_cast<u8>(r & 0xFF);
			s->mac[4] = static_cast<u8>((r >> 8) & 0xFF);
			s->mac[5] = static_cast<u8>((r >> 16) & 0xFF);
		}

		s->dev.speed = USB_SPEED_FULL;
		s->desc.full = &s->desc_dev;
		s->desc.str = uepcb_strings;

		if (usb_desc_parse_dev(uepcb_dev_descriptor, sizeof(uepcb_dev_descriptor), s->desc, s->desc_dev) < 0)
			goto fail;
		if (usb_desc_parse_config(uepcb_config_descriptor, sizeof(uepcb_config_descriptor), s->desc_dev) < 0)
			goto fail;

		s->dev.klass.handle_attach = usb_desc_attach;
		s->dev.klass.handle_reset = uepcb_handle_reset;
		s->dev.klass.handle_control = uepcb_handle_control;
		s->dev.klass.handle_data = uepcb_handle_data;
		s->dev.klass.unrealize = uepcb_handle_destroy;
		s->dev.klass.usb_desc = &s->desc;
		s->dev.klass.product_desc = s->desc.str[2];

		usb_desc_init(&s->dev);
		usb_ep_init(&s->dev);
		uepcb_handle_reset(&s->dev);
		start_transport(s);
		return &s->dev;

	fail:
		uepcb_handle_destroy(&s->dev);
		return nullptr;
	}

	const char* UePcbDevice::Name() const { return "UE PCB (Namco arcade net)"; }
	const char* UePcbDevice::TypeName() const { return "UePcb"; }
	const char* UePcbDevice::IconName() const { return ""; }

	bool UePcbDevice::Freeze(USBDevice* dev, StateWrapper& sw) const
	{
		UePcbState* s = USB_CONTAINER_OF(dev, UePcbState, dev);
		if (!sw.DoMarker("UePcbDevice"))
			return false;
		sw.DoBytes(s->an986_regs, sizeof(s->an986_regs));
		if (sw.IsReading())
		{
			// A frame half collected before the load is not continued by the loaded state.
			s->tx_accum.clear();
			s->tx_skip = false;
		}
		return true;
	}

	// Called whenever settings are applied (also for unrelated changes). Reconnects only when
	// the connection settings changed, so players can switch who is 1P without restarting the
	// emulator (a game reset does not recreate the device). The MAC and the sequence number
	// are kept: the game already uses this MAC, and restarting the sequence at 0 could make
	// the other players drop our next frames as duplicates.
	void UePcbDevice::UpdateSettings(USBDevice* dev, SettingsInterface& si) const
	{
		UePcbState* s = USB_CONTAINER_OF(dev, UePcbState, dev);
		const UePcbState::NetConfig c = read_net_config(si, s->usb_port, TypeName());
		if (c == s->net_cfg)
			return;
		const bool bad_peer = !c.peer.empty() && !is_ipv4(c.peer);
		if (bad_peer || !is_ipv4(c.bind))
		{
			if (!(c == s->net_cfg_rejected))
			{
				s->net_cfg_rejected = c;
				Console.Warning("UePCB: invalid IP, connection unchanged: 1P's IP '%s', bind IP '%s'",
					c.peer.c_str(), c.bind.c_str());
				Host::AddKeyedOSDMessage("UePcbNet",
					fmt::format(TRANSLATE_FS("USB", "Netplay: '{}' is not a valid IP address. Connection unchanged."),
						bad_peer ? c.peer : c.bind),
					Host::OSD_WARNING_DURATION);
			}
			return;
		}

		Console.WriteLn("UePCB: connection settings changed (1P's IP '%s' port %d -> '%s' port %d), reconnecting",
			s->net_cfg.peer.c_str(), s->net_cfg.port, c.peer.c_str(), c.port);
		stop_transport(s);
		// The transport thread has stopped, no locking needed below.
		s->net_cfg_rejected = {};
		s->upeers.clear();
		s->mesh_peers.clear();
		s->rx_streams.clear();
		s->udp_host = {};
		s->udp_next_sid = 1;
		{
			std::lock_guard<std::mutex> lk(s->in_lock);
			s->in_q.clear();
		}
		apply_net_config(s, c);
		start_transport(s);
		Host::AddKeyedOSDMessage("UePcbNet",
			s->is_host ? std::string(TRANSLATE_SV("USB", "Netplay: this PC is now 1P (host).")) :
						 fmt::format(TRANSLATE_FS("USB", "Netplay: connecting to 1P at {}."), s->peer_ip),
			Host::OSD_INFO_DURATION);
	}

	std::span<const SettingInfo> UePcbDevice::Settings(u32 subtype) const
	{
		// Stored under [USB1] UePcb_*.
		static const SettingInfo settings[] = {
			{.type = SettingInfo::Type::String,
				.name = "PeerIP",
				.display_name = "1P's IP (same value on every PC)",
				.description = "Cross-PC: enter the 1P's LAN IP here on EVERY PC (same value). "
							   "The PC whose own IP matches auto-becomes 1P (listens); the rest (2P-4P) connect. "
							   "Same-PC: leave blank on 1P, 127.0.0.1 on the others.",
				.default_value = ""},
			{.type = SettingInfo::Type::String,
				.name = "BindIP",
				.display_name = "Bind IP (1P listen)",
				.description = "1P listen address. 0.0.0.0 = all adapters (LAN/VPN); "
							   "127.0.0.1 = same PC only. Ignored on 2P-4P.",
				.default_value = "0.0.0.0"},
			{.type = SettingInfo::Type::Integer,
				.name = "Port",
				.display_name = "Port",
				.description = "Port for the peer link, same value on every PC (1P opens it and adds a firewall rule automatically).",
				.default_value = "7500",
				.min_value = "1",
				.max_value = "65535",
				.step_value = "1"},
			{.type = SettingInfo::Type::Boolean,
				.name = "Udp",
				.display_name = "Use UDP (recommended)",
				.description = "Same setting on every PC. Turn off only to play with older builds, which use TCP.",
				.default_value = "true"},
			{.type = SettingInfo::Type::String,
				.name = "MacHex",
				.display_name = "MAC 12-hex (optional override)",
				.description = "Leave BLANK - each emu auto-picks a unique MAC (00902e + random). "
							   "Only set this (12 hex) if you need a fixed MAC.",
				.default_value = ""}};
		return settings;
	}
} // namespace usb_uepcb
