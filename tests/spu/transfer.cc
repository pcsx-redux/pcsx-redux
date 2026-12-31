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

// Transfers between the CPU, the SPU's FIFO and sound RAM: 1F801DA6h, 1F801DA8h, the transfer mode in
// SPUCNT, and what SPUSTAT and IRQ9 show of them. The tables are readings of an SCPH-1001; SCPH-5501 and
// SCPH-7001 gave the same.

#include "spu/transfer.h"

#include <stdint.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <vector>

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sstate.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "spu/registers.h"

namespace {

using PCSX::SPU::Transfer;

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

constexpr uint64_t c_sample = Transfer::kSampleCycles;
// The probes timed their writes from an edge of SPUSTAT they saw about this much after the sample began.
constexpr uint64_t c_edge = 36;
constexpr uint32_t c_area = 0x40000;

class SPUTransfer : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        // An IRQ9 goes to I_STAT.
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        m_emulator->m_cpu = PCSX::Cpus::Interpreted();
        ASSERT_NE(m_emulator->m_cpu, nullptr);
        cycle() = 0;
        m_spu = std::make_unique<PCSX::SPU::impl>();
        m_spu->init();
        ASSERT_TRUE(m_spu->openSynchronous());
        m_ram = reinterpret_cast<uint16_t*>(m_spu->getSpuRam());
        ctrl(0);
        samples(2);
        std::fill(m_ram, m_ram + 256 * 1024, uint16_t(0x5555));
    }
    void TearDown() override {
        m_spu->close();
        m_spu.reset();
        m_emulator->m_mem->shutdown();
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    uint64_t& cycle() { return m_emulator->m_cpu->m_regs.cycle; }
    void write(uint32_t reg, uint16_t value) { m_spu->writeRegister(reg, value); }
    void ctrl(uint16_t low) { write(H_SPUctrl, 0xc000 | low); }
    uint16_t stat() { return m_spu->readRegister(H_SPUstat) & 0x7ff; }
    // Moves the CPU to the start of a sample, n on, and the mixer after it.
    void samples(unsigned n) {
        std::vector<int16_t> out(n * 2);
        m_spu->mixSynchronous(out.data(), n);
        cycle() = (cycle() / c_sample + n) * c_sample;
        due();
    }
    void due() {
        auto& cpu = *m_emulator->m_cpu;
        if (!cpu.isScheduled(PCSX::Schedule::SPUIRQ)) return;
        if (cpu.m_regs.scheduleTargets[static_cast<unsigned>(PCSX::Schedule::SPUIRQ)] > cycle()) return;
        cpu.unschedule(PCSX::Schedule::SPUIRQ);
        m_spu->eventDue();
    }
    void address(uint32_t a) { write(H_SPUaddr, a >> 3); }
    void put(unsigned n, uint16_t first = 0x4400) {
        for (unsigned i = 0; i < n; i++) write(H_SPUdata, first + i);
    }
    // How many halfwords from c_area on are not what they were.
    unsigned landed(uint32_t from = c_area) {
        unsigned n = 0;
        while (m_ram[from / 2 + n] != 0x5555) n++;
        return n;
    }
    uint32_t dma(unsigned blocks, bool toSpu, unsigned words = 16) {
        std::vector<uint16_t> data(blocks * words * 2);
        for (size_t i = 0; i < data.size(); i++) data[i] = 0x4400 + i;
        if (toSpu) {
            m_spu->writeDMAMem(data.data(), static_cast<int>(data.size()));
        } else {
            m_spu->readDMAMem(data.data(), static_cast<int>(data.size()));
        }
        return m_spu->dmaStarted(blocks, words, toSpu);
    }

    TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    std::unique_ptr<PCSX::SPU::impl> m_spu;
    uint16_t* m_ram = nullptr;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

}  // namespace

