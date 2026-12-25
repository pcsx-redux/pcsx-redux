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

// DMA past the end of RAM, as nugget's tests/dma/ram-edge measures it on SCPH-1000, 1001, 5501 and 7001:
// past 2MB a transfer goes on into the mirror, so at address 0, and the end of the 8MB window stops the
// channel with a bus error, with MADR and BCR left at the block that did not fit. No channel touches the
// part of the host buffer a 2MB machine lacks, or memory past the buffer.
// At the end, DMA2 without a request from the GPU.

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

#include "core/debug.h"
#include "core/gpu.h"
#include "core/mdec-decoder.h"
#include "core/mdec.h"
#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sstate.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "spu/interface.h"
#include "tests/test-system.h"

namespace {

using PCSX::Tests::TestSystem;

constexpr uint32_t c_words = 16;  // one block of 16 words: 16 bytes before the end, 48 after
constexpr uint32_t c_tail = 0x10;

class DMARamEnd : public ::testing::Test {
   protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->settings.get<PCSX::Emulator::SettingDynarec>().value = false;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        ASSERT_TRUE(PCSX::R3000Acpu::psxInit());
        memset(&m_emulator->m_cpu->m_regs, 0, sizeof(m_emulator->m_cpu->m_regs));
        m_spu = static_cast<PCSX::SPU::impl *>(m_emulator->m_spu.get());
        m_spu->init();
        ASSERT_TRUE(m_spu->openSynchronous());
        m_emulator->m_gpu = PCSX::GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        m_hw = m_emulator->m_hw.get();
        m_hw->write32(0x1f8010f0, 0x08888888);  // DPCR: all channels enabled
    }
    void TearDown() override {
        if (m_emulator) {
            if (m_emulator->m_gpu) m_emulator->m_gpu->shutdown();
            if (m_spu) m_spu->close();
            if (m_emulator->m_cpu) m_emulator->m_cpu->psxShutdown();
            m_emulator->m_mem->shutdown();
            m_emulator.reset();
        }
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    // The retail RAM_SIZE value: an 8MB window, with 2MB or 8MB of RAM behind it.
    void setRam(bool eightMB) {
        m_emulator->settings.get<PCSX::Emulator::Setting8MB>().value = eightMB;
        m_hw->write32(0x1f801060, 0xb88);
        memset(m_emulator->m_mem->m_wram, 0, 8 * 1024 * 1024);
    }
    uint32_t wram32(uint32_t offset) {
        uint32_t v;
        memcpy(&v, m_emulator->m_mem->m_wram + offset, 4);
        return v;
    }

    // Queues 2 * c_words pixels of a fast-filled colour in the GPU's read FIFO; returns one word of them.
    uint32_t queueVramRead() {
        auto gpu = m_emulator->m_gpu.get();
        for (uint32_t w : {0x020000f8u, 0u, (1u << 16) | (c_words * 2)}) gpu->writeData(w);
        gpu->drainRenderer();
        const uint16_t pixel = gpu->getVRAM().data<uint16_t>()[0];
        for (uint32_t w : {0xc0000000u, 0u, (1u << 16) | (c_words * 2)}) gpu->writeData(w);
        gpu->writeStatus(0x04000003);  // GP1(04h)=3: VRAM to CPU
        return (uint32_t(pixel) << 16) | pixel;
    }
    void gpuToRam(uint32_t madr) {
        m_hw->write32(0x1f8010a0, madr);
        m_hw->write32(0x1f8010a4, (1 << 16) | c_words);
        m_hw->write32(0x1f8010a8, 0x01000200);
    }
    // Puts c_words words of a known pattern at the start of sound RAM, with SPUCNT asking to read it.
    void queueSpuRead() {
        uint16_t pattern[c_words * 2];
        for (unsigned i = 0; i < c_words * 2; i++) pattern[i] = 0x1000 + i;
        m_hw->write16(0x1f801da6, 0);
        m_spu->writeDMAMem(pattern, c_words * 2);
        m_hw->write16(0x1f801da6, 0);
        m_hw->write16(0x1f801daa, 0x8030);  // SPUCNT: DMA read
    }
    static uint32_t spuWord(unsigned i) { return ((0x1000 + 2 * i + 1) << 16) | (0x1000 + 2 * i); }
    void spuToRam(uint32_t madr) {
        m_hw->write32(0x1f8010c0, madr);
        m_hw->write32(0x1f8010c4, (1 << 16) | c_words);
        m_hw->write32(0x1f8010c8, 0x01000200);
    }

    void setWram32(uint32_t offset, uint32_t v) { memcpy(m_emulator->m_mem->m_wram + offset, &v, 4); }
    uint16_t vram(unsigned x, unsigned y) {
        m_emulator->m_gpu->drainRenderer();
        return m_emulator->m_gpu->getVRAM().data<uint16_t>()[y * 1024 + x];
    }
    void dma(unsigned n, uint32_t madr, uint32_t bcr, uint32_t chcr) {
        m_hw->write32(0x1f801088 + n * 0x10, chcr & ~0x11000000);  // done with the last one
        m_hw->write32(0x1f801080 + n * 0x10, madr);
        m_hw->write32(0x1f801084 + n * 0x10, bcr);
        m_hw->write32(0x1f801088 + n * 0x10, chcr);
    }
    // c_words words of a known pattern ending c_tail bytes before the RAM end, the rest from 0.
    static uint32_t srcWord(unsigned i) { return 0x00010001 * (0x0400 + i); }
    void setSource(uint32_t ram) {
        for (unsigned i = 0; i < c_words; i++) {
            setWram32(i * 4 < c_tail ? ram - c_tail + i * 4 : i * 4 - c_tail, srcWord(i));
        }
    }
    // CPU-to-VRAM upload of 2 * c_words pixels straddling the RAM end, read back out of VRAM.
    void ramToGpu(uint32_t ram) {
        setSource(ram);
        auto gpu = m_emulator->m_gpu.get();
        gpu->writeStatus(0x04000002);  // GP1(04h)=2: CPU to GP0
        for (uint32_t w : {0xa0000000u, 0u, (1u << 16) | (c_words * 2)}) gpu->writeData(w);
        dma(2, ram - c_tail, (1 << 16) | c_words, 0x01000201);
        for (unsigned i = 0; i < c_words * 2; i++) EXPECT_EQ(vram(i, 0), 0x0400 + i / 2) << "pixel " << i;
    }
    // CPU-to-SPU upload straddling the RAM end, read back out of sound RAM.
    void ramToSpu(uint32_t ram) {
        setSource(ram);
        m_hw->write16(0x1f801da6, 0);
        m_hw->write16(0x1f801daa, 0x8020);  // SPUCNT: DMA write
        dma(4, ram - c_tail, (1 << 16) | c_words, 0x01000201);
        uint16_t back[c_words * 2];
        m_emulator->m_cpu->m_regs.cycle += 3 * 768;  // or what has not landed goes to the new address
        m_hw->write16(0x1f801da6, 0);
        m_spu->readDMAMem(back, c_words * 2);
        for (unsigned i = 0; i < c_words * 2; i++) EXPECT_EQ(back[i], 0x0400 + i / 2) << "halfword " << i;
    }

    // The channel stopped at the end of the window, before its one block was through.
    void expectStopped(unsigned n) {
        EXPECT_EQ(m_hw->read32(0x1f801080 + n * 0x10), 0x800000 - c_tail);
        EXPECT_EQ(m_hw->read32(0x1f801084 + n * 0x10), (1u << 16) | c_words);
        EXPECT_NE(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
    }
    // The first c_tail bytes made it, and address 0 is as it was.
    template <typename Expected>
    void expectCut(uint32_t ram, Expected expected) {
        for (uint32_t i = 0; i < c_tail / 4; i++) {
            EXPECT_EQ(wram32(ram - c_tail + i * 4), expected(i)) << "word " << i;
        }
        for (uint32_t i = 0; i < c_words; i++) EXPECT_EQ(wram32(i * 4), 0u) << "word " << i;
    }

    // The first c_tail bytes sit at the end of RAM, the rest at 0, and nothing follows them.
    template <typename Expected>
    void expectWrapped(uint32_t ram, Expected expected) {
        for (uint32_t i = 0; i < c_tail / 4; i++) {
            EXPECT_EQ(wram32(ram - c_tail + i * 4), expected(i)) << "word " << i;
        }
        for (uint32_t i = c_tail / 4; i < c_words; i++) {
            EXPECT_EQ(wram32(i * 4 - c_tail), expected(i)) << "word " << i;
        }
        EXPECT_EQ(wram32(c_words * 4 - c_tail), 0u);
    }

    TestSystem m_system;
    PCSX::System *m_oldSystem = nullptr;
    PCSX::Emulator *m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::SPU::impl *m_spu = nullptr;
    PCSX::HW *m_hw = nullptr;
};

}  // namespace

TEST_F(DMARamEnd, GpuToRamGoesOnIntoTheMirror) {
    setRam(false);
    const uint32_t word = queueVramRead();
    ASSERT_NE(word, 0u);
    gpuToRam(0x200000 - c_tail);
    expectWrapped(0x200000, [&](uint32_t) { return word; });
    for (uint32_t i = 0; i < c_words; i++) EXPECT_EQ(wram32(0x200000 + i * 4), 0u) << "word " << i;
    EXPECT_EQ(m_hw->read32(0x1f8010a0), 0x200000 - c_tail + c_words * 4);
    EXPECT_EQ(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
}

TEST_F(DMARamEnd, SpuToRamGoesOnIntoTheMirror) {
    setRam(false);
    queueSpuRead();
    spuToRam(0x200000 - c_tail);
    expectWrapped(0x200000, spuWord);
    for (uint32_t i = 0; i < c_words; i++) EXPECT_EQ(wram32(0x200000 + i * 4), 0u) << "word " << i;
    EXPECT_EQ(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
}

TEST_F(DMARamEnd, RamToGpuGoesOnIntoTheMirror) {
    setRam(false);
    ramToGpu(0x200000);
}

TEST_F(DMARamEnd, RamToSpuGoesOnIntoTheMirror) {
    setRam(false);
    ramToSpu(0x200000);
}

TEST_F(DMARamEnd, GpuToRamStopsAtTheWindowEnd) {
    for (bool eightMB : {false, true}) {
        setRam(eightMB);
        const uint32_t word = queueVramRead();
        ASSERT_NE(word, 0u);
        gpuToRam(0x800000 - c_tail);
        expectCut(eightMB ? 0x800000 : 0x200000, [&](uint32_t) { return word; });
        expectStopped(2);
        for (uint32_t i = 0; i < c_words; i++) m_emulator->m_gpu->readData();  // the rest of the picture
    }
}

TEST_F(DMARamEnd, SpuToRamStopsAtTheWindowEnd) {
    for (bool eightMB : {false, true}) {
        setRam(eightMB);
        queueSpuRead();
        spuToRam(0x800000 - c_tail);
        expectCut(eightMB ? 0x800000 : 0x200000, spuWord);
        expectStopped(4);
    }
}

TEST_F(DMARamEnd, WholeBlocksBeforeTheWindowEndGoThrough) {
    setRam(true);
    queueSpuRead();
    dma(4, 0x800000 - 0x20, (4 << 16) | 4, 0x01000200);
    for (unsigned i = 0; i < 8; i++) EXPECT_EQ(wram32(0x800000 - 0x20 + i * 4), spuWord(i)) << "word " << i;
    EXPECT_EQ(m_hw->read32(0x1f8010c0), 0x800000u);
    EXPECT_EQ(m_hw->read32(0x1f8010c4), (2u << 16) | 4u);
}

TEST_F(DMARamEnd, PacedTransferStopsAtTheWindowEnd) {
    // Started before the SPU asks for it, so it goes block by block once SPUCNT does.
    setRam(true);
    queueSpuRead();
    m_hw->write16(0x1f801daa, 0);
    dma(4, 0x800000 - 0x10, (3 << 16) | 2, 0x01000200);
    EXPECT_EQ(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
    m_hw->write16(0x1f801daa, 0x8030);
    for (unsigned i = 0; i < 4; i++) EXPECT_EQ(wram32(0x800000 - 0x10 + i * 4), spuWord(i)) << "word " << i;
    EXPECT_EQ(wram32(0), 0u);
    EXPECT_EQ(m_hw->read32(0x1f8010c0), 0x800000u);
    EXPECT_EQ(m_hw->read32(0x1f8010c4), (1u << 16) | 2u);
    EXPECT_NE(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
}

TEST_F(DMARamEnd, BackwardTransferStopsBelowZero) {
    setRam(false);
    for (unsigned i = 0; i < 3; i++) setWram32(i * 4, srcWord(i));
    setWram32(0x1ffffc, 0x7fff7fff);
    auto gpu = m_emulator->m_gpu.get();
    gpu->writeStatus(0x04000002);
    for (uint32_t w : {0xa0000000u, 0u, (1u << 16) | 8u}) gpu->writeData(w);
    dma(2, 8, (1 << 16) | 4, 0x01000203);
    EXPECT_EQ(m_hw->read32(0x1f8010a0), 8u);
    EXPECT_EQ(m_hw->read32(0x1f8010a4), (1u << 16) | 4u);
    EXPECT_NE(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
    gpu->writeData(0);  // completes the picture
    EXPECT_EQ(vram(0, 0), 0x0402);
    EXPECT_EQ(vram(4, 0), 0x0400);
    EXPECT_EQ(vram(6, 0), 0);
}

TEST_F(DMARamEnd, GpuListNodeGoesOnIntoTheMirror) {
    // A list whose only node has its header in the last word of RAM and its fill command at 0.
    setRam(false);
    setWram32(0x1ffffc, 0x03ffffff);
    setWram32(0, 0x02f8f8f8);
    setWram32(4, 0);
    setWram32(8, (16u << 16) | 16);
    m_emulator->m_gpu->writeStatus(0x04000002);
    dma(2, 0x1ffffc, 0, 0x01000401);
    EXPECT_EQ(vram(0, 0), 0x7fff);
}

TEST_F(DMARamEnd, GpuListInUnmappedRamEnds) {
    setRam(false);
    m_hw->write32(0x1f801060, 0x088);  // RAM_SIZE: a 1MB window
    setWram32(0x1000, 0x00180000);
    dma(2, 0x1000, 0, 0x01000401);
}

TEST_F(DMARamEnd, OtcStopsBelowZero) {
    setRam(false);
    dma(6, 0x000008, 8, 0x11000002);
    EXPECT_EQ(wram32(8), 0x000004u);
    EXPECT_EQ(wram32(4), 0x000000u);
    EXPECT_EQ(wram32(0), 0xfffffcu);
    EXPECT_EQ(wram32(0x1ffffc), 0u);
    EXPECT_NE(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
}

TEST_F(DMARamEnd, BusErrorRaisesBit31AndOneIrq) {
    setRam(false);
    m_hw->write32(0x1f8010f4, 0x7f000000);
    m_hw->write32(0x1f801070, 0);
    dma(6, 0x000008, 8, 0x11000002);
    EXPECT_EQ(m_hw->read32(0x1f8010f4), 0x80008000u);
    EXPECT_EQ(m_hw->read32(0x1f801070) & 8, 8u);
    // Bit 31 is still up, so a second error is not a second IRQ until DICR is written with bit 15 clear.
    m_hw->write32(0x1f801070, 0);
    dma(6, 0x000008, 8, 0x11000002);
    EXPECT_EQ(m_hw->read32(0x1f801070) & 8, 0u);
    m_hw->write32(0x1f8010f4, 0);
    EXPECT_EQ(m_hw->read32(0x1f8010f4), 0u);
    dma(6, 0x000008, 8, 0x11000002);
    EXPECT_EQ(m_hw->read32(0x1f801070) & 8, 8u);
}

TEST_F(DMARamEnd, OtcCountZeroIsTheMaximum) {
    setRam(false);
    dma(6, 0x100000, 0, 0x11000002);
    EXPECT_EQ(wram32(0x100004), 0u);
    EXPECT_EQ(wram32(0x100000), 0x0ffffcu);
    EXPECT_EQ(wram32(0x0c0008), 0x0c0004u);
    EXPECT_EQ(wram32(0x0c0004), 0xffffffu);
    EXPECT_EQ(wram32(0x0c0000), 0u);
}

TEST_F(DMARamEnd, OtcInsideRam) {
    setRam(false);
    dma(6, 0x1000, 4, 0x11000002);
    EXPECT_EQ(wram32(0x1004), 0u);
    EXPECT_EQ(wram32(0x1000), 0x0ffcu);
    EXPECT_EQ(wram32(0x0ff8), 0x0ff4u);
    EXPECT_EQ(wram32(0x0ff4), 0xffffffu);
    EXPECT_EQ(wram32(0x0ff0), 0u);
    EXPECT_EQ(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
}

TEST_F(DMARamEnd, GpuBlockSizeZeroIsTheMaximum) {
    setRam(false);
    auto gpu = m_emulator->m_gpu.get();
    gpu->writeStatus(0x04000002);
    setWram32(0x100000 + 0x3fffc, 0x7fff7fff);
    for (uint32_t w : {0xa0000000u, 0u, (256u << 16) | 512u}) gpu->writeData(w);
    dma(2, 0x100000, 1u << 16, 0x01000201);
    EXPECT_EQ(vram(511, 255), 0x7fff);
    EXPECT_EQ(m_hw->read32(0x1f8010a0), 0x140000u);
    EXPECT_EQ(m_hw->read32(0x1f8010a4), 0u);
    EXPECT_EQ(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
}

TEST_F(DMARamEnd, GpuBlockCountZeroIsTheMaximum) {
    // Forced and forward, so the same count goes through the block by block path as well.
    for (uint32_t chcr : {0x01000201u, 0x11000201u}) {
        setRam(false);
        auto gpu = m_emulator->m_gpu.get();
        gpu->writeStatus(0x04000002);
        const uint16_t mark = (chcr & 0x10000000) ? 0x1234 : 0x7fff;
        setWram32(0x100000 + 0x3fffc, mark * 0x10001u);
        for (uint32_t w : {0xa0000000u, 0u, (256u << 16) | 512u}) gpu->writeData(w);
        dma(2, 0x100000, 1, chcr);
        EXPECT_EQ(vram(511, 255), mark);
        EXPECT_EQ(m_hw->read32(0x1f8010a0), 0x140000u);
        EXPECT_EQ(m_hw->read32(0x1f8010a4), 1u);
    }
}

// Four macroblocks of flat blocks, each luma block its own grey, in 32 words with padding: 512 words of
// 15bpp picture. The same stream as nugget's tests/dma/ram-edge.
class MDECRamEnd : public DMARamEnd {
   protected:
    static constexpr uint32_t c_stream = 0x10200;
    static constexpr uint32_t c_picture = 0x20000;
    static constexpr uint32_t c_pictureWords = 512;
    static constexpr uint32_t c_inBcr = (1 << 16) | 32;
    static constexpr uint32_t c_outBcr = (16 << 16) | 32;
    static constexpr uint32_t c_window = 0x800000;

    static uint32_t streamWord(unsigned i) {
        if (i >= 24) return 0xfe00fe00;
        const int dc = (i % 6 < 2) ? 0 : int(i) * 7 - 80;
        return 0xfe000000 | (1 << 10) | (dc & 0x3ff);
    }
    void setUpMdec() {
        setRam(false);
        for (unsigned i = 0; i < 32; i++) setWram32(0x10000 + 4 * i, 0x08080808);
        PCSX::MDECDecoder::Tables standard;
        standard.setStandard();
        memcpy(m_emulator->m_mem->m_wram + 0x10100, standard.scale, 128);
        for (unsigned i = 0; i < 32; i++) setWram32(c_stream + 4 * i, streamWord(i));
        reset();
        dmaIn(0x40000001, 0x10000);
        dmaIn(0x60000000, 0x10100);
        dmaIn(0x38000020, c_stream);
        dma(1, c_picture, c_outBcr, 0x01000200);
        for (unsigned i = 0; i < c_pictureWords; i++) m_ref[i] = wram32(c_picture + 4 * i);
        ASSERT_NE(m_ref[0], m_ref[4]);
        ASSERT_NE(m_ref[0], m_ref[c_pictureWords - 1]);
        reset();
    }
    void reset() {
        m_hw->write32(0x1f801824, 0x80000000);
        m_hw->write32(0x1f801824, 0x60000000);
        m_hw->write32(0x1f8010f4, 0x7f000000);
    }
    void dmaIn(uint32_t command, uint32_t madr) {
        m_hw->write32(0x1f801820, command);
        dma(0, madr, c_inBcr, 0x01000201);
    }
    bool error() { return m_hw->read32(0x1f8010f4) & 0x8000; }
    uint32_t m_ref[c_pictureWords];
};

TEST_F(MDECRamEnd, StreamGoesOnIntoTheMirror) {
    setUpMdec();
    for (unsigned i = 0; i < 32; i++) setWram32((0x1fffe0 + 4 * i) & 0x1fffff, streamWord(i));
    memset(m_emulator->m_mem->m_wram + c_picture, 0, c_pictureWords * 4);
    dmaIn(0x38000020, 0x1fffe0);
    dma(1, c_picture, c_outBcr, 0x01000200);
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(c_picture + 4 * i), m_ref[i]) << i;
    EXPECT_EQ(m_hw->read32(0x1f801080), 0x200060u);
    EXPECT_FALSE(error());
}

TEST_F(MDECRamEnd, PictureGoesOnIntoTheMirror) {
    setUpMdec();
    dmaIn(0x38000020, c_stream);
    dma(1, 0x1fffe0, c_outBcr, 0x01000200);
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32((0x1fffe0 + 4 * i) & 0x1fffff), m_ref[i]) << i;
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(0x200000 + 4 * i), 0u) << i;
    EXPECT_EQ(m_hw->read32(0x1f801090), 0x2007e0u);
    EXPECT_FALSE(error());
}

TEST_F(MDECRamEnd, StreamStopsAtTheWindow) {
    setUpMdec();
    memset(m_emulator->m_mem->m_wram + c_picture, 0, c_pictureWords * 4);
    dmaIn(0x38000020, c_window - 0x20);
    EXPECT_TRUE(error());
    EXPECT_EQ(m_hw->read32(0x1f801080), c_window - 0x20);
    EXPECT_EQ(m_hw->read32(0x1f801084), c_inBcr);
    // The MDEC waits for the rest, so there is no picture.
    dma(1, c_picture, c_outBcr, 0x01000200);
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(c_picture + 4 * i), 0u) << i;
    EXPECT_NE(m_hw->read32(0x1f801098) & 0x01000000, 0u);
}

// DMA1 writes 15bpp pictures one 8x8 block at a time, 4 words a line.
TEST_F(MDECRamEnd, PictureStopsAtTheWindow) {
    for (uint32_t room : {8u, 32u}) {
        SCOPED_TRACE(room);
        setUpMdec();
        const uint32_t madr = c_window - room * 4;
        dmaIn(0x38000020, c_stream);
        dma(1, madr, c_outBcr, 0x01000200);
        EXPECT_TRUE(error());
        EXPECT_EQ(m_hw->read32(0x1f801090), madr);
        EXPECT_EQ(m_hw->read32(0x1f801094), c_outBcr);
        for (unsigned i = 0; i < room; i++) {
            EXPECT_EQ(wram32((madr + 4 * i) & 0x1fffff), (i % 8 < 4) ? m_ref[i] : 0u) << i;
        }
        for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(4 * i), 0u) << i;
        TearDown();
        SetUp();
    }
}

// Clearing CHCR while a transfer counts down to its interrupt: there is none, and the next one is not cut short.
TEST_F(MDECRamEnd, StoppedTransfersDoNotComplete) {
    setUpMdec();
    dmaIn(0x38000020, c_stream);
    dma(1, c_picture, c_outBcr, 0x01000200);
    auto pending = [this](PCSX::Schedule event) {
        return (m_emulator->m_cpu->m_regs.scheduleMask & (1u << static_cast<unsigned>(event))) != 0;
    };
    ASSERT_TRUE(pending(PCSX::Schedule::MDECINDMA));
    ASSERT_TRUE(pending(PCSX::Schedule::MDECOUTDMA));
    m_hw->write32(0x1f801088, 0);
    m_hw->write32(0x1f801098, 0);
    EXPECT_FALSE(pending(PCSX::Schedule::MDECINDMA));
    EXPECT_FALSE(pending(PCSX::Schedule::MDECOUTDMA));
}

// A reset is the MDEC's own. A DMA1 that waits for a picture gets the first one after it.
TEST_F(MDECRamEnd, WaitingDMASurvivesAReset) {
    setUpMdec();
    memset(m_emulator->m_mem->m_wram + c_picture, 0, c_pictureWords * 4);
    dma(1, c_picture, c_outBcr, 0x01000200);
    reset();
    dmaIn(0x38000020, c_stream);
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(c_picture + 4 * i), m_ref[i]) << i;
}

// Pictures can be taken in pieces that are no whole number of macroblocks, with a save state in between. The
// next piece goes on from where MADR was left: 32 words into a macroblock that is the start of Y2.
TEST_F(MDECRamEnd, SaveStateKeepsAHalfTakenMacroblock) {
    setUpMdec();
    dmaIn(0x38000020, c_stream);
    dma(1, 0x40000, (5 << 16) | 32, 0x01000200);
    const uint32_t next = m_hw->read32(0x1f801090);
    EXPECT_EQ(next, 0x40000u + 132 * 4);
    const std::string state = PCSX::SaveStates::save();
    dma(1, next, (11 << 16) | 32, 0x01000200);
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(0x40000 + 4 * i), m_ref[i]) << i;
    ASSERT_TRUE(PCSX::SaveStates::load(state));
    EXPECT_EQ(wram32(next), 0u);
    dma(1, next, (11 << 16) | 32, 0x01000200);
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(0x40000 + 4 * i), m_ref[i]) << i;
}

// Save states used to hold two registers and a position in the stream in RAM, and DMA0 ended together with the
// DMA1 that took the last of the picture.
class MDECOldSaveState : public MDECRamEnd {
   protected:
    static constexpr uint32_t c_decode = 0x38000020;
    static constexpr uint32_t c_macroblockBytes = 24;  // In the stream.

