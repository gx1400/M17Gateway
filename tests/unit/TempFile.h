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

#if !defined(TempFile_H)
#define	TempFile_H

#include <cstdio>
#include <cstdlib>
#include <string>

#include <unistd.h>

// A file with the given text, removed again when it goes out of scope
class CTempFile {
public:
	CTempFile(const std::string& text) :
	m_path()
	{
		char name[] = "/tmp/m17gw-test-XXXXXX";
		int fd = ::mkstemp(name);
		if (fd >= 0)
			::close(fd);
		m_path = name;
		write(text);
	}

	~CTempFile()
	{
		::unlink(m_path.c_str());
	}

	void write(const std::string& text)
	{
		FILE* fp = ::fopen(m_path.c_str(), "wt");
		if (fp != nullptr) {
			::fputs(text.c_str(), fp);
			::fclose(fp);
		}
	}

	const std::string& path() const
	{
		return m_path;
	}

private:
	std::string m_path;
};

#endif