// In which sample's SPUSTAT a transfer of n halfwords was over, started at 8 places in a sample.
TEST_F(SPUTransfer, OneHalfwordPerVoiceSlot) {
    static constexpr unsigned c_places[] = {19, 118, 217, 305, 404, 503, 591, 690};
    static constexpr struct {
        unsigned n;
        unsigned over[8];
    } c_rows[] = {
        {1, {1, 1, 1, 1, 1, 1, 2, 2}},  {4, {1, 1, 1, 1, 1, 2, 2, 2}},  {8, {1, 1, 1, 1, 2, 2, 2, 2}},
        {16, {1, 1, 2, 2, 2, 2, 2, 2}}, {20, {1, 2, 2, 2, 2, 2, 2, 2}}, {23, {2, 2, 2, 2, 2, 2, 2, 2}},
        {24, {2, 2, 2, 2, 2, 2, 2, 2}}, {25, {2, 2, 2, 2, 2, 2, 3, 3}}, {31, {2, 2, 2, 2, 3, 3, 3, 3}},
        {32, {2, 2, 2, 2, 3, 3, 3, 3}},
    };
    for (const auto& row : c_rows) {
        for (unsigned i = 0; i < 8; i++) {
            SCOPED_TRACE(::testing::Message() << row.n << " halfwords at " << c_places[i]);
            const uint64_t from = cycle();
            address(c_area);
            put(row.n);
            cycle() = from + c_edge + c_places[i];
            ctrl(0x10);
            unsigned over = 0;
            for (unsigned s = 1; s < 5 && !over; s++) {
                cycle() = from + s * c_sample;
                if (stat() == 0x10) over = s;
            }
            EXPECT_EQ(over, row.over[i]);
            cycle() = from;
            samples(5);
            ctrl(0);
            samples(2);
        }
    }
}

// How much of two DMA blocks was in sound RAM after a stop so many cycles into it.
TEST_F(SPUTransfer, AStopCutsADMAWrite) {
    static constexpr struct {
        unsigned place;
        unsigned moved[20];
    } c_rows[] = {
        {39, {1, 1, 6, 12, 17, 17, 20, 25, 31, 33, 38, 38, 41, 46, 52, 57, 62, 62, 64, 64}},
        {295, {0, 1, 7, 7, 9, 15, 19, 25, 30, 30, 33, 36, 41, 47, 52, 51, 54, 59, 64, 64}},
        {551, {0, 0, 3, 8, 13, 19, 24, 24, 27, 32, 35, 40, 45, 45, 48, 53, 59, 64, 64, 64}},
    };
    for (const auto& row : c_rows) {
        for (unsigned i = 0; i < 20; i++) {
            SCOPED_TRACE(::testing::Message() << i * 128 << " cycles from " << row.place);
            Transfer t{Transfer::Kind::Write, 7680 + c_edge + row.place, 64, 32, 56};
            EXPECT_NEAR(t.moved(t.start + i * 128), row.moved[i], 1);
        }
    }
    // The same through the registers, for the last block: the first is through by the time CHCR is idle.
    address(c_area);
    ctrl(0x20);
    samples(2);
    const uint64_t from = cycle();
    cycle() = from + dma(2, true);
    ctrl(0);
    const unsigned left = landed();
    EXPECT_GE(left, 32u);
    EXPECT_LT(left, 40u);
    EXPECT_EQ(m_spu->getTransferAddr(), c_area + left * 2);
    // All of it, once SPUSTAT bit 7 is back.
    address(c_area);
    ctrl(0x20);
    samples(2);
    cycle() += dma(2, true);
    EXPECT_EQ(stat(), 0x20);
    while (stat() == 0x20) cycle() += 100;
    EXPECT_EQ(stat(), 0x2a0);
    ctrl(0);
    EXPECT_EQ(landed(), 64u);
}

