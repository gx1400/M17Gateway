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

#include "Reflectors.h"

static unsigned short portOf(const CM17Reflector* refl)
{
	const sockaddr_in* in = (const sockaddr_in*)&refl->m_addr;
	return ntohs(in->sin_port);
}

TEST(reflectors_load_and_find)
{
	CTempFile hosts("# M17Hosts.txt\nM17-M17 127.0.0.1 17000\nM17-SEC\t127.0.0.1\t17001\n");
	CReflectors reflectors(hosts.path(), "", 0U);

	CHECK(reflectors.load());

	CM17Reflector* refl = reflectors.find("M17-M17");
	CHECK(refl != nullptr);
	if (refl != nullptr) {
		CHECK_EQ(refl->m_name, std::string("M17-M17"));
		CHECK_EQ(portOf(refl), (unsigned short)17000U);
	}

	refl = reflectors.find("M17-SEC");
	CHECK(refl != nullptr);
	if (refl != nullptr)
		CHECK_EQ(portOf(refl), (unsigned short)17001U);

	CHECK(reflectors.find("M17-XXX") == nullptr);
}

// find() compares the first seven characters, so a name with its module finds the reflector
// For the telemetry: how many were read, and how long ago
TEST(reflectors_count_and_age)
{
	CTempFile hosts("M17-M17 127.0.0.1 17000\nM17-TWO 127.0.0.1 17001\n");
	CTempFile none("");
	CReflectors reflectors(hosts.path(), none.path(), 0U);
	CHECK_EQ(reflectors.count(), 0U);
	CHECK_EQ(reflectors.age(), 0U);
	CHECK(reflectors.load());
	CHECK_EQ(reflectors.count(), 2U);
	CHECK(reflectors.age() < 5U);
}

TEST(reflectors_find_ignores_the_module)
{
	CTempFile hosts("M17-M17 127.0.0.1 17000\n");
	CReflectors reflectors(hosts.path(), "", 0U);
	reflectors.load();

	CHECK(reflectors.find("M17-M17 C") != nullptr);
	CHECK(reflectors.find("M17-M17 Z") != nullptr);
}

// Short names are padded to seven characters
TEST(reflectors_short_names_are_padded)
{
	CTempFile hosts("URFSIN 127.0.0.1 17000\n");
	CReflectors reflectors(hosts.path(), "", 0U);
	reflectors.load();

	CM17Reflector* refl = reflectors.find("URFSIN  C");
	CHECK(refl != nullptr);
	if (refl != nullptr)
		CHECK_EQ(refl->m_name, std::string("URFSIN "));
}

// Comment lines and lines without three fields are skipped
TEST(reflectors_skip_comments_and_short_lines)
{
	CTempFile hosts("#M17-OLD 127.0.0.1 17000\nM17-BAD 127.0.0.1\n\nM17-M17 127.0.0.1 17000\n");
	CReflectors reflectors(hosts.path(), "", 0U);
	CHECK(reflectors.load());

	CHECK(reflectors.find("M17-OLD") == nullptr);
	CHECK(reflectors.find("M17-BAD") == nullptr);
	CHECK(reflectors.find("M17-M17") != nullptr);
}

// The second file adds reflectors, but a name already in the first file keeps the first file's entry
TEST(reflectors_first_file_wins)
{
	CTempFile hosts1("M17-M17 127.0.0.1 17000\n");
	CTempFile hosts2("M17-M17 127.0.0.1 17999\nM17-PRV 127.0.0.1 17002\n");
	CReflectors reflectors(hosts1.path(), hosts2.path(), 0U);
	CHECK(reflectors.load());

	CM17Reflector* refl = reflectors.find("M17-M17");
	CHECK(refl != nullptr);
	if (refl != nullptr)
		CHECK_EQ(portOf(refl), (unsigned short)17000U);

	refl = reflectors.find("M17-PRV");
	CHECK(refl != nullptr);
	if (refl != nullptr)
		CHECK_EQ(portOf(refl), (unsigned short)17002U);
}

// A missing file is not an error as long as the other one has reflectors
TEST(reflectors_missing_files)
{
	CTempFile hosts2("M17-PRV 127.0.0.1 17002\n");

	CReflectors onlySecond("/nonexistent/M17Hosts.txt", hosts2.path(), 0U);
	CHECK(onlySecond.load());
	CHECK(onlySecond.find("M17-PRV") != nullptr);

	CReflectors none("/nonexistent/M17Hosts.txt", "/nonexistent/private.txt", 0U);
	CHECK(!none.load());
}

// load() replaces the list, so a reload picks up a changed file
TEST(reflectors_reload_replaces_the_list)
{
	CTempFile hosts("M17-OLD 127.0.0.1 17000\n");
	CReflectors reflectors(hosts.path(), "", 0U);
	reflectors.load();
	CHECK(reflectors.find("M17-OLD") != nullptr);

	hosts.write("M17-NEW 127.0.0.1 17000\n");
	reflectors.load();
	CHECK(reflectors.find("M17-OLD") == nullptr);
	CHECK(reflectors.find("M17-NEW") != nullptr);
}

// With a ReloadTime, clock() reloads the files when it runs out
TEST(reflectors_reload_timer)
{
	CTempFile hosts("M17-OLD 127.0.0.1 17000\n");
	CReflectors reflectors(hosts.path(), "", 1U);
	reflectors.load();

	hosts.write("M17-NEW 127.0.0.1 17000\n");

	reflectors.clock(59000U);
	CHECK(reflectors.find("M17-OLD") != nullptr);

	reflectors.clock(1000U);
	CHECK(reflectors.find("M17-NEW") != nullptr);
}