    // Takes the first blocks of the picture and makes the state an older version would have saved then.
    void takeAndSave(uint32_t blocks, bool ended, uint32_t streamPos, uint32_t taken, const uint32_t *macroblock) {
        using namespace PCSX::SaveStates;
        setUpMdec();
        memset(m_emulator->m_mem->m_wram + c_picture, 0, c_pictureWords * 4);
        dmaIn(c_decode, c_stream);
        dma(1, c_picture, (blocks << 16) | 32, 0x01000200);
        if (ended) finish(PCSX::Schedule::MDECOUTDMA);
        ASSERT_TRUE(busy(0));
        cancel(PCSX::Schedule::MDECINDMA);
        auto state = constructSaveState();
        capture(state);
        auto &mdec = state.get<MDECField>();
        mdec.get<MDECChipVersion>().value = 0;
        mdec.get<MDECReg0>().value = c_decode;
        mdec.get<MDECReg1>().value = 0x30000000;
        mdec.get<MDECRl>().value = c_stream + streamPos - 0x100000;
        mdec.get<MDECRlEnd>().value = c_stream + 128 - 0x100000;
        mdec.get<MDECBlockBufferPos>().value = taken;
        uint8_t buffer[768] = {};
        if (macroblock) memcpy(buffer, macroblock, 512);
        mdec.get<MDECBlockBuffer>().copyFrom(buffer);
        mdec.get<MDECDMAADR>().value = 0;
        reset();
        restore(state);
    }
    bool cancel(PCSX::Schedule event) {
        const uint32_t mask = 1 << static_cast<unsigned>(event);
        const bool scheduled = m_emulator->m_cpu->m_regs.scheduleMask & mask;
        m_emulator->m_cpu->m_regs.scheduleMask &= ~mask;
        return scheduled;
    }
    void finish(PCSX::Schedule event) {
        ASSERT_TRUE(cancel(event));
        if (event == PCSX::Schedule::MDECOUTDMA) {
            m_emulator->m_mdec->scheduledCallback1();
        } else {
            m_emulator->m_mdec->scheduledCallback0();
        }
    }
    bool busy(unsigned n) { return m_hw->read32(0x1f801088 + n * 0x10) & 0x01000000; }
    void expectDone() {
        finish(PCSX::Schedule::MDECOUTDMA);
        finish(PCSX::Schedule::MDECINDMA);
        EXPECT_FALSE(busy(0));
        EXPECT_FALSE(busy(1));
        EXPECT_EQ(m_hw->read32(0x1f801824) & 0xa0000000, 0x80000000u);
        for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(c_picture + 4 * i), m_ref[i]) << i;
    }
};

