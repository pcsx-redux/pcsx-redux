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

// The mixer and the reverb unit against what consoles gave, bit for bit. The numbers below are
// readings: the reverb work area of an SCPH-1001 and an SCPH-5501, which agree, and the digital
// audio output of an SCPH-1001.

#include <stdint.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/r3000a.h"
#include "core/sstate.h"
#include "core/system.h"
#include "fmt/format.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "spu/registers.h"
#include "supportpsx/sf2.h"
#include "supportpsx/spusample.h"
#include "tests/test-system.h"

namespace {

using PCSX::Tests::TestSystem;

struct Random {
    uint32_t state;
    uint32_t operator()() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    }
};

using Readings = std::array<int16_t, 16>;

bool contains(const std::vector<int16_t>& data, const Readings& readings) {
    return std::search(data.begin(), data.end(), readings.begin(), readings.end()) != data.end();
}

class SPUMix : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->m_cpu = PCSX::Cpus::Interpreted();
        ASSERT_NE(m_emulator->m_cpu, nullptr);
        m_emulator->m_cpu->m_regs.cycle = 0;
        m_spu = std::make_unique<PCSX::SPU::impl>();
        m_spu->init();
        ASSERT_TRUE(m_spu->openSynchronous());
        write(H_SPUctrl, 0xc000);
        write(H_SPUmvolL, 0x3fff);
        write(H_SPUmvolR, 0x3fff);
        for (uint32_t i = 0; i < 32; i++) write(H_Reverb + i * 2, 0);
        write(H_SPUrvolL, 0);
        write(H_SPUrvolR, 0);
    }
    void TearDown() override {
        m_spu->close();
        m_spu.reset();
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    // The work area of the probes: 32 regions of 2048 halfwords, to the end of RAM. The write
    // heads are in regions of their own, so what the other taps read stays as it was.
    static constexpr uint32_t c_area = 0x60000;
    static constexpr int c_region = 2048;
    static constexpr int c_areaSize = 32 * c_region;
    static constexpr uint16_t at(int region, int offset) { return region * (c_region / 4) + offset; }

    void write(uint32_t reg, uint16_t value) { m_spu->writeRegister(reg, value); }
    void upload(uint32_t address, std::vector<uint16_t> data) {
        write(H_SPUaddr, address >> 3);
        m_spu->writeDMAMem(data.data(), static_cast<int>(data.size()));
    }
    std::vector<int16_t> download(uint32_t address, int size) {
        std::vector<uint16_t> data(size);
        write(H_SPUaddr, address >> 3);
        m_spu->readDMAMem(data.data(), size);
        return {data.begin(), data.end()};
    }
    std::vector<int16_t> mix(size_t frames) {
        std::vector<int16_t> out(frames * 2);
        m_spu->mixSynchronous(out.data(), frames);
        m_sample += frames;
        m_emulator->m_cpu->m_regs.cycle = m_sample * (PCSX::Emulator::m_psxClockSpeed / 44100);
        return out;
    }
    // Mixes up to the CPU, which is a sample ahead of what mix() leaves, as the mixer thread does
    // before a state is saved. Then follow() moves the CPU ahead again.
    void catchUp() {
        int16_t out[2];
        m_spu->mixSynchronous(out, 1);
    }
    void follow() {
        m_sample++;
        m_emulator->m_cpu->m_regs.cycle = m_sample * (PCSX::Emulator::m_psxClockSpeed / 44100);
    }
    static std::vector<int16_t> side(const std::vector<int16_t>& stereo, int which) {
        std::vector<int16_t> out(stereo.size() / 2);
        for (size_t i = 0; i < out.size(); i++) out[i] = stereo[i * 2 + which];
        return out;
    }

    void fillArea(uint32_t seed, int shift) {
        Random random{seed};
        std::vector<uint16_t> area(c_areaSize);
        for (auto& v : area) v = static_cast<uint16_t>(static_cast<int16_t>(random() >> 16) >> shift);
        upload(c_area, area);
    }

    // One voice that holds a level of about 7000h, from a block of its own at `address`.
    void playLevel(int voice, uint32_t address = 0x1080) {
        std::vector<uint16_t> block(8, 0x7777);
        block[0] = 0x0700;
        upload(address, block);
        const uint32_t base = 0x0c00 + voice * 0x10;
        write(base + 0, 0x3fff);
        write(base + 2, 0x3fff);
        write(base + 4, 0x1000);
        write(base + 6, address >> 3);
        write(base + 8, 0x00ff);
        write(base + 10, 0x1fc0);
        write(voice < 16 ? H_SPUon1 : H_SPUon2, 1 << (voice & 15));
    }

    // Voice 1 released down to 0, reading nothing but one block far away, and set up for a note that attacks at
    // once and holds.
    void silence(uint32_t start, uint16_t pitch) {
        write(0x0c14, 0);
        write(0x0c16, 0x6000 >> 3);
        write(H_SPUon1, 2);
        mix(10);
        write(0x0c1a, 0);
        write(H_SPUoff1, 2);
        mix(40);
        write(0x0c14, pitch);
        write(0x0c16, start >> 3);
        write(0x0c18, 0x00ff);
        write(0x0c1a, 0x1fdf);
    }

    // Makes [mLSAME] a recording of the left input, a halfword for every second sample, from
    // `head` on. The other writes go out of the way.
    void startTape(uint16_t head) {
        write(H_SPUctrl, 0xc000);
        // Writes count from the next sample on: the last tape stops before this one is erased.
        mix(2);
        for (uint32_t i = 0; i < 32; i++) write(H_Reverb + i * 2, 0);
        for (uint32_t r : {11, 18, 19, 26, 27, 28, 29}) write(H_Reverb + r * 2, at(20, 0));
        write(H_Reverb + 2 * 2, 0x7fff);
        write(H_Reverb + 10 * 2, head);
        write(H_Reverb + 30 * 2, 0x7fff);
        upload(c_area, std::vector<uint16_t>(c_areaSize));
        write(H_SPUReverbAddr, c_area >> 3);
        write(H_SPUctrl, 0xc080);
    }
    static int loud(const std::vector<int16_t>& tape) {
        return std::count_if(tape.begin(), tape.end(), [](int16_t v) { return v > 0x1000; });
    }

    // Voices 1 and up on 64 blocks of full scale noise, all started together.
    void playNoise(const std::vector<uint16_t>& left, const std::vector<uint16_t>& right, bool toReverb) {
        Random random{0x2468ace1};
        std::vector<uint16_t> blocks(64 * 8);
        for (int b = 0; b < 64; b++) {
            blocks[b * 8] = b == 0 ? 0x0600 : b == 63 ? 0x0300 : 0;
            for (int i = 2; i < 16; i++) {
                blocks[b * 8 + i / 2] |= ((random() >> 11) & 0xff) << ((i & 1) * 8);
            }
        }
        upload(0x1080, blocks);
        const uint16_t voices = ((1 << left.size()) - 1) << 1;
        for (uint32_t v = 0; v < left.size(); v++) {
            const uint32_t base = 0x0c00 + (v + 1) * 0x10;
            write(base + 0, left[v]);
            write(base + 2, right[v]);
            write(base + 4, 0x1000);
            write(base + 6, 0x1080 >> 3);
            write(base + 8, 0x00ff);
            write(base + 10, 0x1fc0);
        }
        write(H_RVBon1, toReverb ? voices : 0);
        write(H_SPUon1, voices);
    }

    TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    std::unique_ptr<PCSX::SPU::impl> m_spu;
    uint64_t m_sample = 0;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

}  // namespace

// Every write of the reverb unit, 1000 steps of it, from known noise.
TEST_F(SPUMix, ReverbStagesMatchConsoles) {
    struct Arm {
        // vIIR, vCOMB1 to 4, vWALL, vAPF1, vAPF2.
        uint16_t coefficients[8];
        int noiseShift;
        uint64_t hash;
        int firstHead = 0;
    };
    static constexpr Arm c_arms[] = {
        // Room, Hall, Studio Small, and that last one with louder noise.
        {{0x6d80, 0x54b8, 0xbed0, 0x0000, 0x0000, 0xba80, 0x5800, 0x5300}, 3, 0xe0f0e8da280eefa9},
        {{0x6000, 0x5000, 0x4c00, 0xb800, 0xbc00, 0xc000, 0x6000, 0x5c00}, 3, 0x7ff8af443c7e5e42},
        {{0x70f0, 0x4fa8, 0xbce0, 0x4510, 0xbef0, 0xb4c0, 0x5280, 0x4ec0}, 3, 0x3a9b305e1ea85fbb},
        {{0x70f0, 0x4fa8, 0xbce0, 0x4510, 0xbef0, 0xb4c0, 0x5280, 0x4ec0}, 0, 0x40e090f5e87570de},
        {{0x1235, 0x2467, 0xe9ab, 0x1cdf, 0xf123, 0x3457, 0x1679, 0xd7bd}, 2, 0x93e884946a607dff},
        {{0x7fff, 0x7fff, 0x0000, 0x0000, 0x0000, 0x7fff, 0x0000, 0x0000}, 0, 0xf2da8a2f7ea6bfef},
        {{0x7fff, 0x0001, 0x0001, 0x0001, 0x0001, 0x0001, 0x0001, 0x0001}, 0, 0x6f8e1e2f0437ceab},
        {{0x4001, 0x7ffb, 0x7ff3, 0x8005, 0x8011, 0x4003, 0x7ff1, 0x8007}, 0, 0x144fe068ab28ec52},
        // -8000h, which has rules of its own. In the last one the reflections stick to a value
        // that depends on when the unit started.
        {{0x8000, 0x8000, 0x0000, 0x0000, 0x0000, 0x8000, 0x8000, 0x0000}, 2, 0x414304bc7211a5ac},
        {{0x8001, 0x0000, 0x8000, 0x0000, 0x0000, 0x5555, 0x0000, 0x8000}, 2, 0x74b5a1f3c21c24d7, 4},
    };
    // The heads: same side and different side reflections, first and second all-pass, left
    // before right.
    static constexpr int c_heads[8] = {
        0 * c_region + 32,  1 * c_region + 32,  2 * c_region + 32,  3 * c_region + 32,
        28 * c_region + 32, 29 * c_region + 32, 30 * c_region + 32, 31 * c_region,
    };
    int index = 0;
    for (const auto& arm : c_arms) {
        write(H_SPUctrl, 0xc000);
        fillArea(0x12345678 + index * 0x01010101, arm.noiseShift);
        const uint16_t* c = arm.coefficients;
        const uint16_t registers[32] = {
            at(8, 3),   at(12, 5),  c[0],      c[1],      c[2],       c[3],       c[4],       c[5],
            c[6],       c[7],       at(0, 8),  at(1, 8),  at(8, 9),   at(9, 9),   at(10, 10), at(11, 10),
            at(12, 11), at(13, 11), at(2, 8),  at(3, 8),  at(14, 12), at(15, 12), at(16, 13), at(17, 13),
            at(18, 14), at(19, 14), at(28, 8), at(29, 8), at(30, 8),  at(31, 0),  0,          0,
        };
        for (uint32_t i = 0; i < 32; i++) write(H_Reverb + i * 2, registers[i]);
        write(H_SPUReverbAddr, c_area >> 3);
        write(H_SPUctrl, 0xc080);
        mix(2 * 1250);
        write(H_SPUctrl, 0xc000);
        const auto area = download(c_area, c_areaSize);
        uint64_t hash = 0xcbf29ce484222325;
        for (int h = arm.firstHead; h < 8; h++) {
            for (int i = 200; i < 1200; i++) {
                for (int shift : {0, 8}) hash = (hash ^ ((area[c_heads[h] + i] >> shift) & 0xff)) * 0x100000001b3;
            }
        }
        EXPECT_EQ(hash, arm.hash) << "arm " << index;
        index++;
    }
}

// Where a tap reads the very cell that the unit writes in the same step, the order counts (SCPH-1001, 5501 and 7001,
// nugget tests/spu/reverb-core).
TEST_F(SPUMix, ReverbReadsBeforeItWrites) {
    const auto run = [&](std::array<uint16_t, 32> registers, int region) {
        write(H_SPUctrl, 0xc000);
        upload(c_area, std::vector<uint16_t>(c_areaSize, 0x1000));
        for (uint32_t i = 0; i < 32; i++) write(H_Reverb + i * 2, registers[i]);
        write(H_SPUReverbAddr, c_area >> 3);
        write(H_SPUctrl, 0xc080);
        mix(200);
        return int16_t(download(c_area + region * c_region * 2, 50)[49]);
    };
    std::array<uint16_t, 32> registers = {};
    registers[2] = 0x7fff;
    for (int i = 10; i < 30; i++) registers[i] = at(8, 0);
    registers[10] = at(0, 0);
    registers[11] = at(1, 0);
    registers[18] = at(2, 0);
    registers[19] = at(3, 0);
    for (int i = 0; i < 4; i++) registers[26 + i] = at(28 + i, 0);
    // The first comb tap on the second reflection, which writes 0.
    auto comb = registers;
    comb[3] = 0x7fff;
    comb[12] = at(2, 0);
    comb[13] = at(3, 0);
    EXPECT_EQ(run(comb, 2), 0);
    EXPECT_EQ(run(comb, 28), 0xfff);
    EXPECT_EQ(run(comb, 29), 0xfff);
    // The second one is read after it.
    std::swap(comb[3], comb[4]);
    comb[14] = at(2, 0);
    comb[15] = at(3, 0);
    EXPECT_EQ(run(comb, 28), 0);
    // The tap of the second all-pass on what the first one writes, 0 again. That gives 1000h without the tap.
    registers[1] = at(2, 0);
    registers[9] = 0x4000;
    EXPECT_EQ(run(registers, 28), 0);
    EXPECT_EQ(run(registers, 30), 0x800);
    EXPECT_EQ(run(registers, 31), 0x800);
}

// The sum of the sends has one clamp, after all the voices, and the filter down to 22.05 kHz has
// its own. With vIIR at 7FFFh the first reflection stores the input as it comes.
TEST_F(SPUMix, ReverbInputMatchesAConsole) {
    static constexpr Readings c_four = {-16996, -17247, -22921, -13906, -9115,  -32767, 25160, -17880,
                                        8505,   22423,  -32767, -8072,  -13310, -28258, 2049,  -12744};
    // Two voices up, the third down: a clamp at each step would show.
    static constexpr Readings c_three = {-3628, -7464, -10441, -7823, -11689, -32603, 9328, -13345,
                                         -3021, 8428,  -32190, -4465, -6886,  -21688, 1037, -14240};
    const auto tape = [&](const std::vector<uint16_t>& left, size_t offset) {
        write(H_SPUctrl, 0xc000);
        write(H_SPUoff1, 0xffff);
        mix(500 + offset);
        playNoise(left, left, true);
        mix(200);
        startTape(at(0, 8));
        mix(2 * 1900);
        return download(c_area, c_region);
    };
    // The left side always gets the same half of the noise, whenever the voices start.
    const std::vector<uint16_t> four(4, 0x3fff);
    for (size_t offset : {0, 1}) EXPECT_TRUE(contains(tape(four, offset), c_four)) << offset;
    const std::vector<uint16_t> three = {0x3fff, 0x3fff, 0x4000};
    for (size_t offset : {0, 1}) EXPECT_TRUE(contains(tape(three, offset), c_three)) << offset;
}

// The voices are clamped before main volume scales them, not after.
TEST_F(SPUMix, VoicesMatchAConsole) {
    struct Arm {
        std::vector<uint16_t> left, right;
        uint16_t mainLeft, mainRight;
        Readings readingsLeft, readingsRight;
    };
    const std::vector<uint16_t> loud(4, 0x3fff), half(4, 0x1fff);
    const Arm c_arms[] = {
        {loud,
         half,
         0x3fff,
         0x3fff,
         {31416, 32765, 32765, -32766, 32765, 32765, -32766, -32766, -32766, -12024, 14601, 32765, -32766, 32765, 30752,
          32652},
         {32765, 15707, 32765, 31894, -31401, 32122, 31896, -32766, -32766, -32299, -6012, 7299, 27120, -19923, 28434,
          15375}},
        {loud,
         half,
         0x0fff,
         0x1fff,
         {7852, 8189, 8189, -8190, 8189, 8189, -8190, -8190, -8190, -3006, 3649, 8189, -8190, 8189, 7686, 8161},
         {16381, 7853, 16381, 15946, -15700, 16060, 15947, -16382, -16382, -16149, -3006, 3649, 13559, -9961, 14216,
          7687}},
        {{0x3fff, 0x3fff, 0x4000},
         {0x4000, 0x3fff, 0x3fff},
         0x1fff,
         0x1fff,
         {10432, 7973, -7850, 8030, 7973, -10588, -8228, -8075, -1503, 1824, 6779, -4981, 7108, 3843, 4081, 3989},
         {3926, 10432, 7973, -7850, 8030, 7973, -10588, -8228, -8075, -1503, 1824, 6779, -4981, 7108, 3843, 4081}},
        {{0x0801, 0x0402, 0x0204, 0x0108},
         {0x7ff3, 0x7ee5, 0x7dd7, 0x7cc9},
         0x3fff,
         0x2467,
         {3751, -3696, 3777, 3751, -4985, -3874, -3801, -708, 857, 3189, -2345, 3343, 1807, 1919, 1876, -887},
         {-1213, -927, 910, -933, -927, 1228, 954, 936, 173, -213, -788, 577, -826, -448, -475, -464}},
    };
    int index = 0;
    for (const auto& arm : c_arms) {
        write(H_SPUoff1, 0xffff);
        mix(500);
        write(H_SPUmvolL, arm.mainLeft);
        write(H_SPUmvolR, arm.mainRight);
        playNoise(arm.left, arm.right, false);
        const auto out = mix(2100);
        EXPECT_TRUE(contains(side(out, 0), arm.readingsLeft)) << "arm " << index;
        EXPECT_TRUE(contains(side(out, 1), arm.readingsRight)) << "arm " << index;
        index++;
    }
}

// The output side of the unit, from noise in a work area that nothing writes: combs, all-pass
// filters with coefficients of the Room preset, the filter up to 44.1 kHz, the output volumes.
TEST_F(SPUMix, ReverbOutputMatchesAConsole) {
    static constexpr Readings c_left = {9689,   3072,   -7020, -11487, -5197, 3394,  3249,  -5777,
                                        -14568, -15329, -9673, -6433,  -7675, -3462, 10708, 22077};
    static constexpr Readings c_right = {8201,   8130,   13221,  18306, 17379, 15188, 14523,  6596,
                                         -11208, -22602, -12162, 12663, 27658, 15881, -13940, -32766};
    fillArea(0x12345678, 0);
    const uint16_t registers[32] = {
        at(8, 3), at(12, 5), 0,         0x54b8,    0xbed0,     0x2000,     0xe000,     0,
        0x5800,   0x5300,    0,         0,         at(8, 9),   at(9, 9),   at(10, 10), at(11, 10),
        0,        0,         0,         0,         at(14, 12), at(15, 12), at(16, 13), at(17, 13),
        0,        0,         at(28, 8), at(29, 8), at(30, 8),  at(31, 0),  0,          0,
    };
    for (uint32_t i = 0; i < 32; i++) write(H_Reverb + i * 2, registers[i]);
    write(H_SPUReverbAddr, c_area >> 3);
    write(H_SPUrvolL, 0x8000);
    write(H_SPUrvolR, 0x7fff);
    const auto out = mix(3000);
    EXPECT_TRUE(contains(side(out, 0), c_left));
    EXPECT_TRUE(contains(side(out, 1), c_right));
}

