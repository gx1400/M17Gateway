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

#include "M17Defines.h"
#include "M17LSF.h"

#include <cstring>

// A new LSF is all zeros (the voice announcements rely on this, #17)
TEST(lsf_new_is_zero)
{
	CM17LSF lsf;

	unsigned char data[M17_LSF_LENGTH_BYTES];
	::memset(data, 0xAAU, sizeof(data));
	lsf.getNetwork(data);

	for (unsigned int i = 0U; i < M17_LSF_LENGTH_BYTES; i++)
		CHECK_EQ((unsigned int)data[i], 0U);
}

TEST(lsf_addresses)
{
	CM17LSF lsf;
	lsf.setDest("M17-M17 C");
	lsf.setSource("N1ADJ");

	CHECK_EQ(lsf.getDest(), std::string("M17-M17 C"));
	CHECK_EQ(lsf.getSource(), std::string("N1ADJ"));

	// DST is bytes 0-5, SRC 6-11
	unsigned char data[M17_LSF_LENGTH_BYTES];
	lsf.getNetwork(data);
	CHECK(data[0U] != 0U || data[1U] != 0U || data[5U] != 0U);
	CHECK(data[6U] != 0U || data[11U] != 0U);
}

// TYPE (bytes 12 and 13): packet/stream, data type, encryption type and sub-type, CAN
TEST(lsf_type_fields_are_independent)
{
	CM17LSF lsf;
	lsf.setPacketStream(M17_STREAM_TYPE);
	lsf.setDataType(M17_DATA_TYPE_VOICE);
	lsf.setEncryptionType(M17_ENCRYPTION_TYPE_NONE);
	lsf.setEncryptionSubType(M17_ENCRYPTION_SUB_TYPE_CALLSIGNS);
	lsf.setCAN(13U);

	CHECK_EQ((unsigned int)lsf.getPacketStream(), (unsigned int)M17_STREAM_TYPE);
	CHECK_EQ((unsigned int)lsf.getDataType(), (unsigned int)M17_DATA_TYPE_VOICE);
	CHECK_EQ((unsigned int)lsf.getEncryptionType(), (unsigned int)M17_ENCRYPTION_TYPE_NONE);
	CHECK_EQ((unsigned int)lsf.getEncryptionSubType(), (unsigned int)M17_ENCRYPTION_SUB_TYPE_CALLSIGNS);
	CHECK_EQ((unsigned int)lsf.getCAN(), 13U);

	// Changing one field leaves the others alone
	lsf.setPacketStream(M17_PACKET_TYPE);
	CHECK_EQ((unsigned int)lsf.getPacketStream(), (unsigned int)M17_PACKET_TYPE);
	CHECK_EQ((unsigned int)lsf.getDataType(), (unsigned int)M17_DATA_TYPE_VOICE);
	CHECK_EQ((unsigned int)lsf.getCAN(), 13U);

	lsf.setCAN(0U);
	CHECK_EQ((unsigned int)lsf.getCAN(), 0U);
	CHECK_EQ((unsigned int)lsf.getDataType(), (unsigned int)M17_DATA_TYPE_VOICE);
	CHECK_EQ((unsigned int)lsf.getEncryptionSubType(), (unsigned int)M17_ENCRYPTION_SUB_TYPE_CALLSIGNS);
}

// The stream flag is bit 0 of byte 13 (the fix in #19)
TEST(lsf_packet_stream_is_bit_0)
{
	CM17LSF lsf;
	lsf.setPacketStream(M17_STREAM_TYPE);

	unsigned char data[M17_LSF_LENGTH_BYTES];
	lsf.getNetwork(data);
	CHECK_EQ((unsigned int)data[13U], 0x01U);
	CHECK_EQ((unsigned int)data[12U], 0x00U);
}

TEST(lsf_all_can_values)
{
	CM17LSF lsf;
	for (unsigned int can = 0U; can < 16U; can++) {
		lsf.setCAN((unsigned char)can);
		CHECK_EQ((unsigned int)lsf.getCAN(), can);
	}
}

TEST(lsf_meta_round_trip)
{
	CM17LSF lsf;

	unsigned char meta[M17_META_LENGTH_BYTES];
	for (unsigned int i = 0U; i < M17_META_LENGTH_BYTES; i++)
		meta[i] = (unsigned char)(i + 1U);
	lsf.setMeta(meta);

	unsigned char out[M17_META_LENGTH_BYTES];
	lsf.getMeta(out);
	CHECK(::memcmp(meta, out, M17_META_LENGTH_BYTES) == 0);

	// META is bytes 14-27
	unsigned char data[M17_LSF_LENGTH_BYTES];
	lsf.getNetwork(data);
	CHECK(::memcmp(data + 14U, meta, M17_META_LENGTH_BYTES) == 0);
}

TEST(lsf_network_round_trip)
{
	unsigned char in[M17_LSF_LENGTH_BYTES];
	for (unsigned int i = 0U; i < M17_LSF_LENGTH_BYTES; i++)
		in[i] = (unsigned char)(0x30U + i);

	CM17LSF lsf;
	lsf.setNetwork(in);

	unsigned char out[M17_LSF_LENGTH_BYTES];
	lsf.getNetwork(out);
	CHECK(::memcmp(in, out, M17_LSF_LENGTH_BYTES) == 0);
}
