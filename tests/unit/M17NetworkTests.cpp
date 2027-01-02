/*
 *   Copyright (C) 2027 by NZ0P
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

// CM17Network, the reflector link, against a fake reflector on a loopback UDP socket. The
// network's clock() reads at most one datagram per call, so the tests clock it once per
// datagram the fake sends.

#include "Test.h"

#include "M17Defines.h"
#include "M17Network.h"
#include "M17Utils.h"
#include "UDPSocket.h"

#include <cstring>
#include <string>

#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

// The callsign the gateway links with: eight characters of callsign, then the suffix
static const std::string CALLSIGN = "N1ADJ";
static const std::string SUFFIX   = "H";

class CFakeReflector {
public:
	CFakeReflector() :
	m_fd(-1),
	m_port(0U),
	m_peer(),
	m_peerLen(0U)
	{
		m_fd = ::socket(AF_INET, SOCK_DGRAM, 0);

		sockaddr_in addr;
		::memset(&addr, 0, sizeof(addr));
		addr.sin_family      = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port        = 0;
		::bind(m_fd, (sockaddr*)&addr, sizeof(addr));

		socklen_t len = sizeof(addr);
		::getsockname(m_fd, (sockaddr*)&addr, &len);
		m_port = ntohs(addr.sin_port);
	}

	~CFakeReflector()
	{
		::close(m_fd);
	}

	// The reflector's address, as the gateway gets it from the hosts file
	void address(sockaddr_storage& addr, unsigned int& addrLen) const
	{
		CUDPSocket::lookup("127.0.0.1", m_port, addr, addrLen);
	}

	// The next datagram from the gateway, or "" after the timeout
	std::string receive(int timeoutMs = 1000)
	{
		pollfd pfd;
		pfd.fd     = m_fd;
		pfd.events = POLLIN;
		if (::poll(&pfd, 1, timeoutMs) <= 0)
			return "";

		unsigned char buffer[1000U];
		m_peerLen = sizeof(m_peer);
		ssize_t n = ::recvfrom(m_fd, buffer, sizeof(buffer), 0, (sockaddr*)&m_peer, &m_peerLen);
		if (n <= 0)
			return "";

		return std::string((char*)buffer, (size_t)n);
	}

	// Nothing more from the gateway within the time
	bool quiet(int timeoutMs = 200)
	{
		return receive(timeoutMs).empty();
	}

	void send(const std::string& data)
	{
		::sendto(m_fd, data.data(), data.size(), 0, (sockaddr*)&m_peer, m_peerLen);
	}

	// Send from this socket to the gateway that last wrote to the other fake
	void sendToPeerOf(const CFakeReflector& other, const std::string& data)
	{
		::sendto(m_fd, data.data(), data.size(), 0, (sockaddr*)&other.m_peer, other.m_peerLen);
	}

private:
	int              m_fd;
	unsigned short   m_port;
	sockaddr_storage m_peer;
	socklen_t        m_peerLen;
};

static std::string encoded(const std::string& callsign)
{
	unsigned char e[6U];
	CM17Utils::encodeCallsign(callsign, e);
	return std::string((char*)e, 6U);
}

static std::string linkCallsign()
{
	std::string call = CALLSIGN;
	call.resize(M17_CALLSIGN_LENGTH - 1U, ' ');
	return call + SUFFIX;
}

static std::string control(const char* magic)
{
	return std::string(magic, 4U) + encoded("M17-M17");
}

static std::string streamFrame(unsigned char fill)
{
	std::string frame(M17_NETWORK_FRAME_LENGTH, (char)fill);
	frame.replace(0U, 4U, "M17 ");
	return frame;
}

// Give the network time to see a datagram that is on its way, then clock it
static void settle(CM17Network& network, unsigned int ms = 0U)
{
	::usleep(20000);
	network.clock(ms);
}

// Link, and answer the first CONN with an ACKN
static void linkUp(CM17Network& network, CFakeReflector& reflector)
{
	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);

	network.link("M17-M17", addr, addrLen, 'C');
	reflector.receive();
	reflector.send("ACKN");
	settle(network);
}

TEST(network_link_sends_conn)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);

	CHECK(network.link("M17-M17", addr, addrLen, 'C'));
	CHECK(network.getStatus() == M17NET_STATUS::LINKING);

	std::string conn = reflector.receive();
	CHECK_EQ(conn.size(), (size_t)11U);
	CHECK(conn.compare(0U, 4U, "CONN") == 0);
	CHECK(conn.compare(4U, 6U, encoded(linkCallsign())) == 0);
	CHECK_EQ(conn[10U], 'C');

	network.close();
}

TEST(network_ackn_links)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	linkUp(network, reflector);
	CHECK(network.getStatus() == M17NET_STATUS::LINKED);

	network.close();
}

TEST(network_conn_is_resent_every_three_seconds)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);
	network.link("M17-M17", addr, addrLen, 'C');
	CHECK(reflector.receive().compare(0U, 4U, "CONN") == 0);

	network.clock(2900U);
	CHECK(reflector.quiet());

	network.clock(100U);
	CHECK(reflector.receive().compare(0U, 4U, "CONN") == 0);
	CHECK(network.getStatus() == M17NET_STATUS::LINKING);

	network.close();
}

TEST(network_no_answer_fails_after_sixty_seconds)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);
	network.link("M17-M17", addr, addrLen, 'C');

	for (unsigned int i = 0U; i < 59U; i++)
		network.clock(1000U);
	CHECK(network.getStatus() == M17NET_STATUS::LINKING);

	network.clock(1000U);
	CHECK(network.getStatus() == M17NET_STATUS::FAILED);

	network.close();
}

TEST(network_nack_is_a_refusal)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);
	network.link("M17-M17", addr, addrLen, 'C');
	reflector.receive();

	reflector.send("NACK");
	settle(network);
	CHECK(network.getStatus() == M17NET_STATUS::REJECTED);

	// No more CONNs after a refusal
	network.clock(3000U);
	CHECK(reflector.quiet());

	network.close();
}

TEST(network_ping_is_answered_with_pong)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	reflector.send(control("PING"));
	settle(network);

	std::string pong = reflector.receive();
	CHECK_EQ(pong.size(), (size_t)10U);
	CHECK(pong.compare(0U, 4U, "PONG") == 0);
	CHECK(pong.compare(4U, 6U, encoded(linkCallsign())) == 0);

	network.close();
}

// A reflector only PINGs a client it has accepted, so a PING while linking means the ACKN
// was lost: the link is taken as made, the PING is answered, and no more CONNs are sent
TEST(network_ping_while_linking_links)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);
	network.link("M17-M17", addr, addrLen, 'C');
	reflector.receive();

	reflector.send(control("PING"));
	settle(network);

	CHECK(network.getStatus() == M17NET_STATUS::LINKED);
	CHECK(reflector.receive().compare(0U, 4U, "PONG") == 0);

	network.clock(3000U);
	CHECK(reflector.quiet());

	network.close();
}

// A PING from anywhere but the reflector being linked to doesn't count
TEST(network_ping_from_elsewhere_while_linking_is_ignored)
{
	CFakeReflector reflector;
	CFakeReflector stranger;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);
	network.link("M17-M17", addr, addrLen, 'C');
	reflector.receive();

	stranger.sendToPeerOf(reflector, control("PING"));
	settle(network);
	CHECK(network.getStatus() == M17NET_STATUS::LINKING);

	network.close();
}

// While unlinking, a PING doesn't bring the link back
TEST(network_ping_while_unlinking_is_ignored)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	network.unlink();
	reflector.receive();

	reflector.send(control("PING"));
	settle(network);
	CHECK(network.getStatus() == M17NET_STATUS::UNLINKING);
	CHECK(reflector.quiet());

	network.close();
}

// A PING keeps the link alive; 60 seconds without one loses it
TEST(network_link_is_lost_without_pings)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	for (unsigned int i = 0U; i < 30U; i++)
		network.clock(1000U);

	reflector.send(control("PING"));
	settle(network);
	reflector.receive();
	CHECK(network.getStatus() == M17NET_STATUS::LINKED);

	for (unsigned int i = 0U; i < 59U; i++)
		network.clock(1000U);
	CHECK(network.getStatus() == M17NET_STATUS::LINKED);

	network.clock(1000U);
	CHECK(network.getStatus() == M17NET_STATUS::FAILED);

	network.close();
}

// Current behaviour, parity requirement 5: a DISC from the reflector leaves the network
// NOTLINKED, and the gateway doesn't link again
TEST(network_disc_from_reflector_unlinks)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	reflector.send("DISC");
	settle(network);
	CHECK(network.getStatus() == M17NET_STATUS::NOTLINKED);

	network.clock(3000U);
	CHECK(reflector.quiet());

	network.close();
}

TEST(network_unlink_sends_disc)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	network.unlink();
	CHECK(network.getStatus() == M17NET_STATUS::UNLINKING);

	std::string disc = reflector.receive();
	CHECK_EQ(disc.size(), (size_t)10U);
	CHECK(disc.compare(0U, 4U, "DISC") == 0);
	CHECK(disc.compare(4U, 6U, encoded(linkCallsign())) == 0);

	// The reflector's DISC completes it
	reflector.send("DISC");
	settle(network);
	CHECK(network.getStatus() == M17NET_STATUS::NOTLINKED);

	network.close();
}

// Without an answer, the DISC is resent, and the unlink completes after the timeout
TEST(network_unlink_without_answer)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	network.unlink();
	reflector.receive();

	network.clock(3000U);
	CHECK(reflector.receive().compare(0U, 4U, "DISC") == 0);

	for (unsigned int i = 0U; i < 57U; i++)
		network.clock(1000U);
	CHECK(network.getStatus() == M17NET_STATUS::NOTLINKED);

	network.close();
}

TEST(network_unlink_when_not_linked_does_nothing)
{
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	network.unlink();
	CHECK(network.getStatus() == M17NET_STATUS::NOTLINKED);
}

TEST(network_streams_both_ways_when_linked)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	std::string out = streamFrame(0x11U);
	CHECK(network.write((const unsigned char*)out.data()));
	CHECK_EQ(reflector.receive(), out);

	std::string in = streamFrame(0x22U);
	reflector.send(in);
	settle(network);

	unsigned char buffer[M17_NETWORK_FRAME_LENGTH];
	CHECK(network.read(buffer));
	CHECK_EQ(std::string((char*)buffer, M17_NETWORK_FRAME_LENGTH), in);
	CHECK(!network.read(buffer));

	network.close();
}

TEST(network_no_stream_before_linked)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);
	network.link("M17-M17", addr, addrLen, 'C');
	reflector.receive();

	std::string out = streamFrame(0x11U);
	CHECK(!network.write((const unsigned char*)out.data()));
	CHECK(reflector.quiet());

	// A stream from the reflector before the ACKN is dropped
	reflector.send(streamFrame(0x22U));
	settle(network);
	unsigned char buffer[M17_NETWORK_FRAME_LENGTH];
	CHECK(!network.read(buffer));

	network.close();
}

TEST(network_packets_both_ways_when_linked)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	std::string packet(M17_PACKET_NETWORK_MIN_LENGTH + 10U, '\x33');
	packet.replace(0U, 4U, "M17P");

	CHECK(network.writePacket((const unsigned char*)packet.data(), (unsigned int)packet.size()));
	CHECK_EQ(reflector.receive(), packet);

	reflector.send(packet);
	settle(network);

	unsigned char buffer[M17_PACKET_NETWORK_MAX_LENGTH];
	CHECK_EQ(network.readPacket(buffer), (unsigned int)packet.size());
	CHECK_EQ(std::string((char*)buffer, packet.size()), packet);
	CHECK_EQ(network.readPacket(buffer), 0U);

	network.close();
}

// A packet too short to hold an LSF and its CRC is dropped
TEST(network_short_packet_is_dropped)
{
	CFakeReflector reflector;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);
	linkUp(network, reflector);

	std::string packet(M17_PACKET_NETWORK_MIN_LENGTH - 1U, '\x33');
	packet.replace(0U, 4U, "M17P");
	reflector.send(packet);
	settle(network);

	unsigned char buffer[M17_PACKET_NETWORK_MAX_LENGTH];
	CHECK_EQ(network.readPacket(buffer), 0U);

	network.close();
}

// Datagrams from anywhere but the linked reflector are ignored
TEST(network_other_sources_are_ignored)
{
	CFakeReflector reflector;
	CFakeReflector stranger;
	CM17Network network(CALLSIGN, SUFFIX, 0U, false);

	sockaddr_storage addr;
	unsigned int addrLen;
	reflector.address(addr, addrLen);
	network.link("M17-M17", addr, addrLen, 'C');
	reflector.receive();

	// An ACKN to the gateway's port, but from another address
	stranger.sendToPeerOf(reflector, "ACKN");
	settle(network);
	CHECK(network.getStatus() == M17NET_STATUS::LINKING);

	network.close();
}