// Two voices that are too loud together, and a reverb that brings them back into range on the
// right side: there would be more missing if the voices had a clamp of their own.
TEST_F(SPUMix, VoicesAndReverbShareOneClamp) {
    upload(c_area, std::vector<uint16_t>(c_areaSize, 0x6000));
    write(H_SPUReverbAddr, c_area >> 3);
    write(H_SPUrvolL, 0x7fff);
    write(H_SPUrvolR, 0x8000);
    write(H_SPUmvolL, 0x1fff);
    write(H_SPUmvolR, 0x1fff);
    playLevel(1);
    mix(4);
    playLevel(2);
    const auto out = mix(200);
    // 7FFFh through main volume 3FFEh / 8000h.
    EXPECT_EQ(out[2 * 199], (0x7fff * 0x3ffe) >> 15);
    EXPECT_NEAR(out[2 * 199 + 1], (2 * 0x7000 - 0x6000) / 2, 0x200);
}

// The lowest sample through the lowest main volume does not fit.
TEST_F(SPUMix, LowestMainVolumeSaturates) {
    write(H_SPUmvolL, 0x4000);
    write(H_SPUmvolR, 0x6000);
    const std::vector<uint16_t> loud(4, 0x3fff);
    playNoise(loud, loud, false);
    const auto out = mix(2000);
    const auto left = side(out, 0), right = side(out, 1);
    EXPECT_EQ(*std::max_element(left.begin(), left.end()), 32767);
    EXPECT_EQ(*std::min_element(left.begin(), left.end()), -32767);
    EXPECT_EQ(*std::max_element(right.begin(), right.end()), 16384);
    EXPECT_EQ(*std::min_element(right.begin(), right.end()), -16384);
}

// There is no work area address that turns the unit off.
TEST_F(SPUMix, TheReverbRunsAtAnyAddress) {
    write(H_RVBon1, 2);
    playLevel(1);
    mix(100);
    for (uint16_t base : {0x0000, 0x0001, 0x0200, 0x0201, 0xfffe, 0xffff}) {
        const int room = base < 0xfffe ? c_region : (0x80000 - base * 8) / 2;
        startTape(base < 0xfffe ? at(8, 0) : 0);
        const uint32_t tape = base * 8 + (base < 0xfffe ? 2 * 8 * c_region : 0);
        upload(tape, std::vector<uint16_t>(room));
        write(H_SPUReverbAddr, base);
        mix(2 * 100);
        EXPECT_NEAR(loud(download(tape, room)), std::min(room, 100), 1) << "base " << base;
    }
}

// EON counts at every sample, and SPUCNT bit 7 only stops the writes to the work area. The
// voice plays all along.
TEST_F(SPUMix, TheSendFollowsEon) {
    for (int voice : {1, 17}) {
        const uint32_t eon = voice < 16 ? H_RVBon1 : H_RVBon2;
        write(H_SPUctrl, 0xc000);
        playLevel(voice);
        mix(100);
        startTape(at(0, 8));
        mix(400);
        write(eon, 1 << (voice & 15));
        mix(600);
        write(eon, 0);
        mix(400);
        EXPECT_NEAR(loud(download(c_area, c_region)), 300, 4) << "voice " << voice;
        write(H_SPUoff1, 0xffff);
        write(H_SPUoff2, 0xffff);
        mix(100);
    }
}

TEST_F(SPUMix, SpucntBit7DoesNotStopTheSend) {
    write(H_RVBon1, 2);
    playLevel(1);
    mix(100);
    startTape(at(0, 8));
    mix(400);
    write(H_SPUctrl, 0xc000);
    mix(200);
    write(H_SPUctrl, 0xc080);
    // Had the input stopped, it would take the filter 20 samples to get back.
    mix(20);
    const auto tape = download(c_area, c_region);
    EXPECT_NEAR(loud(tape), 210, 2);
    EXPECT_GT(tape[32 + 300 + 1], 0x6000);
}

// An offset that runs past the end of RAM goes on from the start of the work area, once, and is
// not kept inside it. Writing mBASE goes back to the start, also when the value does not change.
TEST_F(SPUMix, ReverbAddresses) {
    write(H_RVBon1, 2);
    playLevel(1);
    mix(100);
    // Eight halfwords below the end of RAM.
    startTape((c_areaSize - 8) / 4);
    mix(2 * 20);
    EXPECT_NEAR(loud(download(c_area + c_areaSize * 2 - 16, 8)), 8, 1);
    EXPECT_NEAR(loud(download(c_area, c_region)), 12, 1);
    // Minus four halfwords is past the end too, and then the start counts twice.
    startTape(0xffff);
    mix(2 * 20);
    EXPECT_NEAR(loud(download(2 * c_area - 0x80000 - 8, 64)), 20, 1);
    EXPECT_EQ(loud(download(c_area, c_region)), 0);

    startTape(at(0, 8));
    mix(2 * 50);
    write(H_SPUReverbAddr, c_area >> 3);
    mix(2 * 50);
    EXPECT_NEAR(loud(download(c_area, c_region)), 50, 1);
}

// A voice whose envelope has ended still reads its sample, at the pitch it has now.
TEST_F(SPUMix, ASilentVoiceFollowsItsPitch) {
    playNoise({0x3fff}, {0x3fff}, false);
    mix(100);
    write(0x0c1a, 0);
    write(H_SPUoff1, 2);
    mix(200);
    const auto reads = [&] {
        write(H_SPUctrl, 0xc000);
        write(H_SPUirqAddr, (0x1080 + 32 * 16) >> 3);
        mix(100);
        write(H_SPUctrl, 0xc040);
        mix(64 * 28);
        return (m_spu->readRegister(H_SPUstat) & 0x40) != 0;
    };
    EXPECT_TRUE(reads());
    write(0x0c14, 0);
    EXPECT_FALSE(reads());
    write(0x0c14, 0x1000);
    EXPECT_TRUE(reads());
}

// The envelope goes on from a level written to ENVX, in the phase it is in. A voice that has ended is
// in its release, so it comes back and fades again. What ENVX says is what is heard.
TEST_F(SPUMix, WritingEnvx) {
    const auto envx = [&] { return static_cast<int16_t>(m_spu->readRegister(0x0c1c)); };
    playLevel(1);
    write(0x0c18, 0x00ff);
    write(0x0c1a, 0x1fdf);  // sustain and release hold their level
    mix(600);
    write(H_SPUmvolL, 0x3fff);
    const int full = mix(4)[2 * 3];
    for (const int level : {0x2000, 0x7000, -0x7000, 0}) {
        SCOPED_TRACE(level);
        write(0x0c1c, level);
        EXPECT_EQ(envx(), level);
        const int heard = mix(20)[2 * 19];
        EXPECT_NEAR(heard, full * level / 0x7ff7, 4);
        EXPECT_EQ(envx(), level);
    }
    write(0x0c1a, 0x1fc8);
    write(0x0c1c, 0x7000);
    write(H_SPUoff1, 2);
    mix(2000);
    EXPECT_EQ(envx(), 0);
    EXPECT_EQ(mix(20)[2 * 19], 0);
    write(0x0c1c, 0x6000);
    EXPECT_EQ(envx(), 0x6000);
    mix(200);
    const int fading = envx();
    EXPECT_GT(fading, 0x1000);
    EXPECT_LT(fading, 0x5f00);
    // What ENVX shows is heard two samples after the one that it belongs to.
    EXPECT_NEAR(mix(2)[2], full * fading / 0x7ff7, 100);
    mix(2000);
    EXPECT_EQ(envx(), 0);
    EXPECT_EQ(mix(20)[2 * 19], 0);

    // Only a key-on brings back a voice that an end block without repeat, or switching the SPU off,
    // has ended.
    const auto staysSilent = [&] {
        EXPECT_EQ(envx(), 0);
        write(0x0c1c, 0x6000);
        const auto out = mix(400);
        EXPECT_EQ(out[2 * 4], 0);
        EXPECT_EQ(out[2 * 399], 0);
        EXPECT_EQ(envx(), 0);
    };
    write(0x0c1a, 0x1fdf);
    write(H_SPUon1, 2);
    mix(100);
    write(H_SPUctrl, 0x4000);
    mix(4);
    write(H_SPUctrl, 0xc000);
    mix(4);
    staysSilent();
    std::vector<uint16_t> oneShot(8, 0x7777);
    oneShot[0] = 0x0100;
    upload(0x2000, oneShot);
    write(0x0c16, 0x2000 >> 3);
    // The key-on takes the start address from the mixer, which has to have seen it.
    mix(2);
    write(H_SPUon1, 2);
    mix(200);
    staysSilent();
}

// What ENVX says and what is heard agree in the corners too.
TEST_F(SPUMix, EnvxWritesThatDoNothing) {
    const auto envx = [&](int voice) { return m_spu->readRegister(0x0c0c + voice * 0x10); };
    const auto silent = [&](int voice) {
        EXPECT_EQ(envx(voice), 0);
        const auto out = mix(2000);
        EXPECT_TRUE(std::all_of(out.begin(), out.end(), [](int16_t v) { return v == 0; }));
    };
    int holds[2] = {};
    // A voice that was never keyed on, over RAM that would be heard.
    upload(0x0000, std::vector<uint16_t>(0x2000, 0x0044));
    write(0x0c20, 0x3fff);
    write(0x0c22, 0x3fff);
    write(0x0c24, 0x1000);
    write(0x0c2a, 0x1fdf);
    mix(4);
    write(0x0c2c, 0x6000);
    mix(4);
    silent(2);
    // One released down to 0, if the SPU was off since.
    playLevel(1);
    write(0x0c1a, 0);
    mix(100);
    write(H_SPUoff1, 2);
    mix(100);
    write(H_SPUctrl, 0x4000);
    mix(50);
    write(H_SPUctrl, 0xc000);
    mix(50);
    write(0x0c1a, 0x1fdf);
    write(0x0c1c, 0x6000);
    mix(4);
    silent(1);
    // One whose key-on is still to come.
    write(0x0c18, 0x7eff);  // attack, a step every 32768 samples
    write(H_SPUon1, 2);
    write(0x0c1c, 0x4000);
    mix(40);
    EXPECT_LE(envx(1), 7);
    EXPECT_LE(std::abs(mix(1)[0]), 7);
    // The level is held at 0 for the 4 samples after that too (SCPH-1001, 5501, 7001). The first
    // write that holds is the 5th or 6th sample's, depending on where in its slot the key-on came.
    write(0x0c18, 0x7fff);  // an attack that never steps
    write(0x0c1a, 0x1fdf);
    for (int parity = 0; parity < 2; parity++) {
        int first = -1;
        for (int after = 0; after < 9; after++) {
            SCOPED_TRACE(::testing::Message() << "parity " << parity << " after " << after);
            if ((m_sample ^ parity) & 1) mix(1);
            write(H_SPUon1, 2);
            if (after) mix(after);
            write(0x0c1c, 0x4000);
            mix(40);
            const int level = envx(1);
            EXPECT_TRUE(level == 0 || level == 0x4000);
            EXPECT_EQ(std::abs(mix(1)[0]) > 0x1000, level != 0);
            if (level && first < 0) first = after;
            EXPECT_EQ(level != 0, first >= 0);
        }
        holds[parity] = first;
    }
    EXPECT_EQ(std::min(holds[0], holds[1]), 5);
    EXPECT_EQ(std::max(holds[0], holds[1]), 6);
}

// The ENVX walk of a voice that nobody has looked at so far takes a new rate from its write on.
TEST_F(SPUMix, EnvxFollowsARateChange) {
    playLevel(1);
    write(0x0c18, (11 << 10) | 0xff);  // attack, +7 every sample
    mix(1000);
    write(0x0c18, 0x7fff);
    mix(1000);
    const int level = m_spu->readRegister(0x0c1c);
    EXPECT_NEAR(level, 7 * 1000, 7 * 8);
    EXPECT_NEAR(mix(1)[0], level * 0x7000 / 0x8000, 0x100);
}

// The compare is there as long as the voice reads the address: when the address is written after
// the enable, and after a state is loaded in the middle of a block.
TEST_F(SPUMix, TheInterruptComparesWhateverCameFirst) {
    write(H_SPUReverbAddr, 0xffff);
    const auto raised = [&] { return (m_spu->readRegister(H_SPUstat) & 0x40) != 0; };
    playNoise({0x3fff}, {0x3fff}, false);
    write(0x0c14, 0x0100);
    mix(500);
    // Block 1 plays from about 450 to 900.
    write(0x0c14, 0);
    write(H_SPUirqAddr, 0x4000 >> 3);
    write(H_SPUctrl, 0xc040);
    mix(100);
    EXPECT_FALSE(raised());
    write(H_SPUirqAddr, (0x1080 + 16) >> 3);
    mix(4);
    EXPECT_TRUE(raised());

    write(H_SPUctrl, 0xc000);
    write(H_SPUirqAddr, (0x1080 + 16 + 8) >> 3);
    mix(4);
    write(H_SPUctrl, 0xc040);
    mix(4);
    EXPECT_FALSE(raised());
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    m_spu->save(*state);
    m_spu->load(*state);
    write(0x0c14, 0x0100);
    mix(300);
    EXPECT_TRUE(raised());
}

// Key-ons and key-offs are taken in slots of two samples. A voice does not see the ones in the slot
// of its key-on or in the next one, so a note that is keyed off right after its key-on plays on.
// The counts are attack steps before the release, for a key-off 0 to 10 samples after the key-on,
// written on the first and on the second sample of a slot (SCPH-1001, 5501, 7001).
TEST_F(SPUMix, KeysRightAfterAKeyOnAreLost) {
    static constexpr int c_playsOn = -1;
    static constexpr int c_first[] = {c_playsOn, c_playsOn, c_playsOn, c_playsOn, 0, 0, 1, 1, 3, 3, 5};
    static constexpr int c_second[] = {c_playsOn, c_playsOn, c_playsOn, 0, 0, 1, 1, 3, 3, 5, 5};
    const auto envx = [&] { return m_spu->readRegister(0x0c1c); };
    playLevel(1);
    mix(100);
    const int full = mix(1)[0];
    write(0x0c18, (11 << 10) | 0xff);  // attack, +7 every sample
    const auto quiet = [&] {
        write(0x0c1a, 0);
        write(H_SPUoff1, 2);
        mix(8);
        ASSERT_EQ(envx(), 0);
        write(0x0c1a, 0x1fdf);  // a release that never steps
    };
    const auto keyOff = [&](int after) {
        quiet();
        write(H_SPUon1, 2);
        if (after) mix(after);
        write(H_SPUoff1, 2);
        mix(1000);
        const int level = envx();
        EXPECT_NEAR(mix(1)[0], full * level / 0x7ff7, 16) << after;
        mix(20);
        return envx() == level ? level / 7 : c_playsOn;
    };
    // Which sample of a slot this one is depends on nothing the program can see.
    if (m_sample & 1) mix(1);
    const bool second = keyOff(3) != c_playsOn;
    for (int parity = 0; parity < 2; parity++) {
        for (int after = 0; after <= 10; after++) {
            SCOPED_TRACE(::testing::Message() << "parity " << parity << " after " << after);
            // keyOff() takes 1029 samples and `after`.
            if ((m_sample ^ parity) & 1) mix(1);
            EXPECT_EQ(keyOff(after), (second != !!parity ? c_second : c_first)[after]);
        }
    }

    // A second key-on is lost the same way, and does not start the note over.
    const auto keyOnTwice = [&](int after) {
        quiet();
        write(H_SPUon1, 2);
        if (after) mix(after);
        write(H_SPUon1, 2);
        mix(200 - after);
        return envx() / 7;
    };
    if (m_sample & 1) mix(1);
    const int once = keyOnTwice(0);
    for (int after = 1; after <= 8; after++) {
        if (m_sample & 1) mix(1);
        const int count = keyOnTwice(after);
        if (after < 3) EXPECT_EQ(count, once) << after;
        if (after >= 4) EXPECT_LE(count, once - 4) << after;
    }

    // In one slot the key-on wins over a key-off that was there first.
    quiet();
    write(H_SPUoff1, 2);
    write(H_SPUon1, 2);
    mix(200);
    EXPECT_GE(envx(), 7 * 190);
}

// A start address written after the key-on counts until the voice has fetched its first header twice,
// 2 or 3 samples after the write, depending on where in its slot the key-on came (SCPH-1001, 5501, 7001).
TEST_F(SPUMix, AStartAddressRightAfterAKeyOnCounts) {
    const auto envx = [&] { return m_spu->readRegister(0x0c1c); };
    playLevel(1);  // a loop at 1080h
    std::vector<uint16_t> ends(8, 0x7777);
    ends[0] = 0x0100;
    upload(0x3000, ends);
    for (const bool toLoop : {false, true}) {
        int last[2] = {};
        for (int parity = 0; parity < 2; parity++) {
            for (int after = 0; after < 7; after++) {
                SCOPED_TRACE(::testing::Message() << toLoop << " parity " << parity << " after " << after);
                write(0x0c16, (toLoop ? 0x3000 : 0x1080) >> 3);
                mix(20);
                if ((m_sample ^ parity) & 1) mix(1);
                write(H_SPUon1, 2);
                if (after) mix(after);
                write(0x0c16, (toLoop ? 0x1080 : 0x3000) >> 3);
                mix(200);
                const bool plays = envx() != 0;
                EXPECT_EQ(mix(1)[0] != 0, plays);
                if (plays == toLoop) {
                    EXPECT_EQ(last[parity], after ? after - 1 : 0);
                    last[parity] = after;
                }
            }
        }
        EXPECT_EQ(std::min(last[0], last[1]), 2);
        EXPECT_EQ(std::max(last[0], last[1]), 3);
    }
}

// Voices 0 and 1 take it at an earlier place in the sample than the others: a write in its last quarter
// waits for the next one (SCPH-1001, 5501, 7001).
TEST_F(SPUMix, TheFirstTwoVoicesTakeAddressesEarly) {
    std::vector<uint16_t> ends(8, 0x7777);
    ends[0] = 0x0100;
    upload(0x3000, ends);
    const auto last = [&](int voice, int phase) {
        const uint32_t base = 0x0c00 + voice * 0x10;
        playLevel(voice);  // a loop at 1080h
        int last = -1;
        for (int after = 0; after < 7; after++) {
            write(base + 6, 0x3000 >> 3);
            mix(20);
            if (m_sample & 1) mix(1);
            write(H_SPUon1, 1 << voice);
            if (after) mix(after);
            m_emulator->m_cpu->m_regs.cycle += phase;
            write(base + 6, 0x1080 >> 3);
            m_emulator->m_cpu->m_regs.cycle -= phase;
            mix(200);
            const bool plays = m_spu->readRegister(base + 12) != 0;
            EXPECT_EQ(mix(1)[0] != 0, plays);
            if (plays) last = after;
        }
        write(base + 6, 0x3000 >> 3);
        write(H_SPUon1, 1 << voice);
        mix(200);
        return last;
    };
    const int usual = last(2, 100);
    EXPECT_GE(usual, 2);
    for (int voice : {0, 1, 2, 12}) {
        SCOPED_TRACE(voice);
        // The others still take it in the sample, and so a write at the start of it is not too late one later.
        EXPECT_EQ(last(voice, 0), voice < 2 ? usual : usual + 1);
        EXPECT_EQ(last(voice, 540), usual);
        EXPECT_EQ(last(voice, 700), voice < 2 ? usual - 1 : usual);
    }
}

