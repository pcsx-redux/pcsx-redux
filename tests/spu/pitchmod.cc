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

// The embedding path: openSynchronous() + mixSynchronous() run the mixer on the caller's
// thread. A voice playing a looping ADPCM block has to come out the same every time, the
// Pitch modulation (PMON). On hardware the modulator is still heard through its own
// volume, and a voice can be modulated and modulate the next one at the same time, so
// PMON chains work (silicon: SCPH-5501, SCPH-7001).

#include <stdint.h>
#include <string.h>

#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <vector>

#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "spu/interpolation.h"
#include "spu/registers.h"

namespace {

class TestSystem final : public PCSX::System {
  public:
    void softReset() override {}
    void hardReset() override {}
    void biosPutc(int) override {}
    const PCSX::Arguments& getArgs() const override { throw std::logic_error("unused"); }
    void printf(std::string&&) override {}
    void log(PCSX::LogClass, std::string&&) override {}
    void message(std::string&&) override {}
    void luaMessage(const std::string&, bool) override {}
    void update(bool) override {}
    void close() override {}
    void purgeAllEvents() override {}
    void testQuit(int) override {}
};

struct Voice {
    uint16_t pitch;
    uint16_t volume;
};

class SPUPitchMod : public ::testing::Test {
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
    }
    void TearDown() override {
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    static constexpr size_t c_frames = 8820;

    // Keys on voices 0..N-1 (those in keyMask) together, each looping a square wave, with
    // the given PMON bits. If split is set, PMON is rewritten to pmonAfter after split frames.
    std::vector<int16_t> mix(const std::vector<Voice>& voices, uint16_t pmon, size_t split = 0, uint16_t pmonAfter = 0,
                             uint16_t keyMask = 0xffff, int interpolation = 2) {
        m_emulator->m_cpu->m_regs.cycle = 0;
        auto spu = std::make_unique<PCSX::SPU::impl>();
        spu->init();
        spu->setCfg(nlohmann::json{{"SPU", {{"Interp", interpolation}}}});
        EXPECT_TRUE(spu->openSynchronous());
        spu->writeRegister(H_SPUctrl, 0xc000);
        spu->writeRegister(H_SPUmvolL, 0x3fff);
        spu->writeRegister(H_SPUmvolR, 0x3fff);
        // A square wave that loops forever: block 0 (loop start) is 28 samples at +7 << 12,
        // block 1 (end + repeat) 28 at -7 << 12.
        uint8_t blocks[32] = {0x00, 0x04};
        for (int i = 2; i < 16; i++) blocks[i] = 0x77;
        blocks[16] = 0x00;
        blocks[17] = 0x03;
        for (int i = 18; i < 32; i++) blocks[i] = 0x99;
        std::vector<uint16_t> words(16);
        memcpy(words.data(), blocks, sizeof(blocks));
        spu->writeRegister(H_SPUaddr, 0x1000 >> 3);
        spu->writeDMAMem(words.data(), static_cast<int>(words.size()));
        uint16_t keys = 0;
        for (size_t v = 0; v < voices.size(); v++) {
            const uint32_t base = 0x0c00 + v * 0x10;
            spu->writeRegister(base + 0, voices[v].volume);
            spu->writeRegister(base + 2, voices[v].volume);
            spu->writeRegister(base + 4, voices[v].pitch);
            spu->writeRegister(base + 6, 0x1000 >> 3);
            spu->writeRegister(base + 8, 0x000f);  // fastest attack, sustain level max
            spu->writeRegister(base + 10, 0x0000);
            keys |= 1 << v;
        }
        spu->writeRegister(H_FMod1, pmon);
        spu->writeRegister(H_SPUon1, keys & keyMask);
        std::vector<int16_t> out(c_frames * 2);
        if (split) {
            spu->mixSynchronous(out.data(), split);
            m_emulator->m_cpu->m_regs.cycle = split * (PCSX::Emulator::m_psxClockSpeed / 44100);
            spu->writeRegister(H_FMod1, pmonAfter);
        }
        spu->mixSynchronous(out.data() + split * 2, c_frames - split);
        spu->close();
        return out;
    }

    TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

bool silent(const std::vector<int16_t>& v) {
    for (auto s : v) {
        if (s != 0) return false;
    }
    return true;
}

// Left-channel sign changes in [from, to).
int crossings(const std::vector<int16_t>& v, size_t from, size_t to) {
    int n = 0;
    for (size_t i = from + 1; i < to; i++) {
        if ((v[i * 2] < 0) != (v[(i - 1) * 2] < 0)) n++;
    }
    return n;
}

}  // namespace

// Voice 0 audible, voice 1 at volume 0: setting voice 1's PMON bit changes nothing heard.
TEST_F(SPUPitchMod, ModulatorIsMixed) {
    const std::vector<Voice> voices = {{0x1000, 0x2000}, {0x0800, 0x0000}};
    const auto plain = mix(voices, 0x0000);
    ASSERT_FALSE(silent(plain));
    EXPECT_EQ(mix(voices, 0x0002), plain);
}

// Voice 0 a slow silent modulator, voice 1 audible, voice 2 silent. Setting voice 2's PMON
// bit makes voice 1 a source too; it must stay modulated exactly as before.
TEST_F(SPUPitchMod, ChainKeepsMiddleVoiceModulated) {
    const std::vector<Voice> voices = {{0x0040, 0x0000}, {0x1000, 0x2000}, {0x0800, 0x0000}};
    const auto unmodulated = mix(voices, 0x0000);
    const auto modulated = mix(voices, 0x0002);
    ASSERT_FALSE(silent(modulated));
    EXPECT_NE(modulated, unmodulated);
    EXPECT_EQ(mix(voices, 0x0006), modulated);
}

// Clearing PMON puts the voice back on its programmed pitch.
TEST_F(SPUPitchMod, ClearingPmonRestoresPitch) {
    const std::vector<Voice> voices = {{0x0040, 0x0000}, {0x1000, 0x2000}};
    const auto reference = mix(voices, 0x0000);
    const auto cleared = mix(voices, 0x0002, 4410, 0x0000);
    // The phase at the switch differs, so allow one crossing either way.
    EXPECT_NEAR(crossings(cleared, 4500, c_frames), crossings(reference, 4500, c_frames), 1);
    // And the window can see modulation at all: with PMON left on it reads differently.
    const auto held = mix(voices, 0x0002);
    EXPECT_GT(std::abs(crossings(held, 4500, c_frames) - crossings(reference, 4500, c_frames)), 10);
}

// A modulator that is not playing is a factor of 1: the target sounds exactly as without PMON,
// at the same pitch step and with its interpolation undisturbed.
TEST_F(SPUPitchMod, SilentModulatorLeavesTargetUntouched) {
    for (int interpolation : {0, 1, 2, 3}) {
        for (uint16_t pitch : {0x0040, 0x0800, 0x1000}) {
            const std::vector<Voice> voices = {{0x0040, 0x0000}, {pitch, 0x2000}};
            const auto plain = mix(voices, 0x0000, 0, 0, 0x0002, interpolation);
            ASSERT_FALSE(silent(plain));
            EXPECT_EQ(mix(voices, 0x0002, 0, 0, 0x0002, interpolation), plain)
                << "interpolation " << interpolation << " pitch " << pitch;
        }
    }
}

// The step arithmetic, by hand from the formula that reproduces the silicon captures.
TEST(SPUPitchModStep, Arithmetic) {
    using PCSX::SPU::Interpolator;
    // A silent modulator leaves the pitch alone.
    EXPECT_EQ(Interpolator::modulatedPitch(0x1235, 0), 0x1235);
    // Bit 0 of the modulator does not count: 3000h * 8003h would give 3001h.
    EXPECT_EQ(Interpolator::modulatedPitch(0x3000, 3), 0x3000);
    EXPECT_EQ(Interpolator::modulatedPitch(0x3000, 4), 0x3001);
    EXPECT_EQ(Interpolator::modulatedPitch(0x3000, -1), 0x2fff);
    // The pitch register saturates after the multiplication, not before.
    EXPECT_EQ(Interpolator::modulatedPitch(0x7fff, -0x4000), 0x3fff);
    EXPECT_EQ(Interpolator::modulatedPitch(0x7fff, -0x6000), 0x1fff);
    EXPECT_EQ(Interpolator::modulatedPitch(0x3fff, 0x7fff), 0x3fff);
    // From 8000h up it is negative, and the product keeps 16 bits.
    EXPECT_EQ(Interpolator::modulatedPitch(0x8000, 0), 0x3fff);
    EXPECT_EQ(Interpolator::modulatedPitch(0x8000, 0x5000), 0x3000);
    EXPECT_EQ(Interpolator::modulatedPitch(0x8000, 0x7000), 0x1000);
    EXPECT_EQ(Interpolator::modulatedPitch(0x8000, -0x8000), 0);
    EXPECT_EQ(Interpolator::modulatedPitch(0xffff, 0x7fff), 0x3fff);
}

// A pitch above 3FFFh is still there for the modulator to scale down. Voice 0 plays a slow
// square wave: its low half slows voice 1 down, less so when voice 1's pitch is higher.
TEST_F(SPUPitchMod, PitchAboveTheMaximumIsScaled) {
    const auto at3fff = mix({{0x0040, 0x0000}, {0x3fff, 0x2000}}, 0x0002);
    const auto at7fff = mix({{0x0040, 0x0000}, {0x7fff, 0x2000}}, 0x0002);
    ASSERT_FALSE(silent(at3fff));
    EXPECT_GT(crossings(at7fff, 0, c_frames), crossings(at3fff, 0, c_frames) + 10);
    // Without modulation both are the maximum.
    EXPECT_EQ(mix({{0x0040, 0x0000}, {0x7fff, 0x2000}}, 0), mix({{0x0040, 0x0000}, {0x3fff, 0x2000}}, 0));
}

// A step of 0 stops the readout for good.
TEST(SPUPitchModStep, ZeroStopsTheReadout) {
    PCSX::SPU::Interpolator interpolator;
    interpolator.keyOn(2);
    while (interpolator.owesSample()) interpolator.tookSample();
    interpolator.setStep(0);
    for (int i = 0; i < 100000; i++) interpolator.advance();
    EXPECT_FALSE(interpolator.owesSample());
}

// ENVX drops to 0 on the sample the mixer stops a one-shot voice, also when the pitch is written
// between the KEY ON and the voice's first audible sample.
TEST_F(SPUPitchMod, PitchWriteAfterKeyOnMovesTheEnd) {
    auto endGap = [&](int writeAt, uint16_t pitch) {
        m_emulator->m_cpu->m_regs.cycle = 0;
        auto spu = std::make_unique<PCSX::SPU::impl>();
        spu->init();
        spu->setCfg(nlohmann::json{{"SPU", {{"Interp", 2}}}});
        EXPECT_TRUE(spu->openSynchronous());
        spu->writeRegister(H_SPUctrl, 0xc000);
        spu->writeRegister(H_SPUmvolL, 0x3fff);
        spu->writeRegister(H_SPUmvolR, 0x3fff);
        // Two blocks at +7 << 12, the second one ends the voice.
        uint8_t blocks[32];
        memset(blocks, 0x77, sizeof(blocks));
        blocks[0] = blocks[1] = blocks[16] = 0;
        blocks[17] = 1;
        std::vector<uint16_t> words(16);
        memcpy(words.data(), blocks, sizeof(blocks));
        spu->writeRegister(H_SPUaddr, 0x1000 >> 3);
        spu->writeDMAMem(words.data(), static_cast<int>(words.size()));
        spu->writeRegister(0x0c00, 0x3fff);
        spu->writeRegister(0x0c02, 0x3fff);
        spu->writeRegister(0x0c04, 0x1000);
        spu->writeRegister(0x0c06, 0x1000 >> 3);
        spu->writeRegister(0x0c08, 0x000f);
        spu->writeRegister(0x0c0a, 0x0000);
        // The key-on takes the start address from the mixer, which has to have seen it.
        int16_t before[8 * 2];
        spu->mixSynchronous(before, 8);
        m_emulator->m_cpu->m_regs.cycle = 8 * (PCSX::Emulator::m_psxClockSpeed / 44100);
        spu->writeRegister(H_SPUon1, 1);
        int lastHeard = -1, lastEnvelope = -1;
        for (int n = 0; n < 128; n++) {
            m_emulator->m_cpu->m_regs.cycle = (8 + n) * (PCSX::Emulator::m_psxClockSpeed / 44100);
            if (n == writeAt) spu->writeRegister(0x0c04, pitch);
            if (spu->readRegister(0x0c0c) != 0) lastEnvelope = n;
            int16_t out[2] = {};
            spu->mixSynchronous(out, 1);
            if (out[0] != 0) lastHeard = n;
        }
        spu->close();
        EXPECT_GT(lastHeard, 10);
        EXPECT_LT(lastEnvelope, 127);
        return lastEnvelope - lastHeard;
    };
    const int reference = endGap(1000, 0x1000);
    for (int writeAt = 1; writeAt < 9; writeAt++) {
        for (uint16_t pitch : {0x0800, 0x2000, 0x3000}) {
            EXPECT_EQ(endGap(writeAt, pitch), reference) << "write at " << writeAt << " pitch " << pitch;
        }
    }
}
