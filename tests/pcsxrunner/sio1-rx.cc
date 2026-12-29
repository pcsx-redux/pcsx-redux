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
#include "tests/pcsxrunner/free-port.h"

// The SIO1 receive path, handshake inputs and interrupts, with the SIO1 server running in protobuf
// mode and tests/lua/sio1-rx.lua connected to it as the peer.
TEST(SIO1Rx, Peer) {
    auto port = freePort(6817);
    auto global = testPortGlobal(port);
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-softgpu", "-sio1-server", "-sio1-port", port.c_str(), "-exec", global.c_str(), "-dofile",
                        "tests/lua/sio1-rx.lua");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

// Two linked emulators keep each other in step, with tests/lua/sio1-clock.lua as a peer that falls behind.
TEST(SIO1Rx, Clock) {
    auto port = freePort(6819);
    auto global = testPortGlobal(port);
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-softgpu", "-sio1-server", "-sio1-port", port.c_str(), "-exec", global.c_str(), "-dofile",
                        "tests/lua/sio1-clock.lua");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}
