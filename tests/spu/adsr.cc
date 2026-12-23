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

// Envelope traces against silicon (SCPH-1001 and SCPH-5501, ENVX polled every ~10us):
// key-on with a linear attack at rate 0 (+0x3800 per sample, peak in three samples),
// decay rate D, sustain level SL, a frozen sustain rate (0x7f) so whatever level the
// decay leaves is held. The decay compares the level against SL only on samples
// where a step lands, so a slow decay always takes its first step. Steps land on
// samples where the SPU-wide sample count is a multiple of the rate's period, so
// two voices on one rate step together whenever they were keyed on.

#include "spu/adsr.h"

#include <stdint.h>

#include <vector>

#include "gtest/gtest.h"

namespace {

using PCSX::SPU::AdsrEnvelope;

constexpr int c_peakSample = 2;  // 0x3800, 0x7000, 0x7fff
constexpr int c_holdSamples = 2000;

void program(AdsrEnvelope &env, int sustainLevel, int decayRate, int attackRate = 0) {
    auto &ex = env.ex();
    ex.get<PCSX::SPU::exAttackModeExp>().value = 0;
    ex.get<PCSX::SPU::exAttackRate>().value = attackRate;
    ex.get<PCSX::SPU::exDecayRate>().value = decayRate;
    ex.get<PCSX::SPU::exSustainLevel>().value = sustainLevel;
    ex.get<PCSX::SPU::exSustainModeExp>().value = 0;
    ex.get<PCSX::SPU::exSustainIncrease>().value = 0;
    ex.get<PCSX::SPU::exSustainRate>().value = 0x7f;
    ex.get<PCSX::SPU::exReleaseModeExp>().value = 0;
    ex.get<PCSX::SPU::exReleaseRate>().value = 0;
    env.keyOn();
}

// One ENVX value per sample from key-on, the first one being SPU-wide sample `start`.
std::vector<int> trace(int sustainLevel, int decayRate, uint64_t start = 0) {
    AdsrEnvelope env;
    program(env, sustainLevel, decayRate);
    std::vector<int> out;
    bool channelOn = true;
    for (int i = 0; i <= c_peakSample + c_holdSamples; i++) out.push_back(env.step(false, channelOn, start + i));
    return out;
}

// Run-length view: the distinct successive values.
std::vector<int> changes(const std::vector<int> &t) {
    std::vector<int> out;
    for (int v : t) {
        if (out.empty() || out.back() != v) out.push_back(v);
    }
    return out;
}

int lastChange(const std::vector<int> &t) {
    int last = 0;
    for (int i = 1; i < static_cast<int>(t.size()); i++) {
        if (t[i] != t[i - 1]) last = i;
    }
    return last;
}

}  // namespace

TEST(SPUAdsr, FastDecayToSustain15) {
    const auto t = trace(15, 0);
    EXPECT_EQ(changes(t), (std::vector<int>{0x3800, 0x7000, 0x7fff, 0x3fff}));
    EXPECT_EQ(lastChange(t), c_peakSample + 1);
}

TEST(SPUAdsr, FastDecayToSustain14) {
    const auto t = trace(14, 0);
    EXPECT_EQ(changes(t), (std::vector<int>{0x3800, 0x7000, 0x7fff, 0x3fff}));
    EXPECT_EQ(lastChange(t), c_peakSample + 1);
}

TEST(SPUAdsr, SlowestDecayStepsOnceAtSustain15) {
    // Decay rate 15 steps every 16 samples on a grid shared by all voices; silicon holds
    // 0x7fff until the next grid sample, takes one step and stops at 0x7ff7. Whatever the
    // key-on sample, the step lands on the same sample modulo 16.
    int64_t gridPhase = -1;
    for (uint64_t start = 0; start < 16; start++) {
        const auto t = trace(15, 15, start);
        EXPECT_EQ(changes(t), (std::vector<int>{0x3800, 0x7000, 0x7fff, 0x7ff7})) << "start " << start;
        const int step = lastChange(t);
        EXPECT_GT(step, c_peakSample) << "start " << start;
        EXPECT_LE(step, c_peakSample + 16) << "start " << start;
        const int64_t phase = static_cast<int64_t>((start + step) % 16);
        if (gridPhase < 0) gridPhase = phase;
        EXPECT_EQ(phase, gridPhase) << "start " << start;
    }
}

