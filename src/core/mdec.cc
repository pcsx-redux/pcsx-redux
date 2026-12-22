/***************************************************************************
 *   Copyright (C) 2010 Gabriele Gorla                                     *
 *   Copyright (C) 2007 Ryan Schultz, PCSX-df Team, PCSX team              *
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

#include "core/mdec.h"

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <iterator>

#include "core/debug.h"
#include "core/logger.h"
#include "core/mdec-decoder.h"
#include "core/psxemulator.h"
#include "core/system.h"

enum {
    // mdec0: command register
    MDEC0_STP = 0x02000000,
    MDEC0_RGB24 = 0x08000000,
    MDEC0_SIZE_MASK = 0x0000FFFF,

    // mdec1: status register
    MDEC1_BUSY = 0x20000000,
    MDEC1_DREQ = 0x18000000,
    MDEC1_FIFO = 0xc0000000,
    MDEC1_RGB24 = 0x02000000,
    MDEC1_STP = 0x00800000,
    MDEC1_RESET = 0x80000000,
};

// The decoder itself - dequantizer, both IDCTs, colour stage - is in
// core/mdec-decoder.cc, shared with tools/mdec. What stays here is the chip
// around it: registers, DMA, the tables' lifetime, and the diagnostics.

void PCSX::MDEC::scaletable_init() {
    // Zero, not the standard constants. See the note in mdec.h: silicon has no
    // default here, and a decode before MDEC(3) produces nothing on hardware.
    m_tables.clearScale();
    scaleTableUploaded = false;
    warnedNoScaleTable = false;
}

void PCSX::MDEC::standardTables_init() {
    // For save states written before the raw quant tables and the scale matrix
    // were serialised. Those emulators always decoded with the standard matrix,
    // and the standard quant table is what nearly every game uploads.
    m_tables.setStandard();
    scaleTableUploaded = true;
    warnedNoScaleTable = false;
}

void PCSX::MDEC::iqtab_init(int *iqtab, const unsigned char *qt) { MDECDecoder::prescaleQuantTable(iqtab, qt); }

void PCSX::MDEC::qtab_fromIqtab(unsigned char *qt, const int *iqtab) {
    MDECDecoder::quantTableFromPrescaled(qt, iqtab);
}

// Copies words of the run-length stream out of guest memory. Decoding can run on past what DMA0 gave, so
// the address wraps at the RAM window like the MADR it came from. Unmapped pages read as all ones.
void PCSX::MDEC::readStream(void *dest, uint32_t address, uint32_t words) const {
    memset(dest, 0xff, words * 4);
    auto &mem = g_emulator->m_mem;
    auto *out = static_cast<uint8_t *>(dest);
    while (words) {
        const bool msan = mem->msanInitialized() && Memory::inMsanRange(address);
        const uint32_t from = msan ? address & ~3 : address & (Memory::c_dmaWindow - 4);
        const uint32_t run = std::min(words, (0x10000 - (from & 0xffff)) / 4);
        if (auto *p = mem->getPointer<uint8_t>(from)) memcpy(out, p, run * 4);
        out += run * 4;
        address += run * 4;
        words -= run;
    }
}

// Decodes the next macroblock into block_buffer.
void PCSX::MDEC::nextMacroblock() {
    // Unbounded, as the chip reads: it keeps pulling halfwords for as long as DMA1 asks for pixels. One
    // macroblock takes at most this many though: six blocks of a header and up to 64 codes, each of which
    // moves on by one coefficient or more.
    constexpr uint32_t c_maxHalfwords = 6 * (1 + DSIZE2);
    uint32_t copy[(c_maxHalfwords + 1) / 2 + 1];
    readStream(copy, mdec.rl, std::size(copy));
    const uint16_t *stream = reinterpret_cast<uint16_t *>(copy) + ((mdec.rl & 2) ? 1 : 0);
    int blk[DSIZE2 * 6];
    mdec.rl += (MDECDecoder::decodeMacroblock(blk, stream, m_tables) - stream) * sizeof(uint16_t);
    if (mdec.reg0 & MDEC0_RGB24) {
        yuv2rgb15(blk, reinterpret_cast<uint16_t *>(mdec.block_buffer));
    } else {
        yuv2rgb24(blk, mdec.block_buffer);
    }
}

void PCSX::MDEC::yuv2rgb15(int *blk, unsigned short *image) {
    MDECDecoder::toRGB15(blk, image, g_emulator->settings.get<Emulator::SettingBnWMdec>(),
                         (mdec.reg0 & MDEC0_STP) != 0);
}

void PCSX::MDEC::yuv2rgb24(int *blk, uint8_t *image) {
    MDECDecoder::toRGB24(blk, image, g_emulator->settings.get<Emulator::SettingBnWMdec>());
}

void PCSX::MDEC::init(void) {
    memset(&mdec, 0, sizeof(mdec));
    m_tables = {};
    scaletable_init();
    mdec.rl = mdec.rl_end = 0x100000;
}

// command register
void PCSX::MDEC::write0(uint32_t data) { mdec.reg0 = data; }

uint32_t PCSX::MDEC::read0(void) { return mdec.reg0; }

// status register
void PCSX::MDEC::write1(uint32_t data) {
    if (data & MDEC1_RESET) {  // mdec reset
        mdec.reg0 = 0;
        mdec.reg1 = 0;
        mdec.pending_dma1.adr = 0;
        mdec.block_buffer_pos = 0;
    }
}

uint32_t PCSX::MDEC::read1(void) {
    uint32_t v = mdec.reg1;
    return v;
}

void PCSX::MDEC::dma0(uint32_t adr, uint32_t bcr, uint32_t chcr) {
    int cmd = mdec.reg0;

    if (chcr != 0x01000201) {
        return;
    }

    /* mdec is STP till dma0 is released */
    mdec.reg1 |= MDEC1_STP;

    const uint32_t size = Memory::dmaCount(bcr >> 16) * (bcr & 0xffff);
    if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
        g_emulator->m_debug->checkDMA(0, adr, uint64_t(size) * 4, false);
    }

    // Past the end of the window the channel stops, and the MDEC waits for words that never come: DMA1
    // gets nothing until a reset. HW::dmaExec sets MADR, BCR and the error.
    if ((adr < Memory::c_dmaWindow) && (adr + uint64_t(size) * 4 > Memory::c_dmaWindow)) {
        scheduleMDECINDMAIRQ(size / 4);
        return;
    }

    switch (cmd >> 28) {
        case 0x3:  // decode
            if (!scaleTableUploaded && !warnedNoScaleTable) {
                warnedNoScaleTable = true;
                g_system->log(LogClass::HARDWARE,
                              _("MDEC decode issued with no scale table uploaded. Real hardware has no default "
                                "here and will decode this to flat grey; send MDEC(3) before MDEC(1).\n"));
            }
            mdec.rl = adr;
            /* now the mdec is busy till all data are decoded */
            mdec.reg1 |= MDEC1_BUSY;
            /* detect the end of decoding */
            mdec.rl_end = mdec.rl + size * 4;

            /* sanity check */
            if (mdec.rl_end <= mdec.rl) {
                scheduleMDECINDMAIRQ(size / 4);
                return;
            }

            /* process the pending dma1 */
            if (mdec.pending_dma1.adr) {
                dma1(mdec.pending_dma1.adr, mdec.pending_dma1.bcr, mdec.pending_dma1.chcr);
            }
            mdec.pending_dma1.adr = 0;
            return;

        case 0x4:  // quantization table upload
        {
            uint8_t tables[2 * DSIZE2];
            readStream(tables, adr, sizeof(tables) / 4);
            m_tables.setQuant(tables, tables + DSIZE2);
        }

            scheduleMDECINDMAIRQ(size / 4);
            return;

        case 0x6: {  // scale table, MDEC(3)
            // 64 signed halfwords with a 14-bit fractional part. This used to be
            // dropped on the floor, which meant a custom table silently decoded
            // with the standard one: correct-looking output here, different output
            // on hardware, and no diagnostic either way.
            int16_t table[DSIZE2];
            readStream(table, adr, sizeof(table) / 4);
            for (unsigned i = 0; i < DSIZE2; i++) table[i] = SWAP_LE16(table[i]);
            m_tables.setScale(table);
            scaleTableUploaded = true;
            warnedNoScaleTable = false;
        }
            scheduleMDECINDMAIRQ(size / 4);
            return;

        default:
            // printf("mdec unknown command\n");
            break;
    }

    scheduledCallback0();
}

