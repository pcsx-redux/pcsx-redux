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
#include <string.h>

#include <vector>

#include "gtest/gtest.h"
#include "support/file.h"
#include "supportpsx/ps1-packer.h"

namespace {

// Runs the few MIPS instructions a booty payload boots with, until it jumps to 0xa0
// with the whole payload copied. The parallel port gives out the file in sequence.
struct Booty {
    std::vector<uint8_t> file;
    size_t position = 0;
    uint32_t regs[32] = {};
    uint8_t low[0x100] = {};
    uint32_t compLoad = 0;
    std::vector<uint32_t> copied;
    bool booted = false;

    uint32_t next() {
        uint32_t ret = 0;
        if (position + 4 <= file.size()) memcpy(&ret, file.data() + position, 4);
        position += 4;
        return ret;
    }

    // Returns the target of a taken branch or jump, or 0.
    uint32_t execute(uint32_t code, uint32_t pc) {
        const uint32_t rs = (code >> 21) & 31, rt = (code >> 16) & 31, imm = code & 0xffff;
        const uint32_t simm = int32_t(int16_t(imm));
        switch (code >> 26) {
            case 0x00:  // jr $ra, or nop
                return (code & 0x3f) == 8 ? regs[rs] : 0;
            case 0x02:  // j
                return (code & 0x03ffffff) << 2;
            case 0x05:  // bne
                return regs[rs] != regs[rt] ? pc + 4 + (simm << 2) : 0;
            case 0x09:  // addiu
                regs[rt] = regs[rs] + simm;
                return 0;
            case 0x0d:  // ori
                regs[rt] = regs[rs] | imm;
                return 0;
            case 0x0f:  // lui
                regs[rt] = imm << 16;
                return 0;
            case 0x10:  // mtc0
                return 0;
            case 0x23:  // lw
                EXPECT_EQ(regs[rs] + simm, 0xbf000000);
                regs[rt] = next();
                return 0;
            case 0x2b: {  // sw
                const uint32_t address = regs[rs] + simm;
                if (address <= sizeof(low) - 4) {
                    memcpy(low + address, &regs[rt], 4);
                } else {
                    if (copied.empty()) compLoad = address;
                    EXPECT_EQ(address, compLoad + copied.size() * 4);
                    copied.push_back(regs[rt]);
                }
                return 0;
            }
        }
        ADD_FAILURE() << "unexpected instruction " << code;
        return 0;
    }

    void run() {
        // The boot hook sits after the 48 bytes of license, and returns to the kernel.
        constexpr uint32_t kernel = 0xbfc00000;
        position = 48;
        regs[31] = kernel;
        for (uint32_t target = 0; target != kernel;) {
            ASSERT_LT(position, file.size());
            target = execute(next(), 0);
            if (target) execute(next(), 0);
        }
        // The kernel's memory configuration.
        for (unsigned i = 0x60; i < sizeof(low); i++) ASSERT_EQ(low[i], 0) << i;
        // The break handler.
        uint32_t pc = 0x40;
        for (size_t steps = 0; steps < 10000000; steps++) {
            uint32_t code;
            memcpy(&code, low + pc, 4);
            uint32_t target = execute(code, pc);
            pc += 4;
            if (!target) continue;
            memcpy(&code, low + pc, 4);
            execute(code, pc);
            if (target == 0xa0) {
                booted = true;
                return;
            }
            ASSERT_LT(target, 0x60);
            pc = target;
        }
    }
};

void checkBooty(size_t size, uint32_t addr) {
    // Noise doesn't compress, so the payload is about as large as the program.
    std::vector<uint8_t> program;
    uint32_t seed = 0x12345678;
    for (size_t i = 0; i < size; i++) {
        seed = seed * 1103515245u + 12345u;
        program.push_back(seed >> 16);
    }
    PCSX::IO<PCSX::File> in(new PCSX::BufferFile(program.data(), program.size()));
    PCSX::IO<PCSX::File> out(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::PS1Packer::Options options{};
    options.booty = true;
    PCSX::PS1Packer::pack(in, out, addr, addr, 0, 0, options);

    Booty booty;
    booty.file.resize(out->size());
    out->readAt(booty.file.data(), booty.file.size(), 0);
    booty.run();
    EXPECT_TRUE(booty.booted);
    EXPECT_EQ(booty.position, booty.file.size());
    // It jumps into what it copied.
    EXPECT_GT(booty.regs[31], booty.compLoad);
    EXPECT_LT(booty.regs[31], booty.compLoad + booty.copied.size() * 4);
}

}  // namespace

TEST(PS1PackerBooty, SmallPayloadIsCopiedWhole) { checkBooty(0x4000, 0x80010000); }

TEST(PS1PackerBooty, PayloadOver16BitsOfWordsIsCopiedWhole) { checkBooty(0x50000, 0x80010000); }