// An address in the middle of a block leaves 12 samples of it. ENVX and the mixer agree on where that ends.
TEST_F(SPUMix, AddressesInTheMiddleOfABlock) {
    std::vector<uint16_t> data(4 * 8, 0x7777);
    for (int block = 0; block < 4; block++) data[block * 8] = 0;
    data[0] = 0x0300;
    // An end flag in the middle is not one.
    data[4] = 0x0100;
    data[2 * 8 + 4] = 0x0100;
    data[3 * 8] = 0x0100;
    upload(0x3000, data);
    write(0x0c10, 0x3fff);
    const auto length = [&](uint32_t start, uint32_t repeat) {
        silence(start, 0x1000);
        write(0x0c1e, repeat >> 3);
        mix(4);
        if (m_sample & 1) mix(1);
        write(H_SPUon1, 2);
        write(0x0c1e, repeat >> 3);
        mix(6);
        write(0x0c1e, repeat >> 3);
        EXPECT_EQ(m_spu->readRegister(0x0c1e), repeat >> 3);
        for (int i = 0; i < 10 && !m_spu->readRegister(0x0c1c); i++) mix(1);
        int count = 0;
        while (m_spu->readRegister(0x0c1c) && count < 1000) {
            mix(1);
            count++;
        }
        // Heard two samples later, and silent from then on.
        mix(3);
        EXPECT_EQ(mix(1)[0], 0);
        return count;
    };
    const int whole = length(0x3010, 0x3010);
    EXPECT_EQ(length(0x3018, 0x3010), whole - 16);
    EXPECT_EQ(length(0x3020, 0x3010), whole - 28);
    EXPECT_EQ(length(0x3028, 0x3010), whole - 28 - 16);
    // One block, and from the end of it to the repeat address.
    EXPECT_EQ(length(0x3000, 0x3020), whole);
    EXPECT_EQ(length(0x3000, 0x3028), whole - 16);
    EXPECT_EQ(length(0x3008, 0x3028), whole - 16 - 16);
}

// ENVX is worked out apart from the mixer. Both have to go by the same address in every sample, or a voice reads as
// ended that is heard, or the other way round.
TEST_F(SPUMix, EnvelopeAndSoundAgreeOnAddresses) {
    Random random{0x2468ace1};
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    int ended = 0, on = 0;
    for (int round = 0; round < 3000; round++) {
        constexpr uint32_t voices[] = {0, 1, 2, 15};
        const uint32_t voice = voices[random() % 4], base = 0x0c00 + voice * 0x10;
        const auto address = [&] { return uint16_t((0x3000 >> 3) + random() % 16); };
        std::vector<uint16_t> data(9 * 8, 0x7777);
        for (int half = 0; half < 18; half++) {
            constexpr uint16_t flags[] = {0, 0, 0x0100, 0x0300, 0x0300, 0x0400, 0x0700};
            // The one in the middle of a block is also data, and has to be heard.
            data[half * 4] = flags[random() % std::size(flags)] | (half & 1 ? 0x1011 : 0);
        }
        // The last one keeps a voice in here.
        data[8 * 8] = 0x0300;
        upload(0x3000, data);
        write(base, 0x3fff);
        write(base + 2, 0x3fff);
        write(base + 4, 0x800 + random() % 0x3000);
        write(base + 6, address());
        write(base + 8, 0x00ff);
        write(base + 10, 0x1fc0);
        write(base + 14, address());
        mix(20 + random() % 2);
        const int key = random() % 4;
        const int writes[] = {int(random() % 16), int(random() % 16), int(random() % 40), int(random() % 60)};
        // Reading ENVX brings it up to date, so some rounds do without for a while. Saving a state changes nothing.
        const int from = round % 2 ? 12 : 44, save = round % 3 ? -1 : int(random() % 40);
        const int off = round % 5 ? -1 : int(8 + random() % 32);
        std::string reads, sounds;
        for (int i = 0; i < 80; i++) {
            // The mixer is where the CPU is, as it is with its thread.
            int16_t out[2];
            m_spu->mixSynchronous(out, 1);
            sounds += out[0] ? '*' : '.';
            reads += i >= from && m_spu->readRegister(base + 12) ? '*' : '.';
            if (i == key) write(H_SPUon1, 1 << voice);
            for (int j = 0, phase = 0; j < 4; j++) {
                if (writes[j] != i) continue;
                constexpr int phases[] = {0, 300, 350, 379, 560, 580, 600, 700};
                const int later = std::max(phase, phases[random() % std::size(phases)]);
                m_emulator->m_cpu->m_regs.cycle += later - phase;
                phase = later;
                j == 3 ? write(base + 4, 0x400 + random() % 0x3400) : write(base + (j ? 14 : 6), address());
            }
            if (i == off) write(H_SPUoff1, 1 << voice);
            if (i == save) m_spu->save(*state);
            follow();
        }
        // From where the note is on. ENVX shows a level one sample before it is heard.
        ASSERT_EQ(reads.substr(from, 80 - from - 1), sounds.substr(from + 1)) << "round " << round;
        reads.back() == '*' ? on++ : ended++;
        write(base, 0);
        write(base + 2, 0);
        write(H_SPUoff1, 1 << 15 | 7);
        mix(10);
    }
    EXPECT_GT(ended, 300);
    EXPECT_GT(on, 300);
}

// An address counts from where the voice takes it: written before that, it is the same as at the end of the sample
// before.
TEST_F(SPUMix, AnAddressBeforeTheVoiceTakesIt) {
    Random random{0x1357abcd};
    auto start = std::make_unique<PCSX::SaveStates::SPU>(), state = std::make_unique<PCSX::SaveStates::SPU>();
    playLevel(15);
    mix(100);
    write(H_SPUoff1, 1 << 15);
    mix(100);
    std::array<int, 2> different = {};
    for (int round = 0; round < 3000; round++) {
        SCOPED_TRACE(round);
        constexpr uint32_t voices[] = {2, 3, 15, 23};
        const uint32_t voice = voices[random() % 4], base = 0x0c00 + voice * 0x10;
        const auto address = [&] { return uint16_t((0x3000 >> 3) + random() % 32); };
        std::vector<uint16_t> data(17 * 8);
        for (auto& half : data) half = random() >> 8;
        for (int block = 0; block < 17; block++) {
            constexpr uint16_t flags[] = {0, 0, 0x0100, 0x0300, 0x0300, 0x0400, 0x0700};
            data[block * 8] = flags[random() % std::size(flags)] | (random() & 0x3f);
        }
        data[16 * 8] = 0x0304;
        write(H_SPUctrl, 0xc000);
        upload(0x3000, data);
        write(base, 0x3fff);
        write(base + 2, 0x3fff);
        write(base + 4, 0x800 + random() % 0x3800);
        write(base + 6, address());
        write(base + 8, 0x00ff);
        write(base + 10, 0x1fc0);
        write(base + 14, address());
        write(H_SPUirqAddr, address() & (random() & 1 ? 0xfffe : 0xffff));
        mix(20 + random() % 2);
        write(H_SPUctrl, 0xc040);
        write(voice < 16 ? H_SPUon1 : H_SPUon2, 1 << (voice % 16));
        // A start address counts right after a key-on, so there is one shortly before the write.
        const bool starts = random() & 1, saves = random() & 1, uploads = random() & 1;
        const int length = random() % 60, keyOn = random() % (starts ? 5 : 20);
        for (int i = 0; i < length; i++) {
            mix(1);
        }
        catchUp();
        m_spu->save(*start);
        const uint64_t cycle = m_emulator->m_cpu->m_regs.cycle, sample = m_sample;
        const uint16_t to = address(), loop = address();
        const bool both = random() & 1;
        const uint32_t reg = base + (starts ? 6 : 14), phase = (random() >> 8) % (voice * 24 - 27);
        const auto writes = [&] {
            if (starts && both) write(base + 14, loop);
            write(reg, to);
        };
        std::vector<int> results[3];
        for (int how = 0; how < 3; how++) {
            m_emulator->m_cpu->m_regs.cycle = cycle;
            m_sample = sample;
            m_spu->load(*start);
            follow();
            const auto at = [&](uint32_t cycles, auto what) {
                m_emulator->m_cpu->m_regs.cycle += cycles;
                what();
                m_emulator->m_cpu->m_regs.cycle -= cycles;
            };
            for (int i = 0; i < 70; i++) {
                int16_t out[2];
                m_spu->mixSynchronous(out, 1);
                results[how].insert(results[how].end(), {out[0], out[1]});
                if (i == keyOn) write(voice < 16 ? H_SPUon1 : H_SPUon2, 1 << (voice % 16));
                // No voice reads it, but the ENVX walk goes up to the end of the sample for it.
                if (i == 4 && uploads) upload(0x6000, {data.begin(), data.begin() + 8});
                if (how == 0 && i == 3) at(700, writes);
                if (how == 0 && i == 4 && !starts) at(phase, [&] { EXPECT_EQ(m_spu->readRegister(reg), to); });
                if (how == 1 && i == 4) {
                    at(phase, [&] {
                        if (saves) {
                            m_spu->save(*state);
                            m_spu->load(*state);
                        }
                        writes();
                        if (saves) {
                            m_spu->save(*state);
                            m_spu->load(*state);
                        }
                        if (!starts) EXPECT_EQ(m_spu->readRegister(reg), to);
                    });
                }
                at(730, [&] {
                    const uint32_t registers[] = {base + 12, base + 14, H_SPUstat,
                                                  uint32_t(voice < 16 ? H_SPUMute1 : H_SPUMute2)};
                    for (const uint32_t r : registers) {
                        // The write itself shows from when it is made.
                        const bool shows = r != base + 14 || i > 4;
                        results[how].push_back(shows ? m_spu->readRegister(r) : 0);
                    }
                });
                follow();
            }
        }
        const auto at =
            std::mismatch(results[1].begin(), results[1].end(), results[0].begin()).first - results[1].begin();
        ASSERT_EQ(results[1], results[0]) << at / 6 << ":" << at % 6 << " " << voice << " " << starts << " " << length
                                          << " " << phase << " " << saves << uploads << both << keyOn;
        if (results[2] != results[0]) different[starts]++;
    }
    EXPECT_GT(different[0], 300);
    EXPECT_GT(different[1], 300);
}

// The pitch, and the PMON bit of the voice above, also count from where the voice takes them.
TEST_F(SPUMix, PitchAndModulationCountFromTheirPlace) {
    constexpr int c_voice = 15;
    constexpr uint32_t base = 0x0c00 + c_voice * 0x10;
    Random random{0x02468ace};
    std::vector<uint16_t> data(64 * 8);
    for (auto& half : data) half = random() >> 8;
    for (int block = 0; block < 64; block++) data[block * 8] = block == 63 ? 0x0304 : 0x0004;
    upload(0x3000, data);
    for (const uint32_t r : {base, base + 0x10}) {
        write(r, 0x3fff);
        write(r + 2, 0x3fff);
        write(r + 4, 0x1100);
        write(r + 6, 0x3000 >> 3);
        write(r + 8, 0x00ff);
        write(r + 10, 0x1fc0);
        write(r + 14, 0x3000 >> 3);
    }
    write(H_SPUon1, 1 << c_voice);
    write(H_SPUon2, 1);
    mix(101);
    catchUp();
    auto start = std::make_unique<PCSX::SaveStates::SPU>();
    m_spu->save(*start);
    const uint64_t cycle = m_emulator->m_cpu->m_regs.cycle, sample = m_sample;
    const auto play = [&](uint32_t reg, uint16_t value, int at, uint32_t phase) {
        m_emulator->m_cpu->m_regs.cycle = cycle;
        m_sample = sample;
        m_spu->load(*start);
        follow();
        mix(at);
        m_emulator->m_cpu->m_regs.cycle += phase;
        write(reg, value);
        m_emulator->m_cpu->m_regs.cycle -= phase;
        return mix(40);
    };
    struct Write {
        uint32_t reg;
        uint16_t value;
        uint32_t taken;
    };
    for (const auto& w : {Write{base + 4, 0x2300, 381}, Write{H_FMod2, 1, 373}}) {
        SCOPED_TRACE(w.reg);
        const auto now = play(w.reg, w.value, 10, 0), later = play(w.reg, w.value, 10, 760);
        EXPECT_NE(now, later);
        EXPECT_EQ(play(w.reg, w.value, 10, w.taken - 1), now);
        EXPECT_EQ(play(w.reg, w.value, 10, w.taken), later);
    }
}

// The rates are taken shortly before the step of the envelope shows in ENVX. A read in between still has the level
// from before, also in the sample that ends the voice.
TEST_F(SPUMix, ARateWrittenBeforeTheStepShows) {
    constexpr int c_voice = 15;
    constexpr uint32_t base = 0x0c00 + c_voice * 0x10;
    std::vector<uint16_t> data(4 * 8, 0x7777);
    for (int block = 0; block < 4; block++) data[block * 8] = block == 3 ? 0x0100 : 0;
    upload(0x3000, data);
    playLevel(c_voice);
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    int steps = 0, ends = 0;
    for (int length = 5; length < 130; length++) {
        std::array<std::array<int, 3>, 3> seen;
        for (int how = 0; how < 3; how++) {
            write(base + 6, 0x3000 >> 3);
            write(base + 8, 0x2fff);
            write(base + 10, 0x1fc0);
            write(H_SPUon1, 1 << c_voice);
            mix(length + ((m_sample + length) & 1));
            auto& cycle = m_emulator->m_cpu->m_regs.cycle;
            const auto from = cycle;
            cycle = from + 373;
            if (how > 0) write(base + 8, 0x2fff);
            for (int i = 0; i < 3; i++) {
                cycle = from + 374 + i;
                if (how == 2 && i == 0) {
                    m_spu->save(*state);
                    m_spu->load(*state);
                }
                seen[how][i] = m_spu->readRegister(base + 12);
            }
            cycle = from;
            mix(200);
        }
        EXPECT_EQ(seen[1], seen[0]) << length;
        EXPECT_EQ(seen[2], seen[0]) << length;
        if (seen[0][1] < seen[0][2]) steps++;
        if (seen[0][1] && !seen[0][2]) ends++;
    }
    EXPECT_GT(steps, 10);
    EXPECT_GT(ends, 0);
    // A level below 0, which a write to ENVX can give.
    for (const uint16_t level : {0x9000, 0xffff}) {
        playLevel(c_voice);
        write(base + 8, 0x7fff);
        mix(20);
        write(base + 12, level);
        mix(2);
        auto& cycle = m_emulator->m_cpu->m_regs.cycle;
        const auto from = cycle;
        cycle = from + 372;
        const int before = m_spu->readRegister(base + 12);
        EXPECT_GT(before, 0x7fff);
        cycle = from + 373;
        write(base + 8, 0x7fff);
        cycle = from + 374;
        m_spu->save(*state);
        m_spu->load(*state);
        cycle = from + 375;
        EXPECT_EQ(m_spu->readRegister(base + 12), before);
        cycle = from;
        mix(20);
    }
}

// A sweep that is written after VOLX has shown the step of its sample, and before the voice takes it, has that step
// still to come.
TEST_F(SPUMix, ASweepWrittenAfterAReadOfItsLevel) {
    constexpr int c_voice = 15;
    constexpr uint32_t base = 0x0c00 + c_voice * 0x10, volx = 0x0e00 + c_voice * 4;
    playLevel(c_voice);
    write(base, 0x8018);
    mix(100);
    const auto play = [&](bool reads, uint32_t phase) {
        write(base, 0);
        mix(4);
        write(base, 0x8018);
        mix(20);
        const uint64_t cycle = m_emulator->m_cpu->m_regs.cycle;
        m_emulator->m_cpu->m_regs.cycle = cycle + 377;
        if (reads) m_spu->readRegister(volx);
        m_emulator->m_cpu->m_regs.cycle = cycle + phase;
        write(base, 0x8014);
        m_emulator->m_cpu->m_regs.cycle = cycle;
        std::vector<uint16_t> levels;
        for (int i = 0; i < 8; i++) {
            m_emulator->m_cpu->m_regs.cycle += 700;
            levels.push_back(m_spu->readRegister(volx));
            m_emulator->m_cpu->m_regs.cycle -= 700;
            mix(1);
        }
        return levels;
    };
    EXPECT_LT(play(false, 380).back(), 0x7fff);
    EXPECT_NE(play(false, 380), play(false, 389));
    for (const uint32_t phase : {380, 388, 389, 500}) EXPECT_EQ(play(true, phase), play(false, phase)) << phase;
}

// Other writes to a voice between two key writes of one slot are not lost, and until the SPU looks
// at the keys, ENVX is the old note's.
TEST_F(SPUMix, WritesBetweenTwoKeyWrites) {
    const auto agree = [&](int voice) {
        // After the voice's turn, where its level changes.
        m_emulator->m_cpu->m_regs.cycle += 700;
        const int level = static_cast<int16_t>(m_spu->readRegister(0x0c0c + voice * 0x10));
        m_emulator->m_cpu->m_regs.cycle -= 700;
        // It is heard two samples after this one.
        EXPECT_NEAR(mix(3)[4], level * 0x7000 / 0x8000 * 0x3fff / 0x4000, 0x200) << voice;
        return level;
    };
    write(H_SPUmvolL, 0x3fff);
    write(H_SPUmvolR, 0x3fff);
    playLevel(1);
    write(0x0c1a, 0x1fdf);
    mix(2000);
    // A release that never steps goes over to one that does, but only from now on.
    write(H_SPUoff1, 2);
    write(0x0c1a, 0x481f);
    write(H_SPUon1, 4);
    mix(100);
    write(H_SPUoff1, 4);
    mix(3000);
    EXPECT_GT(agree(1), 0x7000);
    // The level.
    write(H_SPUoff1, 4);
    write(0x0c1c, 0x2000);
    write(H_SPUoff1, 2);
    mix(20);
    EXPECT_EQ(agree(1), 0x2000);
    // A new note over a playing one.
    write(0x0c1a, 0x1fdf);
    for (int parity = 0; parity < 2; parity++) {
        if ((m_sample ^ parity) & 1) mix(1);
        write(0x0c1c, 0x2000);
        write(H_SPUon1, 2);
        // The samples being made still have the old level.
        mix(2);
        for (int i = 0; i < 12; i++) agree(1);
        mix(100);
        EXPECT_GT(agree(1), 0x7000);
    }
}

