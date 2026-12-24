/***************************************************************************
 *   Copyright (C) 2021 PCSX-Redux authors                                 *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.           *
 ***************************************************************************/

#include "support/binpath.h"

#include <filesystem>
#include <string>

#include "gtest/gtest.h"

#ifdef __linux__

#include <stdio.h>

// Leaves the stack below the caller full of '/' bytes, so a path built from an
// unterminated buffer there picks up extra components.
static __attribute__((noinline)) void dirtyStack() {
    volatile char junk[BUFSIZ * 2];
    for (auto& c : junk) c = '/';
}

TEST(BinPath, ExecutablePathMatchesProcSelfExe) {
    auto expected = std::filesystem::read_symlink("/proc/self/exe");
    for (int i = 0; i < 16; i++) {
        dirtyStack();
        std::filesystem::path path = PCSX::BinPath::getExecutablePath();
        EXPECT_EQ(path, expected);
        EXPECT_EQ(path.parent_path(), expected.parent_path());
    }
}

#endif

#ifdef _WIN32

#include <stdio.h>
#include <windows.h>

#include "support/file.h"

// vsprojects/utf8.manifest makes UTF-8 the code page of narrow strings. Without it, a path outside of the
// system's own code page throws when turned into a string, and fopen() looks for a different file.
TEST(BinPath, NarrowPathsAreUTF8) {
    EXPECT_EQ(GetACP(), UINT(CP_UTF8));

    const char8_t* const name = u8"pcsx-redux-\u00e9-\u65e5\u672c.txt";
    const auto path = std::filesystem::temp_directory_path() / name;
    const auto utf8 = path.u8string();
    const char* const narrow = reinterpret_cast<const char*>(utf8.c_str());
    EXPECT_EQ(path.string(), narrow);
    EXPECT_EQ(std::filesystem::path(narrow), path);

    EXPECT_EQ(PCSX::pathFromBytes(narrow), path);
    EXPECT_NO_THROW(PCSX::pathFromBytes("\xe9\xff.bin"));

    FILE* f = fopen(narrow, "wb");
    ASSERT_NE(f, nullptr);
    fclose(f);
    EXPECT_TRUE(std::filesystem::exists(path));
    std::filesystem::remove(path);
}

#endif