TEST_F(MDECOldSaveState, BetweenTwoSlices) {
    takeAndSave(8, true, 2 * c_macroblockBytes, 0, nullptr);
    dma(1, c_picture + 256 * 4, (8 << 16) | 32, 0x01000200);
    expectDone();
}

TEST_F(MDECOldSaveState, InsideAMacroblock) {
    takeAndSave(5, true, 2 * c_macroblockBytes, 32 * 4, m_ref + 128);
    dma(1, c_picture + 132 * 4, (11 << 16) | 32, 0x01000200);
    expectDone();
}

TEST_F(MDECOldSaveState, DuringTheLastSlice) {
    // The stream is padded, or it is not.
    for (uint32_t streamPos : {4 * c_macroblockBytes, 128u}) {
        SCOPED_TRACE(streamPos);
        takeAndSave(16, false, streamPos, 0, nullptr);
        ASSERT_TRUE(busy(1));
        expectDone();
        TearDown();
        SetUp();
    }
}

// Where MADR goes, and how the rest of the picture is laid out from a new MADR, on SCPH-1000, 5501 and 7001.
TEST_F(MDECRamEnd, PictureTakenInTwoTransfers) {
    struct Case {
        uint32_t bcr1, moved1, bcr2, moved2;
        std::string lines;  // of the second one: which 8x8 block each 4-word line is from
    };
    const Case cases[] = {
        {0x00010020, 4, 0x000f0020, 508, "1.1.1.1.1.1.1.1222222222222222245454545454545456"},
        {0x00010004, 8, 0x00150018, 500, "010101010101012222222222222222454545454545454567"},
        {0x00010004, 8, 0x007f0004, 504, "010101010101012222222222222222454545454545454567"},
        {0x00040004, 32, 0x007c0004, 480, "010101012222222222222222454545454545454567676767"},
        {0x00040004, 32, 0x000f0020, 452, "010101012222222222222222454545454545454567676767"},
        {0x00010010, 32, 0x001f0010, 480, "010101012222222222222222454545454545454567676767"},
        {0x00010020, 4, 0x00780004, 508, "1.1.1.1.1.1.1.1222222222222222245454545454545456"},
    };
    for (auto& c : cases) {
        SCOPED_TRACE(testing::Message() << std::hex << c.bcr1 << " then " << c.bcr2);
        setUpMdec();
        memset(m_emulator->m_mem->m_wram + 0x40000, 0xa5, 0x2000);
        dmaIn(0x38000020, c_stream);
        dma(1, 0x40000, c.bcr1, 0x01000200);
        EXPECT_EQ(m_hw->read32(0x1f801090), 0x40000u + c.moved1 * 4);
        dma(1, 0x41000, c.bcr2, 0x01000200);
        EXPECT_EQ(m_hw->read32(0x1f801090), 0x41000u + c.moved2 * 4);
        std::string lines;
        for (unsigned l = 0; l < c.lines.size(); l++) {
            const uint32_t word = wram32(0x41000 + 16 * l);
            // Blocks 2 and 3 are the same grey, so the first one that matches gets the line.
            char from = '.';
            for (unsigned b = 0; (from == '.') && (b < 10); b++) {
                if (word == m_ref[(b / 4) * 128 + (b & 2) * 32 + (b & 1) * 4]) from = '0' + b;
            }
            lines += from;
        }
        EXPECT_EQ(lines, c.lines);
        TearDown();
        SetUp();
    }
}