// Keys the SPU has yet to look at, and a voice that is just starting, go through a state.
TEST_F(SPUMix, KeysAndStatesInTheSameSlot) {
    const auto envx = [&] { return m_spu->readRegister(0x0c1c); };
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    playLevel(1);
    for (int parity = 0; parity < 2; parity++) {
        for (int before = 0; before < 9; before++) {
            SCOPED_TRACE(::testing::Message() << "parity " << parity << " before " << before);
            // What it does without a state, and then with one.
            int level[2], heard[2];
            for (const bool saved : {false, true}) {
                write(0x0c18, (11 << 10) | 0xff);
                write(0x0c1a, 0);
                write(H_SPUoff1, 2);
                mix(50);
                write(0x0c1a, 0x1fdf);
                if ((m_sample ^ parity) & 1) mix(1);
                write(H_SPUon1, 2);
                if (before) mix(before);
                catchUp();
                if (saved) {
                    m_spu->save(*state);
                    m_spu->load(*state);
                }
                follow();
                mix(4);
                write(H_SPUoff1, 2);
                mix(500);
                level[saved] = envx();
                heard[saved] = mix(1)[0];
            }
            EXPECT_EQ(level[0], level[1]);
            EXPECT_EQ(heard[0], heard[1]);
        }
    }
    // A key-off.
    write(0x0c18, 0x00ff);
    write(H_SPUon1, 2);
    mix(100);
    write(0x0c1a, 0);
    write(H_SPUoff1, 2);
    catchUp();
    m_spu->save(*state);
    m_spu->load(*state);
    follow();
    mix(100);
    EXPECT_EQ(envx(), 0);
    EXPECT_EQ(mix(1)[0], 0);
}

// KON and KOFF are looked at every two samples: of two writes to the same half before that only the
// second counts, and a voice that was only in the first plays on as it was. The halves are apart
// (SCPH-1001, 5501, 7001).
TEST_F(SPUMix, ASecondKeyWriteReplacesTheFirst) {
    static constexpr int c_voices[] = {1, 2, 17};
    const auto base = [](int voice) { return 0x0c00 + voice * 0x10; };
    const auto playing = [&] {
        // What ENVX says is what is heard: with the other voices at volume 0, one at a time.
        unsigned voices = 0;
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) write(base(c_voices[j]), i == j ? 0x3fff : 0);
            const bool level = m_spu->readRegister(base(c_voices[i]) + 12) != 0;
            EXPECT_EQ(mix(8)[2 * 7] != 0, level) << c_voices[i];
            voices |= level << i;
        }
        return voices;
    };
    const auto start = [&](bool on) {
        for (int v : c_voices) {
            playLevel(v);
            write(base(v) + 10, 0);
            mix(4);
        }
        mix(100);
        if (!on) {
            write(H_SPUoff1, 6);
            write(H_SPUoff2, 2);
            mix(20);
        }
        ASSERT_EQ(playing(), on ? 7 : 0);
    };
    struct Case {
        uint32_t first, firstValue, second, secondValue;
        unsigned played;  // bit 0 for voice 1, bit 1 for voice 2, bit 2 for voice 17
    };
    static constexpr Case c_on[] = {{H_SPUon1, 2, H_SPUon1, 4, 2},
                                    {H_SPUon1, 2, H_SPUon1, 0, 0},
                                    {H_SPUon1, 2, H_SPUon2, 2, 5},
                                    {H_SPUon1, 2, H_SPUoff1, 0, 1}};
    static constexpr Case c_off[] = {{H_SPUoff1, 2, H_SPUoff1, 4, 5},
                                     {H_SPUoff1, 2, H_SPUoff1, 0, 7},
                                     {H_SPUoff1, 2, H_SPUoff2, 2, 2},
                                     {H_SPUoff1, 6, H_SPUon1, 4, 6}};
    for (const bool on : {false, true}) {
        for (const auto& c : on ? c_off : c_on) {
            SCOPED_TRACE(::testing::Message()
                         << std::hex << c.first << "=" << c.firstValue << " " << c.second << "=" << c.secondValue);
            start(on);
            write(c.first, c.firstValue);
            write(c.second, c.secondValue);
            mix(40);
            EXPECT_EQ(playing(), c.played);
            // Four samples apart both writes count.
            start(on);
            write(c.first, c.firstValue);
            mix(4);
            write(c.second, c.secondValue);
            mix(40);
            const unsigned both = (c.firstValue & 2 ? 1 : 0) | (c.firstValue & 4 ? 2 : 0);
            EXPECT_EQ(playing() & both, on ? (c.second == H_SPUon1 ? 2 : 0) : both);
        }
    }
}

// The SPU answers byte and word loads too.
TEST_F(SPUMix, RegistersReadAtEveryWidth) {
    ASSERT_NE(m_emulator->m_mem->init(), -1);
    auto& hw = *m_emulator->m_hw;
    std::unique_ptr<PCSX::SPUInterface> mine = std::move(m_spu);
    std::swap(m_emulator->m_spu, mine);
    hw.write16(0x1f801c14, 0x1234);
    hw.write16(0x1f801c16, 0x5678);
    EXPECT_EQ(hw.read16(0x1f801c14), 0x1234);
    EXPECT_EQ(hw.read32(0x1f801c14), 0x56781234);
    EXPECT_EQ(hw.read32(0xbf801c14), 0x56781234);
    EXPECT_EQ(hw.read8(0x1f801c14), 0x34);
    EXPECT_EQ(hw.read8(0x1f801c15), 0x12);
    std::swap(m_emulator->m_spu, mine);
    m_spu.reset(static_cast<PCSX::SPU::impl*>(mine.release()));
    m_emulator->m_mem->shutdown();
}

// Two voices, an envelope and main volume, started at different times, step on the same samples.
TEST_F(SPUMix, SweepsStepTogether) {
    playLevel(3);
    write(0x0c38, 0x44f0);  // attack, a step every 64 samples like the sweeps below
    write(H_SPUon1, 8);
    mix(37);
    write(0x0c10, 0x8000 | (0x11 << 2));
    mix(11);
    write(0x0c20, 0x8000 | (0x11 << 2));
    mix(29);
    write(H_SPUmvolL, 0);
    mix(2);
    write(H_SPUmvolL, 0x8000 | (0x11 << 2));
    mix(100);
    const auto levels = [&] {
        std::array<uint16_t, 4> now;
        size_t i = 0;
        // After the turns of the voices and the mix, where their registers change.
        m_emulator->m_cpu->m_regs.cycle += 750;
        for (uint32_t r : {0x0e04, 0x0e08, 0x0c3c, 0x0db8}) now[i++] = m_spu->readRegister(r);
        m_emulator->m_cpu->m_regs.cycle -= 750;
        return now;
    };
    int steps = 0;
    auto before = levels();
    for (int i = 0; i < 640; i++) {
        mix(1);
        const auto now = levels();
        const bool moved = now[0] != before[0];
        for (size_t v = 1; v < now.size(); v++) EXPECT_EQ(now[v] != before[v], moved) << v << " at " << i;
        steps += moved;
        before = now;
    }
    EXPECT_EQ(steps, 10);
}

// The start of a block raises the interrupt as long as the block plays, its second half only while
// samples 12 to 15 are read. 100h is 16 output samples for each one read.
TEST_F(SPUMix, TheInterruptComparesTheHalfwordBeingRead) {
    write(H_SPUReverbAddr, 0xffff);
    const auto window = [&](uint32_t address) {
        playNoise({0x3fff}, {0x3fff}, false);
        write(0x0c14, 0x0100);
        write(H_SPUirqAddr, address >> 3);
        int first = -1, last = -1;
        // A write counts from the sample after next, and the interrupt shows one after the read.
        for (int i = 0; i < 1400; i += 5) {
            write(H_SPUctrl, 0xc000);
            mix(1);
            write(H_SPUctrl, 0xc040);
            mix(4);
            if (!(m_spu->readRegister(H_SPUstat) & 0x40)) continue;
            if (first < 0) first = i;
            last = i;
        }
        write(H_SPUctrl, 0xc000);
        return std::pair{first, last};
    };
    const auto start = window(0x1080 + 16);
    const auto middle = window(0x1080 + 16 + 8);
    ASSERT_GE(start.first, 0);
    ASSERT_GE(middle.first, 0);
    EXPECT_NEAR(start.second - start.first, 28 * 16, 6);
    EXPECT_NEAR(middle.first - start.first, 12 * 16, 6);
    EXPECT_NEAR(middle.second - middle.first, 4 * 16, 6);
}

// The CPU goes by samplesWithoutIrq() to take an interrupt of the mixer's on time. No interrupt may come
// earlier than it says, and it should not take many looks to get to one.
TEST_F(SPUMix, TheNextInterruptIsKnown) {
    Random random{0x13579bdf};
    unsigned hits = 0, looks = 0, never = 0;
    for (int round = 0; round < 300; round++) {
        SCOPED_TRACE(::testing::Message() << "round " << round);
        const bool modulated = round % 4 == 3, reverbOnly = round % 4 == 2, reverbWrites = round % 8 >= 6;
        write(H_SPUctrl, 0xc000);
        std::vector<uint16_t> data(0x2000);
        for (size_t i = 0; i < data.size(); i++) data[i] = random();
        for (size_t block = 0; block < data.size(); block += 8) {
            const uint32_t dice = random() >> 24;
            data[block] = (dice < 16 ? 0x0100 : dice < 48 ? 0x0300 : dice < 96 ? 0x0400 : 0) | 2;
        }
        upload(0x4000, data);
        // Where it writes, it also writes over the blocks, and with large offsets below its area.
        const int offsetShift = reverbWrites ? 16 : 20;
        for (uint32_t i = 0; i < 32; i++) write(H_Reverb + i * 2, i < 2 || i > 9 ? random() >> offsetShift : 0);
        write(H_SPUReverbAddr, reverbWrites ? 0x400 + (random() >> 19) : 0x10000 - 0x400 - (random() >> 20));
        for (uint32_t ch = 0; ch < 24; ch++) {
            const uint32_t reg = 0x0c00 + ch * 16;
            write(reg, 0);
            write(reg + 2, 0);
            write(reg + 4, reverbOnly ? 0 : random() >> (17 + random() % 4));
            write(reg + 6, (0x4000 >> 3) + random() % 0x7e0);
            write(reg + 8, 0x00ff);
            write(reg + 10, 0x1fc0);
        }
        write(H_FMod1, modulated ? random() : 0);
        write(H_FMod2, modulated ? random() : 0);
        write(H_SPUon1, 0xffff);
        write(H_SPUon2, 0x00ff);
        mix(20 + random() % 1000);
        if (round % 3 == 0) {
            for (uint32_t ch = 0; ch < 24; ch++) write(0x0c0e + ch * 16, (0x4000 >> 3) + random() % 0x7e0);
        }
        mix(random() % 1000);
        write(H_SPUirqAddr, reverbOnly ? 0xf000 + (random() >> 20) : (0x4000 >> 3) + (random() >> 21));
        write(H_SPUctrl, reverbWrites ? 0xc0c0 : 0xc040);
        mix(2);
        const auto raised = [&] { return (m_spu->readRegister(H_SPUstat) & 0x40) != 0; };
        unsigned here = 0;
        for (uint64_t passed = 0; !raised() && passed < 20000;) {
            uint64_t none = m_spu->samplesWithoutIrq();
            if (none == UINT64_MAX) {
                never++;
                none = 20000;
            }
            for (uint64_t left = none; left; left -= std::min<uint64_t>(left, 500)) mix(std::min<uint64_t>(left, 500));
            ASSERT_FALSE(raised()) << "within " << none << " samples";
            mix(1);
            passed += none + 1;
            here++;
        }
        if (!raised() || !here) continue;
        hits++;
        looks += here;
    }
    EXPECT_GT(hits, 80);
    EXPECT_GT(never, 0);
    EXPECT_LT(looks, hits * 10);
    RecordProperty("hits", hits);
    RecordProperty("looks", looks);
}

// A voice reads 4 to 8 samples ahead of what it plays. In output samples from the first envelope step, times
// the pitch over 1000h: block n raises the interrupt at 28n - 8, its second half at 28n + 4, and an
// end block sets ENDX at 28n + 16. One output sample earlier than such a read, the repeat address moves to
// a block with the loop-start flag, and a voice that ends goes silent (SCPH-1001, 5501, 7001).
TEST_F(SPUMix, AVoiceReadsAhead) {
    write(H_SPUReverbAddr, 0xffff);
    write(0x0c10, 0x3fff);
    write(0x0c12, 0x3fff);
    write(0x0c18, 0x00ff);
    write(0x0c1a, 0x1fdf);
    write(0x0c16, 0x3000 >> 3);
    const auto play = [&](uint16_t pitch, int irq) {
        struct Times {
            int loop = -1, endx = -1, silent = -1, irq = -1;
        } times;
        write(H_SPUctrl, 0xc000);
        write(H_SPUirqAddr, irq < 0 ? 0xf000 : (0x3000 >> 3) + irq);
        silence(0x3000, pitch);
        write(0x0c1e, 0x5000 >> 3);
        mix(4);
        write(H_SPUon1, 2);
        write(H_SPUctrl, 0xc040);
        while (!m_spu->readRegister(0x0c1c)) mix(1);
        for (int j = 0; j < 2000; j++) {
            if (times.loop < 0 && m_spu->readRegister(0x0c1e) == 0x3010 >> 3) times.loop = j;
            if (times.endx < 0 && (m_spu->readRegister(H_SPUMute1) & 2)) times.endx = j;
            if (times.silent < 0 && !m_spu->readRegister(0x0c1c)) times.silent = j;
            if (times.irq < 0 && (m_spu->readRegister(H_SPUstat) & 0x40)) times.irq = j;
            mix(1);
        }
        return times;
    };
    for (const uint16_t end : {0x0100, 0x0300}) {
        std::vector<uint16_t> data(5 * 8, 0x1111);
        for (int block = 0; block < 5; block++) data[block * 8] = 0;
        data[8] = 0x0400;
        data[3 * 8] = end;
        upload(0x3000, data);
        for (const int pitch : {0x0100, 0x0400, 0x1000, 0x2000}) {
            SCOPED_TRACE(::testing::Message() << std::hex << "end " << end << " pitch " << pitch);
            const auto when = [&](int samples) { return samples * 0x1000 / pitch; };
            const auto flags = play(pitch, -1);
            // The registers show the mixer a sample late here, but for ENVX.
            EXPECT_NEAR(flags.loop, when(20) - 1, 1);
            EXPECT_NEAR(flags.endx, when(100), 1);
            EXPECT_EQ(flags.silent, end == 0x0100 ? when(100) - 1 : -1);
            for (int unit = 1; unit < 8; unit++) {
                EXPECT_NEAR(play(pitch, unit).irq, when(unit & 1 ? 14 * unit - 10 : 14 * unit - 8), 1) << unit;
            }
        }
    }
}

// The SPU goes by the header as it is in RAM. At a pitch of 100h block 2 is read from sample 767 on, its last
// halfword at 1151, and block 3 at 1215. Consoles took the new flags at once, up to each of these (SCPH-1001,
// 5501, 7001).
TEST_F(SPUMix, AHeaderChangedWhileItsBlockIsRead) {
    write(H_SPUReverbAddr, 0xffff);
    write(0x0c18, 0x00ff);
    write(0x0c1a, 0x1fdf);
    write(0x0c16, 0x3000 >> 3);
    write(0x0c14, 0x0100);
    struct Seen {
        int loop = -1, endx = -1, silent = -1, next = -1;
    };
    const auto play = [&](uint16_t from, uint16_t to, int at) {
        std::vector<uint16_t> data(4 * 8, 0x1111);
        for (int block = 0; block < 4; block++) data[block * 8] = 0;
        data[2 * 8] = from;
        data[3 * 8] = 0x0300;
        Seen seen;
        write(H_SPUctrl, 0xc000);
        silence(0x3000, 0x0100);
        write(0x0c1e, 0x5000 >> 3);
        upload(0x3000, data);
        write(H_SPUirqAddr, 0x3030 >> 3);
        mix(4);
        write(H_SPUon1, 2);
        while (!m_spu->readRegister(0x0c1c)) mix(1);
        if (from != 0x0400 && to != 0x0400) write(0x0c1e, 0x5000 >> 3);
        write(H_SPUctrl, 0xc040);
        for (int j = 0; j < 1400; j++) {
            if (j == at) {
                upload(0x3020, {to});
                write(H_SPUctrl, 0xc040);
            }
            if (seen.loop < 0 && m_spu->readRegister(0x0c1e) == 0x3020 >> 3) seen.loop = j;
            if (seen.endx < 0 && (m_spu->readRegister(H_SPUMute1) & 2)) seen.endx = j;
            if (seen.silent < 0 && !m_spu->readRegister(0x0c1c)) seen.silent = j;
            if (seen.next < 0 && (m_spu->readRegister(H_SPUstat) & 0x40)) seen.next = j;
            mix(1);
        }
        return seen;
    };
    const auto check = [&](uint16_t from, uint16_t to, int at, const Seen& expected) {
        SCOPED_TRACE(::testing::Message() << std::hex << from << " to " << to << " at " << std::dec << at);
        const auto seen = play(from, to, at);
        EXPECT_NEAR(seen.loop, expected.loop, expected.loop < 0 ? 0 : 3);
        EXPECT_NEAR(seen.endx, expected.endx, expected.endx < 0 ? 0 : 3);
        EXPECT_NEAR(seen.silent, expected.silent, expected.silent < 0 ? 0 : 3);
        EXPECT_NEAR(seen.next, expected.next, expected.next < 0 ? 0 : 3);
    };
    // loop, ENDX, silent, block 3
    check(0x0000, 0x0100, 1140, {-1, 1151, 1150, -1});
    check(0x0000, 0x0100, 1180, {-1, -1, 1180, -1});
    check(0x0000, 0x0100, 1225, {-1, -1, -1, 1215});
    check(0x0100, 0x0000, 1140, {-1, -1, -1, 1215});
    check(0x0100, 0x0000, 1180, {-1, 1151, 1150, 1215});
    check(0x0100, 0x0000, 1225, {-1, 1151, 1150, -1});
    check(0x0000, 0x0300, 1140, {-1, 1151, -1, -1});
    check(0x0000, 0x0300, 1180, {-1, -1, -1, -1});
    check(0x0300, 0x0000, 1180, {-1, 1151, -1, 1215});
    check(0x0300, 0x0100, 1180, {-1, 1151, 1180, -1});
    check(0x0000, 0x0400, 700, {767, -1, -1, 1215});
    check(0x0000, 0x0400, 1000, {1000, -1, -1, 1215});
    check(0x0000, 0x0400, 1225, {-1, -1, -1, 1215});
}