void PCSX::MDEC::scheduledCallback0() {
    auto &mem = g_emulator->m_mem;
    mem->clearDMABusy<0>();
    mem->dmaInterrupt<0>();
}

#define MDEC_END_OF_DATA 0xfe00
#define SIZE_OF_24B_BLOCK (16 * 16 * 3)
#define SIZE_OF_16B_BLOCK (16 * 16 * 2)

// Where the n-th word that DMA1 moves goes, counted from the start of the transfer. A 15bpp macroblock comes
// out of the chip one 8x8 block after the other, and DMA1 puts each where it belongs in the 16x16 picture.
// Only that depth has been measured; 24bpp is taken in memory order.
uint32_t PCSX::MDEC::dma1Word(uint32_t n) const {
    if (!(mdec.reg0 & MDEC0_RGB24) || mdec.block_buffer_pos) return n;
    const uint32_t block = (n / 32) % 4;
    const uint32_t line = (n / 4) % 8;
    return (n & ~127) + (block & 2) * 32 + (block & 1) * 4 + line * 8 + n % 4;
}

uint32_t PCSX::MDEC::dma1Blocks(uint32_t adr, uint32_t bcr) const {
    const uint32_t blocks = Memory::dmaCount(bcr >> 16);
    const uint32_t blockSize = bcr & 0xffff;
    if ((adr >= Memory::c_dmaWindow) || (adr + uint64_t(blocks) * blockSize * 4 <= Memory::c_dmaWindow)) return blocks;
    const uint32_t room = (Memory::c_dmaWindow - adr) / 4;
    for (uint32_t n = 0; n < blocks * blockSize; n++) {
        if (dma1Word(n) >= room) return n / blockSize;
    }
    return blocks;
}