// CHCR busy for writes of 16 word blocks (SCPH-1001, SCPH-5501), and the reads that go with them. A single
// block takes as long as the code that reads CHCR, about.
TEST_F(SPUTransfer, DMATakesAsLongAsTheFifo) {
    static constexpr struct {
        unsigned blocks, cycles, within;
    } c_writes[] = {{1, 120, 40},     {2, 1140, 250},     {4, 3365, 250},
                    {16, 16600, 300}, {256, 282900, 600}, {607, 672250, 900}};
    for (const auto& row : c_writes) {
        address(0);
        ctrl(0x20);
        samples(8);
        EXPECT_NEAR(dma(row.blocks, true), row.cycles, row.within) << row.blocks;
        cycle() += 700000;
        ctrl(0);
        samples(2);
    }
    // 8 blocks of a read, the first already in the FIFO, and 8 whose first is not.
    address(0);
    ctrl(0x30);
    samples(8);
    EXPECT_NEAR(dma(8, false), 8384 - 21, 250);
    cycle() += 20000;
    ctrl(0);
    samples(2);
    ctrl(0x30);
    EXPECT_NEAR(dma(8, false), 9155 - 23, 300);
}

// SPUCNT shows in SPUSTAT from the next sample on.
TEST_F(SPUTransfer, StatusIsPutTogetherOncePerSample) {
    cycle() += 100;
    ctrl(0x20);
    cycle() += 600;
    EXPECT_EQ(stat(), 0);
    cycle() += 68;
    EXPECT_EQ(stat(), 0x2a0);
    ctrl(0x0f);
    EXPECT_EQ(stat(), 0x2a0);
    cycle() += c_sample;
    EXPECT_EQ(stat(), 0x0f);
    // Two writes in one sample: the first never shows.
    ctrl(0x01);
    ctrl(0x02);
    EXPECT_EQ(stat(), 0x0f);
    cycle() += c_sample;
    EXPECT_EQ(stat(), 0x02);
    // A read asks for its DMA when the FIFO is full: 32 halfwords from cycle 400 of a sample take three.
    cycle() += 400 + c_edge;
    ctrl(0x30);
    cycle() += c_sample;
    EXPECT_EQ(stat(), 0x30);
    cycle() += c_sample;
    EXPECT_EQ(stat(), 0x30);
    cycle() += c_sample;
    EXPECT_EQ(stat(), 0x1b0);
}

// Every write of transfer mode 1 empties the FIFO, and nothing else does.
TEST_F(SPUTransfer, WhatStartsATransferByHand) {
    address(c_area);
    ctrl(0x10);
    samples(4);
    // The mode was on already: these wait.
    put(8);
    samples(8);
    EXPECT_EQ(landed(), 0u);
    ctrl(0x10);
    samples(8);
    EXPECT_EQ(landed(), 8u);
    // On from there, and the stop right after the start changes nothing.
    put(8, 0x4408);
    samples(2);
    ctrl(0x10);
    ctrl(0);
    samples(8);
    EXPECT_EQ(landed(), 16u);
    for (unsigned i = 0; i < 16; i++) EXPECT_EQ(m_ram[c_area / 2 + i], 0x4400 + i);
    // Halfwords written while it runs go along.
    put(8, 0x4410);
    ctrl(0x10);
    put(8, 0x4418);
    samples(8);
    EXPECT_EQ(landed(), 32u);
    ctrl(0);
}

TEST_F(SPUTransfer, TheFifoHolds32) {
    address(c_area);
    put(40);
    // The address counts when the transfer starts.
    address(c_area + 0x100);
    put(8, 0x4600);
    ctrl(0x10);
    samples(4);
    ctrl(0);
    EXPECT_EQ(landed(), 0u);
    EXPECT_EQ(landed(c_area + 0x100), 32u);
    EXPECT_EQ(m_ram[(c_area + 0x100) / 2 + 31], 0x441f);
}

// Of 32 halfwords the ones that have not moved yet go to an address written in between.
TEST_F(SPUTransfer, AnAddressWrittenDuringATransfer) {
    address(c_area);
    put(32);
    ctrl(0x10);
    cycle() += 4 * 24;
    address(c_area + 0x100);
    samples(4);
    EXPECT_EQ(landed(), 4u);
    EXPECT_EQ(landed(c_area + 0x100), 28u);
}

