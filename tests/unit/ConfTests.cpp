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

#include "Test.h"
#include "TempFile.h"

#include "Conf.h"

#if !defined(SOURCE_DIR)
#define	SOURCE_DIR ".."
#endif

// The sample configuration shipped with the gateway reads as it says
TEST(conf_sample_ini)
{
	CConf conf(SOURCE_DIR "/M17Gateway.ini");
	CHECK(conf.read());

	CHECK_EQ(conf.getCallsign(), std::string("G4KLX"));
	CHECK_EQ(conf.getSuffix(), std::string("R"));
	CHECK_EQ(conf.getRptAddress(), std::string("127.0.0.1"));
	CHECK_EQ(conf.getRptPort(), (unsigned short)17011U);
	CHECK_EQ(conf.getMyPort(), (unsigned short)17010U);
	CHECK(!conf.getDebug());
	CHECK(!conf.getDaemon());
	CHECK(conf.getRFDrop().empty());

	CHECK_EQ(conf.getRxFrequency(), 430475000U);
	CHECK_EQ(conf.getTxFrequency(), 439475000U);

	CHECK_EQ(conf.getLogDisplayLevel(), 1U);
	CHECK_EQ(conf.getLogFileLevel(), 1U);
	CHECK_EQ(conf.getLogFileRoot(), std::string("M17Gateway"));

	CHECK(!conf.getAPRSEnabled());
	CHECK(!conf.getGPSDEnabled());

	// The sample file has MQTT on, as it was before [MQTT] Enable
	CHECK(conf.getMQTTEnabled());

	CHECK(conf.getVoiceEnabled());
	CHECK_EQ(conf.getVoiceLanguage(), std::string("en_GB"));
	CHECK_EQ(conf.getVoiceDirectory(), std::string("./Audio"));

	CHECK_EQ(conf.getNetworkPort(), (unsigned short)17000U);
	CHECK_EQ(conf.getNetworkHosts1(), std::string("./M17Hosts.txt"));
	CHECK_EQ(conf.getNetworkHosts2(), std::string("./private/M17Hosts.txt"));
	CHECK_EQ(conf.getNetworkReloadTime(), 60U);
	CHECK_EQ(conf.getNetworkStartup(), std::string(""));
	CHECK(conf.getNetworkRevert());
	CHECK_EQ(conf.getNetworkHangTime(), 240U);

	CHECK(!conf.getRemoteCommandsEnabled());
	CHECK_EQ(conf.getRemoteCommandsPort(), (unsigned short)6076U);
}

// Keys a file leaves out keep these defaults
TEST(conf_defaults)
{
	CTempFile ini("[General]\nCallsign=N1ADJ\n");
	CConf conf(ini.path());
	CHECK(conf.read());

	CHECK_EQ(conf.getSuffix(), std::string("M"));
	CHECK_EQ(conf.getRptPort(), (unsigned short)0U);
	CHECK_EQ(conf.getNetworkHangTime(), 60U);
	CHECK_EQ(conf.getNetworkReloadTime(), 0U);
	CHECK(!conf.getNetworkRevert());
	CHECK(conf.getVoiceEnabled());
	CHECK_EQ(conf.getVoiceLanguage(), std::string("en_GB"));
	CHECK(!conf.getRemoteCommandsEnabled());
	CHECK_EQ(conf.getRemoteCommandsPort(), (unsigned short)6076U);
	CHECK(!conf.getMQTTEnabled());
	CHECK_EQ(conf.getAPRSAddress(), std::string("127.0.0.1"));
	CHECK_EQ(conf.getAPRSPort(), 8673U);
	CHECK_EQ(conf.getMQTTAddress(), std::string("127.0.0.1"));
	CHECK_EQ(conf.getMQTTPort(), (unsigned short)1883U);
	CHECK_EQ(conf.getMQTTKeepalive(), 60U);
	CHECK(!conf.getMQTTAuthEnabled());
	CHECK_EQ(conf.getMQTTName(), std::string("m17-gateway"));
	CHECK(!conf.getMQTTRetainedCommands());
	CHECK_EQ(conf.getMQTTTelemetry(), 60U);
	CHECK(!conf.getMQTTStreamEvents());
	CHECK(!conf.getMQTTTLSEnabled());
	CHECK_EQ(conf.getMQTTCAFile(), std::string(""));
	CHECK_EQ(conf.getMQTTCommandTopic(), std::string(""));
	CHECK(!conf.getMQTTDiscovery());
	CHECK_EQ(conf.getMQTTDiscoveryPrefix(), std::string("homeassistant"));
	CHECK_EQ(conf.getGPSDPort(), std::string("2947"));
}