// A voice keyed on again reads on in its old sample up to the slot of the key-on, that one included. A
// loop start read there still moves the repeat address, unless that was written (SCPH-1001, 5501, 7001).
TEST_F(SPUMix, AKeyOnWhileTheOldSampleReadsItsLoopStart) {
    write(H_SPUReverbAddr, 0xffff);
    write(0x0c10, 0x3fff);
    write(0x0c18, 0x00ff);
    write(0x0c1a, 0x1fdf);
    std::vector<uint16_t> data(4 * 8, 0x1111);
    for (int block = 0; block < 4; block++) data[block * 8] = 0;
    data[3 * 8] = 0x0300;
    upload(0x4000, data);
    data[8] = 0x0400;
    upload(0x3000, data);
    // Where the second note goes on at its end: the loop of the first one, or this, which ends.
    data[0] = 0x0100;
    upload(0x5000, data);
    const auto play = [&](int again, uint16_t before, uint16_t after, uint16_t second = 0x4000) {
        silence(0x3000, 0x1000);
        write(0x0c16, 0x3000 >> 3);
        write(0x0c1e, 0x5000 >> 3);
        mix(4);
        if (m_sample & 1) mix(1);
        write(H_SPUon1, 2);
        while (!m_spu->readRegister(0x0c1c)) mix(1);
        write(0x0c16, second >> 3);
        if (before) write(0x0c1e, before);
        mix(again);
        write(H_SPUon1, 2);
        if (after) write(0x0c1e, after);
        // The last sample the old note was heard in, counted like `again`.
        int gone = again;
        while (true) {
            // Read with the mixer level with the CPU, as its thread is.
            catchUp();
            const bool on = m_spu->readRegister(0x0c1c) != 0;
            follow();
            if (!on) break;
            gone++;
        }
        mix(8);
        return std::make_pair(gone, m_spu->readRegister(0x0c1e));
    };
    // Undisturbed, the repeat address moves at 18.
    for (int again = 10; again < 30; again++) {
        SCOPED_TRACE(::testing::Message() << "again after " << again);
        const auto seen = play(again, 0, 0);
        EXPECT_EQ(seen.second, (seen.first >= 18 ? 0x3010 : 0x5000) >> 3) << seen.first;
        // ENVX goes by the same address as the mixer.
        mix(300);
        const bool on = m_spu->readRegister(0x0c1c) != 0;
        EXPECT_EQ(on, seen.first >= 18);
        EXPECT_EQ(mix(1)[0] != 0, on);
        EXPECT_EQ(play(again, 0x0a10, 0).second, 0x0a10);
        EXPECT_EQ(play(again, 0, 0x0a20).second, 0x0a20);
        // The new note's own loop start is not held off by a write that early.
        EXPECT_EQ(play(again, 0, 0x0a20, 0x3010).second, 0x3010 >> 3);
    }
}

// A header, or a start address, that changes while a key-on reads it. Where the note goes on is the same
// for the mixer and for ENVX.
TEST_F(SPUMix, ChangesWhileAKeyOnReadsTheHeader) {
    std::vector<uint16_t> block(8, 0x7777);
    const auto put = [&](uint32_t address, uint16_t header) {
        block[0] = header;
        upload(address, block);
    };
    write(0x0c10, 0x3fff);
    int loops = 0, ends = 0;
    for (int kind = 0; kind < 3; kind++) {
        for (int n = 0; n < 14; n++) {
            SCOPED_TRACE(::testing::Message() << "kind " << kind << " after " << n / 2 << " parity " << n % 2);
            silence(0x3000, 0x1000);
            put(0x3000, kind == 1 ? 0x0300 : 0x0700);
            put(0x4000, 0x0300);
            put(0x5000, 0x0100);
            write(0x0c1e, 0x5000 >> 3);
            mix(4);
            if ((m_sample ^ n) & 1) mix(1);
            write(H_SPUon1, 2);
            if (n / 2) mix(n / 2);
            // Sound RAM changes at once, after everything up to now has been mixed.
            catchUp();
            if (kind == 2) {
                write(0x0c16, 0x4000 >> 3);
                write(0x0c16, 0x3000 >> 3);
                write(0x0c16, 0x4000 >> 3);
            } else {
                put(0x3000, kind == 1 ? 0x0700 : 0x0300);
            }
            follow();
            mix(300);
            const bool on = m_spu->readRegister(0x0c1c) != 0;
            EXPECT_EQ(mix(1)[0] != 0, on);
            (on ? loops : ends)++;
        }
    }
    EXPECT_GT(loops, 0);
    EXPECT_GT(ends, 0);
}

// Volume sweeps go through a state with the level they had, for the mixer and for VOLX.
TEST_F(SPUMix, SweepsGoThroughAState) {
    playLevel(3);
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    std::array<std::vector<int>, 2> seen;
    for (const bool saved : {false, true}) {
        write(0x0c30, 0);
        write(H_SPUmvolL, 0);
        while (m_sample % 0x8000) mix(1);
        write(0x0c30, 0xab4a);
        write(H_SPUmvolL, 0x8000 | (0x0e << 2) | 2);
        mix(301);
        catchUp();
        if (saved) {
            m_spu->save(*state);
            m_spu->load(*state);
        }
        follow();
        for (int i = 0; i < 40; i++) {
            const int heard = mix(9)[0];
            seen[saved].insert(seen[saved].end(), {heard, m_spu->readRegister(0x0e0c), m_spu->readRegister(0x0db8)});
        }
    }
    EXPECT_EQ(seen[0], seen[1]);
}

// A new sample over one that has ended, with nobody having looked at the voice in between.
TEST_F(SPUMix, AnUploadOverAFinishedVoice) {
    std::vector<uint16_t> ends(4 * 8, 0x1111), loops(4 * 8, 0x1111);
    for (int block = 0; block < 4; block++) {
        ends[block * 8] = block == 3 ? 0x0100 : 0;
        loops[block * 8] = block == 3 ? 0x0300 : block == 0 ? 0x0400 : 0;
    }
    for (const bool dma : {true, false}) {
        upload(0x3000, ends);
        write(0x0c14, 0x1000);
        write(0x0c16, 0x3000 >> 3);
        write(0x0c18, 0x00ff);
        write(0x0c1a, 0x1fdf);
        write(H_SPUon1, 2);
        mix(1000);
        if (dma) {
            upload(0x3000, loops);
        } else {
            write(H_SPUaddr, 0x3000 >> 3);
            for (const uint16_t halfword : loops) write(H_SPUdata, halfword);
            write(H_SPUctrl, 0xc010);
            mix(3);
            write(H_SPUctrl, 0xc000);
        }
        EXPECT_EQ(m_spu->readRegister(0x0c1c), 0);
        mix(100);
        EXPECT_EQ(m_spu->readRegister(0x0c1c), 0);
    }
}

// The interrupt shows a sample after the read. A key-on in between does not lose it.
TEST_F(SPUMix, AnInterruptOwedAtAKeyOn) {
    write(H_SPUReverbAddr, 0xffff);
    std::vector<uint16_t> data(4 * 8, 0x1111);
    for (int block = 0; block < 4; block++) data[block * 8] = block == 3 ? 0x0300 : 0;
    upload(0x3000, data);
    upload(0x5000, data);
    write(0x0c14, 0x1000);
    write(0x0c18, 0x00ff);
    write(0x0c1a, 0x1fdf);
    int seen = 0;
    for (int after = 15; after < 40; after++) {
        write(H_SPUctrl, 0xc000);
        write(H_SPUirqAddr, 0x3010 >> 3);
        write(0x0c16, 0x3000 >> 3);
        silence(0x3000, 0x1000);
        write(H_SPUon1, 2);
        while (!m_spu->readRegister(0x0c1c)) mix(1);
        write(H_SPUctrl, 0xc040);
        mix(after);
        write(0x0c16, 0x5000 >> 3);
        write(H_SPUon1, 2);
        mix(8);
        const bool fired = m_spu->readRegister(H_SPUstat) & 0x40;
        // Block 1 is read 20 samples in: once it has been, whatever comes after.
        if (seen) EXPECT_TRUE(fired) << after;
        seen += fired;
    }
    EXPECT_GE(seen, 18);
}

// A state from before the voices read ahead, taken in the last block of a one-shot. The note ends, for
// the mixer and for ENVX.
TEST_F(SPUMix, AnOlderStateInTheLastBlock) {
    using PCSX::SPU::AdpcmDecoder;
    using namespace PCSX::SPU::Chan;
    playLevel(3, 0x5000);
    write(0x0c1e, 0x5000 >> 3);
    std::vector<uint16_t> data(4 * 8, 0x7777);
    for (int block = 0; block < 4; block++) data[block * 8] = block == 3 ? 0x0100 : 0;
    upload(0x3000, data);
    write(0x0c10, 0x3fff);
    write(0x0c14, 0x1000);
    write(0x0c16, 0x3000 >> 3);
    write(0x0c18, 0x00ff);
    write(0x0c1a, 0x1fdf);
    write(H_SPUon1, 2);
    mix(60);
    catchUp();
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    for (const bool walk : {true, false}) {
        m_spu->save(*state);
        auto& voice = state->get<PCSX::SaveStates::Channels>().value[1].get<PCSX::SaveStates::Data>();
        for (int i = AdpcmDecoder::kVersionSlot; i < AdpcmDecoder::kSavedSlots; i++) voice.get<SB>().value[i].value = 0;
        voice.get<CurrPtr>().value = AdpcmDecoder::kStoppedOffset;
        voice.get<LoopPtr>().value = 0x5000;
        voice.get<SBPos>().value = 10;
        auto& checkpoints = state->get<PCSX::SaveStates::EnvelopeCheckpoints>();
        checkpoints.value[1].get<PCSX::SaveStates::ECPReadout>().value = 0;
        if (!walk) checkpoints.count = 0;
        m_spu->load(*state);
        follow();
        EXPECT_GT(m_spu->readRegister(0x0c1c), 0x7000);
        mix(40);
        EXPECT_EQ(m_spu->readRegister(0x0c1c), 0);
        write(0x0c30, 0);
        write(0x0c32, 0);
        mix(4);
        EXPECT_NEAR(mix(1)[0], 0, 2);
        write(0x0c30, 0x3fff);
        write(H_SPUon1, 2);
        mix(60);
        catchUp();
    }
}

// So does pitch modulation: the voice below shortens the way round the sample.
TEST_F(SPUMix, ASilentVoiceIsModulated) {
    playNoise({0x3fff}, {0x3fff}, false);
    mix(100);
    write(0x0c1a, 0);
    write(H_SPUoff1, 2);
    playLevel(0, 0x1080 + 64 * 16);
    write(0x0c14, 0x0800);
    // The reverb unit reads its way through RAM too, and raises the same interrupt.
    write(H_SPUReverbAddr, 0xffff);
    write(H_SPUirqAddr, (0x1080 + 32 * 16) >> 3);
    mix(200);
    const auto round = [&] {
        int samples = 0;
        for (int i = 0; i < 2; i++) {
            write(H_SPUctrl, 0xc000);
            mix(100);
            write(H_SPUctrl, 0xc040);
            for (samples = 100; samples < 8000 && !(m_spu->readRegister(H_SPUstat) & 0x40); samples += 25) mix(25);
        }
        return samples;
    };
    EXPECT_NEAR(round(), 64 * 28 * 2, 60);
    write(H_FMod1, 2);
    EXPECT_NEAR(round(), 64 * 28 * 2 * 0x8000 / 0xf000, 60);
    write(H_FMod1, 0);
    round();
    EXPECT_NEAR(round(), 64 * 28 * 2, 60);
}

// SPUCNT bit 14 takes a voice out of the mix and out of the reverb input at once, and brings it back
// the same way, whatever its pitch. The capture buffer never notices.
TEST_F(SPUMix, MuteIsAfterTheCapture) {
    playLevel(1);
    write(0x0c14, 0x0200);
    write(H_RVBon1, 2);
    mix(600);
    startTape(at(0, 8));
    mix(400);
    write(H_SPUctrl, 0x8080);
    auto out = mix(400);
    EXPECT_EQ(out[2 * 2], 0);
    EXPECT_EQ(out[2 * 399], 0);
    EXPECT_EQ(out[2 * 2 + 1], 0);
    EXPECT_EQ(out[2 * 399 + 1], 0);
    mix(200);
    EXPECT_EQ(loud(download(0x800, 512)), 512);
    write(H_SPUctrl, 0xc080);
    out = mix(200);
    EXPECT_GT(out[2 * 2], 0x6000);
    EXPECT_GT(out[2 * 2 + 1], 0x6000);
    write(H_SPUctrl, 0xc000);
    EXPECT_NEAR(loud(download(c_area, c_region)), 300, 3);
}

TEST_F(SPUMix, MuteTakesNoiseToo) {
    playLevel(2);
    write(H_Noise1, 4);
    write(H_SPUctrl, 0xff00);
    mix(300);
    const auto silent = [](const std::vector<int16_t>& out) {
        return std::all_of(out.begin(), out.end(), [](int16_t v) { return v == 0; });
    };
    EXPECT_FALSE(silent(mix(300)));
    write(H_SPUctrl, 0xbf00);
    mix(2);
    EXPECT_TRUE(silent(mix(300)));
}

// SPUCNT bit 15 at 0 ends every voice, and it takes a new key-on to hear one again.
TEST_F(SPUMix, SwitchingTheSpuOffEndsTheVoices) {
    const auto envx = [&] { return m_spu->readRegister(0x0c1c); };
    playLevel(1);
    mix(100);
    EXPECT_GT(envx(), 0x7000);
    write(H_SPUctrl, 0x4000);
    mix(3);
    auto out = mix(100);
    EXPECT_EQ(out[0], 0);
    EXPECT_EQ(out[2 * 99 + 1], 0);
    EXPECT_EQ(envx(), 0);
    write(H_SPUctrl, 0xc000);
    out = mix(100);
    EXPECT_EQ(out[2 * 99], 0);
    EXPECT_EQ(envx(), 0);
    write(H_SPUon1, 2);
    out = mix(100);
    EXPECT_GT(out[2 * 99], 0x6000);
    EXPECT_GT(envx(), 0x7000);
    // Off and on again between two samples.
    write(H_SPUctrl, 0x4000);
    write(H_SPUctrl, 0xc000);
    out = mix(100);
    EXPECT_GT(out[2 * 99], 0x6000);
    EXPECT_GT(envx(), 0x7000);
}

// A write of anything to one half of ENDX clears it, and leaves the other one.
TEST_F(SPUMix, AWriteClearsEndx) {
    playNoise({0x3fff}, {0x3fff}, false);
    const auto endx = [&](uint32_t reg) { return static_cast<uint16_t>(m_spu->readRegister(reg)); };
    for (uint16_t value : {0x0000, 0xffff, 0x0001}) {
        for (int half = 0; half < 2; half++) {
            const uint32_t here = half ? H_SPUMute2 : H_SPUMute1, there = half ? H_SPUMute1 : H_SPUMute2;
            for (int ch : {1, 17}) {
                write(0x0c06 + ch * 16, (0x1080 + 63 * 16) >> 3);
                write(0x0c04 + ch * 16, 0x1000);
            }
            write(H_SPUon1, 2);
            write(H_SPUon2, 2);
            mix(60);
            for (int ch : {1, 17}) write(0x0c04 + ch * 16, 0);
            mix(4);
            ASSERT_EQ(endx(here) & 2, 2);
            ASSERT_EQ(endx(there) & 2, 2);
            write(here, value);
            mix(2);
            EXPECT_EQ(endx(here), 0);
            EXPECT_EQ(endx(there) & 2, 2);
        }
    }
}

// A key-on takes hold on an odd sample, one to three after the write. The SPU has to be on by the voice's turn in
// it. What ENVX says is what is heard.
TEST_F(SPUMix, AKeyOnNeedsTheSpuOn) {
    playLevel(1);
    for (int phase = 0; phase < 2; phase++) {
        for (const bool after : {false, true}) {
            for (int late = 0; late < 6; late++) {
                SCOPED_TRACE(testing::Message() << phase << " " << after << " " << late);
                write(H_SPUctrl, 0x4000);
                mix(20 + ((m_sample & 1) != static_cast<unsigned>(phase)));
                write(H_SPUon1, 2);
                if (late) mix(late);
                if (after) m_emulator->m_cpu->m_regs.cycle += 400;
                write(H_SPUctrl, 0xc000);
                if (after) m_emulator->m_cpu->m_regs.cycle -= 400;
                const bool heard = mix(100)[2 * 99] != 0;
                EXPECT_EQ(m_spu->readRegister(0x0c1c) != 0, heard);
                if (late + after < 3) EXPECT_TRUE(heard);
                if (late + after > 3) EXPECT_FALSE(heard);
            }
        }
    }
}

// The readout goes on, and a key-on while the SPU is off sends it back to the start of the sample.
TEST_F(SPUMix, TheReadoutGoesOnWhileTheSpuIsOff) {
    write(H_SPUReverbAddr, 0xffff);
    for (const bool rekeyed : {false, true}) {
        playNoise({0x3fff}, {0x3fff}, false);
        write(H_SPUirqAddr, (0x1080 + 32 * 16) >> 3);
        mix(700);
        write(H_SPUctrl, 0x4040);
        mix(100);
        if (rekeyed) write(H_SPUon1, 2);
        mix(300);
        EXPECT_EQ(m_spu->readRegister(H_SPUstat) & 0x40, 0);
        write(H_SPUctrl, 0xc040);
        int samples = 0;
        for (; samples < 4000 && !(m_spu->readRegister(H_SPUstat) & 0x40); samples += 10) mix(10);
        // Block 32 comes 896 samples after the key-on, 1100 of them were counted here already.
        EXPECT_NEAR(samples, rekeyed ? 896 - 300 : 1792 + 896 - 1100, 40);
        write(H_SPUctrl, 0xc000);
    }
}

// What is in the reverb already goes on playing.
TEST_F(SPUMix, MuteLeavesTheReverb) {
    upload(c_area, std::vector<uint16_t>(c_areaSize, 0x6000));
    write(H_SPUReverbAddr, c_area >> 3);
    write(H_SPUrvolL, 0x7fff);
    write(H_SPUrvolR, 0x7fff);
    write(H_SPUctrl, 0x8000);
    const auto out = mix(100);
    EXPECT_GT(out[2 * 99], 0x5000);
    EXPECT_GT(out[2 * 99 + 1], 0x5000);
}

// A pitch counts from the voice's turn in the sample on, 24 cycles for each voice after voice 0. ENVX, which the
// CPU side works out by itself, has to see the same end of the sample as is heard.
TEST_F(SPUMix, APitchCountsFromTheTurnOfItsVoice) {
    // Sixteen blocks of a level, and no repeat.
    std::vector<uint16_t> blocks(16 * 8, 0x7777);
    for (int b = 0; b < 16; b++) blocks[b * 8] = b == 0 ? 0x0400 : b == 15 ? 0x0100 : 0;
    // Samples from the write to the last one heard, and to the first one where ENVX is 0.
    const auto run = [&](int voice, uint32_t cycles) {
        // The key-on is taken on every other sample.
        mix(20 + (m_sample & 1));
        upload(0x1080, blocks);
        const uint32_t base = 0x0c00 + voice * 0x10;
        write(base + 0, 0x3fff);
        write(base + 2, 0x3fff);
        write(base + 4, 0x3fff);
        write(base + 6, 0x1080 >> 3);
        write(base + 8, 0x000f);
        write(base + 10, 0x1fc0);
        write(H_SPUon1, 1 << voice);
        mix(60);
        m_emulator->m_cpu->m_regs.cycle += cycles;
        write(base + 4, 0x1000);
        m_emulator->m_cpu->m_regs.cycle -= cycles;
        int heard = 0, envelope = 0;
        for (int i = 1; i < 600; i++) {
            const auto out = mix(1);
            if (out[0]) heard = i;
            if (m_spu->readRegister(base + 12)) envelope = i;
        }
        EXPECT_GT(heard, 50);
        // ENVX is read before the voice's turn, and is 0 two samples before the first silent one.
        EXPECT_EQ(envelope + 2, heard);
        return heard;
    };
    EXPECT_EQ(run(1, 170), run(1, 700));
    EXPECT_EQ(run(15, 170), run(15, 700) + 3);
    EXPECT_EQ(run(15, 170), run(1, 170) + 3);
    EXPECT_EQ(run(0, 8), run(0, 170) + 3);
    EXPECT_EQ(run(0, 170), run(1, 170));
}