TEST_F(SPUTransfer, TheDMAModesThrowTheFifoAway) {
    for (const uint16_t mode : {0x20, 0x30}) {
        address(c_area);
        put(8);
        samples(2);
        ctrl(mode);
        put(8);
        samples(4);
        ctrl(0);
        address(c_area);
        ctrl(0x10);
        samples(4);
        ctrl(0);
        samples(2);
        EXPECT_EQ(landed(), 0u) << mode;
    }
    // A transfer by hand that is running keeps what has moved.
    address(c_area);
    put(32);
    ctrl(0x10);
    cycle() += 9 * 24;
    ctrl(0x20);
    samples(4);
    EXPECT_EQ(landed(), 9u);
}

// The read mode reads one FIFO ahead, and the address stays there.
TEST_F(SPUTransfer, AReadLeavesTheAddressAhead) {
    address(c_area);
    ctrl(0x30);
    samples(4);
    ctrl(0);
    EXPECT_EQ(m_spu->getTransferAddr(), c_area + 64);
    address(c_area);
    ctrl(0x30);
    samples(4);
    dma(2, false);
    samples(12);
    ctrl(0);
    EXPECT_EQ(m_spu->getTransferAddr(), c_area + 3 * 64);
}

// Both ports read back what was written, in every mode, and move nothing.
TEST_F(SPUTransfer, ThePortsReadBackWhatWasWritten) {
    for (const uint16_t mode : {0, 0x10, 0x20, 0x30}) {
        address(c_area);
        write(H_SPUdata, 0x4803);
        ctrl(mode);
        samples(4);
        for (int i = 0; i < 3; i++) EXPECT_EQ(m_spu->readRegister(H_SPUdata), 0x4803);
        if (mode == 0x20) dma(1, true);
        EXPECT_EQ(m_spu->readRegister(H_SPUdata), 0x4803);
        EXPECT_EQ(m_spu->readRegister(H_SPUaddr), c_area >> 3);
        ctrl(0);
        samples(4);
    }
}

// In which sample SPUSTAT bit 6 came for an IRQ address u units into 32 halfwords by hand.
TEST_F(SPUTransfer, IRQ9FromATransferByHand) {
    static constexpr struct {
        unsigned place;
        unsigned sample[9];
    } c_rows[] = {
        {118, {1, 1, 1, 1, 2, 2, 2, 2, 0}}, {217, {1, 1, 1, 2, 2, 2, 2, 2, 0}}, {305, {1, 1, 2, 2, 2, 2, 2, 2, 0}},
        {404, {1, 2, 2, 2, 2, 2, 2, 3, 0}}, {503, {2, 2, 2, 2, 2, 2, 3, 3, 0}}, {591, {2, 2, 2, 2, 2, 3, 3, 3, 0}},
    };
    for (const auto& row : c_rows) {
        for (unsigned u = 1; u <= 9; u++) {
            SCOPED_TRACE(::testing::Message() << "unit " << u << " from " << row.place);
            ctrl(0);
            samples(2);
            write(H_SPUirqAddr, (c_area >> 3) + u);
            address(c_area);
            ctrl(0x40);
            samples(2);
            put(32);
            EXPECT_EQ(stat() & 0x40, 0);
            const uint64_t from = cycle();
            cycle() = from + c_edge + row.place;
            ctrl(0x50);
            unsigned seen = 0;
            for (unsigned s = 1; s < 6 && !seen; s++) {
                cycle() = from + s * c_sample;
                due();
                if (stat() & 0x40) seen = s;
            }
            EXPECT_EQ(seen, row.sample[u - 1]);
            cycle() = from;
            samples(6);
        }
    }
}