void PCSX::MDEC::dma1(uint32_t adr, uint32_t bcr, uint32_t chcr) {
    if (chcr != 0x01000200) return;

    const uint32_t words = Memory::dmaCount(bcr >> 16) * (bcr & 0xffff);
    const uint64_t bytes = uint64_t(words) * 4;
    auto &mem = g_emulator->m_mem;

    if (!(mdec.reg1 & MDEC1_BUSY)) {
        /* add to pending */
        mdec.pending_dma1.adr = adr;
        mdec.pending_dma1.bcr = bcr;
        mdec.pending_dma1.chcr = chcr;
        /* do not free the dma */
        return;
    }

    const bool debug = g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>();

    // A macroblock is 16x16 pixels of 2 or 3 bytes. The transfer takes as many words as it asked for,
    // whatever that is in macroblocks: the rest of the last one waits in block_buffer for the next.
    const uint32_t blockSize = (mdec.reg0 & MDEC0_RGB24) ? SIZE_OF_16B_BLOCK : SIZE_OF_24B_BLOCK;
    // Left over from a decode in the other depth.
    if (mdec.block_buffer_pos >= blockSize) mdec.block_buffer_pos = 0;

    if ((adr < Memory::c_dmaWindow) && (adr + bytes > Memory::c_dmaWindow)) {
        // The words are moved one at a time until the first that falls out of the window.
        const uint32_t room = (Memory::c_dmaWindow - adr) / 4;
        const uint32_t pos = mdec.block_buffer_pos / 4;
        for (uint32_t n = 0; n < words; n++) {
            const uint32_t to = dma1Word(n);
            if (to >= room) break;
            if ((pos + n) % (blockSize / 4) == 0) nextMacroblock();
            auto *p = mem->getPointer<uint8_t>(adr + to * 4);
            if (p) memcpy(p, mdec.block_buffer + (pos + to) * 4 % blockSize, 4);
            if (debug) g_emulator->m_debug->checkDMA(1, adr + to * 4, 4, true);
        }
    } else {
        mem->msanDmaWrite(adr, bytes);
        if (debug) g_emulator->m_debug->checkDMA(1, adr, bytes, true);
        mem->forEachDMARun(adr, words, [&](uint32_t *image, uint32_t address, uint32_t run) {
            while (run) {
                if (mdec.block_buffer_pos == 0) nextMacroblock();
                const uint32_t count = std::min(run, (blockSize - mdec.block_buffer_pos) / 4);
                memcpy(image, mdec.block_buffer + mdec.block_buffer_pos, count * 4);
                image += count;
                run -= count;
                mdec.block_buffer_pos += count * 4;
                if (mdec.block_buffer_pos == blockSize) mdec.block_buffer_pos = 0;
            }
        });
    }

    /* define the power of mdec */
    /* I guess the memory speed is limitating */
    scheduleMDECOUTDMAIRQ(uint32_t(std::min<double>(bytes * double(MDEC_BIAS), INT32_MAX)));
}

void PCSX::MDEC::scheduledCallback1() {
    /* Author : gschwind
     *
     * in that case we have done all decoding stuff
     * Note that : each block end with 0xfe00 flags
     * the list of blocks end with the same 0xfe00 flags
     * data loock like :
     *
     *  data block ...
     *  0xfe00
     *  data block ...
     *  0xfe00
     *  a lost of block ..
     *
     *  0xfe00
     *  the last block
     *  0xfe00
     *  0xfe00
     *
     * OR
     *
     * if the 0xfe00 is not present the data size is important.
     *
     */

    bool done = mdec.rl >= mdec.rl_end;
    if (!done) {
        uint16_t next[2];
        readStream(next, mdec.rl, 1);
        done = SWAP_LE16(next[(mdec.rl & 2) ? 1 : 0]) == MDEC_END_OF_DATA;
    }
    if (done) {
        mdec.reg1 &= ~MDEC1_STP;
        scheduledCallback0();
        mdec.reg1 &= ~MDEC1_BUSY;
    }

    auto &mem = g_emulator->m_mem;
    mem->clearDMABusy<1>();
    mem->dmaInterrupt<1>();
}
