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

// A minimal test harness with no dependencies, so the tests build wherever the gateway does.
//
//	TEST(name) { CHECK(a == b); CHECK_EQ(a, b); }
//
// Every TEST registers itself; TestMain.cpp runs them all, or only those whose name contains argv[1].

#if !defined(Test_H)
#define	Test_H

#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

struct CTestCase {
	const char* m_name;
	void (*m_fn)();
};

std::vector<CTestCase>& testCases();
void testFail(const char* file, int line, const std::string& message);

struct CTestRegistrar {
	CTestRegistrar(const char* name, void (*fn)())
	{
		testCases().push_back(CTestCase{name, fn});
	}
};

#define	TEST(name) \
	static void test_##name(); \
	static CTestRegistrar registrar_##name(#name, test_##name); \
	static void test_##name()

#define	CHECK(cond) \
	do { \
		if (!(cond)) \
			testFail(__FILE__, __LINE__, "CHECK(" #cond ")"); \
	} while (0)

#define	CHECK_EQ(actual, expected) \
	do { \
		auto a_ = (actual); \
		auto e_ = (expected); \
		if (!(a_ == e_)) { \
			std::ostringstream s_; \
			s_ << "CHECK_EQ(" #actual ", " #expected "): got \"" << a_ << "\", want \"" << e_ << "\""; \
			testFail(__FILE__, __LINE__, s_.str()); \
		} \
	} while (0)

#endif