// An event of the SPU can come at any time while a transfer is on its way, and a recompiler takes each one late.
// The IRQ9 comes all the same.
TEST_F(SPUTransfer, IRQ9FromATransferByHandWhateverTheEvents) {
    unsigned lost = 0, tries = 0;
    for (unsigned place = 0; place < c_sample; place += 8) {
        for (unsigned u = 0; u <= 8; u++) {
            for (unsigned step : {24, 100, 300, 768}) {
                ctrl(0);
                samples(2);
                write(H_SPUirqAddr, (c_area >> 3) + u);
                address(c_area + 0x1000);
                ctrl(0x40);
                samples(2);
                address(c_area);
                put(32);
                ASSERT_EQ(stat() & 0x40, 0);
                const uint64_t from = cycle();
                cycle() = from + place;
                ctrl(0x50);
                for (unsigned at = place + step; at < 5 * c_sample; at += step) {
                    cycle() = from + at;
                    m_spu->eventDue();
                }
                cycle() = from + 5 * c_sample;
                due();
                tries++;
                if (!(stat() & 0x40)) lost++;
                cycle() = from;
                samples(6);
            }
        }
    }
    EXPECT_EQ(lost, 0) << "of " << tries;
}

// Nor does SPUCNT stop it, written again on the way with IRQ9 still enabled.
TEST_F(SPUTransfer, IRQ9FromATransferByHandWithSPUCNTWrittenAgain) {
    unsigned lost = 0, tries = 0;
    for (unsigned place = 0; place < c_sample; place += 56) {
        for (unsigned u = 0; u <= 8; u++) {
            for (unsigned again = 8; again < 2 * c_sample; again += 24) {
                ctrl(0);
                samples(2);
                write(H_SPUirqAddr, (c_area >> 3) + u);
                address(c_area + 0x1000);
                ctrl(0x40);
                samples(2);
                address(c_area);
                put(32);
                ASSERT_EQ(stat() & 0x40, 0);
                const uint64_t from = cycle();
                cycle() = from + place;
                ctrl(0x50);
                for (const unsigned at : {again, again + 32}) {
                    cycle() = from + place + at;
                    due();
                    ctrl(0x40);
                }
                for (unsigned s = 3; s < 7; s++) {
                    cycle() = from + s * c_sample;
                    due();
                }
                tries++;
                if (!(stat() & 0x40)) lost++;
                cycle() = from;
                samples(8);
            }
        }
    }
    EXPECT_EQ(lost, 0) << "of " << tries;
}

// Between two blocks of a DMA the address stands still, with more to come. An IRQ9 enabled there comes at the end of a
// sample, as with an address at rest.
TEST_F(SPUTransfer, IRQ9EnabledBetweenTwoDMABlocks) {
    constexpr unsigned c_words = 128;
    unsigned tries = 0;
    for (unsigned place = 0; place < 2 * c_sample; place += 8) {
        ctrl(0);
        samples(8);
        address(c_area);
        // Of long blocks, only the last FIFO's worth of each is counted.
        write(H_SPUirqAddr, (c_area + 2 * c_words * 4 - Transfer::kFifoSize * 2) >> 3);
        ctrl(0x20);
        samples(2);
        Transfer t;
        t.start = cycle();
        t.count = 2 * Transfer::kFifoSize;
        t.block = Transfer::kFifoSize;
        t.refill = c_words * 17 / 4 - 16;
        dma(2, true, c_words);
        const uint64_t from = t.landing(Transfer::kFifoSize), to = t.landing(Transfer::kFifoSize + 1);
        const uint64_t enabled = from + place;
        // The voice that starts next is the first one that compares it.
        const uint64_t compared = std::min(Transfer::afterSlots(enabled, 1), to);
        if (enabled >= to) break;
        tries++;
        cycle() = enabled;
        due();
        ctrl(0x60);
        ASSERT_EQ(stat() & 0x40, 0) << place;
        const uint64_t expected = (compared / c_sample + 1) * c_sample;
        while (cycle() < expected) {
            ASSERT_EQ(stat() & 0x40, 0) << place << " at " << cycle() - enabled;
            cycle() += 8 - cycle() % 8;
            due();
        }
        EXPECT_EQ(stat() & 0x40, 0x40) << place;
    }
    EXPECT_GT(tries, 60);
}