// A voice stopped by pitch 0 holds what the pitch counter had got to. That runs ahead of the sound: written after the
// voice's turn it is the last sample heard, and before it the one before that.
TEST_F(SPUMix, PitchZeroHoldsTheLastSampleHeard) {
    // A saw of sixteen levels.
    std::vector<uint16_t> blocks(16 * 8, 0);
    for (int b = 0; b < 16; b++) {
        blocks[b * 8] = b == 0 ? 0x0400 : b == 15 ? 0x0300 : 0;
        for (int h = 1; h < 8; h++) {
            for (int n = 0; n < 4; n++) blocks[b * 8 + h] |= ((b * 28 + (h - 1) * 4 + n) & 15) << (4 * n);
        }
    }
    for (const uint32_t pitch : {0x1000, 0x0400, 0x2c00}) {
        for (const uint32_t cycles : {170, 700}) {
            mix(20 + (m_sample & 1));
            upload(0x1080, blocks);
            constexpr uint32_t base = 0x0c00 + 15 * 0x10;
            write(base + 0, 0x3fff);
            write(base + 2, 0x3fff);
            write(base + 4, pitch);
            write(base + 6, 0x1080 >> 3);
            write(base + 8, 0x000f);
            write(base + 10, 0x1fc0);
            write(H_SPUon1, 1 << 15);
            mix(100);
            m_emulator->m_cpu->m_regs.cycle += cycles;
            write(base + 4, 0);
            m_emulator->m_cpu->m_regs.cycle -= cycles;
            const auto after = mix(50);
            // after[2] is what the voice had for the sample of the write.
            const int last = cycles == 170 ? 1 : 2, held = after[2 * last];
            EXPECT_NE(after[2 * (last - 1)], held);
            for (int i = last + 1; i < 50; i++) EXPECT_EQ(after[2 * i], held) << pitch << " " << cycles << " " << i;
        }
    }
}

// A pitch written before the voice's turn is the same as one written after its turn a sample earlier, but for the
// sample in between, which is out already. Steps of up to 3FFFh take more than the four samples that are read at
// a time, and going back takes samples the voice is past already. A state taken in between changes nothing.
TEST_F(SPUMix, APitchBeforeTheTurnCatchesUp) {
    std::vector<uint16_t> blocks(24 * 8, 0);
    uint32_t noise = 1;
    for (int b = 0; b < 24; b++) {
        blocks[b * 8] = b == 0 ? 0x0400 : b == 23 ? 0x0300 : 0;
        for (int h = 1; h < 8; h++) blocks[b * 8 + h] = (noise = noise * 1664525 + 1013904223) >> 16;
    }
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    constexpr uint32_t base = 0x0c00 + 15 * 0x10;
    const auto play = [&](uint16_t from, uint16_t to, int at, bool before, bool reload) {
        mix(20 + (m_sample & 1));
        upload(0x1080, blocks);
        write(base + 0, 0x3fff);
        write(base + 2, 0x3fff);
        write(base + 4, from);
        write(base + 6, 0x1080 >> 3);
        write(base + 8, 0x000f);
        write(base + 10, 0x1fc0);
        write(H_SPUon1, 1 << 15);
        mix(40 + at - (before ? 0 : 1));
        const uint32_t cycles = before ? 170 : 700;
        m_emulator->m_cpu->m_regs.cycle += cycles;
        write(base + 4, to);
        m_emulator->m_cpu->m_regs.cycle -= cycles;
        if (!before) mix(1);
        if (reload) {
            mix(1);
            catchUp();
            m_spu->save(*state);
            // Another voice's worth of samples in between.
            mix(100);
            m_spu->load(*state);
            follow();
            // catchUp() has had the first sample.
            return mix(59);
        }
        auto out = mix(61);
        out.erase(out.begin(), out.begin() + 2);
        return out;
    };
    constexpr uint16_t pitches[][2] = {
        {0x0400, 0x3fff}, {0x1000, 0x3800}, {0x2000, 0}, {0x3fff, 0x0100}, {0x3000, 0x2c00}};
    // The simple interpolation has no way back for its ramp.
    for (const int mode : {2, 3, 0}) {
        m_spu->setCfg(nlohmann::json{{"SPU", {{"Interp", mode}}}});
        for (const auto& pitch : pitches) {
            for (int at = 0; at < 16; at++) {
                const auto wanted = play(pitch[0], pitch[1], at, false, false);
                EXPECT_EQ(play(pitch[0], pitch[1], at, true, false), wanted)
                    << mode << " " << pitch[0] << " " << pitch[1] << " " << at;
                if (at < 4) {
                    const std::vector<int16_t> rest(wanted.begin() + 2, wanted.end());
                    EXPECT_EQ(play(pitch[0], pitch[1], at, true, true), rest) << "reloaded " << pitch[1] << " " << at;
                }
            }
        }
    }
}

// Right after a key-on there is nothing to go back to but silence, whatever the voice played before.
TEST_F(SPUMix, APitchBeforeTheTurnAfterAKeyOn) {
    constexpr uint32_t base = 0x0c00 + 15 * 0x10;
    upload(0x2000, {0x0700, 0x7777, 0x7777, 0x7777, 0x7777, 0x7777, 0x7777, 0x7777});
    for (const int mode : {0, 1, 2, 3}) {
        m_spu->setCfg(nlohmann::json{{"SPU", {{"Interp", mode}}}});
        for (int at = 0; at < 12; at++) {
            std::vector<int16_t> out[2];
            for (const bool loud : {false, true}) {
                playLevel(15);
                // One that plays nothing but 0 has nothing to leave behind.
                if (!loud) upload(0x1080, {0x0700, 0, 0, 0, 0, 0, 0, 0});
                mix(200 + (m_sample & 1));
                write(base + 6, 0x2000 >> 3);
                write(H_SPUon1, 1 << 15);
                mix(at);
                write(base + 4, 0);
                out[loud] = mix(30);
                write(base + 4, 0x1000);
            }
            // The old note is heard until the SPU looks at the key-on, and the envelopes are a few steps apart.
            for (size_t i = 2 * std::max(0, 4 - at); i < out[0].size(); i++) {
                EXPECT_NEAR(out[0][i], out[1][i], 64) << mode << " " << at << " " << i;
            }
        }
    }
}

// An older state has no steps to go back on, but the one the voice takes all the time.
TEST_F(SPUMix, APitchAfterAnOlderState) {
    using namespace PCSX::SPU;
    std::vector<uint16_t> blocks(24 * 8, 0);
    uint32_t noise = 1;
    for (int b = 0; b < 24; b++) {
        blocks[b * 8] = b == 0 ? 0x0400 : b == 23 ? 0x0300 : 0;
        for (int h = 1; h < 8; h++) blocks[b * 8 + h] = (noise = noise * 1664525 + 1013904223) >> 16;
    }
    playLevel(15);
    upload(0x1080, blocks);
    write(0x0cf0, 0x3fff);
    write(0x0cf4, 0x1000);
    mix(100);
    catchUp();
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    m_spu->save(*state);
    std::vector<int16_t> out[2];
    for (const bool older : {false, true}) {
        auto& voice = state->get<PCSX::SaveStates::Channels>().value[15].get<PCSX::SaveStates::Data>();
        for (unsigned i = 0; older && i < 2 + Interpolator::kSavedHistory; i++) {
            voice.get<Chan::SB>().value[Interpolator::kSteppedSlot + i].value = 0;
        }
        m_spu->load(*state);
        follow();
        write(0x0cf4, 0x3800);
        out[older] = mix(40);
    }
    EXPECT_EQ(out[0], out[1]);
}

// Values no SPU has saved do not take the mixer out of its buffers, nor out of sound RAM.
TEST_F(SPUMix, ADamagedState) {
    using namespace PCSX::SPU;
    playLevel(15);
    write(0x0cf4, 0x1000);
    write(H_SPUon1, 1 << 15);
    mix(3);
    catchUp();
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    const auto damaged = [&](auto change) {
        m_spu->save(*state);
        change(state->get<PCSX::SaveStates::Channels>().value[15].get<PCSX::SaveStates::Data>());
        m_spu->load(*state);
        follow();
        mix(300);
        write(H_SPUon1, 1 << 15);
        mix(300);
        catchUp();
    };
    for (const int32_t value : {0x7fff0000, -0x7fff0000}) {
        damaged([&](auto& voice) { voice.template get<Chan::spos>().value = value; });
        damaged([&](auto& voice) { voice.template get<Chan::sinc>().value = value; });
    }
    for (const int32_t value : {-2, 0x80000, 0x7ffff}) {
        damaged([&](auto& voice) { voice.template get<Chan::StartPtr>().value = value; });
        damaged([&](auto& voice) { voice.template get<Chan::CurrPtr>().value = value; });
        damaged([&](auto& voice) {
            voice.template get<Chan::CurrPtr>().value = value;
            voice.template get<Chan::SB>().value[AdpcmDecoder::kKeyOnAgeSlot].value = 4;
        });
        damaged([&](auto& voice) { voice.template get<Chan::SB>().value[AdpcmDecoder::kBlockSlot].value = value + 1; });
    }
    for (const int32_t value : {INT32_MIN, INT32_MAX}) {
        const auto walk = [&](auto change) {
            damaged([&](auto&) { change(state->get<PCSX::SaveStates::EnvelopeCheckpoints>().value[15]); });
        };
        walk([&](auto& cp) { cp.template get<PCSX::SaveStates::ECPLeft>().value = value; });
        walk([&](auto& cp) { cp.template get<PCSX::SaveStates::ECPPos>().value = value; });
        walk([&](auto& cp) { cp.template get<PCSX::SaveStates::ECPPitchStep>().value = value; });
    }
    // A manual write that is still moving, in a mode for DMA.
    write(H_SPUctrl, 0xc020);
    damaged([&](auto&) {
        const uint64_t now = m_emulator->m_cpu->m_regs.cycle;
        state->get<PCSX::SaveStates::SPUTransferKind>().value = static_cast<uint32_t>(Transfer::Kind::Manual);
        state->get<PCSX::SaveStates::SPUTransferStart>().value = now + 100;
        state->get<PCSX::SaveStates::SPUTransferCount>().value = 32;
        state->get<PCSX::SaveStates::SPUTransferBlock>().value = 0;
        state->get<PCSX::SaveStates::SPUFifoCount>().value = 32;
    });
    write(H_SPUctrl, 0xc000);
    // And it still plays.
    playLevel(15);
    mix(200);
    EXPECT_GT(m_spu->readRegister(0x0cfc), 0x7000);
}

// It moves what the voice reads like one written after the turn in the sample before: ENDX, the end of the
// sample and IRQ9 come when they come then.
TEST_F(SPUMix, APitchBeforeTheTurnMovesTheReads) {
    // Four blocks, no repeat.
    std::vector<uint16_t> blocks(4 * 8, 0x5555);
    for (int b = 0; b < 4; b++) blocks[b * 8] = b == 0 ? 0x0400 : b == 3 ? 0x0100 : 0;
    // The reverb reads its area whatever SPUCNT says, and would raise the interrupt too.
    write(H_SPUReverbAddr, 0xffff);
    constexpr uint32_t base = 0x0c00 + 15 * 0x10;
    // What the CPU sees after each sample.
    const auto play = [&](uint16_t from, uint16_t to, int at, uint32_t irq, bool before) {
        mix(20 + (m_sample & 1));
        write(H_SPUctrl, 0xc000);
        upload(0x1080, blocks);
        write(H_SPUirqAddr, irq >> 3);
        write(base + 0, 0x3fff);
        write(base + 4, from);
        write(base + 6, 0x1080 >> 3);
        write(base + 8, 0x000f);
        write(base + 10, 0x1fc0);
        write(H_SPUon1, 1 << 15);
        mix(14);
        write(H_SPUctrl, 0xc040);
        mix(at + (before ? 1 : 0));
        const uint32_t cycles = before ? 170 : 700;
        m_emulator->m_cpu->m_regs.cycle += cycles;
        write(base + 4, to);
        m_emulator->m_cpu->m_regs.cycle -= cycles;
        if (!before) mix(1);
        std::vector<uint32_t> seen;
        for (int i = 0; i < 130; i++) {
            mix(1);
            seen.push_back((m_spu->readRegister(H_SPUstat) & 0x40) | (m_spu->readRegister(H_SPUMute1) >> 15) |
                           uint32_t(m_spu->readRegister(base + 12)) << 16);
        }
        // Ends the voice, wherever it is.
        write(H_SPUctrl, 0);
        return seen;
    };
    struct Write {
        uint16_t from, to;
        int until;
    };
    // The last one goes on past the end of the sample.
    constexpr Write writes[] = {{0x1000, 0, 40}, {0x3000, 0x0100, 40}, {0x1000, 0x3800, 125}};
    int late = 0;
    for (const int mode : {2, 0}) {
        m_spu->setCfg(nlohmann::json{{"SPU", {{"Interp", mode}}}});
        for (const auto& w : writes) {
            for (int at = 0; at < w.until; at++) {
                for (const uint32_t irq : {0x1098, 0x10a0}) {
                    const auto wanted = play(w.from, w.to, at, irq, false);
                    EXPECT_EQ(play(w.from, w.to, at, irq, true), wanted)
                        << mode << " " << w.from << " " << w.to << " " << at << " " << irq;
                    late += !(wanted.front() & 0x40) && (wanted.back() & 0x40);
                }
            }
        }
    }
    // The interrupt came after the write in some.
    EXPECT_GT(late, 20);
}

// From which sample on a write is heard, by whether the voice's turn in the sample of the write is still to
// come (SCPH-1001, 5501, 7001; nugget tests/spu/voice-turns).
TEST_F(SPUMix, WritesCountFromTheTurnOfTheVoice) {
    constexpr int c_voice = 15;
    constexpr uint32_t base = 0x0c00 + c_voice * 0x10;
    // 0 is the sample the write is made in.
    const auto heard = [&](uint32_t reg, uint16_t value, uint32_t cycles, int which = 0) {
        write(H_SPUctrl, 0xc000);
        write(H_SPUmvolL, 0x3fff);
        write(H_SPUmvolR, 0x3fff);
        write(H_Noise1, 0);
        playLevel(c_voice);
        mix(100);
        m_emulator->m_cpu->m_regs.cycle += cycles;
        write(reg, value);
        m_emulator->m_cpu->m_regs.cycle -= cycles;
        const auto out = side(mix(20), which);
        return static_cast<int>(std::find_if(out.begin(), out.end(), [&](int16_t v) { return v != out[0]; }) -
                                out.begin());
    };
    struct Write {
        uint32_t reg;
        uint16_t value;
        int before, after;
        uint32_t taken;
    };
    constexpr Write c_writes[] = {
        {H_Noise1, 1 << c_voice, 1, 2, 376},
        {base + 12, 0x1000, 1, 2, 373},
        {base + 0, 0x1000, 2, 3, 389},
        {base + 10, 0x4000, 2, 3, 373},  // a sustain that falls at once
    };
    for (const auto& w : c_writes) {
        EXPECT_EQ(heard(w.reg, w.value, 0), w.before) << std::hex << w.reg;
        EXPECT_EQ(heard(w.reg, w.value, w.taken - 1), w.before) << std::hex << w.reg;
        EXPECT_EQ(heard(w.reg, w.value, w.taken), w.after) << std::hex << w.reg;
        EXPECT_EQ(heard(w.reg, w.value, 760), w.after) << std::hex << w.reg;
    }
    // Bit 15 of SPUCNT stops a voice at its turn.
    EXPECT_EQ(heard(H_SPUctrl, 0x4000, 0), 2);
    EXPECT_EQ(heard(H_SPUctrl, 0x4000, 370), 2);
    EXPECT_EQ(heard(H_SPUctrl, 0x4000, 380), 3);
    // Main volume and the mute bit are taken late in the sample, on the right at cycle 704 and on the left at
    // 736.
    EXPECT_EQ(heard(H_SPUctrl, 0x8000, 720), 1);
    EXPECT_EQ(heard(H_SPUctrl, 0x8000, 736), 2);
    EXPECT_EQ(heard(H_SPUmvolL, 0x1000, 720), 2);
    EXPECT_EQ(heard(H_SPUmvolL, 0x1000, 736), 3);
    EXPECT_EQ(heard(H_SPUctrl, 0x8000, 700, 1), 1);
    EXPECT_EQ(heard(H_SPUctrl, 0x8000, 708, 1), 2);
    EXPECT_EQ(heard(H_SPUmvolR, 0x1000, 700, 1), 2);
    EXPECT_EQ(heard(H_SPUmvolR, 0x1000, 708, 1), 3);
}

// A volume register is looked at once per sample: a fixed level does not show before that, and is lost when a sweep
// comes after it in the same sample (SCPH-5501 and 7001).
TEST_F(SPUMix, AVolumeIsTakenOncePerSample) {
    struct Volume {
        uint32_t reg, level;
        uint32_t turn;
    };
    constexpr Volume c_volumes[] = {
        {0x0c00, 0x0e00, 16}, {0x0c12, 0x0e06, 40}, {0x0d70, 0x0e5c, 568}, {H_SPUmvolL, H_SPUmvolxL, 736}};
    playLevel(1);
    for (const auto& [reg, level, turn] : c_volumes) {
        SCOPED_TRACE(testing::Message() << std::hex << reg);
        const auto at = [&](uint32_t cycle, auto what) {
            m_emulator->m_cpu->m_regs.cycle += cycle;
            const uint16_t result = what();
            m_emulator->m_cpu->m_regs.cycle -= cycle;
            return result;
        };
        const auto put = [&](uint16_t value) {
            write(reg, value);
            return 0;
        };
        const auto get = [&] { return m_spu->readRegister(level); };
        for (const bool apart : {false, true}) {
            write(reg, 0x1000);
            mix(10);
            EXPECT_EQ(get(), 0x2000);
            at(0, [&] { return put(0); });
            EXPECT_EQ(at(turn - 12, get), 0x2000);
            if (apart) {
                EXPECT_EQ(at(turn + 12, get), 0);
                mix(1);
            }
            at(0, [&] { return put(0x802c); });  // up 7 a sample
            const auto out = mix(100);
            EXPECT_NEAR(get(), (apart ? 0 : 0x2000) + 700, 7);
            if (reg == H_SPUmvolL) EXPECT_EQ(out[2 * 90] > 0x1000, !apart);
        }
    }
}

