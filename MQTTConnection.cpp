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

#include "MQTTConnection.h"
#include "Thread.h"

// Built with make MQTT=0 there is no MQTT, and no need for libmosquitto
#if !defined(NO_MQTT)

#include <cassert>
#include <cstdio>
#include <cstring>

#if defined(_WIN32) || defined(_WIN64)
#include <process.h>
#else
#include <unistd.h>
#endif

CMQTTConnection::CMQTTConnection(const std::string& host, unsigned short port, const std::string& name, const bool authEnabled, const std::string& username, const std::string& password, const std::vector<std::pair<std::string, MQTT_CALLBACK>>& subs, unsigned int keepalive, MQTT_QOS qos) :
m_host(host),
m_port(port),
m_name(name),
m_authEnabled(authEnabled),
m_username(username),
m_password(password),
m_subs(subs),
m_keepalive(keepalive),
m_qos(qos),
m_mosq(nullptr),
m_connected(false),
m_availTopic(),
m_online(),
m_offline(),
m_saidOffline(false),
m_connects(0U),
m_tls(false),
m_caFile(),
m_lastError(),
m_lastErrorTime(0)
{
	assert(!host.empty());
	assert(port > 0U);
	assert(!name.empty());
	assert(keepalive >= 5U);

	::mosquitto_lib_init();
}

CMQTTConnection::~CMQTTConnection()
{
	::mosquitto_lib_cleanup();
}

bool CMQTTConnection::open()
{
	char name[50U];
#if defined(_WIN32) || defined(_WIN64)
	::sprintf(name, "M17Gateway.%u", (unsigned)::_getpid());
#else
	::sprintf(name, "M17Gateway.%u", (unsigned)::getpid());
#endif

	::fprintf(stdout, "M17Gateway (%s) connecting to MQTT as %s\n", m_name.c_str(), name);

	m_mosq = ::mosquitto_new(name, true, this);
	if (m_mosq == nullptr){
		::fprintf(stderr, "MQTT Error newing: Out of memory.\n");
		return false;
	}

	if (m_authEnabled)
		::mosquitto_username_pw_set(m_mosq, m_username.c_str(), m_password.c_str());

	if (m_tls) {
		int rc;
		if (!m_caFile.empty()) {
			// The library only says its arguments are wrong
			FILE* fp = ::fopen(m_caFile.c_str(), "rb");
			if (fp == nullptr) {
				::fprintf(stderr, "MQTT Error setting up TLS: the CA file %s can't be read\n", m_caFile.c_str());
				::mosquitto_destroy(m_mosq);
				m_mosq = nullptr;
				return false;
			}
			::fclose(fp);

			rc = ::mosquitto_tls_set(m_mosq, m_caFile.c_str(), nullptr, nullptr, nullptr, nullptr);
		} else {
#if LIBMOSQUITTO_VERSION_NUMBER >= 2000000
			rc = ::mosquitto_int_option(m_mosq, MOSQ_OPT_TLS_USE_OS_CERTS, 1);
#else
			rc = ::mosquitto_tls_set(m_mosq, nullptr, "/etc/ssl/certs", nullptr, nullptr, nullptr);
#endif
		}

		// Not without TLS instead, that isn't what was asked for
		if (rc != MOSQ_ERR_SUCCESS) {
			::fprintf(stderr, "MQTT Error setting up TLS%s%s: %s\n", m_caFile.empty() ? "" : " with CA file ", m_caFile.c_str(), ::mosquitto_strerror(rc));
			::mosquitto_destroy(m_mosq);
			m_mosq = nullptr;
			return false;
		}

		// Why a connection with TLS fails, a certificate that doesn't check for one, is only in the library's log
		::mosquitto_log_callback_set(m_mosq, onLog);
	}

	if (!m_availTopic.empty()) {
		int rc = ::mosquitto_will_set(m_mosq, m_availTopic.c_str(), (int)m_offline.size(), m_offline.c_str(), static_cast<int>(MQTT_QOS::AT_LEAST_ONCE), true);
		if (rc != MOSQ_ERR_SUCCESS)
			::fprintf(stderr, "MQTT Error setting the last will: %s\n", ::mosquitto_strerror(rc));
	}

	::mosquitto_connect_callback_set(m_mosq, onConnect);
	::mosquitto_subscribe_callback_set(m_mosq, onSubscribe);
	::mosquitto_message_callback_set(m_mosq, onMessage);
	::mosquitto_disconnect_callback_set(m_mosq, onDisconnect);

// Use asynchronous connection to prevent the gateway from blocking if the broker is down
	int rc = ::mosquitto_connect_async(m_mosq, m_host.c_str(), m_port, m_keepalive);
	if (rc != MOSQ_ERR_SUCCESS) {
		// Do not destroy m_mosq and do not return false.
		// Mosquitto will try to reconnect in the background. Just warn the user.
		::fprintf(stderr, "MQTT Warning: Unable to connect immediately (will keep trying): %s\n", ::mosquitto_strerror(rc));
	}
	rc = ::mosquitto_loop_start(m_mosq);
	if (rc != MOSQ_ERR_SUCCESS) {
		::mosquitto_disconnect(m_mosq);
		::mosquitto_destroy(m_mosq);
		m_mosq = nullptr;
		::fprintf(stderr, "MQTT Error loop starting: %s\n", ::mosquitto_strerror(rc));
		return false;
	}

	return true;
}