// The same in 24bpp, two words a letter, from 32 words before the second MADR. The corrections MADR gets can
// take it below where it started. SCPH-1001, 5501 and 7001.
TEST_F(MDECRamEnd, Picture24bppTakenInTwoTransfers) {
    struct Case {
        uint32_t bcr1, moved1, bcr2, moved2;
        std::string words;
    };
    const Case cases[] = {
        {0x00010020, 62, 0x00170020, 706,
         "111...111...111.00111000111000111222333222333222333222333222333222333222333222333444555444555444"},
        {0x00010004, 4, 0x001f0018, 726,
         "................01110001110001110001110001110001110001110001112223332223332223332223332223332223"},
        {0x00010004, 4, 0x00bf0004, 764,
         "................01110001110001110001110001110001110001110001112223332223332223332223332223332223"},
        {0x00030010, 6, 0x002d0010, 762,
         "................111...111...111...111...111...111...111...11122233322233322233322233322233322233"},
        {0x00010020, 62, 0x00b80004, 706,
         "111...111...111.00111000111000111222333222333222333222333222333222333222333222333444555444555444"},
        {0x00030020, 96, 0x00150020, 672,
         "................22233322233322233322233322233322233322233322233344455544455544455544455544455544"},
        {0x00020020, 34, 0x00160020, 734,
         "................1...111...111...111...111...1112223332223332223332223332223332223332223332223334"},
        {0x00010008, 14, 0x005f0008, 754,
         "............111.00111000111000111000111000111000111000111222333222333222333222333222333222333222"},
    };
    setUpMdec();
    dmaIn(0x30000020, c_stream);
    dma(1, 0x40000, (24 << 16) | 32, 0x01000200);
    EXPECT_EQ(m_hw->read32(0x1f801090), 0x40000u + 768 * 4);
    uint32_t grey[8];
    for (unsigned b = 0; b < 8; b++) grey[b] = wram32(0x40000 + 4 * ((b / 4) * 192 + (b & 2) * 48 + (b & 1) * 6));
    for (auto& c : cases) {
        SCOPED_TRACE(testing::Message() << std::hex << c.bcr1 << " then " << c.bcr2);
        TearDown();
        SetUp();
        setUpMdec();
        memset(m_emulator->m_mem->m_wram + 0x40000, 0xa5, 0x3000);
        dmaIn(0x30000020, c_stream);
        dma(1, 0x40000, c.bcr1, 0x01000200);
        EXPECT_EQ(m_hw->read32(0x1f801090), 0x40000u + c.moved1 * 4);
        dma(1, 0x41000, c.bcr2, 0x01000200);
        EXPECT_EQ(m_hw->read32(0x1f801090), 0x41000u + c.moved2 * 4);
        std::string words;
        for (unsigned i = 0; i < c.words.size(); i++) {
            const uint32_t word = wram32(0x41000 - 32 * 4 + 8 * i);
            char from = '.';
            for (unsigned b = 0; (from == '.') && (b < 8); b++) {
                if (word == grey[b]) from = '0' + b;
            }
            words += from;
        }
        EXPECT_EQ(words, c.words);
    }
}

