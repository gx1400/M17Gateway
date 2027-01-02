/*
 *   Copyright (C) 2022,2023,2025,2026 by Jonathan Naylor G4KLX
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

#if !defined(MQTTPUBLISHER_H)
#define	MQTTPUBLISHER_H

enum class MQTT_QOS : int {
	AT_MODE_ONCE  = 0,
	AT_LEAST_ONCE = 1,
	EXACTLY_ONCE  = 2
};

// Built with make MQTT=0 (NO_MQTT) there is no MQTT: the class is only declared, so that the
// pointer to the connection, which is then always null, still compiles
#if defined(NO_MQTT)

#include <string>

class CMQTTConnection {
public:
	bool publish(const char*, const char*, bool = false) { return false; }
	bool publish(const char*, const std::string&, bool = false) { return false; }
	bool publish(const char*, const std::string&, bool, MQTT_QOS) { return false; }
	bool publishOffline() { return false; }
	unsigned int connects() const { return 0U; }
	void close() {}
};

#else

#include <mosquitto.h>

#include <atomic>
#include <ctime>
#include <vector>
#include <string>

// Called, on the MQTT thread, with a message on a subscribed topic. retained is set on one the broker had
// kept and hands over at subscribing, which is at every connect, and not on one published meanwhile.
typedef void (*MQTT_CALLBACK)(const unsigned char* data, unsigned int length, bool retained);

class CMQTTConnection {
public:
	CMQTTConnection(const std::string& host, unsigned short port, const std::string& name, const bool authEnabled, const std::string& username, const std::string& password, const std::vector<std::pair<std::string, MQTT_CALLBACK>>& subs, unsigned int keepalive, MQTT_QOS qos = MQTT_QOS::EXACTLY_ONCE);
	~CMQTTConnection();

	bool open();

	bool publish(const char* topic, const char* text, bool retain = false);
	bool publish(const char* topic, const std::string& text, bool retain = false);
	bool publish(const char* topic, const unsigned char* data, unsigned int len, bool retain = false);
	// The same at a quality of service of its own, instead of the connection's
	bool publish(const char* topic, const std::string& text, bool retain, MQTT_QOS qos);
	bool publish(const char* topic, const unsigned char* data, unsigned int len, bool retain, MQTT_QOS qos);

	// Before open(). At every connect to the broker, online is published on the topic, retained. If the
	// connection is then lost without close(), as when the program dies, the broker publishes offline
	// there itself (the last will). So the topic says whether anything else retained can be believed.
	void setAvailability(const std::string& topic, const std::string& online, const std::string& offline);
	// Before open(). The connection is then made with TLS, and only to a broker whose certificate is for
	// the address connected to and was issued by an authority in the file, or, with no file, by one
	// the system trusts. Never without TLS instead: if it can't be set up, open() fails.
	void setTLS(const std::string& caFile);

	// Publishes offline, for an orderly stop, when the broker doesn't. close() does it if it wasn't done.
	bool publishOffline();

	// How many times the connection to the broker has been made. A broker that restarted has forgotten
	// what it retained, so when this changes, whatever is retained wants publishing again.
	unsigned int connects() const;

	void close();

private:
	std::string    m_host;
	unsigned short m_port;
	std::string    m_name;
	bool           m_authEnabled;
	std::string    m_username;
	std::string    m_password;
	std::vector<std::pair<std::string, MQTT_CALLBACK>> m_subs;
	unsigned int   m_keepalive;
	MQTT_QOS       m_qos;
	mosquitto*     m_mosq;
	bool           m_connected;
	std::string    m_availTopic;
	std::string    m_online;
	std::string    m_offline;
	bool           m_saidOffline;
	std::atomic<unsigned int> m_connects;
	bool           m_tls;
	std::string    m_caFile;
	std::string    m_lastError;
	time_t         m_lastErrorTime;

	static void onConnect(mosquitto* mosq, void* obj, int rc);
	static void onSubscribe(mosquitto* mosq, void* obj, int mid, int qosCount, const int* grantedQOS);
	static void onMessage(mosquitto* mosq, void* obj, const mosquitto_message* message);
	static void onDisconnect(mosquitto* mosq, void* obj, int rc);
	static void onLog(mosquitto* mosq, void* obj, int level, const char* text);
};

#endif

#endif