// While the flag is up no other IRQ9 comes, so the CPU has nothing to wait for, whatever it writes meanwhile.
// Only an acknowledge starts it again.
TEST_F(SPUTransfer, NoEventsWhileTheIRQ9FlagStays) {
    const auto scheduled = [&] { return m_emulator->m_cpu->isScheduled(PCSX::Schedule::SPUIRQ); };
    address(c_area);
    for (const uint16_t irq : {0, 0x100 >> 3}) {
        SCOPED_TRACE(::testing::Message() << "IRQ address " << irq);
        write(H_SPUirqAddr, irq);
        for (unsigned round = 0; round < 3; round++) {
            ctrl(0x40);
            EXPECT_TRUE(scheduled());
            samples(2);
            for (unsigned s = 0; s < 520 && !(stat() & 0x40); s++) samples(1);
            EXPECT_NE(stat() & 0x40, 0);
            // The transfer mode changes, IRQ9 stays enabled.
            ctrl(0x60);
            EXPECT_FALSE(scheduled());
            write(H_SPUirqAddr, irq);
            EXPECT_FALSE(scheduled());
            samples(2);
            ctrl(0x40);
            EXPECT_FALSE(scheduled());
            samples(2);
            EXPECT_NE(stat() & 0x40, 0);
            // An acknowledge, and enabled again before the mixer has seen it.
            ctrl(0);
        }
        ctrl(0);
        samples(2);
        EXPECT_EQ(stat() & 0x40, 0);
    }
}

// The address is compared at rest as well: when either side of it is written, when IRQ9 is enabled, and
// again after every acknowledge.
TEST_F(SPUTransfer, IRQ9FromAnAddressAtRest) {
    const auto start = [&] {
        ctrl(0);
        write(H_SPUirqAddr, 0xe000);
        address(0x60000);
        samples(3);
        EXPECT_EQ(stat() & 0x40, 0);
    };
    start();
    ctrl(0x40);
    samples(3);
    address(c_area);
    samples(3);
    EXPECT_EQ(stat() & 0x40, 0);
    write(H_SPUirqAddr, c_area >> 3);
    samples(3);
    EXPECT_EQ(stat() & 0x40, 0x40);
    ctrl(0);
    samples(3);
    EXPECT_EQ(stat() & 0x40, 0);
    ctrl(0x40);
    samples(3);
    EXPECT_EQ(stat() & 0x40, 0x40);

    start();
    write(H_SPUirqAddr, c_area >> 3);
    address(c_area);
    samples(3);
    EXPECT_EQ(stat() & 0x40, 0);
    ctrl(0x40);
    samples(3);
    EXPECT_EQ(stat() & 0x40, 0x40);

    // Gone again before it was enabled.
    start();
    write(H_SPUirqAddr, c_area >> 3);
    address(c_area);
    samples(3);
    address(0x60000);
    samples(3);
    ctrl(0x40);
    samples(3);
    EXPECT_EQ(stat() & 0x40, 0);
}

// It has to be exactly at the IRQ address: one of n halfwords into its 8 bytes raises it on the way there,
// and not again.
TEST_F(SPUTransfer, IRQ9NeedsTheExactAddress) {
    for (unsigned n = 0; n < 10; n++) {
        for (unsigned u = 1; u < 3; u++) {
            SCOPED_TRACE(::testing::Message() << n << " halfwords, unit " << u);
            ctrl(0);
            write(H_SPUirqAddr, (c_area >> 3) + u);
            address(0x60000);
            samples(2);
            ctrl(0x40);
            samples(2);
            address(c_area);
            put(n);
            ctrl(0x50);
            // The end of the transfer is an event of its own, before the sample is over.
            cycle() += 12 * 24;
            due();
            samples(5);
            EXPECT_EQ((stat() & 0x40) != 0, n >= u * 4);
            ctrl(0);
            samples(3);
            ctrl(0x40);
            samples(3);
            EXPECT_EQ((stat() & 0x40) != 0, n == u * 4);
        }
    }
}