// MADR steps over the neighbour of each 8x8 block, so where the words go decides if a block fits, not their count.
TEST_F(MDECRamEnd, FirstBlockEndsPastTheWindow) {
    setUpMdec();
    dmaIn(0x38000020, c_stream);
    dma(1, 0x7fff80, (1 << 16) | 32, 0x01000200);
    EXPECT_TRUE(error());
    EXPECT_EQ(m_hw->read32(0x1f801090), 0x7fff80u);
    EXPECT_EQ(m_hw->read32(0x1f801094), (1u << 16) | 32);
}

TEST_F(MDECRamEnd, SecondBlockEndsPastTheWindow) {
    setUpMdec();
    dmaIn(0x38000020, c_stream);
    dma(1, 0x7fff08, c_outBcr, 0x01000200);
    EXPECT_TRUE(error());
    EXPECT_EQ(m_hw->read32(0x1f801090), 0x7fff18u);
    EXPECT_EQ(m_hw->read32(0x1f801094), (15u << 16) | 32);
}

// 736 words from the middle of a macroblock move MADR by 706, which is all there is room for.
TEST_F(MDECRamEnd, Picture24bppEndsWithTheWindow) {
    setUpMdec();
    dmaIn(0x30000020, c_stream);
    dma(1, 0x40000, (1 << 16) | 32, 0x01000200);
    dma(1, c_window - 706 * 4, (23 << 16) | 32, 0x01000200);
    EXPECT_FALSE(error());
    EXPECT_EQ(m_hw->read32(0x1f801090), c_window);
    EXPECT_EQ(m_hw->read32(0x1f801094), 32u);
}

