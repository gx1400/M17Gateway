/*
*   Copyright (C) 2016,2018,2020,2021,2025 by Jonathan Naylor G4KLX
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

#if !defined(M17Gateway_H)
#define	M17Gateway_H

#include "M17Network.h"
#include "APRSWriter.h"
#include "GPSHandler.h"
#include "Conf.h"
#include "Timer.h"

#include <cstdio>
#include <string>
#include <vector>
#include <deque>
#include <mutex>

#if !defined(_WIN32) && !defined(_WIN64)
#include <netdb.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <unistd.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#else
#include <winsock.h>
#endif

enum class M17_STATUS {
	NOTLINKED,
	LINKED,
	LINKING,
	UNLINKING,
	ECHO
};

// A remote command is at most this long: a UDP one is read into a buffer this size, and one over MQTT
// that is longer is refused
const unsigned int REMOTE_COMMAND_MAX_LENGTH = 99U;

// A request on the answering command topic ([MQTT] CommandTopic) is JSON around a command, at most this long
const unsigned int REMOTE_REQUEST_MAX_LENGTH = 512U;

// A command as it arrived over MQTT, or a request on the answering command topic. One that is too
// long is queued without its text.
struct MQTTCommand {
	std::string  m_text;
	unsigned int m_length;
	bool         m_retained;
	bool         m_request;
};

// Counted from the start and never reset, for the telemetry message
struct M17Counters {
	unsigned long long m_linkAttempts;
	unsigned long long m_linkAccepted;
	unsigned long long m_linkRefused;
	unsigned long long m_linkTimeouts;
	unsigned long long m_linkLost;
	unsigned long long m_linkDisconnects;
	unsigned long long m_rfFrames;
	unsigned long long m_rfStreams;
	unsigned long long m_rfPackets;
	unsigned long long m_netFrames;
	unsigned long long m_netStreams;
	unsigned long long m_netPackets;
	unsigned long long m_netFramesMissing;
	unsigned long long m_commandsAccepted;
	unsigned long long m_commandsHeld;
	unsigned long long m_commandsRefused;
	unsigned long long m_textsSent;
};

class CM17Gateway
{
public:
	CM17Gateway(const std::string& file);
	~CM17Gateway();

	int run();

private:
	CConf            m_conf;
	M17_STATUS       m_status;
	M17_STATUS       m_oldStatus;
	CM17Network*     m_network;
	std::string      m_reflector;
	unsigned int     m_addrLen;
	sockaddr_storage m_addr;
	char             m_module;
	uint16_t         m_rfLinkId;
	CAPRSWriter*     m_writer;
	CGPSHandler*     m_gps;
	bool             m_legacy;
	unsigned char*   m_probe;
	unsigned int     m_probeLength;
	unsigned int     m_probeTries;
	CTimer           m_probeTimer;
	std::mutex       m_commandMutex;
	std::deque<MQTTCommand> m_commands;
	// What <Name>/state/link says: the last link message, the state it amounts to and since when,
	// and the remote command being held for a clear channel, if one is
	std::string      m_linkMessage;
	std::string      m_linkState;
	std::string      m_linkSince;
	std::string      m_held;
	std::string      m_started;
	unsigned int     m_mqttConnects;
	M17Counters      m_counters;
	time_t           m_startTime;
	time_t           m_linkedTime;

	void createGPS();

	void startProbe();
	void sendProbe();
	void clockProbe(unsigned int ms);
	bool isProbeReply(const unsigned char* packet, unsigned int length);

	bool isLegacyReflector() const;
	std::string linkCallsign() const;
	static std::string trim(const std::string& callsign);
	static bool isBroadcast(const std::string& dst);
	// With prefixed set, /ECHO, #ECHO, /INFO and #INFO are read as ECHO and INFO
	static std::string radioCommand(const std::string& dst, bool prefixed);
	// The link state in words, the text reply to a packet sent to INFO
	std::string infoText() const;
	// An SMS packet from this gateway to the callsign, on the channel access number it used, as MMDVMHost takes it
	unsigned int createTextPacket(const std::string& dst, const std::string& text, unsigned char can, unsigned char* packet) const;
	void writeStream(unsigned char* buffer, const std::string& src, const std::string& dst);

	// MQTT
	void writeJSONStatus(const std::string& message);
	void writeJSONLink(const std::string& action, const std::string& reason, const std::string& cause, const std::string& by = "");
	// The retained state, on <Name>/state/link and <Name>/state/info
	void writeStateLink();
	void writeStateInfo();
	// What Home Assistant needs to show the gateway by itself, under its discovery prefix
	void writeDiscovery();
	void setHeld(const std::string& command);
	// The counters and a few gauges, on <Name>/telemetry
	void writeTelemetry(unsigned int hosts, unsigned int hostsAge);
	// A stream from the reflector that has ended, on <Name>/event/stream
	void writeStreamEvent(const std::string& src, unsigned int ms, unsigned int frames, unsigned int missing, bool complete);
	// Whether the stream frame starts a stream, given the last one's id and whether it is still going
	static bool startsStream(const unsigned char* frame, uint16_t& id, bool& open);
	void queueCommand(const unsigned char* command, unsigned int length, bool retained, bool request);
	bool nextCommand(MQTTCommand& command);
	static void onCommand(const unsigned char* command, unsigned int length, bool retained);
	static void onRequest(const unsigned char* request, unsigned int length, bool retained);
	// [MQTT] CommandTopic when it can be used, else empty
	std::string commandTopic() const;
};

#endif