// MQTT is on when the file has an [MQTT] section, as every file written for MQTT before [MQTT] Enable
// has, and off when it has none, as every file from before MQTT has. Enable overrides both ways.
TEST(conf_mqtt_enable)
{
	CTempFile none("[General]\nCallsign=N1ADJ\n");
	CConf conf1(none.path());
	CHECK(conf1.read());
	CHECK(!conf1.getMQTTEnabled());

	CTempFile section("[General]\nCallsign=N1ADJ\n\n[MQTT]\nAddress=192.0.2.1\nPort=1884\n");
	CConf conf2(section.path());
	CHECK(conf2.read());
	CHECK(conf2.getMQTTEnabled());
	CHECK_EQ(conf2.getMQTTAddress(), std::string("192.0.2.1"));

	CTempFile empty("[General]\nCallsign=N1ADJ\n\n[MQTT]\n");
	CConf conf3(empty.path());
	CHECK(conf3.read());
	CHECK(conf3.getMQTTEnabled());

	CTempFile off("[General]\nCallsign=N1ADJ\n\n[MQTT]\nEnable=0\nAddress=192.0.2.1\n");
	CConf conf4(off.path());
	CHECK(conf4.read());
	CHECK(!conf4.getMQTTEnabled());

	CTempFile on("[General]\nCallsign=N1ADJ\n\n[MQTT]\nEnable=1\n");
	CConf conf5(on.path());
	CHECK(conf5.read());
	CHECK(conf5.getMQTTEnabled());
}

// Retained commands over MQTT are ignored unless asked for, also with the sample file
TEST(conf_mqtt_retained_commands)
{
	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK(!sample.getMQTTRetainedCommands());

	CTempFile on("[General]\nCallsign=N1ADJ\n\n[MQTT]\nRetainedCommands=1\n");
	CConf conf(on.path());
	CHECK(conf.read());
	CHECK(conf.getMQTTRetainedCommands());
}

// Telemetry is every minute unless told otherwise, 0 is off
TEST(conf_mqtt_telemetry)
{
	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK_EQ(sample.getMQTTTelemetry(), 60U);

	CTempFile off("[General]\nCallsign=N1ADJ\n\n[MQTT]\nTelemetry=0\n");
	CConf conf1(off.path());
	CHECK(conf1.read());
	CHECK_EQ(conf1.getMQTTTelemetry(), 0U);

	CTempFile ten("[General]\nCallsign=N1ADJ\n\n[MQTT]\nTelemetry=10\n");
	CConf conf2(ten.path());
	CHECK(conf2.read());
	CHECK_EQ(conf2.getMQTTTelemetry(), 10U);
}

// A message for each stream from the reflector only when asked for, also with the sample file
TEST(conf_mqtt_stream_events)
{
	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK(!sample.getMQTTStreamEvents());

	CTempFile on("[General]\nCallsign=N1ADJ\n\n[MQTT]\nStreamEvents=1\n");
	CConf conf(on.path());
	CHECK(conf.read());
	CHECK(conf.getMQTTStreamEvents());
}

// TLS to the broker only when asked for, also with the sample file
TEST(conf_mqtt_tls)
{
	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK(!sample.getMQTTTLSEnabled());
	CHECK_EQ(sample.getMQTTCAFile(), std::string(""));

	CTempFile on("[General]\nCallsign=N1ADJ\n\n[MQTT]\nTLS=1\nCAFile=/etc/ssl/ca.pem\n");
	CConf conf(on.path());
	CHECK(conf.read());
	CHECK(conf.getMQTTTLSEnabled());
	CHECK_EQ(conf.getMQTTCAFile(), std::string("/etc/ssl/ca.pem"));
}

// No answering command topic unless one is named, also with the sample file
TEST(conf_mqtt_command_topic)
{
	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK_EQ(sample.getMQTTCommandTopic(), std::string(""));

	CTempFile on("[General]\nCallsign=N1ADJ\n\n[MQTT]\nCommandTopic=request\n");
	CConf conf(on.path());
	CHECK(conf.read());
	CHECK_EQ(conf.getMQTTCommandTopic(), std::string("request"));
}

// Nothing for Home Assistant unless asked for, also with the sample file
TEST(conf_mqtt_discovery)
{
	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK(!sample.getMQTTDiscovery());
	CHECK_EQ(sample.getMQTTDiscoveryPrefix(), std::string("homeassistant"));

	CTempFile on("[General]\nCallsign=N1ADJ\n\n[MQTT]\nDiscovery=1\nDiscoveryPrefix=ha\n");
	CConf conf(on.path());
	CHECK(conf.read());
	CHECK(conf.getMQTTDiscovery());
	CHECK_EQ(conf.getMQTTDiscoveryPrefix(), std::string("ha"));
}

