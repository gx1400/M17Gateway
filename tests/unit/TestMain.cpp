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
#include "Log.h"

#include <cstring>

static unsigned int g_failures = 0U;

std::vector<CTestCase>& testCases()
{
	static std::vector<CTestCase> cases;
	return cases;
}

void testFail(const char* file, int line, const std::string& message)
{
	::fprintf(stderr, "    %s:%d: %s\n", file, line, message.c_str());
	g_failures++;
}

int main(int argc, char** argv)
{
	const char* filter = (argc > 1) ? argv[1] : nullptr;

	// No log file, nothing on the console, and no MQTT
	::LogInitialise(false, ".", "unit-tests", 0U, 0U, false, 0U);

	unsigned int run = 0U, failed = 0U;
	for (const CTestCase& test : testCases()) {
		if (filter != nullptr && ::strstr(test.m_name, filter) == nullptr)
			continue;

		unsigned int before = g_failures;
		test.m_fn();
		run++;

		if (g_failures != before) {
			::fprintf(stderr, "FAIL %s\n", test.m_name);
			failed++;
		} else {
			::fprintf(stdout, "ok   %s\n", test.m_name);
		}
	}

	::LogFinalise();

	::fprintf(stdout, "\n%u tests, %u failed\n", run, failed);

	return (failed == 0U && run > 0U) ? 0 : 1;
}