bool CMQTTConnection::publish(const char* topic, const char* text, bool retain)
{
	assert(topic != nullptr);
	assert(text != nullptr);

	return publish(topic, (unsigned char*)text, (unsigned int)::strlen(text), retain);
}

bool CMQTTConnection::publish(const char* topic, const std::string& text, bool retain)
{
	assert(topic != nullptr);

	return publish(topic, (unsigned char*)text.c_str(), (unsigned int)text.size(), retain);
}

bool CMQTTConnection::publish(const char* topic, const unsigned char* data, unsigned int len, bool retain)
{
	return publish(topic, data, len, retain, m_qos);
}

bool CMQTTConnection::publish(const char* topic, const std::string& text, bool retain, MQTT_QOS qos)
{
	assert(topic != nullptr);

	return publish(topic, (unsigned char*)text.c_str(), (unsigned int)text.size(), retain, qos);
}

bool CMQTTConnection::publish(const char* topic, const unsigned char* data, unsigned int len, bool retain, MQTT_QOS qos)
{
	assert(topic != nullptr);
	assert(data != nullptr);

	if (!m_connected)
		return false;

	if (::strchr(topic, '/') == nullptr) {
		char topicEx[100U];
		::sprintf(topicEx, "%s/%s", m_name.c_str(), topic);

		int rc = ::mosquitto_publish(m_mosq, nullptr, topicEx, len, data, static_cast<int>(qos), retain);
		if (rc != MOSQ_ERR_SUCCESS) {
			::fprintf(stderr, "MQTT Error publishing: %s\n", ::mosquitto_strerror(rc));
			return false;
		}
	} else {
		int rc = ::mosquitto_publish(m_mosq, nullptr, topic, len, data, static_cast<int>(qos), retain);
		if (rc != MOSQ_ERR_SUCCESS) {
			::fprintf(stderr, "MQTT Error publishing: %s\n", ::mosquitto_strerror(rc));
			return false;
		}
	}

	return true;
}

void CMQTTConnection::setAvailability(const std::string& topic, const std::string& online, const std::string& offline)
{
	assert(!topic.empty());

	// As publish(): a topic without a / goes under the name
	m_availTopic = (topic.find_first_of('/') == std::string::npos) ? m_name + "/" + topic : topic;
	m_online     = online;
	m_offline    = offline;
}

bool CMQTTConnection::publishOffline()
{
	if (m_availTopic.empty() || !m_connected)
		return false;

	m_saidOffline = true;

	return publish(m_availTopic.c_str(), m_offline, true, MQTT_QOS::AT_LEAST_ONCE);
}

void CMQTTConnection::setTLS(const std::string& caFile)
{
	m_tls    = true;
	m_caFile = caFile;
}

unsigned int CMQTTConnection::connects() const
{
	return m_connects;
}

void CMQTTConnection::close()
{
	if (m_mosq != nullptr) {
		// A disconnect in good order doesn't make the broker publish the last will, so say offline here
		// if the caller hasn't, and give the MQTT thread a moment to send it
		if (!m_saidOffline && publishOffline())
			CThread::sleep(250U);

		::mosquitto_disconnect(m_mosq);
		::mosquitto_loop_stop(m_mosq, true);
		::mosquitto_destroy(m_mosq);
		m_mosq = nullptr;
	}
}