// Where the address rests: after a DMA write at its end, after a read a FIFO past it.
TEST_F(SPUTransfer, IRQ9AfterADMA) {
    const auto rests = [&](bool read, unsigned blocks) {
        std::vector<unsigned> units;
        for (unsigned u = 0; u < 34; u++) {
            ctrl(0);
            write(H_SPUirqAddr, 0xe000);
            address(c_area);
            samples(2);
            ctrl(read ? 0x30 : 0x20);
            samples(6);
            if (blocks) dma(blocks, !read);
            samples(12);
            ctrl(0);
            write(H_SPUirqAddr, (c_area >> 3) + u);
            samples(2);
            ctrl(0x40);
            samples(3);
            if (stat() & 0x40) units.push_back(u);
        }
        return units;
    };
    using Units = std::vector<unsigned>;
    EXPECT_EQ(rests(false, 0), Units{0});
    EXPECT_EQ(rests(false, 2), Units{16});
    EXPECT_EQ(rests(true, 0), Units{8});
    EXPECT_EQ(rests(true, 1), Units{16});
    EXPECT_EQ(rests(true, 2), Units{24});
}

TEST_F(SPUTransfer, OverTheEndOfSoundRAM) {
    address(0x7fff8);
    put(8);
    ctrl(0x10);
    samples(4);
    for (unsigned i = 0; i < 4; i++) EXPECT_EQ(m_ram[0x7fff8 / 2 + i], 0x4400 + i);
    EXPECT_EQ(m_spu->getTransferAddr(), 8u);
}

// A state in the middle of a transfer, and one with halfwords that wait in the FIFO.
TEST_F(SPUTransfer, AStateKeepsTheTransfer) {
    for (const bool started : {true, false}) {
        SCOPED_TRACE(started);
        ctrl(0);
        samples(2);
        std::fill(m_ram + c_area / 2, m_ram + c_area / 2 + 64, uint16_t(0x5555));
        address(c_area);
        put(32);
        if (started) ctrl(0x10);
        cycle() += 5 * 24;
        auto state = std::make_unique<PCSX::SaveStates::SPU>();
        m_spu->save(*state);
        const uint64_t saved = cycle();
        address(0x60000);
        ctrl(0x20);
        cycle() += 9 * c_sample;
        cycle() = saved;
        m_spu->load(*state);
        if (!started) ctrl(0x10);
        cycle() += 3 * c_sample;
        ctrl(0);
        EXPECT_EQ(landed(), 32u);
        EXPECT_EQ(m_spu->getTransferAddr(), c_area + 64);
        samples(12);
    }
}

// A state goes on by itself after a load, with no register touched.
TEST_F(SPUTransfer, AStateGoesOnByItself) {
    address(c_area);
    write(H_SPUirqAddr, (c_area + 0x400) >> 3);
    ctrl(0x60);
    samples(2);
    dma(100, true);
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    const uint64_t saved = cycle();
    m_spu->save(*state);
    ctrl(0);
    write(H_SPUirqAddr, 0xe000);
    samples(400);
    ASSERT_EQ(stat() & 0x40, 0);
    cycle() = saved;
    m_emulator->m_cpu->unschedule(PCSX::Schedule::SPUIRQ);
    m_spu->load(*state);
    // The SPU has a look at its voices first. 400h bytes are 16 blocks.
    // Not by SPUSTAT, which makes the SPU look.
    using Memory = PCSX::Memory;
    const auto raised = [this] { return (m_emulator->m_mem->readHardwareRegister<Memory::ISTAT>() & 0x200) != 0; };
    m_emulator->m_mem->writeHardwareRegister<Memory::ISTAT>(0);
    for (int i = 0; i < 3 && !raised(); i++) {
        ASSERT_TRUE(m_emulator->m_cpu->isScheduled(PCSX::Schedule::SPUIRQ));
        cycle() = m_emulator->m_cpu->m_regs.scheduleTargets[static_cast<unsigned>(PCSX::Schedule::SPUIRQ)];
        due();
    }
    EXPECT_TRUE(raised());
    EXPECT_EQ(stat() & 0x40, 0x40);
    EXPECT_NEAR(cycle() - saved, 17600, 1000);
}

