/***************************************************************************
 *   Copyright (C) 2026 PCSX-Redux authors                                 *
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

#include "gtest/gtest.h"
#include "main/main.h"

// shm.lua reaches the shared display block through POSIX shm_open and mmap, which Windows does not have.
#ifdef _WIN32
#define SKIP_WITHOUT_POSIX_SHM() GTEST_SKIP() << "shm.lua needs POSIX shm_open/mmap"
#else
#define SKIP_WITHOUT_POSIX_SHM() (void)0
#endif

// The guest test drives SIO0 directly. setup-host.lua writes the host input fields of the shared display
// block that -shmdisplay creates: a multitap on port 1 with three of its four slots filled, and a mouse
// with pending motion on port 2. setup-nohost.lua writes the same fields with hostInput left at 0, which
// must change nothing: no tap, no mouse, no host buttons. Each leaves its arm for the guest in the
// scratchpad.

TEST(Multitap, HostInterpreter) {
    SKIP_WITHOUT_POSIX_SHM();
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-luacov", "-shmdisplay", "-dofile", "src/mips/tests/sio/multitap/setup-host.lua", "-loadexe",
                        "src/mips/tests/sio/multitap/multitap.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(Multitap, HostDynarec) {
    SKIP_WITHOUT_POSIX_SHM();
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec", "-luacov",
                        "-shmdisplay", "-dofile", "src/mips/tests/sio/multitap/setup-host.lua", "-loadexe",
                        "src/mips/tests/sio/multitap/multitap.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(Multitap, NoHostInterpreter) {
    SKIP_WITHOUT_POSIX_SHM();
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-luacov", "-shmdisplay", "-dofile", "src/mips/tests/sio/multitap/setup-nohost.lua", "-loadexe",
                        "src/mips/tests/sio/multitap/multitap.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

// setup-req1.lua plugs a neGcon in slot A and leaves B to D empty, as on the real tap the guest's replay
// was measured with: long reads after a long read that did not send 42h at the start of slot A's block are
// the four-byte garbage response.
TEST(Multitap, Req1Interpreter) {
    SKIP_WITHOUT_POSIX_SHM();
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-luacov", "-shmdisplay", "-dofile", "src/mips/tests/sio/multitap/setup-req1.lua", "-loadexe",
                        "src/mips/tests/sio/multitap/multitap.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(Multitap, Req1Dynarec) {
    SKIP_WITHOUT_POSIX_SHM();
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec", "-luacov",
                        "-shmdisplay", "-dofile", "src/mips/tests/sio/multitap/setup-req1.lua", "-loadexe",
                        "src/mips/tests/sio/multitap/multitap.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

// Slots B to D with pads from the settings, and no host application. See tests/lua/multitap-slots.lua.
TEST(Multitap, SlotsInterpreter) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-luacov", "-dofile", "tests/lua/multitap-slots.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}

TEST(Multitap, SlotsDynarec) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec", "-luacov",
                        "-dofile", "tests/lua/multitap-slots.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}