TEST(SPUAdsr, VoicesShareTheStepGrid) {
    // Linear attack at shift 16 steps every 32 samples. Silicon (voices 0 and 23, the
    // second keyed on 2 to 21 samples after the first) steps both voices on the same samples.
    constexpr int kAttackShift16 = 16 << 2;
    constexpr uint64_t kPeriod = 32;
    for (uint64_t offset : {2u, 5u, 11u, 21u}) {
        AdsrEnvelope a, b;
        program(a, 15, 0, kAttackShift16);
        program(b, 15, 0, kAttackShift16);
        bool onA = true, onB = true;
        int lastA = 0, lastB = 0, stepsB = 0;
        int64_t gridPhase = -1;
        for (uint64_t s = 0; s < 64 * kPeriod; s++) {
            const int va = a.step(false, onA, s);
            bool stepA = va != lastA;
            lastA = va;
            if (stepA) {
                const int64_t phase = static_cast<int64_t>(s % kPeriod);
                if (gridPhase < 0) gridPhase = phase;
                EXPECT_EQ(phase, gridPhase) << "offset " << offset;
            }
            if (s < offset) continue;
            const int vb = b.step(false, onB, s);
            const bool stepB = vb != lastB;
            lastB = vb;
            EXPECT_EQ(stepA, stepB) << "offset " << offset << " sample " << s;
            if (stepB) stepsB++;
        }
        // 64 * 32 samples hold 64 grid steps and voice B is keyed on inside the first period, so it
        // takes every step after its key-on: 63 or 64 depending on where the first one falls.
        EXPECT_GE(stepsB, 63) << "offset " << offset;
    }
}

// Above 6000h an exponential attack steps a quarter as often, but at most every 32768 samples. At
// shifts 30 and 31 the slower rate overflows, and they step every 32 and 64 (SCPH-1001, 5501, 7001).
TEST(SPUAdsr, SlowestExponentialAttacksOverflowPastTheKnee) {
    static constexpr struct {
        int rate;
        uint64_t period;
        int step;
    } c_cases[] = {{0x61, 32768, 6}, {0x6a, 32768, 5}, {0x74, 32768, 7}, {0x78, 32, 7},
                   {0x79, 32, 6},    {0x7b, 32, 4},    {0x7c, 64, 7},    {0x7e, 64, 5}};
    for (const auto& c : c_cases) {
        SCOPED_TRACE(c.rate);
        AdsrEnvelope env;
        program(env, 15, 0, c.rate);
        env.ex().get<PCSX::SPU::exAttackModeExp>().value = 1;
        env.setLevel(0x7000);
        bool on = true;
        int last = 0x7000;
        std::vector<uint64_t> at;
        for (uint64_t s = 0; at.size() < 3 && s < 4 * 32768; s++) {
            const int now = env.step(false, on, s);
            if (now == last) continue;
            EXPECT_EQ(now - last, c.step);
            last = now;
            at.push_back(s);
        }
        ASSERT_EQ(at.size(), 3);
        EXPECT_EQ(at[1] - at[0], c.period);
        EXPECT_EQ(at[2] - at[1], c.period);
    }
}

TEST(SPUAdsr, MidDecaySettlesAtSustain14) {
    // Silicon ENVX sequence, one step per sample, settling ~0.75ms after the peak.
    const std::vector<int> silicon = {0x3800, 0x7000, 0x7fff, 0x7fbf, 0x7f7f, 0x7f3f, 0x7eff, 0x7ebf, 0x7e7f,
                                      0x7e3f, 0x7dff, 0x7dc0, 0x7d81, 0x7d42, 0x7d03, 0x7cc4, 0x7c85, 0x7c46,
                                      0x7c07, 0x7bc8, 0x7b8a, 0x7b4c, 0x7b0e, 0x7ad0, 0x7a92, 0x7a54, 0x7a16,
                                      0x79d8, 0x799b, 0x795e, 0x7921, 0x78e4, 0x78a7, 0x786a, 0x782d, 0x77f0};
    const auto t = trace(14, 8);
    EXPECT_EQ(changes(t), silicon);
    EXPECT_EQ(lastChange(t), c_peakSample + 33);
}

TEST(SPUAdsr, MidDecayStepsOnceAtSustain15) {
    const auto t = trace(15, 8);
    EXPECT_EQ(changes(t), (std::vector<int>{0x3800, 0x7000, 0x7fff, 0x7fbf}));
    EXPECT_EQ(lastChange(t), c_peakSample + 1);
}