// The Text command is off unless asked for, and always has a limit on how often
TEST(conf_remote_commands_text)
{
	CTempFile none("[General]\nCallsign=N1ADJ\n");
	CConf conf1(none.path());
	CHECK(conf1.read());
	CHECK(!conf1.getRemoteCommandsText());
	CHECK_EQ(conf1.getRemoteCommandsTextInterval(), 30U);
	CHECK_EQ(conf1.getRemoteCommandsTextCAN(), 0U);

	CTempFile set("[Remote Commands]\nText=1\nTextInterval=120\nTextCAN=7\n");
	CConf conf2(set.path());
	CHECK(conf2.read());
	CHECK(conf2.getRemoteCommandsText());
	CHECK_EQ(conf2.getRemoteCommandsTextInterval(), 120U);
	CHECK_EQ(conf2.getRemoteCommandsTextCAN(), 7U);

	CTempFile low("[Remote Commands]\nText=1\nTextInterval=0\nTextCAN=16\n");
	CConf conf3(low.path());
	CHECK(conf3.read());
	CHECK_EQ(conf3.getRemoteCommandsTextInterval(), 5U);
	CHECK_EQ(conf3.getRemoteCommandsTextCAN(), 0U);
}

// Without MQTT, APRS goes to this address and port over UDP
TEST(conf_aprs_address)
{
	CTempFile ini("[General]\nCallsign=N1ADJ\n\n[APRS]\nEnable=1\nAddress=192.0.2.7\nPort=8674\n");
	CConf conf(ini.path());
	CHECK(conf.read());
	CHECK(conf.getAPRSEnabled());
	CHECK_EQ(conf.getAPRSAddress(), std::string("192.0.2.7"));
	CHECK_EQ(conf.getAPRSPort(), 8674U);
}

// RelinkAfterDisc is off unless set, including in the sample file
TEST(conf_relink_after_disc)
{
	CTempFile none("[Network]\nHangTime=240\n");
	CConf confNone(none.path());
	CHECK(confNone.read());
	CHECK_EQ(confNone.getNetworkRelinkAfterDisc(), 0U);

	CTempFile set("[Network]\nRelinkAfterDisc=30\n");
	CConf conf(set.path());
	CHECK(conf.read());
	CHECK_EQ(conf.getNetworkRelinkAfterDisc(), 30U);

	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK_EQ(sample.getNetworkRelinkAfterDisc(), 0U);
}

// The listen addresses are empty unless set: every interface, as before they could be set
TEST(conf_listen_addresses)
{
	CTempFile none("[General]\nLocalPort=17010\n[Remote Commands]\nEnable=1\n");
	CConf confNone(none.path());
	CHECK(confNone.read());
	CHECK_EQ(confNone.getMyAddress(), std::string(""));
	CHECK_EQ(confNone.getRemoteCommandsAddress(), std::string(""));

	CTempFile set("[General]\nLocalAddress=127.0.0.1\n[Remote Commands]\nAddress=::1\n");
	CConf conf(set.path());
	CHECK(conf.read());
	CHECK_EQ(conf.getMyAddress(), std::string("127.0.0.1"));
	CHECK_EQ(conf.getRemoteCommandsAddress(), std::string("::1"));

	// The sample file leaves both unset
	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK_EQ(sample.getMyAddress(), std::string(""));
	CHECK_EQ(sample.getRemoteCommandsAddress(), std::string(""));
}

TEST(conf_prefixed_commands)
{
	CTempFile none("[General]\nCallsign=N1ADJ\n");
	CConf confNone(none.path());
	CHECK(confNone.read());
	CHECK(!confNone.getPrefixedCommands());

	CTempFile set("[General]\nPrefixedCommands=1\n");
	CConf conf(set.path());
	CHECK(conf.read());
	CHECK(conf.getPrefixedCommands());

	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK(!sample.getPrefixedCommands());
}

TEST(conf_info_text)
{
	CTempFile none("[General]\nCallsign=N1ADJ\n");
	CConf confNone(none.path());
	CHECK(confNone.read());
	CHECK(!confNone.getInfoText());

	CTempFile set("[General]\nInfoText=1\n");
	CConf conf(set.path());
	CHECK(conf.read());
	CHECK(conf.getInfoText());

	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK(!sample.getInfoText());
}

