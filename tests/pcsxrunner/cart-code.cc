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

std::vector<uint8_t> loopAndCalls() {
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
    return rom;
}

// Calls a function twice. The second time there is nothing behind the second bank, at 1f040000, any more: its code
// reads as an opcode that doesn't exist, and the exception handler exits with 0. The one at 1f03fff8 starts in the
// first bank and runs into the second. The one at 1f040400 takes the second bank away by itself, so already the first
// call must not return. In the other two, an exception before the first call returns exits with 1.
std::vector<uint8_t> bankChange(uint32_t function) {
    const bool isGoneAtOnce = function == 0xbf040400;
    const uint32_t afterTheCall = isGoneAtOnce ? 0x10000004 : 0x3c0a1f06;
    std::vector<uint8_t> rom(0x40000, 0xff);
    put32(rom, 0x100,
          {
              0x40806000,                             // mtc0  $zero, $12
              0x3c08a000,                             // lui   $t0, 0xa000
              0x3c093c1a,                             // lui   $t1, 0x3c1a
              0x35291f80,                             // ori   $t1, 0x1f80
              0xad090080,                             // sw    $t1, 0x80($t0)    lui $k0, 0x1f80
              0x3c09a753,                             // lui   $t1, 0xa753
              0x35292082,                             // ori   $t1, 0x2082
              0xad090084,                             // sw    $t1, 0x84($t0)    sh  $s3, 0x2082($k0)
              0x3c091000,                             // lui   $t1, 0x1000
              0x3529ffff,                             // ori   $t1, 0xffff
              0xad090088,                             // sw    $t1, 0x88($t0)    b   .
              0xad00008c,                             // sw    $zero, 0x8c($t0)
              0x240a00a0,                             // li    $t2, 0xa0
              0x0140f809,                             // jalr  $t2               FlushCache
              0x24090044,                             // li    $t1, 0x44
              0x3c100000 | (function >> 16),          // lui   $s0, function
              0x36100000 | (function & 0xffff),       // ori   $s0, function
              0x24130000 | (isGoneAtOnce ? 0u : 1u),  // li    $s3, 0 or 1
              0x0200f809,                             // jalr  $s0
              0x00000000,                             // nop
              0x24130000,                             // li    $s3, 0
              afterTheCall,                           // b to the exit with 1, or lui $t2, 0x1f06
              0x24090001,                             // li    $t1, 1
              0xa1490001,                             // sb    $t1, 1($t2)
              0x0200f809,                             // jalr  $s0
              0x00000000,                             // nop
              0x3c081f80,                             // lui   $t0, 0x1f80
              0x24090001,                             // li    $t1, 1
              0xa5092082,                             // sh    $t1, 0x2082($t0)
              0x1000ffff,                             // b     .
              0x00000000,                             // nop
          });
    put32(rom, 0x3fff8, {0x00000000, 0x00000000});
    put32(rom, 0, {0x03e00008, 0x00000000});  // jr $ra; nop
    // lui $t2, 0x1f06; li $t1, 1; sb $t1, 1($t2); nop; jr $ra; nop
    put32(rom, 0x400, {0x3c0a1f06, 0x24090001, 0xa1490001, 0x00000000, 0x03e00008, 0x00000000});
    return rom;
}

// Reads the second bank from the first one, twice, by the same code. It is gone the second time.
std::vector<uint8_t> bankRead() {
    std::vector<uint8_t> rom(0x40000, 0xff);
    put32(rom, 0, {0x12345678});
    put32(rom, 0x100,
          {
              0x0fc00140,  // jal   0x1f000500
              0x00000000,  // nop
              0x3c081234,  // lui   $t0, 0x1234
              0x35085678,  // ori   $t0, 0x5678
              0x00488026,  // xor   $s0, $v0, $t0
              0x3c0a1f06,  // lui   $t2, 0x1f06
              0x24090001,  // li    $t1, 1
              0xa1490001,  // sb    $t1, 1($t2)
              0x0fc00140,  // jal   0x1f000500
              0x00000000,  // nop
              0x00401027,  // nor   $v0, $v0, $zero
              0x02028025,  // or    $s0, $s0, $v0
              0x0010482b,  // sltu  $t1, $zero, $s0
              0x3c081f80,  // lui   $t0, 0x1f80
              0xa5092082,  // sh    $t1, 0x2082($t0)
              0x1000ffff,  // b     .
              0x00000000,  // nop
          });
    put32(rom, 0x500,
          {0x3c081f04, 0x8d020000, 0x03e00008, 0x00000000});  // lui $t0, 0x1f04; lw $v0, 0($t0); jr $ra; nop
    return rom;
}

int runCart(const char* name, const char* cpu, const std::vector<uint8_t>& rom) {
    const auto dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto romPath = dir / "cart.rom";
    std::ofstream(romPath, std::ios::binary).write(reinterpret_cast<const char*>(rom.data()), rom.size());
    // The setting takes effect with a hard reset.
    const auto script = fmt::format(R"(
        PCSX.settings.emulator.EXP1Filepath = [==[{}]==]
        PCSX.settings.emulator.PIOConnected = true
        PCSX.hardResetEmulator()
        local frames = 0
        CartTimeout = PCSX.Events.createEventListener('GPU::Vsync', function()
            frames = frames + 1
            if frames == 30 then PCSX.getRegisters().pc = 0x1f000100 end
            if frames > 300 then PCSX.quit(3) end
        end)
        -- An error in the recompiler pauses, and then there is no more vsync. The way out of a test pauses too, but
        -- nothing runs after that.
        CartPause = PCSX.Events.createEventListener('ExecutionFlow::Pause', function()
            PCSX.nextTick(function() PCSX.quit(4) end)
        end))",
                                    romPath.generic_string());
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", cpu, "-exec",
                        script.c_str());
    const int ret = invoker.invoke();
    std::filesystem::remove_all(dir);
    return ret;
}

}  // namespace

TEST(CartCode, Interpreter) {
    EXPECT_EQ(runCart("pcsx-redux-cart-code-interpreter", "-interpreter", loopAndCalls()), 0);
}
TEST(CartCode, Dynarec) { EXPECT_EQ(runCart("pcsx-redux-cart-code-dynarec", "-dynarec", loopAndCalls()), 0); }

TEST(CartCode, IntoAnotherBankInterpreter) {
    EXPECT_EQ(runCart("pcsx-redux-cart-into-interpreter", "-interpreter", bankChange(0xbf03fff8)), 0);
}
TEST(CartCode, IntoAnotherBankDynarec) {
    EXPECT_EQ(runCart("pcsx-redux-cart-into-dynarec", "-dynarec", bankChange(0xbf03fff8)), 0);
}

TEST(CartCode, ReadsAnotherBankInterpreter) {
    EXPECT_EQ(runCart("pcsx-redux-cart-read-interpreter", "-interpreter", bankRead()), 0);
}
TEST(CartCode, ReadsAnotherBankDynarec) {
    EXPECT_EQ(runCart("pcsx-redux-cart-read-dynarec", "-dynarec", bankRead()), 0);
}

TEST(CartCode, ChangesItsOwnBankInterpreter) {
    EXPECT_EQ(runCart("pcsx-redux-cart-own-interpreter", "-interpreter", bankChange(0xbf040400)), 0);
}
TEST(CartCode, ChangesItsOwnBankDynarec) {
    EXPECT_EQ(runCart("pcsx-redux-cart-own-dynarec", "-dynarec", bankChange(0xbf040400)), 0);
}