// Writes that wait for their sample are applied in order when there is no mixing in between: before a state is saved,
// and when the clock jumps.
TEST_F(SPUMix, WaitingWritesKeepTheirOrder) {
    const auto at = [&](uint32_t cycles, uint32_t reg, uint16_t value) {
        m_emulator->m_cpu->m_regs.cycle += cycles;
        write(reg, value);
        m_emulator->m_cpu->m_regs.cycle -= cycles;
    };
    for (const bool jump : {false, true}) {
        SCOPED_TRACE(jump);
        write(H_SPUctrl, 0xc000);
        write(H_SPUmvolL, 0x3fff);
        playLevel(0);
        mix(100);
        // A fixed level, and a slow sweep from there a sample later.
        write(0x0c00, 0);
        mix(1);
        at(100, 0x0c00, 0x8050);
        // The mute bit, and off again a sample later.
        at(750, H_SPUctrl, 0x8000);
        mix(1);
        at(100, H_SPUctrl, 0xc000);
        if (jump) {
            m_sample += 60000;
            m_emulator->m_cpu->m_regs.cycle = m_sample * (PCSX::Emulator::m_psxClockSpeed / 44100);
            write(H_SPUmvolR, 0x3fff);
        } else {
            auto state = std::make_unique<PCSX::SaveStates::SPU>();
            m_spu->save(*state);
        }
        const auto out = mix(40);
        EXPECT_LT(out[2 * 39], 0x100);
        EXPECT_GT(out[2 * 39 + 1], 0x4000);
    }
}

// A write that counts from the next sample on still does with a state saved in between, in the SPU that goes on and in
// one that loads it.
TEST_F(SPUMix, AStateKeepsTheWritesThatWait) {
    using namespace PCSX::SaveStates;
    Random random{0x1234567};
    constexpr uint32_t base = 0x0c00;
    fillArea(0x5a5a1, 2);
    for (uint32_t i = 0; i < 10; i++) write(H_Reverb + i * 2, 0x3000 + i * 0x111);
    for (uint32_t i = 10; i < 30; i++) write(H_Reverb + i * 2, at(i, 0));
    write(H_Reverb + 60, 0x4000);
    write(H_Reverb + 62, 0x5000);
    write(H_SPUReverbAddr, c_area >> 3);
    write(H_SPUrvolL, 0x3000);
    write(H_SPUrvolR, 0x2000);
    playNoise({0x3000, 0x2000, 0x1000}, {0x1000, 0x3000, 0x2000}, true);
    write(H_SPUctrl, 0xc080);
    // Voices 0 and 1 take their addresses early. Here they start on them, and voice 2 is on its way to a repeat.
    mix(300);
    catchUp();
    auto start = std::make_unique<SPU>(), state = std::make_unique<SPU>();
    m_spu->save(*start);
    const uint64_t cycle = m_emulator->m_cpu->m_regs.cycle, sample = m_sample;
    std::vector<uint32_t> registers = {H_SPUmvolL, H_SPUmvolR, H_SPUrvolL, H_SPUrvolR, H_SPUctrl,      H_SPUctrl,
                                       H_Noise1,   H_Noise1,   H_RVBon1,   H_RVBon1,   H_SPUReverbAddr};
    for (uint32_t ch = 0; ch < 4; ch++) {
        for (const uint32_t r : {0, 2, 4, 6, 8, 10, 12, 14}) registers.push_back(base + ch * 0x10 + r);
    }
    for (uint32_t i = 0; i < 32; i++) registers.push_back(H_Reverb + i * 2);
    int different = 0;
    size_t waited = 0;
    for (int round = 0; round < 1500; round++) {
        struct Write {
            unsigned phase;
            uint32_t reg;
            uint16_t value;
        };
        std::array<Write, 4> writes;
        for (auto& w : writes) {
            w = {(random() >> 8) % 760, registers[(random() >> 8) % registers.size()], uint16_t(random() >> 8)};
            if (w.reg == H_SPUctrl) w.value = (w.value & 0x4080) | 0x8000;
            const uint32_t r = w.reg & 0x0f;
            // Somewhere in the noise.
            if (w.reg < 0x0d80 && (r == 6 || r == 14)) w.value = (0x1080 >> 3) + w.value % 100;
        }
        std::sort(writes.begin(), writes.end(), [](const auto& a, const auto& b) { return a.phase < b.phase; });
        const bool key = random() & 0x100;
        const unsigned lead = (random() >> 8) % 6;
        std::vector<int16_t> outs[3];
        std::vector<uint16_t> reads[3];
        std::string names;
        for (int how = 0; how < 3; how++) {
            m_emulator->m_cpu->m_regs.cycle = cycle;
            m_sample = sample;
            m_spu->load(*start);
            if (key) write(H_SPUon1, 3);
            follow();
            const auto one = [&] {
                int16_t out[2];
                m_spu->mixSynchronous(out, 1);
                outs[how].insert(outs[how].end(), out, out + 2);
            };
            for (unsigned i = 0; i < lead; i++) {
                one();
                follow();
            }
            one();
            const uint64_t now = m_emulator->m_cpu->m_regs.cycle;
            for (const auto& w : writes) {
                m_emulator->m_cpu->m_regs.cycle = now + w.phase;
                write(w.reg, w.value);
                if (how == 0) names += fmt::format(" {}:{:x}={:x}", w.phase, w.reg, w.value);
            }
            if (how > 0) m_spu->save(*state);
            if (how == 1) waited += state->get<SPULateField>().get<SPULateWrites>().value.size();
            if (how == 2) m_spu->load(*state);
            m_emulator->m_cpu->m_regs.cycle = now;
            follow();
            for (int i = 0; i < 30; i++) {
                one();
                for (uint32_t ch = 0; ch < 4; ch++) {
                    for (const uint32_t r : {base + ch * 0x10 + 12, base + ch * 0x10 + 14, 0x0e00 + ch * 4}) {
                        reads[how].push_back(m_spu->readRegister(r));
                    }
                }
                reads[how].push_back(m_spu->readRegister(0x0db8));
                reads[how].push_back(m_spu->readRegister(0x0dba));
                follow();
            }
        }
        ASSERT_EQ(outs[1], outs[0]) << "saved, round " << round << " " << key << lead << names;
        ASSERT_EQ(reads[1], reads[0]) << "saved, round " << round << " " << key << lead << names;
        ASSERT_EQ(outs[2], outs[0]) << "loaded, round " << round << " " << key << lead << names;
        ASSERT_EQ(reads[2], reads[0]) << "loaded, round " << round << " " << key << lead << names;
    }
    EXPECT_GT(waited, 1500);
}

// Before its turn a voice's ENVX is still the one of the sample before. A write to its repeat address, or a state saved
// then, does not change that, nor what a write to the envelope does after it.
TEST_F(SPUMix, TheReadoutGetsAheadOfEnvx) {
    constexpr uint32_t base = 0x0c00 + 23 * 0x10;
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    int rising = 0;
    mix(20);
    catchUp();
    auto start = std::make_unique<PCSX::SaveStates::SPU>();
    m_spu->save(*start);
    const uint64_t cycle = m_emulator->m_cpu->m_regs.cycle, sample = m_sample;
    for (const int then : {0, 8, 10, 12}) {
        std::vector<uint16_t> levels[3];
        for (int how = 0; how < 3; how++) {
            m_emulator->m_cpu->m_regs.cycle = cycle;
            m_sample = sample;
            m_spu->load(*start);
            playLevel(23);
            // 7 steps up of a quarter of the range in 32 samples, then down.
            write(base + 8, 0x1c8f);
            write(base + 10, 0x5fc8);
            write(H_SPUon2, 1 << 7);
            for (int i = 0; i < 60; i++) {
                int16_t out[2];
                m_spu->mixSynchronous(out, 1);
                levels[how].push_back(m_spu->readRegister(base + 12));
                if (how == 1) write(base + 14, 0x1080 >> 3);
                if (how == 2) m_spu->save(*state);
                levels[how].push_back(m_spu->readRegister(base + 12));
                rising += levels[how].back() > 0 && levels[how].back() < 0x7000;
                if (then && i == 20) write(base + then, then == 12 ? 0x1000 : then == 8 ? 0x007f : 0x9fc0);
                levels[how].push_back(m_spu->readRegister(base + 12));
                m_emulator->m_cpu->m_regs.cycle += 700;
                levels[how].push_back(m_spu->readRegister(base + 12));
                m_emulator->m_cpu->m_regs.cycle -= 700;
                follow();
            }
        }
        EXPECT_EQ(levels[1], levels[0]) << then;
        EXPECT_EQ(levels[2], levels[0]) << then;
    }
    EXPECT_GT(rising, 100);
}

// The end of a sample found ahead of ENVX, and a state whose ENVX nobody has read for long.
TEST_F(SPUMix, TheReadoutFindsTheEndAheadOfEnvx) {
    constexpr uint32_t base = 0x0c00 + 23 * 0x10;
    std::vector<uint16_t> blocks(40 * 8, 0x1111);
    for (int b = 0; b < 40; b++) blocks[b * 8] = b == 0 ? 0x0400 : b == 39 ? 0x0100 : 0;
    upload(0x4000, blocks);
    mix(20);
    catchUp();
    auto start = std::make_unique<PCSX::SaveStates::SPU>(), state = std::make_unique<PCSX::SaveStates::SPU>();
    m_spu->save(*start);
    const uint64_t cycle = m_emulator->m_cpu->m_regs.cycle, sample = m_sample;
    const auto play = [&] {
        m_emulator->m_cpu->m_regs.cycle = cycle;
        m_sample = sample;
        m_spu->load(*start);
        write(base + 4, 0x1000);
        write(base + 6, 0x4000 >> 3);
        write(base + 8, 0x00ff);
        write(base + 10, 0x1fc0);
        write(H_SPUon2, 1 << 7);
    };
    const auto next = [&] {
        int16_t out[2];
        m_spu->mixSynchronous(out, 1);
    };
    const auto envx = [&] { return m_spu->readRegister(base + 12); };
    play();
    int last = 0;
    for (int i = 0; i < 1300; i++) {
        next();
        if (envx()) last = i;
        follow();
    }
    ASSERT_GT(last, 1000);
    ASSERT_LT(last, 1200);
    for (int i = last - 3; i < last + 3; i++) {
        uint16_t seen[2], later[2];
        for (const bool ahead : {false, true}) {
            play();
            for (int j = 0; j < i; j++) {
                next();
                follow();
            }
            next();
            if (ahead) write(base + 14, 0x4000 >> 3);
            write(base + 12, 0x1000);
            seen[ahead] = envx();
            follow();
            next();
            follow();
            next();
            later[ahead] = envx();
        }
        EXPECT_EQ(seen[1], seen[0]) << i - last;
        EXPECT_EQ(later[1], later[0]) << i - last;
    }
    // An upload makes the walk go by what has been read.
    for (const bool reads : {true, false}) {
        play();
        for (int i = 0; i < last - 20; i++) {
            next();
            if (reads) envx();
            follow();
        }
        next();
        upload(0x7000, std::vector<uint16_t>(32));
        m_spu->save(*state);
        m_spu->load(*state);
        int end = last - 20;
        while (envx() && end < last + 100) {
            follow();
            next();
            end++;
        }
        EXPECT_EQ(end, last + 1) << reads;
    }
}

// Cubic interpolation can go past 16 bits, and a state keeps that.
TEST_F(SPUMix, AStateKeepsLoudSamples) {
    m_spu->setCfg(nlohmann::json{{"SPU", {{"Interp", 3}}}});
    // Three samples at one end, then one at the other, 12 times 7 of them.
    std::vector<uint16_t> blocks(4 * 8, 0x8777);
    for (int b = 0; b < 4; b++) blocks[b * 8] = b == 0 ? 0x0400 : b == 3 ? 0x0300 : 0;
    upload(0x2000, blocks);
    playLevel(1);
    write(0x0c14, 0x0800);
    write(0x0c16, 0x2000 >> 3);
    write(H_SPUmvolL, 0x1000);
    write(H_SPUon1, 2);
    mix(20);
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    const auto play = [&](bool load) {
        std::vector<int16_t> all;
        int past = 0;
        for (int i = 0; i < 60; i++) {
            int16_t out[2];
            m_spu->mixSynchronous(out, 1);
            all.push_back(out[0]);
            m_spu->save(*state);
            const auto& voice = state->get<PCSX::SaveStates::Channels>().value[1].get<PCSX::SaveStates::Data>();
            past += voice.get<PCSX::SPU::Chan::SB>().value[53].value > 0x7fff;
            if (load) m_spu->load(*state);
            follow();
        }
        EXPECT_GT(past, 5);
        return all;
    };
    const uint16_t pitch = 0x0800;
    const auto once = [&](bool load) {
        write(0x0c14, pitch);
        write(H_SPUon1, 2);
        mix(20 + (m_sample & 1));
        return play(load);
    };
    const auto kept = once(false);
    EXPECT_EQ(once(true), kept);
}

// A pitch that comes before the voice's turn moves a replacement sample as it moves the original.
TEST_F(SPUMix, APitchBeforeTheTurnMovesAReplacement) {
    constexpr uint32_t base = 0x0c00 + 23 * 0x10;
    // Two blocks that loop, and a ramp in their place.
    std::vector<uint16_t> blocks(2 * 8, 0x1111);
    blocks[0] = 0x0400;
    blocks[8] = 0x0300;
    upload(0x1080, blocks);
    std::vector<uint8_t> ram(512 * 1024);
    std::memcpy(ram.data() + 0x1080, blocks.data(), blocks.size() * 2);
    const auto extent = PCSX::SPUSample::walk(ram.data(), 0x1080);
    const uint64_t signature = PCSX::SPUSample::signature(ram.data(), extent);
    PCSX::SF2::Sample ramp;
    ramp.name = fmt::format("{:016x}", signature);
    for (int i = 0; i < 300; i++) ramp.pcm.push_back(int16_t(i * 100));
    const uint32_t size = extent.end - extent.start;
    auto bank = PCSX::SF2::write({ramp}, "pack", PCSX::SPUSample::recordLine(signature, size, 60) + "\n");
    auto overlay = PCSX::SPU::Overlay::fromSF2(bank.data(), bank.size());
    ASSERT_NE(overlay, nullptr);
    m_spu->setOverlay(overlay);
    const auto play = [&](unsigned phase, uint16_t to) {
        mix(20 + (m_sample & 1));
        write(base + 0, 0x3fff);
        write(base + 4, 0x1000);
        write(base + 6, 0x1080 >> 3);
        write(base + 8, 0x000f);
        write(base + 10, 0x1fc0);
        write(H_SPUon2, 1 << 7);
        mix(30);
        if (phase < 700) mix(1);
        m_emulator->m_cpu->m_regs.cycle += phase;
        write(base + 4, to);
        m_emulator->m_cpu->m_regs.cycle -= phase;
        if (phase >= 700) mix(1);
        const auto out = side(mix(40), 0);
        write(H_SPUctrl, 0);
        mix(4);
        write(H_SPUctrl, 0xc000);
        return out;
    };
    for (const uint16_t to : {0x0000, 0x0800, 0x3000}) {
        // One written after the turn in the sample before counts from the same sample on.
        const auto wanted = play(700, to);
        // The original holds one level.
        if (to) EXPECT_NE(wanted[39], wanted[30]);
        EXPECT_EQ(play(100, to), wanted) << to;
    }
}

// A key-on sets the voice's place in its ring of 12 samples back to the beginning, over five turns. A turn that finds
// SPUCNT bit 15 at 0 leaves it out. So the sample is ahead of where it is otherwise, or behind once it has to wait for
// the ring to come around. The ranges are readings of an SCPH-1001: by the filter history that the next note got.
TEST_F(SPUMix, AKeyOnWhileTheSpuIsOffKeepsThePlaceInTheRing) {
    struct Reading {
        unsigned parity;     // of the sample the old note is keyed on in
        int off, keyOn, on;  // samples after that
        int least, most;     // sixteenths of a sample ahead
    };
    constexpr Reading readings[] = {
        {1, 301, 296, 356, -3, 15},   {1, 300, 296, 356, 15, 27},   {1, 301, 298, 358, 27, 51},
        {1, 300, 298, 358, 27, 51},   {1, 301, 300, 360, 54, 78},   {1, 300, 300, 360, -57, -39},
        {1, 301, 302, 362, -21, -3},  {1, 301, 304, 364, 15, 27},   {1, 301, 306, 366, 54, 78},
        {1, 300, 340, 340, -6, 12},   {0, 301, 341, 343, 30, 48},   {0, 300, 301, 302, -6, 12},
        {0, 300, 301, 303, -42, -18}, {1, 301, 302, 305, -18, -6},  {1, 300, 300, 301, -6, 12},
        {0, 301, 301, 303, -42, -18}, {0, 300, 299, 303, 66, 75},   {1, 300, 298, 301, 48, 51},
        {1, 301, 298, 302, 30, 48},   {0, 301, 296, 356, 15, 27},   {0, 300, 296, 356, 27, 51},
        {0, 301, 298, 358, 27, 51},   {0, 300, 298, 358, 54, 78},   {0, 301, 300, 360, -57, -39},
        {1, 301, 341, 343, -6, 12},   {1, 301, 341, 345, 75, 93},   {1, 300, 301, 303, -6, 12},
        {1, 301, 303, 305, -6, 12},   {0, 301, 300, 303, -42, -18}, {0, 300, 298, 301, 51, 75},
        {0, 301, 298, 302, 48, 51},
    };
    std::vector<uint16_t> blocks(64 * 8, 0x1111);
    for (int b = 0; b < 64; b++) blocks[b * 8] = b == 0 ? 0x0400 : b == 63 ? 0x0300 : 0;
    upload(0x4000, blocks);
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    const auto place = [&](const Reading& r, bool goesOff, bool atOnce, uint16_t pitch = 0x1080, int load = -1) {
        write(0x0c14, pitch);
        write(0x0c16, 0x4000 >> 3);
        write(0x0c18, 0x00ff);
        write(0x0c1a, 0x1fc0);
        mix(20);
        if ((m_sample & 1) != r.parity) mix(1);
        // Late in the sample, after all of the turns.
        const auto late = [&](uint32_t reg, uint16_t value) {
            m_emulator->m_cpu->m_regs.cycle += 680;
            write(reg, value);
            m_emulator->m_cpu->m_regs.cycle -= 680;
        };
        for (int i = 0; i < 420; i++) {
            if (i == 0 || i == r.keyOn) late(H_SPUon1, 2);
            if (goesOff && i == r.off) late(H_SPUctrl, 0x4000);
            if (goesOff && i == r.on) late(H_SPUctrl, 0xc000);
            // More than one sample at a time where nothing is written, as the mixer thread does.
            const auto quiet = [&](int s) { return s != r.off && s != r.keyOn && s != r.on; };
            int n = 1;
            while (atOnce && i + n < 420 && quiet(i + n)) n++;
            if (i == load) {
                catchUp();
                // Time does not go back behind the writes.
                m_emulator->m_cpu->m_regs.cycle += 700;
                m_spu->save(*state);
                m_spu->load(*state);
                follow();
                continue;
            }
            mix(n);
            i += n - 1;
        }
        catchUp();
        m_spu->save(*state);
        follow();
        using namespace PCSX::SPU;
        const auto& voice = state->get<PCSX::SaveStates::Channels>().value[1].get<PCSX::SaveStates::Data>();
        const auto slot = [&](int i) { return voice.get<Chan::SB>().value[i].value; };
        const int block = (slot(AdpcmDecoder::kBlockSlot) - 1 - 0x4000) / 16;
        const int taken = block * 28 + slot(AdpcmDecoder::kGroupSlot) * 4 - slot(AdpcmDecoder::kQueuedSlot);
        return taken + voice.get<Chan::spos>().value / 65536.0;
    };
    for (const auto& r : readings) {
        for (const bool atOnce : {false, true}) {
            SCOPED_TRACE(::testing::Message()
                         << r.parity << " " << r.off << " " << r.keyOn << " " << r.on << " " << atOnce);
            const double ahead = (place(r, true, atOnce) - place(r, false, atOnce)) * 16;
            EXPECT_GE(ahead, r.least);
            EXPECT_LT(ahead, r.most);
        }
    }
    // A state at any time in between changes nothing.
    for (const auto& r : readings) {
        for (const uint16_t pitch : {0x1080, 0x3fff}) {
            const double whole = place(r, true, false, pitch);
            for (int load = r.keyOn - 1; load < r.keyOn + 9; load++) {
                EXPECT_EQ(place(r, true, false, pitch, load), whole)
                    << r.parity << " " << r.off << " " << r.keyOn << " " << r.on << " " << pitch << " " << load;
            }
        }
    }
}