TEST(conf_remote_wait_for_clear)
{
	CTempFile none("[Remote Commands]\nEnable=1\n");
	CConf confNone(none.path());
	CHECK(confNone.read());
	CHECK(!confNone.getRemoteCommandsWaitForClear());

	CTempFile set("[Remote Commands]\nWaitForClear=1\n");
	CConf conf(set.path());
	CHECK(conf.read());
	CHECK(conf.getRemoteCommandsWaitForClear());

	CConf sample(SOURCE_DIR "/M17Gateway.ini");
	CHECK(sample.read());
	CHECK(!sample.getRemoteCommandsWaitForClear());
	CHECK(!sample.getRemoteCommandsText());
}

TEST(conf_missing_file)
{
	CConf conf("/nonexistent/M17Gateway.ini");
	CHECK(!conf.read());
}

// The callsign and suffix are upper-cased
TEST(conf_callsign_upper_case)
{
	CTempFile ini("[General]\nCallsign=n1adj\nSuffix=h\n");
	CConf conf(ini.path());
	CHECK(conf.read());

	CHECK_EQ(conf.getCallsign(), std::string("N1ADJ"));
	CHECK_EQ(conf.getSuffix(), std::string("H"));
}

// The startup reflector is stored in the nine-character form, whichever way it is written
TEST(conf_startup_reflector_forms)
{
	CTempFile a("[Network]\nStartup=M17-M17_C\n");
	CConf confA(a.path());
	CHECK(confA.read());
	CHECK_EQ(confA.getNetworkStartup(), std::string("M17-M17 C"));

	CTempFile b("[Network]\nStartup=URFSIN_C\n");
	CConf confB(b.path());
	CHECK(confB.read());
	CHECK_EQ(confB.getNetworkStartup(), std::string("URFSIN  C"));
}

// RFDrop is a comma separated, upper-cased list with spaces trimmed
TEST(conf_rf_drop_list)
{
	CTempFile ini("[General]\nRFDrop=parrot, Ctrl ,,XYZ\n");
	CConf conf(ini.path());
	CHECK(conf.read());

	std::vector<std::string> drop = conf.getRFDrop();
	CHECK_EQ(drop.size(), (size_t)3U);
	if (drop.size() == 3U) {
		CHECK_EQ(drop[0U], std::string("PARROT"));
		CHECK_EQ(drop[1U], std::string("CTRL"));
		CHECK_EQ(drop[2U], std::string("XYZ"));
	}
}

// An unquoted # starts a comment, so a # destination in RFDrop needs the value in quotes
TEST(conf_rf_drop_hash_needs_quotes)
{
	CTempFile plain("[General]\nRFDrop=PARROT,#CTRL\n");
	CConf confPlain(plain.path());
	CHECK(confPlain.read());
	CHECK_EQ(confPlain.getRFDrop().size(), (size_t)1U);

	CTempFile quoted("[General]\nRFDrop=\"parrot, #Ctrl ,,XYZ\"\n");
	CConf conf(quoted.path());
	CHECK(conf.read());

	std::vector<std::string> drop = conf.getRFDrop();
	CHECK_EQ(drop.size(), (size_t)3U);
	if (drop.size() == 3U) {
		CHECK_EQ(drop[0U], std::string("PARROT"));
		CHECK_EQ(drop[1U], std::string("#CTRL"));
		CHECK_EQ(drop[2U], std::string("XYZ"));
	}
}

// An unquoted value ends at a #, and trailing blanks are removed; a quoted value is kept whole
TEST(conf_comments_and_quotes)
{
	CTempFile ini("[Info]\nName=Nowhere   # a comment\nDescription=\"Multi # Mode\"\n");
	CConf conf(ini.path());
	CHECK(conf.read());

	CHECK_EQ(conf.getName(), std::string("Nowhere"));
	CHECK_EQ(conf.getDescription(), std::string("Multi # Mode"));
}

// Keys in an unknown section are ignored, not applied to the previous section
TEST(conf_unknown_section_is_ignored)
{
	CTempFile ini("[General]\nCallsign=N1ADJ\n[Something Else]\nCallsign=G4KLX\n");
	CConf conf(ini.path());
	CHECK(conf.read());

	CHECK_EQ(conf.getCallsign(), std::string("N1ADJ"));
}

// 1 is true; anything else, "true" included, is false (how every boolean key reads today)
TEST(conf_booleans_are_one_or_zero)
{
	CTempFile ini("[Remote Commands]\nEnable=true\n[Network]\nRevert=1\n");
	CConf conf(ini.path());
	CHECK(conf.read());

	CHECK(!conf.getRemoteCommandsEnabled());
	CHECK(conf.getNetworkRevert());
}
