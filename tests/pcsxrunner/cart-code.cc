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

#include <stdint.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "fmt/format.h"
#include "gtest/gtest.h"
#include "main/main.h"

// Code in a cartridge ROM: a loop, a call within the first bank, and one to its mirror at 1f040000 through KSEG1.
// It exits with 0 when the results add up.

namespace {

void put32(std::vector<uint8_t>& rom, uint32_t offset, std::initializer_list<uint32_t> words) {
    for (auto word : words) {
        for (unsigned i = 0; i < 4; i++) rom[offset++] = word >> (i * 8);
    }
}

int runCart(const char* name, const char* cpu) {
    std::vector<uint8_t> rom(0x40000, 0xff);
    put32(rom, 0x100,
          {
              0x3c081f80,  // lui   $t0, 0x1f80
              0x35082082,  // ori   $t0, 0x2082
              0x24100000,  // li    $s0, 0
              0x2411000a,  // li    $s1, 10
              0x26100003,  // addiu $s0, 3
              0x2631ffff,  // addiu $s1, -1
              0x1620fffd,  // bnez  $s1, -3
              0x00000000,  // nop
              0x0fc00080,  // jal   0x1f000200
              0x24020000,  // li    $v0, 0
              0x02028021,  // addu  $s0, $v0
              0x3c09bf04,  // lui   $t1, 0xbf04
              0x35290200,  // ori   $t1, 0x0200
              0x0120f809,  // jalr  $t1
              0x24020000,  // li    $v0, 0
              0x02028021,  // addu  $s0, $v0
              0x2610ffd8,  // addiu $s0, -40
              0xa5100000,  // sh    $s0, 0($t0)
              0x1000ffff,  // b     .
              0x00000000,  // nop
          });
    put32(rom, 0x200, {0x03e00008, 0x24020005});  // jr $ra; li $v0, 5

    const auto dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto romPath = dir / "cart.rom";
    std::ofstream(romPath, std::ios::binary).write(reinterpret_cast<const char*>(rom.data()), rom.size());
    // The setting takes effect with a hard reset.
    const auto script = fmt::format(R"(
        PCSX.settings.emulator.EXP1Filepath = '{}'
        PCSX.settings.emulator.PIOConnected = true
        PCSX.hardResetEmulator()
        local frames = 0
        CartTimeout = PCSX.Events.createEventListener('GPU::Vsync', function()
            frames = frames + 1
            if frames == 30 then PCSX.getRegisters().pc = 0x1f000100 end
            if frames > 300 then PCSX.quit(3) end
        end))",
                                    romPath.generic_string());
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", cpu, "-exec",
                        script.c_str());
    const int ret = invoker.invoke();
    std::filesystem::remove_all(dir);
    return ret;
}

}  // namespace

TEST(CartCode, Interpreter) { EXPECT_EQ(runCart("pcsx-redux-cart-code-interpreter", "-interpreter"), 0); }
TEST(CartCode, Dynarec) { EXPECT_EQ(runCart("pcsx-redux-cart-code-dynarec", "-dynarec"), 0); }
