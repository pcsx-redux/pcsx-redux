/***************************************************************************
 *   Copyright (C) 2027 PCSX-Redux authors                                 *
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

#include "support/sharedmem.h"

#include "gtest/gtest.h"

#ifdef __linux__

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <unistd.h>

TEST(SharedMem, SharesTheMemoryUnderItsName) {
    struct statvfs fs;
    if (access("/dev/shm", W_OK) != 0 || statvfs("/dev/shm", &fs) != 0 || fs.f_bavail * fs.f_frsize < 8192) {
        GTEST_SKIP() << "no room in /dev/shm";
    }
    PCSX::SharedMem mem;
    ASSERT_TRUE(mem.init("sharedmem-test", 8192, true));
    int fd = shm_open(mem.getSharedName().c_str(), O_RDWR, 0);
    ASSERT_GE(fd, 0);
    auto view = static_cast<uint8_t*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    close(fd);
    ASSERT_NE(view, MAP_FAILED);
    EXPECT_EQ(view[8191], 0);
    mem.getPtr()[8191] = 0x5a;
    EXPECT_EQ(view[8191], 0x5a);
    munmap(view, 8192);
}

// One page more than /dev/shm can ever hold.
TEST(SharedMem, FallsBackToOrdinaryMemoryWhenItDoesNotFit) {
    struct statvfs fs;
    if (statvfs("/dev/shm", &fs) != 0 || fs.f_blocks == 0) GTEST_SKIP() << "/dev/shm has no size";
    const size_t size = (fs.f_blocks + 1) * fs.f_frsize;
    PCSX::SharedMem mem;
    EXPECT_FALSE(mem.init("sharedmem-test", size, false));
    if (!mem.getPtr()) GTEST_SKIP() << "not enough memory";
    mem.getPtr()[size - 1] = 0x5a;
    EXPECT_EQ(mem.getPtr()[size - 1], 0x5a);
    EXPECT_LT(shm_open(mem.getSharedName().c_str(), O_RDWR, 0), 0);
    EXPECT_EQ(errno, ENOENT);
}

#endif