// A DMA1 that waits for a picture leaves its registers alone, also when CHCR is written again.
TEST_F(MDECRamEnd, WaitingDMA1StartedAgain) {
    setUpMdec();
    memset(m_emulator->m_mem->m_wram + c_picture, 0, c_pictureWords * 4);
    dma(1, c_picture, c_outBcr, 0x01000200);
    m_hw->write32(0x1f801098, 0x01000200);
    EXPECT_EQ(m_hw->read32(0x1f801090), c_picture);
    EXPECT_EQ(m_hw->read32(0x1f801094), c_outBcr);
    dmaIn(0x38000020, c_stream);
    EXPECT_FALSE(error());
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(c_picture + 4 * i), m_ref[i]) << i;
    EXPECT_EQ(m_hw->read32(0x1f801094), 32u);
}

// The same for a DMA0 that waits because the MDEC doesn't ask for input.
TEST_F(MDECRamEnd, WaitingDMA0StartedAgain) {
    setUpMdec();
    memset(m_emulator->m_mem->m_wram + c_picture, 0, c_pictureWords * 4);
    m_hw->write32(0x1f801824, 0x20000000);
    dmaIn(0x38000020, c_stream);
    m_hw->write32(0x1f801088, 0x01000201);
    EXPECT_FALSE(error());
    m_hw->write32(0x1f801824, 0x60000000);
    dma(1, c_picture, c_outBcr, 0x01000200);
    for (unsigned i = 0; i < c_pictureWords; i++) ASSERT_EQ(wram32(c_picture + 4 * i), m_ref[i]) << i;
}

// Breakpoints see the words that are written, not the neighbour's lines between them.
TEST_F(MDECRamEnd, BreakpointsOnTheWordsDMA1Writes) {
    using PCSX::Debug;
    setUpMdec();
    m_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>().get<PCSX::Emulator::DebugSettings::Debug>().value =
        true;
    unsigned written = 0, skipped = 0;
    auto count = [](unsigned &hits) {
        return [&hits](const Debug::Breakpoint *, uint32_t, unsigned, const char *) {
            hits++;
            return true;
        };
    };
    m_emulator->m_debug->addBreakpoint(0x80000000 + c_picture + 0x80, Debug::BreakpointType::Write, 4, "test",
                                       count(written));
    m_emulator->m_debug->addBreakpoint(0x80000000 + c_picture + 0x10, Debug::BreakpointType::Write, 4, "test",
                                       count(skipped));
    dma(1, c_picture, (1 << 16) | 32, 0x01000200);
    EXPECT_EQ(written, 0u);
    dmaIn(0x38000020, c_stream);
    EXPECT_EQ(written, 1u);
    EXPECT_EQ(skipped, 0u);
    m_emulator->m_debug->removeAllBreakpoints();
}

TEST_F(MDECRamEnd, BlockCountZeroRunsOutOfTheWindow) {
    setUpMdec();
    dmaIn(0x38000020, c_stream);
    dma(1, c_window - 0x1000, 32, 0x01000200);
    EXPECT_TRUE(error());
    EXPECT_EQ(m_hw->read32(0x1f801090), c_window);
    EXPECT_EQ(m_hw->read32(0x1f801094), ((0x10000u - 0x20) << 16) | 32);
}