// Nor does what ran before the load, or before a hard reset, end up in the sound RAM of the state.
TEST_F(SPUTransfer, ALoadDropsTheTransferBefore) {
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    m_spu->save(*state);
    const uint64_t saved = cycle();
    samples(100);
    address(c_area);
    ctrl(0x20);
    samples(2);
    dma(1, true);
    samples(4);
    std::fill(m_ram, m_ram + 256 * 1024, uint16_t(0x1234));
    cycle() = saved;
    m_spu->load(*state);
    EXPECT_EQ(landed(), 0u);
    EXPECT_EQ(m_ram[c_area / 2], 0x5555);
    EXPECT_EQ(m_ram[c_area / 2 + 31], 0x5555);
}

// A DMA read started before the FIFO is full waits for that, and misses no IRQ9 on the way.
TEST_F(SPUTransfer, AReadDMAWaitsForTheFifo) {
    for (unsigned unit = 1; unit < 8; unit++) {
        SCOPED_TRACE(unit);
        ctrl(0);
        samples(2);
        address(c_area);
        write(H_SPUirqAddr, (c_area >> 3) + unit);
        ctrl(0x40);
        samples(3);
        ASSERT_EQ(stat() & 0x40, 0);
        const uint64_t from = cycle();
        cycle() += 700;
        ctrl(0x70);
        cycle() += 70;
        dma(2, false);
        EXPECT_EQ(stat() & 0x7bf, 0x30);
        for (unsigned i = 0; i < 4; i++) {
            cycle() += c_sample;
            due();
        }
        EXPECT_EQ(stat() & 0x40, 0x40);
        cycle() = from;
        samples(12);
    }
}

// TSA written in read mode: the FIFO keeps what it has, and the DMA goes on at the new address after it.
TEST_F(SPUTransfer, AnAddressWrittenInReadMode) {
    for (unsigned i = 0; i < 256; i++) m_ram[c_area / 2 + i] = 0x6000 + i;
    address(c_area + 0x100);
    ctrl(0x30);
    samples(6);
    address(c_area);
    uint16_t read[64];
    m_spu->readDMAMem(read, 64);
    m_spu->dmaStarted(2, 16, false);
    samples(12);
    EXPECT_EQ(read[0], 0x6080);
    EXPECT_EQ(read[31], 0x609f);
    EXPECT_EQ(read[32], 0x6000);
    EXPECT_EQ(read[63], 0x601f);
    address(c_area);
    ctrl(0);
    EXPECT_EQ(m_spu->getTransferAddr(), c_area);
}

// The end of a DMA write that has not landed goes to an address written then.
TEST_F(SPUTransfer, AnAddressWrittenInTheTailOfAWrite) {
    address(c_area);
    ctrl(0x20);
    samples(2);
    cycle() += dma(2, true);
    address(c_area + 0x200);
    samples(6);
    ctrl(0);
    const unsigned there = landed(c_area + 0x200);
    EXPECT_GT(there, 20u);
    EXPECT_EQ(landed() + there, 64u);
    EXPECT_EQ(m_ram[c_area / 2 + 0x100 + there - 1], 0x443f);
    EXPECT_EQ(m_spu->getTransferAddr(), c_area + 0x200 + there * 2);
}

// A stop cuts a DMA write after a load where it would have cut it without.
TEST_F(SPUTransfer, AStateInTheTailOfAWrite) {
    address(c_area);
    ctrl(0x20);
    samples(2);
    cycle() += dma(2, true);
    auto state = std::make_unique<PCSX::SaveStates::SPU>();
    m_spu->save(*state);
    const uint64_t saved = cycle();
    ctrl(0);
    const unsigned left = landed();
    const uint32_t end = m_spu->getTransferAddr();
    EXPECT_LT(left, 40u);
    cycle() = saved;
    m_spu->load(*state);
    EXPECT_EQ(landed(), 64u);
    ctrl(0);
    EXPECT_EQ(landed(), left);
    EXPECT_EQ(m_spu->getTransferAddr(), end);
}
