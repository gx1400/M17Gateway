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

#include "M17Utils.h"

#include <cstdint>
#include <cstring>

static uint64_t encoded(const std::string& callsign)
{
	unsigned char e[6U];
	CM17Utils::encodeCallsign(callsign, e);

	uint64_t v = 0ULL;
	for (unsigned int i = 0U; i < 6U; i++)
		v = (v << 8) | e[i];

	return v;
}

static std::string roundTrip(const std::string& callsign)
{
	unsigned char e[6U];
	CM17Utils::encodeCallsign(callsign, e);
	return CM17Utils::decodeCallsign(e);
}

// The base-40 values of the two radio commands, as radios send them
TEST(callsign_encodes_echo_and_info)
{
	CHECK_EQ(encoded("ECHO"), 0x0000000ED87DULL);
	CHECK_EQ(encoded("INFO"), 0x0000000ECDB9ULL);
}

TEST(callsign_round_trips)
{
	CHECK_EQ(roundTrip("N1ADJ"), std::string("N1ADJ"));
	CHECK_EQ(roundTrip("NZ0P"), std::string("NZ0P"));
	CHECK_EQ(roundTrip("EA/N1ADJ"), std::string("EA/N1ADJ"));
	CHECK_EQ(roundTrip("M17-M17 C"), std::string("M17-M17 C"));
	CHECK_EQ(roundTrip("UNLINK"), std::string("UNLINK"));
}

// Trailing spaces encode as nothing, so they don't come back
TEST(callsign_trailing_spaces_are_dropped)
{
	CHECK_EQ(roundTrip("N1ADJ    "), std::string("N1ADJ"));
	CHECK_EQ(encoded("N1ADJ    "), encoded("N1ADJ"));
}

TEST(callsign_broadcast)
{
	CHECK_EQ(encoded("ALL      "), 0xFFFFFFFFFFFFULL);
	unsigned char e[6U];
	::memset(e, 0xFFU, 6U);
	CHECK_EQ(CM17Utils::decodeCallsign(e), std::string("ALL      "));
}

// A leading # is a separate range of values, above the ordinary callsigns
TEST(callsign_hash_prefix)
{
	CHECK(encoded("#ECHO") >= 262144000000000ULL);
	CHECK_EQ(roundTrip("#ECHO"), std::string("#ECHO"));
	CHECK_EQ(roundTrip("#ALL"), std::string("#ALL"));
}

TEST(callsign_invalid_values)
{
	unsigned char e[6U] = { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU };
	CHECK_EQ(CM17Utils::decodeCallsign(e), std::string("Invalid"));

	::memset(e, 0x00U, 6U);
	CHECK_EQ(CM17Utils::decodeCallsign(e), std::string(""));
}

// A character outside the M17 alphabet, lower case included, encodes as a space
TEST(callsign_unknown_characters_are_spaces)
{
	CHECK_EQ(encoded("N1A*J"), encoded("N1A J"));
	CHECK_EQ(encoded("n1adj"), encoded(" 1   "));
}

// Only the first nine characters count
TEST(callsign_longer_than_nine_is_cut)
{
	CHECK_EQ(encoded("ABCDEFGHIJK"), encoded("ABCDEFGHI"));
}

TEST(reflector_name_forms)
{
	CHECK_EQ(CM17Utils::reflectorName("M17-M17 C"), std::string("M17-M17 C"));
	CHECK_EQ(CM17Utils::reflectorName("M17-M17_C"), std::string("M17-M17 C"));
	CHECK_EQ(CM17Utils::reflectorName("URFSIN_C"), std::string("URFSIN  C"));
	CHECK_EQ(CM17Utils::reflectorName("URFSIN__C"), std::string("URFSIN  C"));
	CHECK_EQ(CM17Utils::reflectorName("URFSIN C"), std::string("URFSIN  C"));
	CHECK_EQ(CM17Utils::reflectorName("M17-M17 C  "), std::string("M17-M17 C"));
}

TEST(reflector_name_empty_is_nine_spaces)
{
	CHECK_EQ(CM17Utils::reflectorName(""), std::string(9U, ' '));
	CHECK_EQ(CM17Utils::reflectorName("   "), std::string(9U, ' '));
}

// M17 CRC-16: polynomial 0x5935, initial value 0xFFFF; the M17 specification's test vectors
TEST(crc16_spec_vectors)
{
	CHECK_EQ(CM17Utils::createCRC16((const unsigned char*)"", 0U), (uint16_t)0xFFFFU);
	CHECK_EQ(CM17Utils::createCRC16((const unsigned char*)"A", 1U), (uint16_t)0x206EU);
	CHECK_EQ(CM17Utils::createCRC16((const unsigned char*)"123456789", 9U), (uint16_t)0x772BU);

	unsigned char all[256U];
	for (unsigned int i = 0U; i < 256U; i++)
		all[i] = (unsigned char)i;
	CHECK_EQ(CM17Utils::createCRC16(all, 256U), (uint16_t)0x1C31U);
}

TEST(crc16_add_appends_big_endian)
{
	unsigned char data[11U] = { '1', '2', '3', '4', '5', '6', '7', '8', '9', 0x00U, 0x00U };
	CM17Utils::addCRC16(data, 9U);
	CHECK_EQ((unsigned int)data[9U], 0x77U);
	CHECK_EQ((unsigned int)data[10U], 0x2BU);

	// The CRC over the data and its CRC is zero
	CHECK_EQ(CM17Utils::createCRC16(data, 11U), (uint16_t)0x0000U);
}