// The words are all moved when the first write returns, but the channel is still busy: nothing starts again.
TEST_F(DMARamEnd, ChcrWrittenAgainWhileBusy) {
    setRam(false);
    m_emulator->m_gpu->writeStatus(0x04000002);
    dma(2, 0x100000, (1 << 16) | 16, 0x01000201);
    ASSERT_NE(m_hw->read32(0x1f8010a8) & 0x01000000, 0u);
    m_hw->write32(0x1f8010a8, 0x01000201);
    EXPECT_EQ(m_hw->read32(0x1f8010a0), 0x100040u);
    EXPECT_EQ(m_hw->read32(0x1f8010a4), 16u);
    EXPECT_EQ(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
}

// A block count of zero is 10000h of them, which cannot fit.
TEST_F(DMARamEnd, BlockCountZeroRunsOutOfTheWindow) {
    setRam(false);
    m_emulator->m_gpu->writeStatus(0x04000002);
    dma(2, 0x700000, 16, 0x01000201);
    EXPECT_NE(m_hw->read32(0x1f8010f4) & 0x8000, 0u);
    EXPECT_EQ(m_hw->read32(0x1f8010a0), 0x800000u);
    EXPECT_EQ(m_hw->read32(0x1f8010a4), (0xc000u << 16) | 16);
}

// The words of a macroblock go to their place in the picture, and only those count as written.
TEST_F(MDECRamEnd, PartOfAMacroblockInitializesWhatItWrites) {
    setUpMdec();
    auto &mem = *m_emulator->m_mem;
    mem.initMsan(true);
    const uint32_t picture = mem.msanAlloc(256 * 4);
    dmaIn(0x38000020, c_stream);
    dma(1, picture, (1 << 16) | 32, 0x01000200);
    for (uint32_t i = 0; i < 64; i++) {
        const auto status = mem.msanGetStatus<4>(picture + i * 4);
        EXPECT_EQ(status == PCSX::MsanStatus::OK, (i % 8) < 4) << "word " << i;
    }
}

TEST_F(MDECRamEnd, BlockSizeZeroIsTheMaximum) {
    setRam(false);
    reset();
    m_hw->write32(0x1f801820, 0x3800ffff);
    dma(0, 0x1000, 1 << 16, 0x01000201);
    EXPECT_EQ(m_hw->read32(0x1f801080), 0x1000u + 0x40000);
    EXPECT_FALSE(error());
}

// SWL and SWR read the word they store into, and that must not take anything out of a FIFO.
TEST_F(DMARamEnd, PartialStoresLeaveFIFOsAlone) {
    setRam(false);
    const uint32_t word = queueVramRead();
    ASSERT_NE(word, 0u);
    auto &mem = *m_emulator->m_mem;
    for (uint32_t i = 0; i < 2 * c_words; i++) mem.read32Masked(0x1f801810, 0);
    EXPECT_TRUE(m_emulator->m_gpu->hasPendingReadback());
    for (uint32_t i = 0; i < c_words; i++) EXPECT_EQ(mem.read32(0x1f801810), word) << "word " << i;
}

// What DMA2 does without a DREQ, which is GP1(04h)=0, and with CHCR bits 28 and 29 (nugget tests/dma/edges,
// SCPH-1000, 5501 and 7001). The words are GP0(E1h), read back as GPUSTAT bits 0-10.
class DMA2Request : public DMARamEnd {
   protected:
    static constexpr uint32_t c_list = 0x1000;
    static constexpr uint32_t c_nodes = 4;

    void SetUp() override {
        DMARamEnd::SetUp();
        setRam(false);
        m_emulator->m_gpu->writeStatus(0);
        request(0);
        gp0(0xe1000000);
    }
    void gp0(uint32_t value) { m_emulator->m_gpu->writeData(value); }
    void request(unsigned direction) { m_emulator->m_gpu->writeStatus(0x04000000 | direction); }
    uint32_t seen() { return m_emulator->m_gpu->readStatus() & 0x7ff; }
    uint32_t madr() { return m_hw->read32(0x1f8010a0); }
    uint32_t bcr() { return m_hw->read32(0x1f8010a4); }
    uint32_t chcr() { return m_hw->read32(0x1f8010a8); }
    uint32_t dicr() { return m_hw->read32(0x1f8010f4); }
    void setChcr(uint32_t value) { m_hw->write32(0x1f8010a8, value); }
    // Runs the event that ends the transfer, if one is due.
    bool finish() {
        auto &cpu = m_emulator->m_cpu;
        if (!cpu->isScheduled(PCSX::Schedule::GPUDMA)) return false;
        cpu->unschedule(PCSX::Schedule::GPUDMA);
        m_emulator->m_gpu->gpuInterrupt();
        return true;
    }
    static uint32_t node(uint32_t n) { return c_list + n * 16; }
    // Node n sends GP0(E1h) with n + 1.
    void startList(uint32_t value) {
        for (uint32_t n = 0; n < c_nodes; n++) {
            setWram32(node(n), 0x01000000 | (n == c_nodes - 1 ? 0xffffff : node(n + 1)));
            setWram32(node(n) + 4, 0xe1000001 + n);
        }
        dma(2, c_list, 0, value);
    }
    // Word n is GP0(E1h) with n + 1.
    void startWords(uint32_t words, uint32_t bcrValue, uint32_t value) {
        for (uint32_t n = 0; n < words; n++) setWram32(c_list + n * 4, 0xe1000001 + n);
        dma(2, c_list, bcrValue, value);
    }
};

TEST_F(DMA2Request, AListWaitsAtItsFirstHeader) {
    startList(0x01000401);
    EXPECT_FALSE(finish());
    EXPECT_EQ(seen(), 0u);
    EXPECT_EQ(madr(), c_list);
    EXPECT_EQ(chcr(), 0x01000401u);
    request(2);
    EXPECT_EQ(seen(), c_nodes);
    EXPECT_TRUE(finish());
    EXPECT_EQ(madr(), 0xffffffu);
    EXPECT_EQ(chcr(), 0x00000401u);
}

TEST_F(DMA2Request, Bit28SendsOneNode) {
    m_hw->write32(0x1f8010f4, 0x00840004);  // an interrupt for each
    startList(0x11000401);
    for (uint32_t n = 1; n < c_nodes; n++) {
        EXPECT_FALSE(finish());
        EXPECT_EQ(seen(), n);
        EXPECT_EQ(madr(), node(n));
        EXPECT_EQ(chcr(), 0x01000401u);
        EXPECT_EQ(dicr(), 0x84840004u);
        m_hw->write32(0x1f8010f4, 0x7f840004);
        setChcr(0x11000401);
    }
    EXPECT_EQ(dicr(), 0x00840004u);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), c_nodes);
    EXPECT_EQ(chcr(), 0x00000401u);
    EXPECT_EQ(dicr(), 0x84840004u);
}

