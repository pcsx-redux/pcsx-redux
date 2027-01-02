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

// The SPU Samples window credits a sample that repeats with no loop-start flag with the loop
// address the voice holds at its key-ons. These drive a real SPU, mixed synchronously, with the
// SPU logger on, and check which address the window credits.

#include <stdint.h>
#include <string.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/spulogger.h"
#include "core/sstate.h"
#include "core/system.h"
#include "fmt/format.h"
#include "gtest/gtest.h"
#include "gui/widgets/spusamples.h"
#include "spu/interface.h"
#include "supportpsx/sf2.h"
#include "tests/test-system.h"

namespace {

using PCSX::Tests::TestSystem;

// Sample A at 1000h loops to its own first block, through a loop-start flag there. Sample B at
// 2000h ends on repeat with no loop-start flag, so it loops wherever the voice's loop address is.
constexpr uint32_t c_a = 0x1000;
constexpr uint32_t c_b = 0x2000;
constexpr int c_blocks = 4;

class SPUSamplesLoops : public ::testing::Test {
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
        uint8_t* ram = m_spu->getSpuRam();
        put(ram, c_a, 0x04, 0x10);
        put(ram, c_b, 0, 0x30);
        m_logger = m_emulator->m_spuLogger.get();
        m_logger->clear();
        m_logger->setEnabled(true);
        write(0x0daa, 0xc000);  // SPUCNT, on and unmuted
        write(0x0c04, 0x1000);  // voice 0 pitch, 44100 Hz
        write(0x0c08, 0x00ff);  // fastest attack, so the voice is audible at once
        write(0x0c0a, 0x0000);
    }
    void TearDown() override {
        if (m_spu) m_spu->close();
        m_spu.reset();
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    static void put(uint8_t* ram, uint32_t start, uint8_t firstFlags, uint8_t seed) {
        for (int i = 0; i < c_blocks; i++) {
            uint8_t* b = ram + start + i * 16;
            b[0] = 0;
            b[1] = i == c_blocks - 1 ? 0x03 : 0;
            if (i == 0) b[1] |= firstFlags;
            memset(b + 2, seed + i, 14);
        }
    }

    void write(uint32_t reg, uint16_t value) { m_spu->writeRegister(0x1f801000 | reg, value); }

    // Mixes `frames` samples and moves the CPU clock to the last one mixed.
    void mix(size_t frames) {
        std::vector<int16_t> out(frames * 2);
        m_spu->mixSynchronous(out.data(), frames);
        m_frames += frames;
        m_emulator->m_cpu->m_regs.cycle = (m_frames - 1) * c_cyclesPerSample;
    }

    // Keys voice 0 on at `start`, and lets it play long enough to read its first blocks.
    void keyOn(uint32_t start) {
        write(0x0c06, uint16_t(start >> 3));
        mix(8);
        write(0x0d88, 1);
        mix(256);
    }

    const PCSX::Widgets::SPUSamples::Sample& rebuild() {
        m_widget.rebuild(m_logger, m_spu->getSpuRam());
        auto& samples = m_widget.samples();
        auto it = samples.find(c_b);
        if (it == samples.end()) throw std::runtime_error("sample B was not seen keyed on");
        return it->second;
    }

    static constexpr uint64_t c_cyclesPerSample = PCSX::Emulator::m_psxClockSpeed / 44100;

    TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    std::unique_ptr<PCSX::SPU::impl> m_spu;
    PCSX::SPULogger* m_logger = nullptr;
    size_t m_frames = 0;
    bool m_show = true;
    std::vector<std::string> m_favorites;
    PCSX::Widgets::SPUSamples m_widget{m_show, m_favorites};
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

}  // namespace

// Control: the loop register written inside B before its key-on is B's loop.
TEST_F(SPUSamplesLoops, AWrittenLoopInsideTheSampleIsItsLoop) {
    write(0x0c0e, uint16_t((c_b + 0x10) >> 3));
    mix(8);
    keyOn(c_b);
    const auto& s = rebuild();
    EXPECT_TRUE(s.gameLoop);
    EXPECT_EQ(s.loop, c_b + 0x10);
}

// A's loop-start flag moves the voice's loop address to A after the CPU wrote one inside B. B,
// keyed next on the same voice, loops to A, outside itself.
TEST_F(SPUSamplesLoops, ALoopLatchedByTheLastSampleIsNotTheWrittenOne) {
    write(0x0c0e, uint16_t((c_b + 0x10) >> 3));
    mix(8);
    keyOn(c_a);
    keyOn(c_b);
    const auto& s = rebuild();
    EXPECT_FALSE(s.gameLoop) << std::hex << "credited with " << s.loop;
}

// The loop register is moved outside B while the logger is paused. B, keyed after the pause,
// loops there.
TEST_F(SPUSamplesLoops, ALoopWrittenWhileTheLoggerIsPausedCounts) {
    write(0x0c0e, uint16_t((c_b + 0x10) >> 3));
    mix(8);
    m_logger->setEnabled(false);
    write(0x0c0e, uint16_t(0x3000 >> 3));
    mix(8);
    m_logger->setEnabled(true);
    keyOn(c_b);
    const auto& s = rebuild();
    EXPECT_FALSE(s.gameLoop) << std::hex << "credited with " << s.loop;
}

// Where a voice is reading follows the mixer: one block for each 28 samples at pitch 1000h, then
// round the loop, and nowhere before the first key-on or past the end of a one-shot.
TEST_F(SPUSamplesLoops, VoicePositionFollowsTheMixer) {
    EXPECT_FALSE(m_spu->getVoicePosition(0).has_value());
    EXPECT_FALSE(m_spu->getVoicePosition(24).has_value());
    uint8_t* ram = m_spu->getSpuRam();
    write(0x0c06, uint16_t(c_a >> 3));
    mix(8);
    write(0x0d88, 1);
    mix(1);
    auto where = [&]() {
        const auto p = m_spu->getVoicePosition(0);
        return p ? int((p->block - c_a) / 16 * 28 + p->sample) : -1;
    };
    mix(16);
    const int first = where();
    ASSERT_GE(first, 0);
    ASSERT_LT(first, 28);
    mix(28);
    EXPECT_EQ(where(), first + 28);
    mix(28);
    EXPECT_EQ(where(), first + 56);
    // Sample A loops to its own first block after its fourth.
    mix(28 * 2);
    EXPECT_EQ(where(), first);
    // Without the repeat flag, the voice is off once the last block has played.
    ram[c_a + 16 * (c_blocks - 1) + 1] = 0x01;
    mix(28 * (c_blocks + 1));
    EXPECT_EQ(where(), -1);
}

// The block libspu parks its idle voices on isn't a sample worth listing or exporting.
TEST_F(SPUSamplesLoops, ParkedVoicesAreSilentSamples) {
    constexpr uint32_t c_parked = 0x3000;
    memset(m_spu->getSpuRam() + c_parked, 0x07, 16);
    keyOn(c_parked);
    keyOn(c_b);
    EXPECT_FALSE(rebuild().silent);
    ASSERT_TRUE(m_widget.samples().contains(c_parked));
    EXPECT_TRUE(m_widget.samples().at(c_parked).silent);
    const auto bank = PCSX::Widgets::SPUSamples::exportSF2(m_spu->getSpuRam(), m_widget.samples());
    EXPECT_EQ(PCSX::SF2::read(bank.data(), bank.size()).size(), 1u);
}

// Clearing forgets what was seen so far and nothing else: a key-on after it lists its sample again.
TEST_F(SPUSamplesLoops, ClearOnlyForgetsThePast) {
    keyOn(c_a);
    keyOn(c_b);
    EXPECT_EQ(rebuild().keyOns, 1u);
    const auto events = m_logger->size();
    m_widget.clear(m_logger);
    EXPECT_TRUE(m_widget.samples().empty());
    EXPECT_EQ(m_logger->size(), events);
    keyOn(c_b);
    EXPECT_EQ(rebuild().keyOns, 1u);
    EXPECT_EQ(m_widget.samples().size(), 1u);
}

// A MIDI export's programs are the presets a SoundFont of the same samples gets, copies included.
TEST_F(SPUSamplesLoops, InstrumentsAreNumberedLikeTheSoundFont) {
    constexpr uint32_t c_copy = 0x2800, c_parked = 0x1800, c_last = 0x3000;
    uint8_t* ram = m_spu->getSpuRam();
    put(ram, c_copy, 0x04, 0x10);  // the same data as A
    memset(ram + c_parked, 0x07, 16);
    put(ram, c_last, 0x04, 0x50);
    ram[c_last + (c_blocks - 1) * 16 + 1] = 0x01;  // a one-shot
    for (uint32_t start : {c_a, c_parked, c_b, c_copy, c_last}) keyOn(start);
    rebuild();
    auto& samples = m_widget.samples();
    const auto instruments = PCSX::Widgets::SPUSamples::instruments(ram, samples);
    const auto bank = PCSX::Widgets::SPUSamples::exportSF2(ram, samples);
    const auto presets = PCSX::SF2::read(bank.data(), bank.size());
    ASSERT_EQ(presets.size(), 3u);
    ASSERT_EQ(instruments.size(), 4u);
    for (auto& [start, instrument] : instruments) {
        ASSERT_LT(instrument.program, presets.size());
        EXPECT_EQ(presets[instrument.program].name, fmt::format("{:016x}", samples.at(start).signature));
    }
    EXPECT_EQ(instruments.at(c_a).program, instruments.at(c_copy).program);
    EXPECT_EQ(instruments.at(c_a).length, 0u);
    EXPECT_EQ(instruments.at(c_last).length, uint32_t(c_blocks * 28));
}

// Pausing the logger or loading a state breaks the history of the registers. The entries that follow
// from one another are the ones after it, with the registers as they were by then.
TEST_F(SPUSamplesLoops, AnInterruptedCaptureKeepsItsLastSpan) {
    write(0x0c00, 0x1111);
    keyOn(c_a);
    EXPECT_EQ(m_logger->lastSpan().first, 0u);
    // Pausing to end a capture takes nothing away from it.
    m_logger->setEnabled(false);
    write(0x0c00, 0x2222);
    mix(8);
    EXPECT_EQ(m_logger->lastSpan().first, 0u);
    m_logger->setEnabled(true);
    size_t before = m_logger->size();
    write(0x0c02, 0x3333);
    EXPECT_EQ(m_logger->lastSpan().first, before);
    EXPECT_EQ(m_logger->lastSpan().registers[0], 0x2222);

    PCSX::SaveStates::SaveState state = PCSX::SaveStates::constructSaveState();
    auto& saved = state.get<PCSX::SaveStates::SPUField>();
    m_spu->save(saved);
    write(0x0c00, 0x4444);
    mix(8);
    before = m_logger->size();
    m_spu->load(saved);
    EXPECT_GE(m_logger->lastSpan().first, before);
    EXPECT_EQ(m_logger->lastSpan().registers[0], 0x2222);
    m_logger->clear();
    EXPECT_EQ(m_logger->lastSpan().first, 0u);
}

// A note belongs to the sample that was there when it was keyed on.
TEST_F(SPUSamplesLoops, ReplacedSamplesTakeNoOldNotes) {
    keyOn(c_b);
    EXPECT_EQ(rebuild().since, 0u);
    put(m_spu->getSpuRam(), c_b, 0x04, 0x60);
    EXPECT_EQ(rebuild().since, m_logger->seen());
}

// The same when the list only looks afterwards: the notes from before the last write there are another sample's.
TEST_F(SPUSamplesLoops, SamplesReplacedBeforeTheFirstLookTakeNoOldNotes) {
    using Kind = PCSX::SPULogger::Kind;
    keyOn(c_a);
    keyOn(c_b);
    write(0x0da6, (c_b + 0x20) >> 3);
    mix(8);
    ASSERT_EQ(m_spu->getTransferAddr(), c_b + 0x20);
    // A DMA that asks for more than what reaches sound RAM.
    m_logger->log(Kind::DMAWrite, c_b + 0x20, 0x80, 0);
    uint16_t words[16];
    memcpy(words, m_spu->getSpuRam() + c_b + 0x20, sizeof(words));
    m_spu->writeDMAMem(words, 16);
    const auto written = m_logger->seen();
    m_logger->log(Kind::PIOWrite, c_b + c_blocks * 16, 2, 0);
    m_logger->ramWritten(c_b + c_blocks * 16, 2);
    EXPECT_EQ(m_logger->writtenAt(c_b + 0x20, c_b + 0x40), written);
    EXPECT_EQ(m_logger->writtenAt(c_b, c_b + 0x20), 0u);
    write(0x0c04, 0x0800);
    keyOn(c_b);
    const auto& s = rebuild();
    EXPECT_EQ(s.since, written);
    EXPECT_EQ(s.keyOns, 2u);
    EXPECT_EQ(s.pitches, (PCSX::RootKey::PitchCounts{{0x0800, 1}}));
    EXPECT_EQ(m_widget.samples().at(c_a).since, 0u);
}

// Writes made while the logger is paused count as well.
TEST_F(SPUSamplesLoops, SamplesReplacedInAPauseTakeNoOldNotes) {
    keyOn(c_a);
    keyOn(c_b);
    m_logger->setEnabled(false);
    m_logger->ramWritten(c_b, 0);
    EXPECT_EQ(m_logger->writtenAt(c_b, c_b + 16), 0u);
    m_logger->ramWritten(c_b, c_blocks * 16);
    EXPECT_EQ(rebuild().since, m_logger->seen());
    EXPECT_EQ(m_widget.samples().at(c_a).since, 0u);
}

// A key-on at an address with no end after it doesn't belong to the sample uploaded there later.
TEST_F(SPUSamplesLoops, ASampleThatHadNoEndTakesNoOldNotes) {
    uint8_t* ram = m_spu->getSpuRam();
    constexpr uint32_t c_open = 0x7f000;
    memset(ram + c_open, 0, 0x1000);
    keyOn(c_open);
    keyOn(c_b);
    rebuild();
    ASSERT_TRUE(m_widget.samples().at(c_open).truncated);
    put(ram, c_open, 0x04, 0x60);
    write(0x0c00, 0x1111);
    rebuild();
    EXPECT_EQ(m_widget.samples().at(c_open).since, m_logger->seen());
}

// After the ring has dropped events before the first look, the notes it still has count, except those from
// before a write.
TEST_F(SPUSamplesLoops, ALongLogKeepsTheNotesItHas) {
    for (size_t i = 0; i < PCSX::SPULogger::c_capacity; i++) m_logger->log(PCSX::SPULogger::Kind::DMARead, 0, 2, 0);
    keyOn(c_b);
    EXPECT_EQ(rebuild().since, 0u);
}

// Once the ring has dropped everything from before a pause, its oldest entry still follows from the
// registers at the end of it.
TEST_F(SPUSamplesLoops, TheFirstEntryAfterAPauseKeepsItsRegisters) {
    write(0x0c00, 0x1111);
    m_logger->setEnabled(false);
    write(0x0c00, 0x2222);
    m_logger->setEnabled(true);
    write(0x0c02, 0x3333);
    for (size_t i = 1; i < PCSX::SPULogger::c_capacity; i++) m_logger->log(PCSX::SPULogger::Kind::DMARead, 0, 2, 0);
    ASSERT_EQ((*m_logger)[0].value, 0x3333u);
    EXPECT_EQ(m_logger->lastSpan().first, 0u);
    EXPECT_EQ(m_logger->lastSpan().registers[0], 0x2222);
    m_logger->log(PCSX::SPULogger::Kind::DMARead, 0, 2, 0);
    EXPECT_EQ(m_logger->lastSpan().registers[0], 0x2222);
    EXPECT_EQ(m_logger->lastSpan().registers[1], 0x3333);
}

// A state load replaces sound RAM, so the dump would not have the samples of the capture. Pausing
// to end a capture doesn't.
TEST_F(SPUSamplesLoops, AStateLoadEndsAnSPDCapture) {
    m_emulator->m_spu->init();
    keyOn(c_a);
    std::vector<uint8_t> out;
    m_logger->setEnabled(false);
    write(0x0c00, 0x2222);
    EXPECT_EQ(m_logger->exportSPD(out, {}), "");
    PCSX::SaveStates::SaveState state = PCSX::SaveStates::constructSaveState();
    auto& saved = state.get<PCSX::SaveStates::SPUField>();
    m_spu->save(saved);
    m_spu->load(saved);
    EXPECT_NE(m_logger->exportSPD(out, {}), "");
    m_logger->clear();
    m_logger->setEnabled(true);
    write(0x0c00, 0x3333);
    EXPECT_EQ(m_logger->exportSPD(out, {}), "");
}

// A voice goes on with the sample it was keyed on with, whatever its start register says since.
TEST_F(SPUSamplesLoops, AStateKeepsTheSampleAVoicePlays) {
    for (uint32_t start : {c_a, 0u}) {
        keyOn(start);
        EXPECT_EQ(m_spu->voiceStart(0), start);
        write(0x0c06, uint16_t(c_b >> 3));
        mix(8);
        EXPECT_EQ(m_spu->voiceStart(0), start);
        PCSX::SaveStates::SaveState state = PCSX::SaveStates::constructSaveState();
        auto& saved = state.get<PCSX::SaveStates::SPUField>();
        m_spu->save(saved);
        m_spu->load(saved);
        EXPECT_EQ(m_spu->voiceStart(0), start);
    }
}