// A sweep of main volume is heard two samples after MVOLX shows it, on both sides.
TEST_F(SPUMix, MainSweepsAreHeardAsTheyRead) {
    playLevel(1);
    const auto full = mix(100);
    const int dry[2] = {full[2 * 99], full[2 * 99 + 1]};
    write(H_SPUmvolL, 0);
    write(H_SPUmvolR, 0);
    mix(10);
    for (int cycles : {0, 720, 750}) {
        for (uint32_t r : {H_SPUmvolL, H_SPUmvolR}) write(r, 0);
        mix(10);
        m_emulator->m_cpu->m_regs.cycle += cycles;
        for (uint32_t r : {H_SPUmvolL, H_SPUmvolR}) write(r, 0x8014);  // 448 a sample
        m_emulator->m_cpu->m_regs.cycle -= cycles;
        std::vector<int> shown, heard;
        for (int i = 0; i < 40; i++) {
            m_emulator->m_cpu->m_regs.cycle += 767;
            for (uint32_t r : {H_SPUmvolxL, H_SPUmvolxR}) shown.push_back(m_spu->readRegister(r));
            m_emulator->m_cpu->m_regs.cycle -= 767;
            for (int16_t v : mix(1)) heard.push_back(v);
        }
        for (size_t i = 0; i + 4 < heard.size(); i++) {
            EXPECT_NEAR(heard[i + 4], dry[i & 1] * shown[i] / 0x7ffe, 2) << cycles << " " << i;
        }
        EXPECT_GT(shown.back(), 10000);
    }
}

// A repeat address written while the SPU is off, before the voice's turn, leaves alone what the voice has read.
TEST_F(SPUMix, ARepeatAddressWhileOffAndOnAgain) {
    playLevel(15);
    upload(0x3000, {0x0100, 0, 0, 0, 0, 0, 0, 0});
    mix(300);
    const auto at = [&](uint32_t cycles, uint32_t reg, uint16_t value) {
        m_emulator->m_cpu->m_regs.cycle += cycles;
        write(reg, value);
        m_emulator->m_cpu->m_regs.cycle -= cycles;
    };
    at(700, H_SPUctrl, 0x4000);
    mix(1);
    at(100, 0x0cfe, 0x3000 >> 3);
    at(200, 0x0cfe, 0x1080 >> 3);
    at(300, H_SPUctrl, 0xc000);
    const auto out = mix(200);
    EXPECT_NE(out[2 * 199], 0);
    EXPECT_NE(m_spu->readRegister(0x0cfc), 0);
}

// The reverb unit reads its registers after the turns of the voices, each every time it uses it, for the left side in
// one sample and for the right one in the next. The order is that of SCPH-1001, 5501 and 7001, the places are those
// that give the digital output of an SCPH-1001.
TEST_F(SPUMix, WhenTheReverbTakesItsRegisters) {
    const auto writeAt = [&](uint32_t reg, uint16_t value, uint32_t cycles) {
        m_emulator->m_cpu->m_regs.cycle += cycles;
        write(reg, value);
        m_emulator->m_cpu->m_regs.cycle -= cycles;
    };
    // The step of the unit from which on a write counts, for one made on either sample of two.
    const auto step = [&](uint32_t reg, uint16_t before, uint16_t after, int region, uint32_t cycles) {
        int sum = 0;
        for (int parity = 0; parity < 2; parity++) {
            write(H_SPUctrl, 0xc000);
            mix(10 + ((m_sample & 1) != static_cast<unsigned>(parity)));
            upload(c_area, std::vector<uint16_t>(c_areaSize, 0x1000));
            for (uint32_t i = 0; i < 32; i++) write(H_Reverb + i * 2, i >= 10 && i < 30 ? at(8 + i / 2, 0) : 0);
            write(H_Reverb + 4, 0x7fff);
            write(H_Reverb + 20, at(0, 1));
            write(H_Reverb + 22, at(1, 0));
            write(H_Reverb + 52, at(2, 0));
            write(H_Reverb + 54, at(3, 0));
            write(reg, before);
            write(H_SPUReverbAddr, c_area >> 3);
            write(H_SPUctrl, 0xc080);
            mix(40);
            writeAt(reg, after, cycles);
            mix(40);
            const auto cells = download(c_area + region * c_region * 2, c_region);
            sum += std::find_if(cells.begin(), cells.end(), [](int16_t v) { return v < 0x800; }) - cells.begin();
        }
        return sum;
    };
    struct Write {
        uint32_t reg;
        uint16_t before, after;
        int region;
        uint32_t cycle;
    };
    constexpr Write c_writes[] = {
        {H_Reverb + 4, 0, 0x7fff, 0, 632},           {H_Reverb + 4, 0, 0x7fff, 1, 632},
        {H_Reverb + 20, at(0, 1), at(4, 0), 4, 640}, {H_Reverb + 22, at(1, 0), at(4, 0), 4, 640},
        {H_Reverb + 52, at(2, 0), at(4, 0), 4, 704}, {H_Reverb + 54, at(3, 0), at(4, 0), 4, 704},
    };
    for (const auto& w : c_writes) {
        SCOPED_TRACE(testing::Message() << std::hex << w.reg << " region " << w.region);
        const int early = step(w.reg, w.before, w.after, w.region, 0);
        EXPECT_EQ(step(w.reg, w.before, w.after, w.region, w.cycle - 4), early);
        EXPECT_EQ(step(w.reg, w.before, w.after, w.region, w.cycle + 4), early + 1);
        EXPECT_EQ(step(w.reg, w.before, w.after, w.region, 767), early + 1);
    }
    // Bit 7 of SPUCNT, off and on again.
    const auto stored = [&](uint32_t cycles) {
        write(H_SPUctrl, 0xc000);
        mix(10);
        upload(c_area, std::vector<uint16_t>(c_areaSize, 0x1000));
        write(H_Reverb + 52, at(2, 0));
        write(H_Reverb + 54, at(3, 0));
        write(H_SPUReverbAddr, c_area >> 3);
        write(H_SPUctrl, 0xc080);
        mix(40);
        writeAt(H_SPUctrl, 0xc000, cycles);
        mix(40);
        const auto cells = download(c_area + 2 * 2 * c_region, 2 * c_region);
        return std::count(cells.begin(), cells.end(), 0);
    };
    EXPECT_EQ(stored(700), 40);
    EXPECT_EQ(stored(708), 41);
    // A new work area starts with the next side, and goes on to the next address after the right one. That comes a
    // little after the right side itself.
    const auto first = [&](unsigned parity, uint32_t cycles) {
        write(H_SPUctrl, 0xc000);
        mix(10 + ((m_sample & 1) != parity));
        upload(c_area, std::vector<uint16_t>(c_areaSize, 0x1000));
        write(H_Reverb + 4, 0x7fff);
        write(H_Reverb + 20, at(0, 1));
        write(H_Reverb + 22, at(1, 1));
        write(H_SPUReverbAddr, c_area >> 3);
        write(H_SPUctrl, 0xc080);
        mix(40);
        writeAt(H_SPUReverbAddr, (c_area >> 3) + at(8, 0), cycles);
        mix(40);
        std::array<int, 2> cells;
        for (int i = 0; i < 2; i++) {
            const auto region = download(c_area + (8 + i) * c_region * 2, c_region);
            cells[i] =
                std::find_if(region.begin(), region.end(), [](int16_t v) { return v < 0x800; }) - region.begin() - 4;
        }
        return cells;
    };
    using Cells = std::array<int, 2>;
    const unsigned left = first(0, 760) == Cells{1, 0} ? 0 : 1;
    EXPECT_EQ(first(left, 500), (Cells{0, 0}));
    EXPECT_EQ(first(left, 650), (Cells{1, 0}));
    EXPECT_EQ(first(left, 760), (Cells{1, 0}));
    EXPECT_EQ(first(left, 767), (Cells{1, 0}));
    EXPECT_EQ(first(left ^ 1, 500), (Cells{1, 0}));
    EXPECT_EQ(first(left ^ 1, 650), (Cells{1, 1}));
    EXPECT_EQ(first(left ^ 1, 760), (Cells{1, 1}));
    EXPECT_EQ(first(left ^ 1, 767), (Cells{0, 0}));
    // The output volumes come with the mix.
    write(H_SPUctrl, 0xc000);
    upload(c_area, std::vector<uint16_t>(c_areaSize, 0x4000));
    const auto heard = [&](int which, uint32_t cycles) {
        const uint32_t reg = which ? H_SPUrvolR : H_SPUrvolL;
        write(reg, 0x7fff);
        mix(100);
        writeAt(reg, 0, cycles);
        const auto out = side(mix(20), which);
        return std::find(out.begin(), out.end(), 0) - out.begin();
    };
    EXPECT_EQ(heard(0, 0), 1);
    EXPECT_EQ(heard(0, 740), 1);
    EXPECT_EQ(heard(0, 748), 2);
    EXPECT_EQ(heard(1, 720), 1);
    EXPECT_EQ(heard(1, 728), 2);
}

// vAPF2 is used twice: for what the unit stores, and after that for what it puts out (SCPH-1001, its digital output).
TEST_F(SPUMix, TheReverbTakesItsLastFactorTwice) {
    struct Result {
        int stored, heard;
    };
    // The first cell and the first sample that go by the new factor, for a write on either sample of two.
    const auto run = [&](uint32_t cycles) {
        Result result = {};
        for (unsigned parity = 0; parity < 2; parity++) {
            write(H_SPUctrl, 0xc000);
            for (uint32_t i = 0; i < 32; i++) write(H_Reverb + i * 2, i >= 10 && i < 30 ? at(8, 0) : 0);
            mix(100 + ((m_sample & 1) != parity));
            upload(c_area, std::vector<uint16_t>(c_areaSize, 0x1000));
            // The two all-pass filters write to regions of their own, and read from one that nothing writes to.
            for (uint32_t i : {10, 11, 18, 19}) write(H_Reverb + i * 2, at(4, 0));
            for (uint32_t i = 26; i < 30; i++) write(H_Reverb + i * 2, at(i - 26, 0));
            write(H_Reverb + 0, uint16_t(at(0, 0) - at(8, 0)));
            write(H_Reverb + 2, uint16_t(at(2, 0) - at(8, 0)));
            write(H_SPUrvolL, 0x7fff);
            write(H_SPUReverbAddr, c_area >> 3);
            write(H_SPUctrl, 0xc080);
            mix(60);
            m_emulator->m_cpu->m_regs.cycle += cycles;
            write(H_Reverb + 18, 0x4000);
            m_emulator->m_cpu->m_regs.cycle -= cycles;
            const auto out = side(mix(60), 0);
            const auto changed = [](const std::vector<int16_t>& values) {
                const auto differs = [&](int16_t v) { return std::abs(v - values[0]) > 0x100; };
                return std::find_if(values.begin(), values.end(), differs) - values.begin();
            };
            result.heard += changed(out);
            result.stored += changed(download(c_area + 2 * c_region * 2, c_region));
        }
        return result;
    };
    const Result early = run(700), between = run(720), late = run(732);
    EXPECT_EQ(between.stored, early.stored + 1);
    // Bigger for one step, as only one of the two uses has the new factor, and so over the threshold sooner.
    EXPECT_LE(between.heard, early.heard);
    EXPECT_EQ(late.stored, between.stored);
    EXPECT_GT(late.heard, between.heard);
}

// SPUCNT bit 15 at 0 for a short while stops the voices whose turn comes in between, for the CPU and in the
// mix alike.
TEST_F(SPUMix, OffAndOnAroundATurn) {
    constexpr int c_voice = 15;
    struct Gap {
        int off, on;
        bool stops;
    };
    constexpr Gap c_gaps[] = {{0, 300, false},         {300, 440, true},       {440, 700, false},
                              {700, 768 + 300, false}, {700, 768 + 440, true}, {0, 768 + 300, true}};
    for (const auto& [off, on, stops] : c_gaps) {
        SCOPED_TRACE(::testing::Message() << off << " " << on);
        write(H_SPUctrl, 0xc000);
        playLevel(c_voice);
        mix(100);
        m_emulator->m_cpu->m_regs.cycle += off;
        write(H_SPUctrl, 0x4000);
        m_emulator->m_cpu->m_regs.cycle -= off;
        if (on >= 768) mix(1);
        m_emulator->m_cpu->m_regs.cycle += on % 768;
        write(H_SPUctrl, 0xc000);
        m_emulator->m_cpu->m_regs.cycle -= on % 768;
        mix(10);
        EXPECT_EQ(m_spu->readRegister(0x0c0c + c_voice * 0x10) == 0, stops);
        EXPECT_EQ(mix(1)[0] == 0, stops);
    }
}

// A pitch and SPUCNT bit 15 = 0 in one sample, both before the voice's turn, while a key-on starts it. The pitch is the
// same as at the end of the sample before.
TEST_F(SPUMix, APitchAndOffWhileAVoiceStarts) {
    constexpr uint32_t base = 0x0c00 + 15 * 0x10;
    std::vector<uint16_t> blocks(64 * 8, 0x1111);
    for (int b = 0; b < 64; b++) blocks[b * 8] = b == 0 ? 0x0400 : b == 63 ? 0x0300 : 0;
    upload(0x4000, blocks);
    playLevel(15);
    mix(100);
    catchUp();
    auto start = std::make_unique<PCSX::SaveStates::SPU>(), state = std::make_unique<PCSX::SaveStates::SPU>();
    m_spu->save(*start);
    const uint64_t cycle = m_emulator->m_cpu->m_regs.cycle, sample = m_sample;
    // Where the old note is counts, so it is the same one each time.
    const auto place = [&](int after, unsigned parity, bool before) {
        m_emulator->m_cpu->m_regs.cycle = cycle;
        m_sample = sample;
        m_spu->load(*start);
        follow();
        const auto at = [&](uint32_t cycles, uint32_t reg, uint16_t value) {
            m_emulator->m_cpu->m_regs.cycle += cycles;
            write(reg, value);
            m_emulator->m_cpu->m_regs.cycle -= cycles;
        };
        write(H_SPUctrl, 0xc000);
        write(base + 4, 0x1080);
        write(base + 6, 0x4000 >> 3);
        write(base + 8, 0x00ff);
        write(base + 10, 0x1fc0);
        mix(40 + ((m_sample & 1) != parity));
        write(H_SPUon1, 1 << 15);
        for (int i = 0; i < 100; i++) {
            if (i == after && !before) at(700, base + 4, 0x3800);
            if (i == after + 1) {
                if (before) at(100, base + 4, 0x3800);
                at(200, H_SPUctrl, 0x4000);
            }
            if (i == after + 5) write(H_SPUctrl, 0xc000);
            mix(1);
        }
        catchUp();
        m_spu->save(*state);
        follow();
        using namespace PCSX::SPU;
        const auto& voice = state->get<PCSX::SaveStates::Channels>().value[15].get<PCSX::SaveStates::Data>();
        const auto slot = [&](int i) { return voice.get<Chan::SB>().value[i].value; };
        const int block = (slot(AdpcmDecoder::kBlockSlot) - 1 - 0x4000) / 16;
        const int taken = block * 28 + slot(AdpcmDecoder::kGroupSlot) * 4 - slot(AdpcmDecoder::kQueuedSlot);
        return taken * 0x10000 + voice.get<Chan::spos>().value;
    };
    for (int after = 0; after < 10; after++) {
        for (const unsigned parity : {0, 1}) {
            EXPECT_EQ(place(after, parity, true), place(after, parity, false)) << after << " " << parity;
        }
    }
}

// A state saved while the SPU is off knows which voices that has reached.
TEST_F(SPUMix, AStateWhileOffAndOnAgain) {
    constexpr int c_voice = 15;
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    for (const bool stops : {false, true}) {
        SCOPED_TRACE(stops);
        write(H_SPUctrl, 0xc000);
        playLevel(c_voice);
        mix(100);
        catchUp();
        const auto envx = [&] { return m_spu->readRegister(0x0c0c + c_voice * 0x10); };
        const uint64_t cycle = m_emulator->m_cpu->m_regs.cycle;
        write(H_SPUctrl, 0x4000);
        // Its turn is around cycle 368.
        m_emulator->m_cpu->m_regs.cycle = cycle + 200;
        m_spu->save(*state);
        m_spu->load(*state);
        EXPECT_GT(envx(), 0x7000);
        m_emulator->m_cpu->m_regs.cycle = cycle + (stops ? 440 : 300);
        write(H_SPUctrl, 0xc000);
        m_emulator->m_cpu->m_regs.cycle = cycle;
        mix(10);
        EXPECT_EQ(envx() == 0, stops);
        EXPECT_EQ(mix(1)[0] == 0, stops);
    }
}

// Writes to ENVX and to the rates on either side of the turn leave the CPU and the mixer with one envelope.
TEST_F(SPUMix, EnvelopeWritesAroundTheTurn) {
    constexpr uint32_t base = 0x0c00 + 15 * 0x10;
    playLevel(15);
    const int loudest = mix(100)[2 * 99];
    for (const uint32_t cycles : {0, 170, 500}) {
        for (int after = 4; after < 40; after++) {
            SCOPED_TRACE(::testing::Message() << cycles << " after " << after);
            playLevel(15);
            // Up by a quarter each sample, down a little each sample, held.
            write(base + 8, 0x047c);
            write(base + 10, 0x1fdf);
            write(H_SPUon1, 1 << 15);
            mix(after);
            m_emulator->m_cpu->m_regs.cycle += cycles;
            write(base + 12, 0x7fff);
            write(base + 12, 0x1000);
            write(base + 8, 0x2c7c);
            m_emulator->m_cpu->m_regs.cycle -= cycles;
            for (int i = 0; i < 6; i++) {
                mix(37);
                const int level = static_cast<int16_t>(m_spu->readRegister(base + 12));
                // A step is 7, or 6 as it is heard.
                EXPECT_NEAR(mix(2)[2], level * loudest / 0x7fff, 3);
            }
        }
    }
}