TEST_F(DMA2Request, Bits28And29SendTheWholeList) {
    startList(0x31000401);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), c_nodes);
    EXPECT_EQ(madr(), 0xffffffu);
    EXPECT_EQ(chcr(), 0x20000401u);
}

TEST_F(DMA2Request, AForcedListWithARequestRunsThrough) {
    request(2);
    startList(0x11000401);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), c_nodes);
    EXPECT_EQ(chcr(), 0x00000401u);
}

TEST_F(DMA2Request, AStoppedListStartsAfresh) {
    startList(0x01000401);
    setChcr(0x00000401);
    request(2);
    EXPECT_EQ(seen(), 0u);
    startList(0x01000401);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), c_nodes);
}

TEST_F(DMA2Request, Bits28And29SendEveryBlock) {
    startWords(16, (4 << 16) | 4, 0x31000201);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), 16u);
    EXPECT_EQ(madr(), c_list + 64);
    EXPECT_EQ(bcr(), 4u);
    EXPECT_EQ(chcr(), 0x20000201u);
}

// The event that would have ended the first transfer is not the second one's.
TEST_F(DMA2Request, AWaitingTransferOutlivesTheOneItReplaces) {
    request(2);
    startWords(16, (4 << 16) | 4, 0x01000201);
    request(0);
    m_hw->write32(0x1f8010a0, c_list);
    m_hw->write32(0x1f8010a4, (2 << 16) | 4);
    setChcr(0x01000201);
    EXPECT_FALSE(finish());
    EXPECT_EQ(chcr(), 0x01000201u);
    request(2);
    EXPECT_EQ(seen(), 8u);
    EXPECT_TRUE(finish());
}

TEST_F(DMA2Request, ABurstAfterBlocksIsNotTheSameTransfer) {
    request(2);
    startWords(16, (4 << 16) | 4, 0x01000201);
    m_hw->write32(0x1f8010a0, c_list);
    m_hw->write32(0x1f8010a4, 2);
    setChcr(0x01000001);
    EXPECT_EQ(seen(), 2u);
    EXPECT_TRUE(finish());
}

TEST_F(DMA2Request, ABurstWaitsForTheRequest) {
    startWords(16, 16, 0x01000001);
    EXPECT_FALSE(finish());
    EXPECT_EQ(seen(), 0u);
    EXPECT_EQ(chcr(), 0x01000001u);
    request(2);
    EXPECT_EQ(seen(), 16u);
    EXPECT_TRUE(finish());
    EXPECT_EQ(madr(), c_list);
    EXPECT_EQ(bcr(), 16u);
    EXPECT_EQ(chcr(), 0x00000001u);
}

TEST_F(DMA2Request, Bit29HoldsAForcedBurst) {
    startWords(16, 16, 0x31620101);
    EXPECT_FALSE(finish());
    EXPECT_EQ(seen(), 0u);
    EXPECT_EQ(madr(), c_list);
    EXPECT_EQ(chcr(), 0x31620101u);
    setChcr(0x11620101);
    EXPECT_EQ(chcr(), 0x01620101u);
    EXPECT_EQ(seen(), 16u);
    // Too late to hold it, and no second transfer.
    gp0(0xe1000000);
    setChcr(0x21620101);
    EXPECT_EQ(seen(), 0u);
    EXPECT_TRUE(finish());
    EXPECT_EQ(madr(), c_list + 64);
    EXPECT_EQ(bcr(), 0u);
}

TEST_F(DMA2Request, OnlyWordsWithAddressBit2ArriveUnasked) {
    setWram32(c_list, 0x02ffffff);
    setWram32(c_list + 4, 0xe1000001);
    setWram32(c_list + 8, 0xe1000002);
    dma(2, c_list, 0, 0x11000401);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), 1u);
    startWords(3, 3, 0x11000001);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), 2u);
}

TEST_F(DMA2Request, AStoppedTransferDoesNotEndTheNextOne) {
    request(2);
    startList(0x01000401);
    setChcr(0x00000401);
    request(0);
    startList(0x01000401);
    EXPECT_FALSE(finish());
    EXPECT_EQ(chcr(), 0x01000401u);
    request(2);
    EXPECT_TRUE(finish());
}

TEST_F(DMA2Request, SteppingStopsAtTheEndOfTheList) {
    // What the word at FFFFFCh, a mirror of the last one in RAM, must not be taken for.
    setWram32(0x1ffffc, 0x01001000);
    startList(0x11000401);
    for (uint32_t n = 1; n < c_nodes + 3; n++) setChcr(0x11000401);
    EXPECT_EQ(madr(), 0xffffffu);
    EXPECT_EQ(chcr(), 0x01000401u);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), c_nodes);
    EXPECT_EQ(chcr(), 0x00000401u);
    request(2);
    EXPECT_FALSE(finish());
}

TEST_F(DMA2Request, ABurstInsideAPolygonGoesOnWithTheNextRequest) {
    request(2);
    gp0(0x20000000);
    startWords(16, 16, 0x01000001);
    EXPECT_FALSE(finish());
    for (unsigned i = 0; i < 3; i++) gp0(0);
    request(2);
    EXPECT_TRUE(finish());
    EXPECT_EQ(seen(), 16u);
}

TEST_F(DMA2Request, Bit29AloneDoesNothing) {
    request(2);
    startWords(16, 16, 0x21000001);
    EXPECT_EQ(seen(), 16u);
    EXPECT_TRUE(finish());
    gp0(0xe1000000);
    startWords(16, (4 << 16) | 4, 0x21000201);
    EXPECT_EQ(seen(), 16u);
    EXPECT_TRUE(finish());
}

TEST_F(DMARamEnd, NothingMovesPastTheWindow) {
    setRam(false);
    m_emulator->m_gpu->writeStatus(0x04000002);
    setWram32(0x10, 0xe1000001);
    dma(2, 0x800010, (1 << 16) | 1, 0x01000201);
    EXPECT_EQ(m_emulator->m_gpu->readStatus() & 0x7ff, 0u);
    EXPECT_EQ(m_hw->read32(0x1f8010a0), 0x800010u);
    EXPECT_EQ(m_hw->read32(0x1f8010a4), (1u << 16) | 1u);
    EXPECT_EQ(m_hw->read32(0x1f8010f4) & 0x8000, 0x8000u);
    m_hw->write32(0x1f8010f4, 0);
    dma(6, 0x800010, 4, 0x11000002);
    EXPECT_EQ(wram32(0x10), 0xe1000001u);
    EXPECT_EQ(wram32(0x0c), 0u);
    EXPECT_EQ(m_hw->read32(0x1f8010f4) & 0x8000, 0x8000u);
    EXPECT_EQ(m_hw->read32(0x1f8010e8) & 0x01000000, 0u);
}