void CMQTTConnection::onConnect(mosquitto* mosq, void* obj, int rc)
{
	assert(mosq != nullptr);
	assert(obj != nullptr);

	::fprintf(stdout, "MQTT: on_connect: %s\n", ::mosquitto_connack_string(rc));
	if (rc != 0) {
		::mosquitto_disconnect(mosq);
		return;
	}

	CMQTTConnection* p = static_cast<CMQTTConnection*>(obj);
	p->m_connected = true;

	if (!p->m_availTopic.empty()) {
		p->m_saidOffline = false;
		p->publish(p->m_availTopic.c_str(), p->m_online, true, MQTT_QOS::AT_LEAST_ONCE);
	}

	p->m_connects++;

	for (std::vector<std::pair<std::string, MQTT_CALLBACK>>::const_iterator it = p->m_subs.cbegin(); it != p->m_subs.cend(); ++it) {
		std::string topic = (*it).first;

		if (topic.find_first_of('/') == std::string::npos) {
			char topicEx[100U];
			::sprintf(topicEx, "%s/%s", p->m_name.c_str(), topic.c_str());

			rc = ::mosquitto_subscribe(mosq, nullptr, topicEx, static_cast<int>(p->m_qos));
			if (rc != MOSQ_ERR_SUCCESS) {
				::fprintf(stderr, "MQTT: error subscribing to %s - %s\n", topicEx, ::mosquitto_strerror(rc));
				::mosquitto_disconnect(mosq);
			}
		} else {
			rc = ::mosquitto_subscribe(mosq, nullptr, topic.c_str(), static_cast<int>(p->m_qos));
			if (rc != MOSQ_ERR_SUCCESS) {
				::fprintf(stderr, "MQTT: error subscribing to %s - %s\n", topic.c_str(), ::mosquitto_strerror(rc));
				::mosquitto_disconnect(mosq);
			}
		}
	}
}

void CMQTTConnection::onSubscribe(mosquitto* mosq, void* obj, int mid, int qosCount, const int* grantedQOS)
{
	assert(mosq != nullptr);
	assert(obj != nullptr);
	assert(grantedQOS != nullptr);

	for (int i = 0; i < qosCount; i++)
		::fprintf(stdout, "MQTT: on_subscribe: %d:%d\n", i, grantedQOS[i]);
}

void CMQTTConnection::onMessage(mosquitto* mosq, void* obj, const mosquitto_message* message)
{
	assert(mosq != nullptr);
	assert(obj != nullptr);
	assert(message != nullptr);

	CMQTTConnection* p = static_cast<CMQTTConnection*>(obj);

	for (std::vector<std::pair<std::string, MQTT_CALLBACK>>::const_iterator it = p->m_subs.cbegin(); it != p->m_subs.cend(); ++it) {
		std::string topic = (*it).first;

		char topicEx[100U];
		::sprintf(topicEx, "%s/%s", p->m_name.c_str(), topic.c_str());

		if (::strcmp(topicEx, message->topic) == 0) {
			(*it).second((unsigned char*)message->payload, message->payloadlen, message->retain);
			break;
		}
	}
}

// The library's errors, each once, and again after a minute if it goes on: the connection is tried
// again every second or so
void CMQTTConnection::onLog(mosquitto* mosq, void* obj, int level, const char* text)
{
	assert(obj != nullptr);

	if (text == nullptr || (level & (MOSQ_LOG_ERR | MOSQ_LOG_WARNING)) == 0)
		return;

	CMQTTConnection* p = static_cast<CMQTTConnection*>(obj);

	time_t now;
	::time(&now);

	if (p->m_lastError == text && (now - p->m_lastErrorTime) < 60)
		return;

	p->m_lastError     = text;
	p->m_lastErrorTime = now;

	::fprintf(stderr, "MQTT: %s\n", text);
}

void CMQTTConnection::onDisconnect(mosquitto* mosq, void* obj, int rc)
{
	assert(mosq != nullptr);
	assert(obj != nullptr);

	::fprintf(stdout, "MQTT: on_disconnect: %s\n", ::mosquitto_reason_string(rc));

	CMQTTConnection* p = static_cast<CMQTTConnection*>(obj);
	p->m_connected = false;
}

#endif