// A falling envelope may go past zero, and is there one sample later, whatever the rate. A rise is slower below
// -6000h as it is above 6000h. ENVX of SCPH-1001, 5501 and 7001.
TEST(SPUAdsr, LevelsPastZero) {
    enum { Up, Down, UpExponential, DownExponential, Release };
    static const struct {
        int kind, rate, start;
        std::vector<int> levels;
    } c_arms[] = {
        {Down, 0x0b, 0x2222, {0x1822, 0x0e22, 0x0422, -0x05de, 0}},
        {Down, 0x3a, 0x0010, {0x000a, 0x0004, -2, 0}},
        {Down, 0x29, -0x2222, {0}},
        {DownExponential, 0x35, -0x8000, {0}},
        {UpExponential, 0x03, -0x8000, {-30720, -28672, -26624, -24576, -16384, -8192, 0, 8192}},
        {UpExponential, 0x34, -0x8000, {-32761, -32754, -32747}},
        {Release, 0x38, 0x0012, {0x000a, 0x0002, -6, 0}},
        {Release, 0x00, 0x2222, {0x2222 - 0x4000, 0}},
        // A rate of all ones never steps, and still ends past zero.
        {Down, 0x7f, -0x2222, {0}},
        {DownExponential, 0x7f, -1, {0}},
        {Release, 0x7f, -0x8000, {0}},
    };
    for (const auto& arm : c_arms) {
        SCOPED_TRACE(::testing::Message() << "kind " << arm.kind << " rate " << arm.rate << " from " << arm.start);
        AdsrEnvelope env;
        program(env, 15, 0);
        auto& ex = env.ex();
        bool on = true;
        uint64_t n = 1;
        while (ex.get<PCSX::SPU::exState>().value != 2) env.step(false, on, n++);
        env.setLevel(static_cast<int16_t>(arm.start));
        ex.get<PCSX::SPU::exSustainIncrease>().value = 1;
        // Held by the frozen rate, negative or not.
        for (int i = 0; i < 20; i++) EXPECT_EQ(env.step(false, on, n++), arm.start);
        ex.get<PCSX::SPU::exSustainModeExp>().value = arm.kind == UpExponential || arm.kind == DownExponential;
        ex.get<PCSX::SPU::exSustainIncrease>().value = arm.kind == Up || arm.kind == UpExponential;
        ex.get<PCSX::SPU::exSustainRate>().value = arm.rate;
        ex.get<PCSX::SPU::exReleaseRate>().value = arm.rate >> 2;
        std::vector<int> seen;
        int last = arm.start;
        uint64_t moved = 0;
        for (int i = 0; i < 4000 && seen.size() < arm.levels.size(); i++, n++) {
            const int level = env.step(arm.kind == Release, on, n);
            if (level == last) continue;
            if (level == 0 && last < 0 && arm.start > 0) {
                EXPECT_EQ(n, moved + 1);
            }
            seen.push_back(last = level);
            moved = n;
        }
        EXPECT_EQ(seen, arm.levels);
        EXPECT_EQ(on, arm.kind != Release);
    }
}

// Where a decay goes from a level written to ENVX, with a sustain that rises by 7 at once. The sustain level is
// looked at on every sample, without the sign, and 7FFFh is never at it.
TEST(SPUAdsr, DecayFromAWrittenLevel) {
    static const struct {
        int sustain, start;
        std::vector<int> levels;
    } c_arms[] = {
        {15, 0x7ffe, {0x7fff}},
        {15, 0x7800, {0x7807, 0x780e}},
        {15, 0x7fff, {0x7ff7, 0x7ffe, 0x7fff}},
        {15, -1, {0x0006, 0x000d}},
        {14, 0x7800, {0x77f8, 0x77ff, 0x7806}},
        {14, 0x77ff, {0x7806, 0x780d}},
        {14, -0x0801, {-0x07fa, -0x07f3}},
        {14, -0x0800, {0, 7, 14}},
        {5, 0x3000, {0x2ffd, 0x3004}},
        {5, 0x2fff, {0x3006, 0x300d}},
        {5, -0x5001, {-0x4ffa, -0x4ff3}},
        {5, -0x5000, {0, 7}},
        {0, 0x0800, {0x07ff, 0x0806}},
        {0, -0x2222, {0, 7}},
        {0, -0x8000, {-0x7ff9, -0x7ff2}},
    };
    for (const auto& arm : c_arms) {
        for (int phase = 0; phase < 16; phase++) {
            SCOPED_TRACE(::testing::Message() << "sustain level " << arm.sustain << " from " << arm.start);
            AdsrEnvelope env;
            program(env, arm.sustain, 15);
            auto& ex = env.ex();
            ex.get<PCSX::SPU::exSustainIncrease>().value = 1;
            ex.get<PCSX::SPU::exSustainRate>().value = 0x2c;
            bool on = true;
            uint64_t n = 160 + phase;
            for (int i = 0; i <= c_peakSample; i++) env.step(false, on, n++);
            // One sample more, for the attack to be over. That may take the decay's first step.
            ex.get<PCSX::SPU::exSustainLevel>().value = 0;
            env.step(false, on, n++);
            ex.get<PCSX::SPU::exSustainLevel>().value = arm.sustain;
            env.setLevel(static_cast<int16_t>(arm.start));
            std::vector<int> seen;
            for (int last = arm.start, i = 0; i < 100 && seen.size() < arm.levels.size(); i++) {
                const int level = env.step(false, on, n++);
                if (level != last) seen.push_back(last = level);
            }
            EXPECT_EQ(seen, arm.levels);
        }
    }
}
