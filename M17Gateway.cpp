/*
*   Copyright (C) 2016,2017,2018,2020,2021,2024,2025 by Jonathan Naylor G4KLX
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

#include "M17Gateway.h"
#include "RptNetwork.h"
#include "Reflectors.h"
#include "StopWatch.h"
#include "M17Utils.h"
#include "Version.h"
#include "Thread.h"
#include "M17LSF.h"
#include "Timer.h"
#include "Voice.h"
#include "Utils.h"
#include "Echo.h"
#include "Log.h"
#include "MQTTConnection.h"
#include "GitVersion.h"

#if defined(_WIN32) || defined(_WIN64)
#include <Windows.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <pwd.h>
#endif

#if defined(_WIN32) || defined(_WIN64)
const char* DEFAULT_INI_FILE = "M17Gateway.ini";
#else
const char* DEFAULT_INI_FILE = "/etc/M17Gateway.ini";
#endif

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <ctime>
#include <cstring>

static bool m_killed = false;
static int  m_signal = 0;

// The running gateway, for the MQTT command callback, which has no context of its own
static CM17Gateway* m_gateway = nullptr;

// Defined in Log.cpp, so log lines can also be published
extern CMQTTConnection* m_mqtt;

#if !defined(NO_MQTT)
// The version of the messages on the topics that M17Gateway adds to G4KLX's: raised when a field
// changes its meaning or goes, not when one is added
const unsigned int MQTT_SCHEMA = 1U;


// {"<key>": body} on <Name>/<topic>
static void publishObject(const std::string& name, const std::string& topic, const std::string& key, nlohmann::json& body, bool retain, MQTT_QOS qos)
{
	if (m_mqtt == nullptr)
		return;

	body["schema"] = MQTT_SCHEMA;

	nlohmann::json top;
	top[key] = body;

	std::string full = name + "/" + topic;
	m_mqtt->publish(full.c_str(), top.dump(), retain, qos);
}
#endif

// Probing a reflector with a packet to PARROT, to find whether it uses the legacy protocol
const unsigned int PROBE_TIMEOUT = 1500U;	// Milliseconds to wait for each reply, about ten times a normal reply
const unsigned int PROBE_TRIES   = 3U;
const char*        PROBE_MARKER  = "M17Gateway PARROT probe ";

#if !defined(_WIN32) && !defined(_WIN64)
static void sigHandler(int signum)
{
	m_killed = true;
	m_signal = signum;
}
#endif

int main(int argc, char** argv)
{
	const char* iniFile = DEFAULT_INI_FILE;
	if (argc > 1) {
		for (int currentArg = 1; currentArg < argc; ++currentArg) {
			std::string arg = argv[currentArg];
			if ((arg == "-v") || (arg == "--version")) {
				::fprintf(stdout, "M17Gateway version %s git #%.7s\n", VERSION, gitversion);
				return 0;
			} else if (arg.substr(0, 1) == "-") {
				::fprintf(stderr, "Usage: M17Gateway [-v|--version] [filename]\n");
				return 1;
			} else {
				iniFile = argv[currentArg];
			}
		}
	}

#if !defined(_WIN32) && !defined(_WIN64)
	::signal(SIGINT,  sigHandler);
	::signal(SIGTERM, sigHandler);
	::signal(SIGHUP,  sigHandler);
#endif

	int ret = 0;

	do {
		m_signal = 0;

		CM17Gateway* gateway = new CM17Gateway(std::string(iniFile));
		ret = gateway->run();

		delete gateway;

		switch (m_signal) {
			case 0:
				break;
			case 2:
				::LogInfo("M17Gateway-%s exited on receipt of SIGINT", VERSION);
				break;
			case 15:
				::LogInfo("M17Gateway-%s exited on receipt of SIGTERM", VERSION);
				break;
			case 1:
				::LogInfo("M17Gateway-%s is restarting on receipt of SIGHUP", VERSION);
				break;
			default:
				::LogInfo("M17Gateway-%s exited on receipt of an unknown signal", VERSION);
				break;
		}
	} while (m_signal == 1);

	::LogFinalise();

	return ret;
}

CM17Gateway::CM17Gateway(const std::string& file) :
m_conf(file),
m_status(M17_STATUS::NOTLINKED),
m_oldStatus(M17_STATUS::NOTLINKED),
m_network(nullptr),
m_reflector(),
m_addrLen(0U),
m_addr(),
m_module(' '),
m_rfLinkId(0U),
m_writer(nullptr),
m_gps(nullptr),
m_legacy(false),
m_probe(nullptr),
m_probeLength(0U),
m_probeTries(0U),
m_probeTimer(1000U, 0U, PROBE_TIMEOUT),
m_commandMutex(),
m_commands(),
m_linkMessage(),
m_linkState(),
m_linkSince(),
m_held(),
m_started(),
m_mqttConnects(0U),
m_counters(),
m_startTime(0),
m_linkedTime(0)
{
	CUDPSocket::startup();

	m_probe = new unsigned char[M17_PACKET_NETWORK_MAX_LENGTH];

	::srand((unsigned int)::time(nullptr));
}

CM17Gateway::~CM17Gateway()
{
	delete[] m_probe;

	CUDPSocket::shutdown();
}

// Legacy reflectors (urfd, and mrefd before 1.0.0) only forward streams addressed to the reflector
// and module, and don't support packet mode. A reflector using the current protocol forwards traffic
// to its real destination, which is passed on unchanged. A reflector is treated as current until it
// fails to answer a packet sent to PARROT, which no legacy reflector supports.
bool CM17Gateway::isLegacyReflector() const
{
	return m_legacy;
}

void CM17Gateway::startProbe()
{
	m_legacy      = false;
	m_probeTries  = 0U;
	m_probeLength = 0U;

	// An M17P packet from this gateway to PARROT, raw data with a random tag so the reply can be recognised
	unsigned char* p = m_probe;
	::memcpy(p, "M17P", 4U);
	p += 4U;

	::memset(p, 0x00U, M17_LSF_LENGTH_BYTES);
	CM17Utils::encodeCallsign("PARROT", p + 0U);
	CM17Utils::encodeCallsign(linkCallsign(), p + 6U);
	// TYPE is all zeros for packet mode, and META is unused
	CM17Utils::addCRC16(p, M17_LSF_LENGTH_BYTES - M17_CRC_LENGTH_BYTES);
	p += M17_LSF_LENGTH_BYTES;

	unsigned char* payload = p;
	*p++ = M17_PACKET_PROTOCOL_RAW;
	::memcpy(p, PROBE_MARKER, ::strlen(PROBE_MARKER));
	p += ::strlen(PROBE_MARKER);
	for (unsigned int i = 0U; i < 4U; i++)
		*p++ = ::rand() & 0xFFU;
	CM17Utils::addCRC16(payload, p - payload);
	p += M17_CRC_LENGTH_BYTES;

	m_probeLength = p - m_probe;

	sendProbe();
}

void CM17Gateway::sendProbe()
{
	m_probeTries++;
	LogDebug("Sending PARROT probe %u to %s", m_probeTries, m_reflector.c_str());

	m_network->writePacket(m_probe, m_probeLength);
	m_probeTimer.start();
}

void CM17Gateway::clockProbe(unsigned int ms)
{
	m_probeTimer.clock(ms);
	if (!m_probeTimer.isRunning() || !m_probeTimer.hasExpired())
		return;

	if (m_status != M17_STATUS::LINKED) {
		// The link went away, a new probe is sent when it comes back
		m_probeTimer.stop();
	} else if (m_probeTries < PROBE_TRIES) {
		sendProbe();
	} else {
		m_probeTimer.stop();
		m_legacy = true;
		LogMessage("%s did not answer a packet to PARROT, treating it as a legacy reflector", m_reflector.c_str());
	}
}

// Is this the reflector's PARROT reply to the probe? The reflector may readdress it, so only the data is compared
bool CM17Gateway::isProbeReply(const unsigned char* packet, unsigned int length)
{
	assert(packet != nullptr);

	if (m_probeLength == 0U || length != m_probeLength)
		return false;

	unsigned int offset = 4U + M17_LSF_LENGTH_BYTES;
	if (::memcmp(packet + offset, m_probe + offset, m_probeLength - offset) != 0)
		return false;

	if (m_probeTimer.isRunning() || m_legacy)
		LogMessage("%s answered a packet to PARROT, it uses the current protocol", m_reflector.c_str());

	m_probeTimer.stop();
	m_legacy = false;

	return true;
}

// The decoded broadcast address is padded with spaces, which looks odd in the log
// The callsign this gateway links with: the callsign and the suffix in the last place
std::string CM17Gateway::linkCallsign() const
{
	std::string callsign = m_conf.getCallsign();
	callsign.resize(M17_CALLSIGN_LENGTH - 1U, ' ');
	callsign += m_conf.getSuffix().substr(0U, 1U);
	return callsign;
}

std::string CM17Gateway::trim(const std::string& callsign)
{
	return callsign.substr(0U, callsign.find_last_not_of(' ') + 1U);
}

std::string CM17Gateway::radioCommand(const std::string& dst, bool prefixed)
{
	if (!prefixed)
		return dst;

	std::string trimmed = trim(dst);
	if (trimmed.size() == 5U && (trimmed.at(0U) == '/' || trimmed.at(0U) == '#')) {
		std::string command = trimmed.substr(1U);
		if (command == "ECHO" || command == "INFO")
			return command;
	}

	return dst;
}

std::string CM17Gateway::infoText() const
{
	std::string gateway = trim(m_conf.getCallsign()) + " " + m_conf.getSuffix().substr(0U, 1U);

	// "M17-M17 C", and "URFSIN C" rather than the padded "URFSIN  C"
	std::string reflector;
	for (char c : trim(m_reflector)) {
		if (c != ' ' || reflector.empty() || reflector.back() != ' ')
			reflector.push_back(c);
	}

	if (m_status == M17_STATUS::LINKED)
		return gateway + " is linked to " + reflector;

	if (m_status == M17_STATUS::LINKING)
		return gateway + " is not linked; trying to link to " + reflector;

	if (!reflector.empty() && m_network->getStatus() == M17NET_STATUS::REJECTED)
		return gateway + " is not linked; " + reflector + " refused the link";

	return gateway + " is not linked to a reflector";
}

unsigned int CM17Gateway::createTextPacket(const std::string& dst, const std::string& text, unsigned char can, unsigned char* packet) const
{
	assert(packet != nullptr);

	unsigned char* p = packet;
	::memcpy(p, "M17P", 4U);
	p += 4U;

	// TYPE is all zeros for packet mode apart from the channel access number, and META is unused
	::memset(p, 0x00U, M17_LSF_LENGTH_BYTES);
	CM17Utils::encodeCallsign(dst, p + 0U);
	CM17Utils::encodeCallsign(linkCallsign(), p + 6U);

	// A radio may ignore what isn't on its channel access number, so answer on the one it used
	CM17LSF lsf;
	lsf.setNetwork(p);
	lsf.setCAN(can);
	lsf.getNetwork(p);

	CM17Utils::addCRC16(p, M17_LSF_LENGTH_BYTES - M17_CRC_LENGTH_BYTES);
	p += M17_LSF_LENGTH_BYTES;

	// An SMS: the protocol, the text with its terminating zero, then the CRC
	unsigned int length = (unsigned int)text.size();
	unsigned int room = M17_PACKET_NETWORK_MAX_LENGTH - (unsigned int)(p - packet) - 2U - M17_CRC_LENGTH_BYTES;
	if (length > room)
		length = room;

	unsigned char* payload = p;
	*p++ = M17_PACKET_PROTOCOL_SMS;
	::memcpy(p, text.c_str(), length);
	p += length;
	*p++ = 0x00U;
	CM17Utils::addCRC16(payload, (unsigned int)(p - payload));
	p += M17_CRC_LENGTH_BYTES;

	return (unsigned int)(p - packet);
}

bool CM17Gateway::isBroadcast(const std::string& dst)
{
	std::string trimmed = trim(dst);

	return trimmed.empty() || trimmed == "ALL" || trimmed == "#ALL";
}

void CM17Gateway::writeStream(unsigned char* buffer, const std::string& src, const std::string& dst)
{
	assert(buffer != nullptr);

	if (isLegacyReflector()) {
		if (isBroadcast(dst)) {
			CM17Utils::encodeCallsign(m_reflector, buffer + 6U);
		} else {
			// Only on the first frame, the last frame of a stream can also have a zero frame number
			uint16_t fn = (buffer[34U] << 8) + (buffer[35U] << 0);
			if (fn == 0U)
				LogMessage("Voice from %s to %s, %s only accepts broadcast traffic, so it will probably be dropped", src.c_str(), dst.c_str(), m_reflector.c_str());
		}
	}

	// MMDVMHost sends a zero CRC, and the destination may have changed above. Reflectors pass the CRC on
	// to their other clients, some of which check it, so it has to be right.
	CM17Utils::addCRC16(buffer, M17_NETWORK_FRAME_LENGTH - M17_CRC_LENGTH_BYTES);

	m_network->write(buffer);
}

int CM17Gateway::run()
{
	bool ret = m_conf.read();
	if (!ret) {
		::fprintf(stderr, "M17Gateway: cannot read the .ini file\n");
		return 1;
	}

#if !defined(_WIN32) && !defined(_WIN64)
	bool m_daemon = m_conf.getDaemon();
	if (m_daemon) {
		// Create new process
		pid_t pid = ::fork();
		if (pid == -1) {
			::fprintf(stderr, "Couldn't fork() , exiting\n");
			return 1;
		} else if (pid != 0) {
			exit(EXIT_SUCCESS);
		}

		// Create new session and process group
		if (::setsid() == -1) {
			::fprintf(stderr, "Couldn't setsid(), exiting\n");
			return 1;
		}

		// Set the working directory to the root directory
		if (::chdir("/") == -1) {
			::fprintf(stderr, "Couldn't cd /, exiting\n");
			return 1;
		}

		// If we are currently root...
		if (getuid() == 0) {
			struct passwd* user = ::getpwnam("mmdvm");
			if (user == nullptr) {
				::fprintf(stderr, "Could not get the mmdvm user, exiting\n");
				return 1;
			}

			uid_t mmdvm_uid = user->pw_uid;
			gid_t mmdvm_gid = user->pw_gid;

			// Set user and group ID's to mmdvm:mmdvm
			if (setgid(mmdvm_gid) != 0) {
				::fprintf(stderr, "Could not set mmdvm GID, exiting\n");
				return 1;
			}

			if (setuid(mmdvm_uid) != 0) {
				::fprintf(stderr, "Could not set mmdvm UID, exiting\n");
				return 1;
			}

			// Double check it worked (AKA Paranoia)
			if (setuid(0) != -1) {
				::fprintf(stderr, "It's possible to regain root - something is wrong!, exiting\n");
				return 1;
			}
		}
	}
#endif

#if !defined(_WIN32) && !defined(_WIN64)
        ret = ::LogInitialise(m_daemon, m_conf.getLogFilePath(), m_conf.getLogFileRoot(), m_conf.getLogFileLevel(), m_conf.getLogDisplayLevel(), m_conf.getLogFileRotate(), m_conf.getLogMQTTLevel());
#else
        ret = ::LogInitialise(false, m_conf.getLogFilePath(), m_conf.getLogFileRoot(), m_conf.getLogFileLevel(), m_conf.getLogDisplayLevel(), m_conf.getLogFileRotate(), m_conf.getLogMQTTLevel());
#endif
	if (!ret) {
		::fprintf(stderr, "M17Gateway: unable to open the log file\n");
		return -1;
	}

#if !defined(_WIN32) && !defined(_WIN64)
	if (m_daemon) {
		::close(STDIN_FILENO);
		::close(STDOUT_FILENO);
		::close(STDERR_FILENO);
	}
#endif

	// The quality of service is by what a message is for. At least once (1) for what is acted on or
	// kept: commands and their answers, the status and link messages, the state and the events. At
	// most once (0) for what is only read or is followed by the next one: log lines, telemetry,
	// stream events. Never exactly once (2), which G4KLX's programs use for everything: it costs four
	// packets a message and buys nothing here, because what is published while the connection is
	// down is dropped either way, and a repeated message does no harm.
	//
	// MQTT, as in G4KLX's gateway programs, in addition to the log file and the UDP remote commands:
	// status and link messages on <Name>/json, log lines on <Name>/log, and the remote commands on
	// <Name>/command, answered on <Name>/response. The connection retries in the background if the
	// broker isn't there. Off with [MQTT] Enable=0, or with no [MQTT] section at all.
	m_gateway = this;
	if (m_conf.getMQTTEnabled()) {
#if defined(NO_MQTT)
		LogWarning("[MQTT] is enabled, but this M17Gateway was built without MQTT (make MQTT=0), continuing without it");
#else
		std::vector<std::pair<std::string, MQTT_CALLBACK>> subscriptions;
		if (m_conf.getRemoteCommandsEnabled())
			subscriptions.push_back(std::make_pair("command", CM17Gateway::onCommand));

		// The same commands wrapped in JSON on <Name>/<CommandTopic>, each answered on
		// <Name>/<CommandTopic>/response with what became of it
		if (!m_conf.getMQTTCommandTopic().empty()) {
			if (commandTopic().empty())
				LogWarning("[MQTT] CommandTopic=%s isn't used, it needs [Remote Commands] Enable=1 and a name of its own without / + # or spaces", m_conf.getMQTTCommandTopic().c_str());
			else
				subscriptions.push_back(std::make_pair(commandTopic(), CM17Gateway::onRequest));
		}

		m_mqtt = new CMQTTConnection(m_conf.getMQTTAddress(), m_conf.getMQTTPort(), m_conf.getMQTTName(), m_conf.getMQTTAuthEnabled(), m_conf.getMQTTUsername(), m_conf.getMQTTPassword(), subscriptions, m_conf.getMQTTKeepalive(), MQTT_QOS::AT_LEAST_ONCE);
		// <Name>/availability says online, retained, while the gateway is connected to the broker, and
		// offline once it has stopped or the broker has lost it
		m_mqtt->setAvailability("availability", "online", "offline");
		// For a broker that isn't on this machine
		if (m_conf.getMQTTTLSEnabled())
			m_mqtt->setTLS(m_conf.getMQTTCAFile());
		ret = m_mqtt->open();
		if (!ret) {
			delete m_mqtt;
			m_mqtt = nullptr;
			LogWarning("Unable to start MQTT, continuing without it");
		}
#endif
	}

	createGPS();

	CRptNetwork* localNetwork = new CRptNetwork(m_conf.getMyPort(), m_conf.getRptAddress(), m_conf.getRptPort(), m_conf.getDebug(), m_conf.getMyAddress());
	ret = localNetwork->open();
	if (!ret)
		return 1;

	m_network = new CM17Network(m_conf.getCallsign(), m_conf.getSuffix(), m_conf.getNetworkLocalPort(), m_conf.getNetworkDebug());

	CUDPSocket* remoteSocket = nullptr;
	if (m_conf.getRemoteCommandsEnabled()) {
		// With no Address, the remote commands are heard on every interface, as before
		remoteSocket = new CUDPSocket(m_conf.getRemoteCommandsAddress(), m_conf.getRemoteCommandsPort());
		ret = remoteSocket->open();
		if (!ret) {
			delete remoteSocket;
			remoteSocket = nullptr;
		}
	}

	CReflectors reflectors(m_conf.getNetworkHosts1(), m_conf.getNetworkHosts2(), m_conf.getNetworkReloadTime());
	reflectors.load();

	bool triggerVoice = false;
	bool infoSaysLinking = false;
	CVoice* voice = nullptr;
	if (m_conf.getVoiceEnabled()) {
		voice = new CVoice(m_conf.getVoiceDirectory(), m_conf.getVoiceLanguage(), m_conf.getCallsign());
		bool ok = voice->open();
		if (!ok) {
			delete voice;
			voice = nullptr;
		}
	}

	CEcho echo(240U);

	CTimer hangTimer(1000U, m_conf.getNetworkHangTime());

	// Linking again after the reflector disconnects the gateway (DISC), if RelinkAfterDisc is set
	unsigned int relinkAfterDisc = m_conf.getNetworkRelinkAfterDisc();
	CTimer discTimer(1000U, relinkAfterDisc);
	std::string discReflector;
	// With [Remote Commands] WaitForClear, a remote link change waits until nothing has been
	// heard, relayed or sent for a second, so it doesn't cut a call off. The latest one wins.
	bool waitForClear = m_conf.getRemoteCommandsWaitForClear();
	bool retainedCommands = m_conf.getMQTTRetainedCommands();
	CTimer activity(1000U, 1U);
	std::string heldCommand;
	std::string heldVia;

	// A packet sent to ECHO is returned after a short delay, so the radio has time to return to receive
	unsigned char* echoPacket = new unsigned char[M17_PACKET_NETWORK_MAX_LENGTH];
	unsigned int echoPacketLength = 0U;
	CTimer echoPacketTimer(1000U, 1U);

	CStopWatch stopWatch;
	stopWatch.start();

	m_started = CUtils::createTimestamp();
	::time(&m_startTime);

	// The counters and a few gauges on <Name>/telemetry, every so many seconds. Not retained, and
	// numbers only, with no callsigns: for graphs and alarms, not for reading.
	CTimer telemetryTimer(1000U, m_conf.getMQTTTelemetry());
	if (m_mqtt != nullptr && m_conf.getMQTTTelemetry() > 0U)
		telemetryTimer.start();

	// To tell where one stream ends and the next begins, each way
	uint16_t rfStreamId = 0U, netStreamId = 0U;
	bool rfStreamOpen = false, netStreamOpen = false;

	// The stream from the reflector that is going: who it is from, its frames, and the frames that
	// didn't come, by the gaps in the frame numbers. It ends with its last frame, or, that being
	// lost, with the next stream or a second of silence.
	bool streamEvents = m_conf.getMQTTStreamEvents();
	std::string netSource;
	unsigned int netFrames = 0U, netMissing = 0U, netLastMS = 0U;
	uint16_t netExpected = 0U;
	CStopWatch netWatch;
	CTimer netStreamTimer(1000U, 1U);

	auto endNetStream = [&](bool complete) {
		if (netFrames == 0U)
			return;

		if (streamEvents)
			writeStreamEvent(netSource, netLastMS + M17_FRAME_TIME, netFrames, netMissing, complete);

		netFrames     = 0U;
		netMissing    = 0U;
		netStreamOpen = false;
		netStreamTimer.stop();
	};

	LogMessage("M17Gateway-%s is starting", VERSION);
	LogMessage("Built %s %s (GitID #%.7s)", __TIME__, __DATE__, gitversion);
	writeJSONStatus("M17Gateway is starting");

	std::vector<std::string> rfDrop = m_conf.getRFDrop();
	bool prefixedCommands = m_conf.getPrefixedCommands();
	bool infoText = m_conf.getInfoText();

	std::string startupReflector = m_conf.getNetworkStartup();
	bool revert = m_conf.getNetworkRevert();

	if (voice != nullptr)
		voice->unlinked();

	if (!startupReflector.empty()) {
		CM17Reflector* refl = reflectors.find(startupReflector);
		if (refl != nullptr) {
			char module = startupReflector.at(M17_CALLSIGN_LENGTH - 1U);
			if (module >= 'A' && module <= 'Z') {
				m_reflector = startupReflector;
				m_addr      = refl->m_addr;
				m_addrLen   = refl->m_addrLen;
				m_module    = module;

				LogMessage("Linking at startup to %s", m_reflector.c_str());

				m_status = m_oldStatus = M17_STATUS::LINKING;
				m_network->link(m_reflector, m_addr, m_addrLen, m_module);
				writeJSONLink("linking", "startup", "startup");

				if (voice != nullptr)
					voice->linkedTo(m_reflector);
			} else {
				LogWarning("Not linking at startup: %s has no module (A to Z) in [Network] Startup", startupReflector.c_str());
				// Or Revert would link to it later, with that module
				startupReflector.clear();
			}
		} else {
			LogWarning("Not linking at startup: %s isn't in the hosts files", startupReflector.c_str());
			startupReflector.clear();
		}
	}

	// The link message is retained, so say so when there is no startup reflector rather than leave an old one standing
	if (m_status == M17_STATUS::NOTLINKED)
		writeJSONLink("unlinked", "startup", "startup");

	if (voice != nullptr)
		voice->start();

	// Remote commands, over UDP or MQTT, are handled the same way and return a reply, or nothing
	auto processCommand = [&](std::string command, const std::string& via) -> std::string {
		// Tools such as netcat add a line ending
		command.erase(command.find_last_not_of(" \t\r\n") + 1U);

		if (command.compare(0U, 9U, "Reflector") == 0) {
			m_counters.m_commandsAccepted++;

			// For the link event: how the command came
			const std::string by = via.empty() ? "udp" : "mqtt";

			std::string reflector = CM17Utils::reflectorName((command.length() > 10U) ? command.substr(10U) : "");

			// As for RF: the current reflector again when not linked to it.
			bool unlinked = (m_status == M17_STATUS::NOTLINKED) || (m_status == M17_STATUS::UNLINKING);
			if (reflector != m_reflector || (unlinked && !reflector.empty())) {
				if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING) {
					LogMessage("Unlinked from reflector %s by remote command%s", m_reflector.c_str(), via.c_str());

					m_network->unlink();

					hangTimer.stop();
				}

				CM17Reflector* refl = reflectors.find(reflector);
				if (refl != nullptr) {
					char module = reflector.at(M17_CALLSIGN_LENGTH - 1U);
					if (module >= 'A' && module <= 'Z') {
						m_reflector = reflector;
						m_addr      = refl->m_addr;
						m_addrLen   = refl->m_addrLen;
						m_module    = module;

						// Link to the new reflector
						LogMessage("Switched to reflector %s by remote command%s", m_reflector.c_str(), via.c_str());

						m_status = m_oldStatus = M17_STATUS::LINKING;
						m_network->link(m_reflector, m_addr, m_addrLen, m_module);
						writeJSONLink("linking", "remote", "command", by);

						if (voice != nullptr) {
							voice->linkedTo(m_reflector);
							voice->start();
						}

						hangTimer.start();
					} else {
						// Not a module: the old link is gone, say so.
						LogWarning("Invalid module in %s requested by remote command%s", reflector.c_str(), via.c_str());

						m_reflector.clear();
						if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING) {
							m_status = m_oldStatus = M17_STATUS::UNLINKING;
							writeJSONLink("unlinked", "remote", "command", by);
						}

						if (voice != nullptr) {
							voice->unlinked();
							voice->start();
						}
					}
				} else {
					m_reflector.clear();
					if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING) {
						m_status = m_oldStatus = M17_STATUS::UNLINKING;
						writeJSONLink("unlinked", "remote", "command", by);

						if (voice != nullptr) {
							voice->unlinked();
							voice->start();
						}
					}

					hangTimer.stop();
				}
			}

			return "";
		} else if (command.compare(0U, 6U, "status") == 0) {
			m_counters.m_commandsAccepted++;
			return std::string("m17:") + ((m_network == nullptr) ? "n/a" : ((m_network->getStatus() == M17NET_STATUS::LINKED) ? "conn" : "disc"));
		} else if (command.compare(0U, 4U, "host") == 0) {
			m_counters.m_commandsAccepted++;
			std::string ref(m_reflector);
			std::replace(ref.begin(), ref.end(), ' ', '_');
			return std::string("m17:\"") + (((m_network == nullptr) || (ref.length() == 0)) ? "NONE" : ref) + "\"";
		} else {
			m_counters.m_commandsRefused++;
			CUtils::dump("Invalid remote command received", (const unsigned char*)command.c_str(), (unsigned int)command.length());
			return "";
		}
	};

	unsigned int n = 0U;

	// With WaitForClear, a Reflector command over UDP or MQTT is held while the channel is busy
	// [Remote Commands] Text=1: "Text <callsign or ALL> <message>" sends the message to RF as a text
	// message from the gateway. It makes the gateway transmit, so it is off unless asked for, and kept
	// on a short lead: printable text only, as long as a remote command can be (about 90 characters),
	// never over a transmission, whatever WaitForClear says, one waiting at a time, and at most one
	// every TextInterval seconds. Only to RF, never to the reflector.
	bool textEnabled = m_conf.getRemoteCommandsText();
	unsigned char textCAN = (unsigned char)m_conf.getRemoteCommandsTextCAN();
	unsigned char textPacket[M17_PACKET_NETWORK_MAX_LENGTH];
	unsigned int textPacketLength = 0U;
	std::string textWaiting;
	CTimer textInterval(1000U, m_conf.getRemoteCommandsTextInterval());

	auto sendText = [&]() {
		LogMessage("Sending text message to RF: %s", textWaiting.c_str());
		localNetwork->writePacket(textPacket, textPacketLength);
		textPacketLength = 0U;
		m_counters.m_textsSent++;
	};

	// What became of it: accepted, held, or the reason it was refused
	auto textCommand = [&](const std::string& command, const std::string& via) -> std::string {
		auto refuse = [&](const char* reason) -> std::string {
			m_counters.m_commandsRefused++;
			LogWarning("Remote command Text%s refused: %s", via.c_str(), reason);
			return reason;
		};

		// Text <destination> <message>
		size_t start = command.find_first_not_of(' ', 4U);
		size_t space = (start == std::string::npos) ? std::string::npos : command.find(' ', start);
		size_t begin = (space == std::string::npos) ? std::string::npos : command.find_first_not_of(' ', space);
		if (begin == std::string::npos)
			return refuse("no_text");

		std::string dst  = command.substr(start, space - start);
		std::string text = command.substr(begin);

		std::replace(dst.begin(), dst.end(), '_', ' ');
		std::transform(dst.begin(), dst.end(), dst.begin(), ::toupper);
		if (dst.length() > M17_CALLSIGN_LENGTH || dst.find_first_not_of(" ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.") != std::string::npos)
			return refuse("invalid_destination");

		for (std::string::const_iterator it = text.begin(); it != text.end(); ++it) {
			if (*it < ' ' || *it > '~')
				return refuse("invalid_text");
		}

		if (textPacketLength > 0U)
			return refuse("busy");

		if (textInterval.isRunning() && !textInterval.hasExpired())
			return refuse("rate_limited");

		m_counters.m_commandsAccepted++;

		textWaiting = "to " + dst + ", \"" + text + "\", by remote command" + via;
		if (dst == "ALL")
			dst.resize(M17_CALLSIGN_LENGTH, ' ');
		textPacketLength = createTextPacket(dst, text, textCAN, textPacket);
		textInterval.start();

		if ((activity.isRunning() && !activity.hasExpired()) || m_status == M17_STATUS::ECHO) {
			m_counters.m_commandsHeld++;
			LogMessage("Text message %s held until the channel is clear", textWaiting.c_str());
			return "held";
		}

		sendText();

		return "accepted";
	};

	auto remoteCommand = [&](std::string command, const std::string& via) -> std::string {
		command.erase(command.find_last_not_of(" \t\r\n") + 1U);

		// Without Text=1 it is an unknown command, as it always was
		if (textEnabled && (command == "Text" || command.compare(0U, 5U, "Text ") == 0)) {
			textCommand(command, via);
			return "";
		}

		if (command.compare(0U, 9U, "Reflector") == 0) {
			bool busy = (activity.isRunning() && !activity.hasExpired()) || m_status == M17_STATUS::ECHO;
			if (waitForClear && busy) {
				if (!heldCommand.empty())
					LogMessage("Remote command \"%s\" replaced by a newer one", heldCommand.c_str());
				heldCommand = command;
				heldVia     = via;
				m_counters.m_commandsHeld++;
				setHeld(heldCommand);
				LogMessage("Remote command \"%s\"%s held until the channel is clear", heldCommand.c_str(), heldVia.c_str());
				return "";
			}

			// Acted on now, so it replaces a held one
			heldCommand.clear();
			setHeld("");
		}

		return processCommand(command, via);
	};

#if !defined(NO_MQTT)
	// A request on the answering command topic: {"id": ..., "command": "..."}, the command being one of
	// the remote commands. Every request is answered, with its id, as accepted, held (for a clear
	// channel) or refused and why. Unlike on <Name>/command, a Reflector command that names a
	// reflector or module that doesn't exist is refused and changes nothing: refused always means
	// that nothing was done.
	const std::string requestTopic = commandTopic();
	auto handleRequest = [&](const MQTTCommand& request) {
		nlohmann::json id;

		auto answer = [&](const std::string& result, const std::string& reason, const std::string& reply) {
			nlohmann::json json;

			json["timestamp"] = CUtils::createTimestamp();
			json["result"]    = result;

			if (!id.is_null())
				json["id"] = id;
			if (!reason.empty())
				json["reason"] = reason;
			if (!reply.empty())
				json["reply"] = reply;

			publishObject(m_conf.getMQTTName(), requestTopic + "/response", "response", json, false, MQTT_QOS::AT_LEAST_ONCE);
		};

		// The reason and not the request, which could be anything
		auto refuse = [&](const std::string& reason) {
			m_counters.m_commandsRefused++;
			LogWarning("Request over MQTT refused: %s", reason.c_str());
			answer("refused", reason, "");
		};

		if (request.m_length > REMOTE_REQUEST_MAX_LENGTH) {
			refuse("too_long");
			return;
		}

		nlohmann::json json = nlohmann::json::parse(request.m_text, nullptr, false);
		if (json.is_discarded() || !json.is_object()) {
			refuse("invalid_json");
			return;
		}

		// The id is the sender's, to match the answer to the request: a short string or a whole number
		if (json.contains("id")) {
			const nlohmann::json& value = json["id"];
			if ((value.is_string() && value.get<std::string>().length() <= 64U) || value.is_number_integer()) {
				id = value;
			} else {
				refuse("invalid_id");
				return;
			}
		}

		// The broker hands a retained request over at every connect. Never acted on, whatever RetainedCommands says.
		if (request.m_retained) {
			refuse("retained");
			return;
		}

		if (!json.contains("command") || !json["command"].is_string()) {
			refuse("no_command");
			return;
		}

		std::string text = json["command"].get<std::string>();
		text.erase(text.find_last_not_of(" \t\r\n") + 1U);

		if (text.length() > REMOTE_COMMAND_MAX_LENGTH) {
			refuse("too_long");
			return;
		}

		if (text.compare(0U, 9U, "Reflector") == 0) {
			std::string reflector = CM17Utils::reflectorName((text.length() > 10U) ? text.substr(10U) : "");
			if (reflector.find_first_not_of(' ') != std::string::npos) {
				if (reflectors.find(reflector) == nullptr) {
					refuse("unknown_reflector");
					return;
				}

				char module = reflector.at(M17_CALLSIGN_LENGTH - 1U);
				if (module < 'A' || module > 'Z') {
					refuse("invalid_module");
					return;
				}
			}

			bool held = waitForClear && ((activity.isRunning() && !activity.hasExpired()) || m_status == M17_STATUS::ECHO);

			remoteCommand(text, " over MQTT");

			answer(held ? "held" : "accepted", "", "");
		} else if (text.compare(0U, 6U, "status") == 0 || text.compare(0U, 4U, "host") == 0) {
			answer("accepted", "", remoteCommand(text, " over MQTT"));
		} else if (textEnabled && (text == "Text" || text.compare(0U, 5U, "Text ") == 0)) {
			std::string result = textCommand(text, " over MQTT");
			if (result == "accepted" || result == "held")
				answer(result, "", "");
			else
				answer("refused", result, "");
		} else {
			refuse("unknown_command");
		}
	};
#endif

	while (!m_killed) {
		// At every connect to the broker, which may have restarted and forgotten it, the state again
		if (m_mqtt != nullptr && m_mqtt->connects() != m_mqttConnects) {
			m_mqttConnects = m_mqtt->connects();
			writeStateInfo();
			writeDiscovery();
			writeStateLink();
		}

		M17NET_STATUS netStatus = m_network->getStatus();

		switch (m_status) {
		case M17_STATUS::LINKING:
			switch (netStatus) {
			case M17NET_STATUS::LINKING:
				// Nothing to do
				break;
			case M17NET_STATUS::LINKED:
				m_status = m_oldStatus = M17_STATUS::LINKED;
				LogMessage("Linked to %s", m_reflector.c_str());
				writeJSONLink("linking", "established", "accepted");
				startProbe();
				break;
			case M17NET_STATUS::REJECTED:
				m_status = m_oldStatus = M17_STATUS::NOTLINKED;
				LogMessage("Linking rejected by %s", m_reflector.c_str());
				writeJSONLink("failed", "rejected", "nack");
				if (voice != nullptr) {
					voice->unlinked();
					voice->start();
				}
				break;
			default:
				LogMessage("Linking failed with %s, trying again", m_reflector.c_str());
				writeJSONLink("failed", "timer", "timeout");
				m_network->link(m_reflector, m_addr, m_addrLen, m_module);
				break;
			}
			break;

		case M17_STATUS::LINKED:
			switch (netStatus) {
			case M17NET_STATUS::LINKED:
				// Nothing to do
				break;
			case M17NET_STATUS::FAILED:
				LogMessage("Relinking to reflector %s", m_reflector.c_str());
				writeJSONLink("relinking", "", "lost");
				m_network->link(m_reflector, m_addr, m_addrLen, m_module);
				m_status = M17_STATUS::LINKING;
				break;
			default:
				m_status = m_oldStatus = M17_STATUS::NOTLINKED;
				LogMessage("Link failed with %s", m_reflector.c_str());
				// Disconnected by the reflector, and not retrying
				writeJSONLink("failed", "", "disc");
				if (voice != nullptr) {
					voice->unlinked();
					voice->start();
				}

				// The reflector sent DISC: by the specification it may be going down for
				// maintenance, and the client may link again after a while
				if (netStatus == M17NET_STATUS::NOTLINKED && relinkAfterDisc > 0U) {
					LogMessage("Linking to %s again in %u seconds", m_reflector.c_str(), relinkAfterDisc);
					discReflector = m_reflector;
					discTimer.start();
				}
				break;
			}
			break;

		case M17_STATUS::UNLINKING:
			switch (netStatus) {
			case M17NET_STATUS::UNLINKING:
				// Nothing to do
				break;
			default:
				m_status = m_oldStatus = M17_STATUS::NOTLINKED;
				LogMessage("Unlinked from %s", m_reflector.c_str());
				break;
			}
			break;

		default:	// M17_STATUS::NOTLINKED or M17_STATUS::ECHO
			break;
		}

		unsigned char buffer[100U];

		if (m_status == M17_STATUS::LINKED) {
			// From the reflector to the MMDVM
			bool ret = m_network->read(buffer);
			if (ret) {
				activity.start();

				m_counters.m_netFrames++;
				CM17LSF lsf;
				lsf.setNetwork(buffer + 6U);

				bool wasOpen = netStreamOpen;
				uint16_t netFn = ((buffer[34U] << 8) + (buffer[35U] << 0)) & 0x7FFFU;
				if (startsStream(buffer, netStreamId, netStreamOpen)) {
					// The one before never sent its last frame
					bool nowOpen = netStreamOpen;
					if (wasOpen)
						endNetStream(false);
					netStreamOpen = nowOpen;

					m_counters.m_netStreams++;
					netSource   = trim(lsf.getSource());
					netExpected = netFn;	// Joined part of the way through, nothing before it is missing
					netWatch.start();
				}

				// Frames between the one expected and this one didn't come. One that is far behind is a
				// repeat or a late one, and a last frame may have no number of its own: not a gap.
				uint16_t gap = (netFn - netExpected) & 0x7FFFU;
				if (gap < 0x4000U) {
					netMissing                   += gap;
					m_counters.m_netFramesMissing += gap;
					netExpected                   = (netFn + 1U) & 0x7FFFU;
				}

				netFrames++;
				netLastMS = netWatch.elapsed();
				netStreamTimer.start();

				if (!netStreamOpen)
					endNetStream(true);

				if (n > 40U) {
					// Change the type to show that it's callsign data
					lsf.setEncryptionType(M17_ENCRYPTION_TYPE_NONE);
					lsf.setEncryptionSubType(M17_ENCRYPTION_SUB_TYPE_CALLSIGNS);

					// Copy the encoded source and the reflector into the META field
					unsigned char meta[M17_META_LENGTH_BYTES];
					::memset(meta, 0x00U, M17_META_LENGTH_BYTES);
					::memcpy(meta + 0U, buffer + 12U, 6U);
					CM17Utils::encodeCallsign(m_reflector, meta + 6U);
					lsf.setMeta(meta);

					if (n > 45U)
						n = 0U;
				}

				n++;

				// Replace the destination callsign with the broadcast callsign
				lsf.setDest("ALL");
				lsf.getNetwork(buffer + 6U);

				localNetwork->write(buffer);

				uint16_t fn = (buffer[34U] << 8) + (buffer[35U] << 0);
				if ((fn & 0x8000U) == 0x8000U)
					n = 0U;

				hangTimer.start();
			}
		} else if (m_status == M17_STATUS::ECHO) {
			// From the echo unit to the MMDVM
			ECHO_STATE est = echo.read(buffer);
			switch (est) {
				case ECHO_STATE::DATA:
					activity.start();
					if (n > 40U) {
						CM17LSF lsf;
						lsf.setNetwork(buffer + 6U);

						// Change the type to show that it's callsign data
						lsf.setEncryptionType(M17_ENCRYPTION_TYPE_NONE);
						lsf.setEncryptionSubType(M17_ENCRYPTION_SUB_TYPE_CALLSIGNS);

						// Copy the encoded source into the META field
						unsigned char meta[M17_META_LENGTH_BYTES];
						::memset(meta, 0x00U, M17_META_LENGTH_BYTES);
						::memcpy(meta + 0U, buffer + 12U, 6U);
						lsf.setMeta(meta);

						lsf.getNetwork(buffer + 6U);

						if (n > 45U)
							n = 0U;
					}

					n++;

					localNetwork->write(buffer);

					hangTimer.start();
					break;

				case ECHO_STATE::END:
					// End of the message, restore the original status
					m_status = m_oldStatus;
					n = 0U;
					break;

				default:
					break;
			}
		}

		// From the MMDVM to the reflector or control data
		bool ret = localNetwork->read(buffer);
		if (ret) {
			activity.start();

			m_counters.m_rfFrames++;
			if (startsStream(buffer, rfStreamId, rfStreamOpen))
				m_counters.m_rfStreams++;

			CM17LSF lsf;
			lsf.setNetwork(buffer + 6U);

			std::string src = lsf.getSource();
			std::string dst = lsf.getDest();

			if (m_gps != nullptr)
				m_gps->process(lsf);

			std::string dest(dst);
			dest.erase(dest.find_last_not_of(' ') + 1U);

			if (std::find(rfDrop.cbegin(), rfDrop.cend(), dest) != rfDrop.cend()) {
				// Listed in [General] RFDrop: for this station only,
				// never sent to the reflector.
			} else if (radioCommand(dst, prefixedCommands) == "ECHO") {
				if (m_status != M17_STATUS::ECHO) {
					m_oldStatus = m_status;
					echo.clear();
				}

				echo.write(buffer);
				m_status = M17_STATUS::ECHO;
				hangTimer.start();

				uint16_t fn = (buffer[34U] << 8) + (buffer[35U] << 0);
				if ((fn & 0x8000U) == 0x8000U)
					echo.end();
			} else if (radioCommand(dst, prefixedCommands) == "INFO") {
				// The prompt made when the link was asked for says "linked to" before the
				// reflector has answered: say "linking" until it has, and "linked" after
				if (voice != nullptr) {
					if (m_status == M17_STATUS::LINKING) {
						voice->linkingTo(m_reflector);
						infoSaysLinking = true;
					} else if (m_status == M17_STATUS::LINKED && infoSaysLinking) {
						voice->linkedTo(m_reflector);
						infoSaysLinking = false;
					}
				}

				hangTimer.start();
				triggerVoice = true;
			} else if (dst == "UNLINK") {
				if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING) {
					LogMessage("Unlinking from reflector %s triggered by %s", m_reflector.c_str(), src.c_str());

					m_status = m_oldStatus = M17_STATUS::UNLINKING;
					m_network->unlink();
					writeJSONLink("unlinked", "user", "rf", trim(src));

					if (voice != nullptr)
						voice->unlinked();
				}

				// And no linking again to a reflector that disconnected the gateway
				if (discTimer.isRunning()) {
					LogMessage("Not linking to %s again, UNLINK sent by %s", discReflector.c_str(), src.c_str());
					discTimer.stop();
				}

				triggerVoice = true;
				hangTimer.stop();
			} else if (dst.size() == M17_CALLSIGN_LENGTH) {
				std::string reflector = dst;
				char module = reflector.at(M17_CALLSIGN_LENGTH - 1U);

				// The current reflector again only when not linked to it: after
				// an UNLINK (or an unlink for inactivity) m_reflector still
				// names it, and it has to be possible to link back. Only once
				// per transmission: every frame of it carries the request, and
				// if the reflector rejects the link, the status is NOTLINKED
				// again before the transmission ends.
				uint16_t id = (buffer[4U] << 8) + (buffer[5U] << 0);
				bool unlinked = ((m_status == M17_STATUS::NOTLINKED) || (m_status == M17_STATUS::UNLINKING)) && (id != m_rfLinkId);
				if ((reflector != m_reflector || unlinked) && module >= 'A' && module <= 'Z') {
					m_rfLinkId = id;

					if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING) {
						LogMessage("Unlinking from reflector %s triggered by %s", m_reflector.c_str(), src.c_str());

						m_network->unlink();
					}

					triggerVoice = true;

					CM17Reflector* refl = reflectors.find(reflector);
					if (refl != nullptr) {
						m_reflector = reflector;
						m_addr      = refl->m_addr;
						m_addrLen   = refl->m_addrLen;
						m_module    = module;

						// Link to the new reflector
						LogMessage("Linking to reflector %s triggered by %s", m_reflector.c_str(), src.c_str());

						m_status = m_oldStatus = M17_STATUS::LINKING;
						m_network->link(m_reflector, m_addr, m_addrLen, m_module);
						writeJSONLink("linking", "user", "rf", trim(src));

						if (voice != nullptr)
							voice->linkedTo(m_reflector);

						hangTimer.start();
					} else {
						if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING) {
							m_status = m_oldStatus = M17_STATUS::UNLINKING;
							writeJSONLink("unlinked", "user", "rf", trim(src));
						}

						if (voice != nullptr)
							voice->unlinked();

						hangTimer.stop();
					}
				} else {
					if (m_status == M17_STATUS::LINKED) {
						writeStream(buffer, src, dst);
						hangTimer.start();
					}
				}
			} else {
				if (m_status == M17_STATUS::LINKED) {
					writeStream(buffer, src, dst);
					hangTimer.start();
				}
			}
		}

		// Packets from the MMDVM to the reflector, or to the echo
		unsigned char packet[M17_PACKET_NETWORK_MAX_LENGTH];
		unsigned int packetLength = localNetwork->readPacket(packet);
		if (packetLength > 0U) {
			activity.start();
			m_counters.m_rfPackets++;
			CM17LSF lsf;
			lsf.setNetwork(packet + 4U);

			// Only used for logging and to compare, the packet itself is unchanged
			std::string src = trim(lsf.getSource());
			std::string dst = trim(lsf.getDest());

			if (radioCommand(dst, prefixedCommands) == "ECHO") {
				LogMessage("Packet from %s to ECHO, returning it", src.c_str());

				::memcpy(echoPacket, packet, packetLength);
				echoPacketLength = packetLength;
				echoPacketTimer.start();
				hangTimer.start();
			} else if (infoText && radioCommand(dst, prefixedCommands) == "INFO") {
				// Answered with the link state in a text message, after the same short delay as the echo
				std::string text = this->infoText();
				LogMessage("Packet from %s to INFO, answering \"%s\"", src.c_str(), text.c_str());
				echoPacketLength = createTextPacket(src, text, lsf.getCAN(), echoPacket);
				echoPacketTimer.start();
				hangTimer.start();
			} else if (m_status == M17_STATUS::LINKED && isLegacyReflector()) {
				LogMessage("Packet from %s to %s dropped, %s doesn't support packet mode", src.c_str(), dst.c_str(), m_reflector.c_str());
			} else if (m_status == M17_STATUS::LINKED) {
				LogMessage("Packet from %s to %s, sending it to %s", src.c_str(), dst.c_str(), m_reflector.c_str());

				// The destination is left alone, the reflector handles it and it's covered by the CRC
				m_network->writePacket(packet, packetLength);
				hangTimer.start();
			} else {
				LogMessage("Packet from %s to %s dropped, not linked to a reflector", src.c_str(), dst.c_str());
			}
		}

		// Packets from the reflector to the MMDVM
		if (m_status == M17_STATUS::LINKED) {
			packetLength = m_network->readPacket(packet);
			if (packetLength > 0U && !isProbeReply(packet, packetLength)) {
				activity.start();
				m_counters.m_netPackets++;
				CM17LSF lsf;
				lsf.setNetwork(packet + 4U);

				LogMessage("Packet from %s to %s received from %s", trim(lsf.getSource()).c_str(), trim(lsf.getDest()).c_str(), m_reflector.c_str());

				// Mark it as transmitted from the network, as m17-gateway does, so receivers can tell it from
				// local RF: callsign data naming this gateway and the reflector. The source stays the sender,
				// so the radio shows who sent it.
				lsf.setEncryptionType(M17_ENCRYPTION_TYPE_NONE);
				lsf.setEncryptionSubType(M17_ENCRYPTION_SUB_TYPE_CALLSIGNS);

				unsigned char meta[M17_META_LENGTH_BYTES];
				::memset(meta, 0x00U, M17_META_LENGTH_BYTES);
				CM17Utils::encodeCallsign(linkCallsign(), meta + 0U);
				CM17Utils::encodeCallsign(m_reflector, meta + 6U);
				lsf.setMeta(meta);

				// The LSF has its own CRC, which MMDVMHost checks, the packet's CRC covers only the payload
				lsf.getNetwork(packet + 4U);
				CM17Utils::addCRC16(packet + 4U, M17_LSF_LENGTH_BYTES - M17_CRC_LENGTH_BYTES);

				localNetwork->writePacket(packet, packetLength);
				hangTimer.start();
			}
		}

		if (echoPacketTimer.isRunning() && echoPacketTimer.hasExpired()) {
			localNetwork->writePacket(echoPacket, echoPacketLength);
			echoPacketTimer.stop();
		}

		if (voice != nullptr) {
			if (triggerVoice) {
				uint16_t fn = (buffer[34U] << 8) + (buffer[35U] << 0);
				if ((fn & 0x8000U) == 0x8000U) {
					voice->start();
					triggerVoice = false;
				}
			}

			ret = voice->read(buffer);
			if (ret) {
				activity.start();
				localNetwork->write(buffer);
			}
		}

		if (remoteSocket != nullptr) {
			sockaddr_storage addr;
			unsigned int addrLen;
			int res = remoteSocket->read(buffer, REMOTE_COMMAND_MAX_LENGTH, addr, addrLen);
			if (res > 0) {
				std::string reply = remoteCommand(std::string((char*)buffer, res), "");
				if (!reply.empty())
					remoteSocket->write((const unsigned char*)reply.c_str(), (unsigned int)reply.length(), addr, addrLen);
			}
		}

		MQTTCommand command;
		while (nextCommand(command)) {
#if !defined(NO_MQTT)
			if (command.m_request) {
				handleRequest(command);
				continue;
			}
#endif

			if (command.m_length > REMOTE_COMMAND_MAX_LENGTH) {
				// Its length and not its text, which could be anything, of any size
				LogWarning("Remote command over MQTT refused, it has %u bytes and the most is %u", command.m_length, REMOTE_COMMAND_MAX_LENGTH);
				m_counters.m_commandsRefused++;
				continue;
			}

			if (command.m_retained && !retainedCommands) {
				// The broker hands a retained command over at every connect, so it would be acted on at every
				// start of the gateway or the broker, over [Network] Startup
				std::string text = command.m_text;
				for (std::string::iterator it = text.begin(); it != text.end(); ++it) {
					if (*it < ' ' || *it > '~')
						*it = '.';
				}
				LogWarning("Remote command \"%s\" over MQTT ignored, it is a retained one ([MQTT] RetainedCommands)", text.c_str());
				m_counters.m_commandsRefused++;
				continue;
			}

			std::string reply = remoteCommand(command.m_text, " over MQTT");
			if (!reply.empty() && m_mqtt != nullptr)
				m_mqtt->publish("response", reply);
		}

		// A text message that was held, once the channel is clear
		if (textPacketLength > 0U && !(activity.isRunning() && !activity.hasExpired()) && m_status != M17_STATUS::ECHO)
			sendText();

		// A held link change, once the channel is clear
		if (!heldCommand.empty() && !(activity.isRunning() && !activity.hasExpired()) && m_status != M17_STATUS::ECHO) {
			LogMessage("The channel is clear, acting on remote command \"%s\"%s", heldCommand.c_str(), heldVia.c_str());
			std::string held = heldCommand;
			heldCommand.clear();
			setHeld("");
			processCommand(held, heldVia);
		}

		unsigned int ms = stopWatch.elapsed();
		stopWatch.start();

		if (voice != nullptr)
			voice->clock(ms);

		if (m_writer != nullptr)
			m_writer->clock(ms);

		reflectors.clock(ms);

		telemetryTimer.clock(ms);
		if (telemetryTimer.isRunning() && telemetryTimer.hasExpired()) {
			writeTelemetry(reflectors.count(), reflectors.age());
			telemetryTimer.start();
		}

		localNetwork->clock(ms);

		m_network->clock(ms);

		echo.clock(ms);

		hangTimer.clock(ms);
		netStreamTimer.clock(ms);
		if (netStreamTimer.isRunning() && netStreamTimer.hasExpired())
			endNetStream(false);

		discTimer.clock(ms);
		// While the echo is recording or playing back, the status it returns to isn't known yet: wait for it
		if (discTimer.isRunning() && discTimer.hasExpired() && m_status != M17_STATUS::ECHO) {
			discTimer.stop();

			// Not if the link was changed or dropped in the meantime
			if (m_status == M17_STATUS::NOTLINKED && !m_reflector.empty() && m_reflector == discReflector) {
				LogMessage("Linking again to %s, which disconnected the gateway", m_reflector.c_str());
				writeJSONLink("relinking", "", "relink_after_disc");
				m_status = m_oldStatus = M17_STATUS::LINKING;
				m_network->link(m_reflector, m_addr, m_addrLen, m_module);

				// "Not linked" was said at the DISC, so say this too, and have INFO say it from now on
				if (voice != nullptr) {
					voice->linkedTo(m_reflector);
					voice->start();
				}
			}
		}

		activity.clock(ms);
		echoPacketTimer.clock(ms);
		textInterval.clock(ms);
		clockProbe(ms);
		if (hangTimer.isRunning() && hangTimer.hasExpired()) {
			if (revert && !startupReflector.empty() && m_reflector != startupReflector) {
				if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING)
					m_network->unlink();

				// The startup reflector may have left the hosts files since
				// startup (a reload): then unlink rather than follow a null.
				CM17Reflector* refl = reflectors.find(startupReflector);
				if (refl != nullptr) {
					LogMessage("Relinked from %s to %s due to inactivity", m_reflector.c_str(), startupReflector.c_str());

					m_reflector = startupReflector;
					m_addr      = refl->m_addr;
					m_addrLen   = refl->m_addrLen;
					m_module    = startupReflector.at(M17_CALLSIGN_LENGTH - 1U);

					m_status = m_oldStatus = M17_STATUS::LINKING;
					m_network->link(m_reflector, m_addr, m_addrLen, m_module);
					writeJSONLink("linking", "timer", "inactivity");

					if (voice != nullptr) {
						voice->linkedTo(startupReflector);
						voice->start();
					}

					hangTimer.start();
				} else {
					LogWarning("Unable to relink to %s, it is no longer in the hosts files", startupReflector.c_str());

					if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING) {
						m_status = m_oldStatus = M17_STATUS::UNLINKING;
						writeJSONLink("unlinked", "timer", "inactivity");
					}

					if (voice != nullptr) {
						voice->unlinked();
						voice->start();
					}

					m_reflector.clear();

					hangTimer.stop();
				}
			} else if (revert && startupReflector.empty() && (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING)) {
				LogMessage("Unlinking from %s due to inactivity", m_reflector.c_str());

				m_status = m_oldStatus = M17_STATUS::UNLINKING;
				m_network->unlink();
				writeJSONLink("unlinked", "timer", "inactivity");

				if (voice != nullptr) {
					voice->unlinked();
					voice->start();
				}

				m_reflector.clear();

				hangTimer.stop();
			}
		}

		if (ms < 5U)
			CThread::sleep(5U);
	}

	delete voice;

	localNetwork->close();
	delete localNetwork;

	delete[] echoPacket;

	if (remoteSocket != nullptr) {
		remoteSocket->close();
		delete remoteSocket;
	}

	if (m_status == M17_STATUS::LINKED || m_status == M17_STATUS::LINKING)
		m_network->unlink();
	m_network->close();
	delete m_network;

	writeJSONLink("unlinked", "shutdown", "shutdown");
	writeJSONStatus("M17Gateway is stopping");

	if (m_mqtt != nullptr) {
		m_mqtt->publishOffline();
		// Give the MQTT thread time to deliver the last messages, the link message is retained
		CThread::sleep(500U);
		m_mqtt->close();
		delete m_mqtt;
		m_mqtt = nullptr;
	}

	m_gateway = nullptr;

	if (m_gps != nullptr) {
		m_writer->close();
		delete m_writer;
		delete m_gps;
	}

	return 0;
}

void CM17Gateway::createGPS()
{
	if (!m_conf.getAPRSEnabled())
		return;

	std::string callsign  = m_conf.getCallsign();
	std::string address   = m_conf.getAPRSAddress();
	unsigned int port     = m_conf.getAPRSPort();
	std::string suffix    = m_conf.getAPRSSuffix();
	bool debug            = m_conf.getDebug();

	// Over MQTT when that's on, else to the address and port over UDP
	m_writer = new CAPRSWriter(callsign, suffix, address, port, debug);

	unsigned int txFrequency = m_conf.getTxFrequency();
	unsigned int rxFrequency = m_conf.getRxFrequency();
	std::string desc         = m_conf.getAPRSDescription();
	std::string symbol  	 = m_conf.getAPRSSymbol();

	m_writer->setInfo(txFrequency, rxFrequency, desc, symbol);

	// The fixed position, used when GPS isn't (or isn't built in)
	float latitude  = m_conf.getLatitude();
	float longitude = m_conf.getLongitude();
	int height      = m_conf.getHeight();

	m_writer->setStaticLocation(latitude, longitude, height);

	// GPS from gpsd ([GPSD] Enable), when built with gpsd
	if (m_conf.getGPSDEnabled())
		m_writer->setGPSDLocation(m_conf.getGPSDAddress(), m_conf.getGPSDPort());

	bool ret = m_writer->open();
	if (!ret) {
		delete m_writer;
		m_writer = nullptr;
		return;
	}

	m_gps = new CGPSHandler(callsign, suffix, m_writer);
}

void CM17Gateway::writeJSONStatus(const std::string& message)
{
#if !defined(NO_MQTT)
	nlohmann::json json;

	json["timestamp"] = CUtils::createTimestamp();
	json["message"]   = message;

	WriteJSON("status", json, false);
#endif
}

// As G4KLX's gateway programs' link message, with protocol "m17" and the module in its own field.
// A completed link is "linking" with the reason "established". Retained, so a dashboard that
// starts later still sees the current link.
// cause and by are for the link event, which says more than the reason G4KLX's message has room for:
// what made the change, and for a command or a radio, which way it came or who sent it.
void CM17Gateway::writeJSONLink(const std::string& action, const std::string& reason, const std::string& cause, const std::string& by)
{
	// Counted for the telemetry. An attempt is each time the reflector is asked for a link.
	if ((action == "linking" && reason != "established") || action == "relinking" || cause == "timeout")
		m_counters.m_linkAttempts++;

	if (cause == "accepted") {
		m_counters.m_linkAccepted++;
		::time(&m_linkedTime);
	} else if (cause == "nack") {
		m_counters.m_linkRefused++;
	} else if (cause == "timeout") {
		m_counters.m_linkTimeouts++;
	} else if (cause == "lost") {
		m_counters.m_linkLost++;
	} else if (cause == "disc") {
		m_counters.m_linkDisconnects++;
	}

#if !defined(NO_MQTT)
	nlohmann::json json;

	json["timestamp"] = CUtils::createTimestamp();
	json["action"]    = action;

	if (!reason.empty())
		json["reason"] = reason;

	if (action != "unlinked" && !m_reflector.empty()) {
		json["reflector"] = trim(m_reflector.substr(0U, M17_CALLSIGN_LENGTH - 1U));

		char module = m_reflector.at(m_reflector.length() - 1U);
		if (module >= 'A' && module <= 'Z')
			json["module"] = std::string(1U, module);
	}

	json["protocol"] = "m17";

	// What the message leaves the link as. A failed attempt ("failed", "timer") is tried again.
	std::string state;
	if (action == "linking")
		state = (reason == "established") ? "linked" : "linking";
	else if (action == "relinking")
		state = "linking";
	else if (action == "unlinked")
		state = "unlinked";
	else if (reason == "rejected")
		state = "refused";
	else if (reason == "timer")
		state = "linking";
	else
		state = "failed";

	if (state != m_linkState) {
		m_linkState = state;
		m_linkSince = json["timestamp"].get<std::string>();
	}

	m_linkMessage = json.dump();

	WriteJSON("link", json, true);

	writeStateLink();

	// <Name>/event/link, not retained: each change as it happens, with what caused it
	nlohmann::json event;

	event["timestamp"] = json["timestamp"];
	event["state"]     = state;
	event["cause"]     = cause;

	if (!by.empty())
		event["by"] = by;

	// The reflector it is about, also when that is the one just left
	if (m_reflector.length() == M17_CALLSIGN_LENGTH) {
		event["reflector"] = trim(m_reflector.substr(0U, M17_CALLSIGN_LENGTH - 1U));

		char module = m_reflector.at(M17_CALLSIGN_LENGTH - 1U);
		if (module >= 'A' && module <= 'Z')
			event["module"] = std::string(1U, module);
	}

	publishObject(m_conf.getMQTTName(), "event/link", "link", event, false, MQTT_QOS::AT_LEAST_ONCE);
#endif
}

// <Name>/state/link, retained: the last link message, with the state it amounts to (linked, linking,
// unlinked, failed or refused), since when, and a remote command held for a clear channel. The whole
// state each time, so one message is enough to know it, and a repeat does no harm. m17-gateway
// publishes its link message on the same topic.
void CM17Gateway::writeStateLink()
{
#if !defined(NO_MQTT)
	if (m_mqtt == nullptr || m_linkMessage.empty())
		return;

	nlohmann::json json = nlohmann::json::parse(m_linkMessage);

	json["state"] = m_linkState;
	json["since"] = m_linkSince;

	if (!m_held.empty())
		json["held_command"] = m_held;

	publishObject(m_conf.getMQTTName(), "state/link", "link", json, true, MQTT_QOS::AT_LEAST_ONCE);
#endif
}

// <Name>/state/info, retained: what is running, and which of its optional parts are on
void CM17Gateway::writeStateInfo()
{
#if !defined(NO_MQTT)
	if (m_mqtt == nullptr)
		return;

	nlohmann::json json;

	json["timestamp"] = CUtils::createTimestamp();
	json["program"]   = "M17Gateway";
	json["version"]   = VERSION;
	json["commit"]    = std::string(gitversion).substr(0U, 7U);
	json["built"]     = std::string(__DATE__) + " " + __TIME__;
	json["started"]   = m_started;
	json["callsign"]  = m_conf.getCallsign();
	json["suffix"]    = m_conf.getSuffix();

	nlohmann::json options;
#if defined(USE_GPSD)
	options["gpsd"] = true;
#else
	options["gpsd"] = false;
#endif
	json["options"] = options;

	nlohmann::json features;
	features["startup"]           = m_conf.getNetworkStartup();
	features["revert"]            = m_conf.getNetworkRevert();
	features["hang_time"]         = m_conf.getNetworkHangTime();
	features["relink_after_disc"] = m_conf.getNetworkRelinkAfterDisc();
	features["remote_commands"]   = m_conf.getRemoteCommandsEnabled();
	features["wait_for_clear"]    = m_conf.getRemoteCommandsWaitForClear();
	features["retained_commands"] = m_conf.getMQTTRetainedCommands();
	features["prefixed_commands"] = m_conf.getPrefixedCommands();
	features["info_text"]         = m_conf.getInfoText();
	features["voice"]             = m_conf.getVoiceEnabled();
	features["aprs"]              = m_conf.getAPRSEnabled();
	features["gpsd"]              = m_conf.getGPSDEnabled();
	features["telemetry"]         = m_conf.getMQTTTelemetry();
	features["stream_events"]     = m_conf.getMQTTStreamEvents();
	features["tls"]               = m_conf.getMQTTTLSEnabled();
	features["command_topic"]     = commandTopic();
	features["discovery"]         = m_conf.getMQTTDiscovery();
	features["text_command"]      = m_conf.getRemoteCommandsText();
	json["features"] = features;

	publishObject(m_conf.getMQTTName(), "state/info", "info", json, true, MQTT_QOS::AT_LEAST_ONCE);
#endif
}

// <Name>/telemetry, not retained, at the least quality of service: one that is lost is followed by
// the next. Numbers only, counters from the start of the program and a few gauges, so it goes
// straight into a time series database. No callsigns.
void CM17Gateway::writeTelemetry(unsigned int hosts, unsigned int hostsAge)
{
#if !defined(NO_MQTT)
	if (m_mqtt == nullptr)
		return;

	time_t now;
	::time(&now);

	bool linked = (m_status == M17_STATUS::LINKED) || (m_status == M17_STATUS::ECHO && m_oldStatus == M17_STATUS::LINKED);

	nlohmann::json json;

	json["timestamp"]         = CUtils::createTimestamp();
	json["uptime"]            = (now > m_startTime) ? (unsigned long long)(now - m_startTime) : 0ULL;
	json["linked"]            = linked ? 1 : 0;
	json["link_uptime"]       = (linked && now > m_linkedTime) ? (unsigned long long)(now - m_linkedTime) : 0ULL;
	json["link_attempts"]     = m_counters.m_linkAttempts;
	json["link_accepted"]     = m_counters.m_linkAccepted;
	json["link_refused"]      = m_counters.m_linkRefused;
	json["link_timeouts"]     = m_counters.m_linkTimeouts;
	json["link_lost"]         = m_counters.m_linkLost;
	json["link_disconnects"]  = m_counters.m_linkDisconnects;
	json["rf_frames"]         = m_counters.m_rfFrames;
	json["rf_streams"]        = m_counters.m_rfStreams;
	json["rf_packets"]        = m_counters.m_rfPackets;
	json["net_frames"]        = m_counters.m_netFrames;
	json["net_streams"]       = m_counters.m_netStreams;
	json["net_packets"]       = m_counters.m_netPackets;
	json["net_frames_missing"] = m_counters.m_netFramesMissing;
	json["commands_accepted"] = m_counters.m_commandsAccepted;
	json["commands_held"]     = m_counters.m_commandsHeld;
	json["commands_refused"]  = m_counters.m_commandsRefused;
	json["texts_sent"]        = m_counters.m_textsSent;
	json["hosts"]             = hosts;
	json["hosts_age"]         = hostsAge;
	json["mqtt_connects"]     = m_mqtt->connects();

	publishObject(m_conf.getMQTTName(), "telemetry", "telemetry", json, false, MQTT_QOS::AT_MODE_ONCE);
#endif
}

// <Name>/event/stream, not retained, with [MQTT] StreamEvents: one message for each stream from the
// reflector when it ends. Off unless asked for, because it is the one message whose number grows
// with the traffic. The totals are in the telemetry either way.
void CM17Gateway::writeStreamEvent(const std::string& src, unsigned int ms, unsigned int frames, unsigned int missing, bool complete)
{
#if !defined(NO_MQTT)
	if (m_mqtt == nullptr)
		return;

	nlohmann::json json;

	json["timestamp"]      = CUtils::createTimestamp();
	json["source"]         = "network";
	json["src_callsign"]   = src;
	json["duration"]       = double(ms / 100U) / 10.0;
	json["frames"]         = frames;
	json["frames_missing"] = missing;
	json["complete"]       = complete;

	if (m_reflector.length() == M17_CALLSIGN_LENGTH) {
		json["reflector"] = trim(m_reflector.substr(0U, M17_CALLSIGN_LENGTH - 1U));

		char module = m_reflector.at(M17_CALLSIGN_LENGTH - 1U);
		if (module >= 'A' && module <= 'Z')
			json["module"] = std::string(1U, module);
	}

	publishObject(m_conf.getMQTTName(), "event/stream", "stream", json, false, MQTT_QOS::AT_MODE_ONCE);
#endif
}

bool CM17Gateway::startsStream(const unsigned char* frame, uint16_t& id, bool& open)
{
	assert(frame != nullptr);

	uint16_t frameId = (frame[4U] << 8) + (frame[5U] << 0);
	uint16_t fn      = (frame[34U] << 8) + (frame[35U] << 0);

	// A new id, or the same one after a last frame. A stream whose last frame was lost ends at the next one.
	bool starts = !open || frameId != id;

	id   = frameId;
	open = (fn & 0x8000U) == 0U;

	return starts;
}

// With [MQTT] Discovery=1: a retained message for each thing Home Assistant can show, on
// <DiscoveryPrefix>/<kind>/m17gateway_<Name>/<thing>/config, saying which of the gateway's topics
// it is on and how to read it there. Home Assistant then shows the gateway as a device with these
// sensors without being configured. Nothing else is published for it: the values are the
// availability, state and telemetry messages that are there anyway.
void CM17Gateway::writeDiscovery()
{
#if !defined(NO_MQTT)
	if (m_mqtt == nullptr || !m_conf.getMQTTDiscovery())
		return;

	const std::string name   = m_conf.getMQTTName();
	const std::string prefix = m_conf.getMQTTDiscoveryPrefix();

	// Home Assistant takes letters, digits, _ and - in these
	std::string node = "m17gateway_" + name;
	for (std::string::iterator it = node.begin(); it != node.end(); ++it) {
		if (!::isalnum((unsigned char)*it) && *it != '_' && *it != '-')
			*it = '_';
	}

	nlohmann::json device;
	device["identifiers"]  = nlohmann::json::array({node});
	device["name"]         = "M17Gateway " + name;
	device["model"]        = "M17Gateway";
	device["manufacturer"] = "M17 Project";
	device["sw_version"]   = VERSION;

	auto entity = [&](const char* kind, const char* id, const char* label, const std::string& topic, const std::string& value, nlohmann::json more) {
		more["name"]               = label;
		more["unique_id"]          = node + "_" + id;
		more["state_topic"]        = name + "/" + topic;
		more["value_template"]     = value;
		more["availability_topic"] = name + "/availability";
		more["device"]             = device;

		std::string config = prefix + "/" + kind + "/" + node + "/" + id + "/config";
		m_mqtt->publish(config.c_str(), more.dump(), true, MQTT_QOS::AT_LEAST_ONCE);
	};

	entity("binary_sensor", "linked", "Linked", "state/link", "{{ 'ON' if value_json.link.state == 'linked' else 'OFF' }}", {{"device_class", "connectivity"}});
	entity("sensor", "link_state", "Link state", "state/link", "{{ value_json.link.state }}", {{"icon", "mdi:link-variant"}});
	entity("sensor", "reflector", "Reflector", "state/link", "{{ (value_json.link.reflector | default('')) ~ ' ' ~ (value_json.link.module | default('')) }}", {{"icon", "mdi:radio-tower"}});

	// The telemetry, when there is any
	if (m_conf.getMQTTTelemetry() > 0U) {
		struct { const char* m_id; const char* m_label; bool m_seconds; } NUMBERS[] = {
			{"uptime",             "Uptime",                        true},
			{"link_uptime",        "Link uptime",                   true},
			{"link_attempts",      "Link attempts",                 false},
			{"link_refused",       "Links refused",                 false},
			{"link_lost",          "Links lost",                    false},
			{"rf_streams",         "Transmissions from the radio",  false},
			{"net_streams",        "Transmissions from the reflector", false},
			{"net_frames",         "Frames from the reflector",     false},
			{"net_frames_missing", "Frames missing from the reflector", false}
		};

		for (const auto& number : NUMBERS) {
			nlohmann::json more;
			more["entity_category"] = "diagnostic";
			if (number.m_seconds) {
				more["device_class"]        = "duration";
				more["unit_of_measurement"] = "s";
			} else {
				more["state_class"] = "total_increasing";
			}

			entity("sensor", number.m_id, number.m_label, "telemetry", std::string("{{ value_json.telemetry.") + number.m_id + " }}", more);
		}
	}
#endif
}

// A Reflector command held until the channel is clear, or none: it shows in the link state
void CM17Gateway::setHeld(const std::string& command)
{
	if (command == m_held)
		return;

	m_held = command;

	writeStateLink();
}

// MQTT messages arrive on the MQTT thread, so commands are queued for the main loop
void CM17Gateway::queueCommand(const unsigned char* command, unsigned int length, bool retained, bool request)
{
	MQTTCommand entry;
	entry.m_length   = length;
	entry.m_retained = retained;
	entry.m_request  = request;
	// One that is too long is refused by the main loop, which has no use for its text
	if (length <= (request ? REMOTE_REQUEST_MAX_LENGTH : REMOTE_COMMAND_MAX_LENGTH))
		entry.m_text.assign((const char*)command, length);

	std::lock_guard<std::mutex> lock(m_commandMutex);
	m_commands.push_back(entry);
}

bool CM17Gateway::nextCommand(MQTTCommand& command)
{
	std::lock_guard<std::mutex> lock(m_commandMutex);
	if (m_commands.empty())
		return false;

	command = m_commands.front();
	m_commands.pop_front();
	return true;
}

void CM17Gateway::onCommand(const unsigned char* command, unsigned int length, bool retained)
{
	// An empty message has no payload at all
	if (m_gateway != nullptr && (command != nullptr || length == 0U))
		m_gateway->queueCommand(command, length, retained, false);
}

void CM17Gateway::onRequest(const unsigned char* request, unsigned int length, bool retained)
{
	if (m_gateway != nullptr && (request != nullptr || length == 0U))
		m_gateway->queueCommand(request, length, retained, true);
}

std::string CM17Gateway::commandTopic() const
{
	std::string topic = m_conf.getMQTTCommandTopic();

	if (topic.empty() || !m_conf.getRemoteCommandsEnabled())
		return "";

	// One level under <Name>, and not one of the topics there already
	if (topic.find_first_of("/+# \t") != std::string::npos)
		return "";

	const char* TAKEN[] = {"command", "response", "json", "log", "availability", "telemetry", "state", "event"};
	for (const char* taken : TAKEN) {
		if (topic == taken)
			return "";
	}

	return topic;
}
