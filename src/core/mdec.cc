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

#include <assert.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <iterator>

#include "core/debug.h"
#include "core/logger.h"
#include "core/mdec-decoder.h"
#include "core/psxemulator.h"
#include "core/system.h"

// MDEC1, read.
static constexpr uint32_t c_outEmpty = 0x80000000;
static constexpr uint32_t c_inFull = 0x40000000;
static constexpr uint32_t c_busy = 0x20000000;
static constexpr uint32_t c_inRequest = 0x10000000;
static constexpr uint32_t c_outRequest = 0x08000000;
// MDEC1, written.
static constexpr uint32_t c_reset = 0x80000000;
static constexpr uint32_t c_enableIn = 0x40000000;
static constexpr uint32_t c_enableOut = 0x20000000;

static constexpr uint32_t c_chcrBusy = 0x01000000;
static constexpr uint16_t c_padding = 0xfe00;

// How much decoded output the chip holds past the decoder. With one 15bpp macroblock decoded, the decoder goes
// on to Y3, Y4 and the next Cr after 15, 47 and 79 words are read.
static constexpr uint32_t c_outRoom = 49;
// While input is still needed, output is asked for with more than this many words of it.
static constexpr uint32_t c_outLevel = 25;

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

void PCSX::MDEC::init(void) {
    m_state = {};
    m_tables = {};
    scaletable_init();
}

// The behaviour below is that of nugget tests/mdec/status on SCPH-1000, 1001, 5501, 7001 and 9002, except
// where a comment says otherwise. The decoder takes no time of its own: it goes as far as its input and the
// room for its output let it, and what paces a movie is the duration of DMA1.

bool PCSX::MDEC::roomForLuma() const {
    const auto depth = static_cast<MDECDecoder::Depth>((m_state.command >> 27) & 3);
    return m_state.outCount + MDECDecoder::wordsPerRow(depth) * DSIZE <= c_outRoom;
}

bool PCSX::MDEC::canAccept() const {
    if ((m_state.remaining == 0) || m_state.draining) return false;
    if (m_state.kind != Decode) return true;
    // The decoder does not ask for the input of a luma block before there is room for the pixels.
    const bool lumaNext = !isColour() || (m_state.block >= 2);
    return !lumaNext || roomForLuma();
}

void PCSX::MDEC::startCommand(uint32_t command) {
    auto &s = m_state;
    s.command = command;
    s.fifoCount = s.fifoPos = s.draining = 0;
    s.codeCount = s.coefficient = s.block = s.waiting = 0;
    s.remaining = 0;
    s.kind = None;
    s.counter = command & 0xffff;
    switch (command >> 29) {
        case 1:
            if (!scaleTableUploaded && !warnedNoScaleTable) {
                warnedNoScaleTable = true;
                g_system->log(LogClass::HARDWARE,
                              _("MDEC decode issued with no scale table uploaded. Real hardware has no default "
                                "here and will decode this to flat grey; send MDEC(3) before MDEC(1).\n"));
            }
            s.kind = Decode;
            s.remaining = command & 0xffff;
            s.writeBuffer = 0;
            s.late = s.readBuffer;
            s.rowsPending = 0;
            if (s.outCount == 0) s.outIndex = 0;
            break;
        case 2:
            s.kind = Quant;
            s.remaining = (command & 1) ? 32 : 16;
            break;
        case 3:
            s.kind = Scale;
            s.remaining = 32;
            break;
        default:
            return;
    }
    s.counter = (s.remaining - 1) & 0xffff;
}

void PCSX::MDEC::acceptWord(uint32_t word) {
    auto &s = m_state;
    s.fifo[s.fifoCount++] = word;
    s.remaining--;
    s.counter = (s.counter - 1) & 0xffff;
    if ((s.fifoCount < 32) && s.remaining) return;
    if (s.kind == Decode) {
        s.fifoPos = 0;
        s.draining = 1;
    } else {
        finishTable();
        s.fifoCount = 0;
    }
}

void PCSX::MDEC::finishTable() {
    if (m_state.kind == Quant) {
        uint8_t tables[2 * DSIZE2];
        for (unsigned i = 0; i < sizeof(tables); i++) tables[i] = m_state.fifo[i / 4] >> (i % 4 * 8);
        // Without bit 0 there is no second table, and the one in place stays.
        const bool both = (m_state.command & 1) != 0;
        if (!both) memcpy(tables + DSIZE2, m_tables.qtUV, DSIZE2);
        m_tables.setQuant(tables, tables + DSIZE2);
        return;
    }
    int16_t table[DSIZE2];
    for (unsigned i = 0; i < DSIZE2; i++) table[i] = static_cast<int16_t>(m_state.fifo[i / 2] >> (i % 2 * 16));
    m_tables.setScale(table);
    scaleTableUploaded = true;
    warnedNoScaleTable = false;
}

void PCSX::MDEC::readCode(uint16_t code) {
    auto &s = m_state;
    if (s.codeCount == 0) {
        if (code == c_padding) return;
        s.coefficient = 0;
        s.codes[s.codeCount++] = code;
        return;
    }
    s.coefficient += (code >> 10) + 1;
    if (s.coefficient <= 63) s.codes[s.codeCount++] = code;
    // An end code is one with the longest run. A block with all of its coefficients needs none.
    if (s.coefficient >= 63) finishBlock();
}

void PCSX::MDEC::finishBlock() {
    auto &s = m_state;
    uint16_t codes[DSIZE2 + 1];
    for (unsigned i = 0; i < s.codeCount; i++) codes[i] = SWAP_LE16(static_cast<uint16_t>(s.codes[i]));
    codes[s.codeCount] = SWAP_LE16(c_padding);
    s.codeCount = s.coefficient = 0;
    int block[DSIZE2];
    const bool luma = !isColour() || (s.block >= 2);
    MDECDecoder::decodeBlock(block, codes, m_tables, luma);
    if (luma) {
        memcpy(s.luma[s.writeBuffer], block, sizeof(block));
        s.waiting = 1;
    } else {
        memcpy(s.chroma + s.block * DSIZE2, block, sizeof(block));
        s.block++;
    }
}

void PCSX::MDEC::emitRows(unsigned buffer, unsigned first, unsigned rows) {
    auto &s = m_state;
    MDECDecoder::Output format;
    format.depth = static_cast<MDECDecoder::Depth>((s.command >> 27) & 3);
    format.isSigned = (s.command & 0x04000000) != 0;
    format.bit15 = (s.command & 0x02000000) != 0;
    format.grey = g_emulator->settings.get<Emulator::SettingBnWMdec>();
    uint32_t words[6 * DSIZE];
    MDECDecoder::toWords(words, s.luma[buffer], s.chroma, (s.block - 2) & 3, first, rows, format);
    const unsigned count = MDECDecoder::wordsPerRow(format.depth) * rows;
    for (unsigned i = 0; i < count; i++) {
        assert(s.outCount < std::size(s.out));
        s.out[(s.outPos + s.outCount++) % std::size(s.out)] = words[i];
    }
}

void PCSX::MDEC::emitLuma() {
    auto &s = m_state;
    s.waiting = 0;
    if (!s.late) {
        emitRows(s.readBuffer, 0, DSIZE);
        s.readBuffer ^= 1;
    } else {
        // Measured for mono only.
        if (s.rowsPending) {
            emitRows(s.readBuffer, 1, DSIZE - 1);
            s.readBuffer ^= 1;
        }
        emitRows(s.readBuffer, 0, 1);
        s.rowsPending = 1;
    }
    s.writeBuffer ^= 1;
    if (isColour()) s.block = (s.block + 1) % 6;
}

bool PCSX::MDEC::runDecoder() {
    auto &s = m_state;
    if (s.kind != Decode) return false;
    if (s.waiting) {
        if (!roomForLuma()) return false;
        emitLuma();
        return true;
    }
    if (s.draining) {
        while (!s.waiting && (s.fifoPos < 64)) {
            const uint32_t word = s.fifo[s.fifoPos / 2];
            readCode(static_cast<uint16_t>(word >> (s.fifoPos % 2 * 16)));
            s.fifoPos++;
        }
        if (s.fifoPos == 64) s.fifoCount = s.draining = 0;
        return true;
    }
    if (inputEnded() && s.rowsPending) {
        emitRows(s.readBuffer, 1, DSIZE - 1);
        s.readBuffer ^= 1;
        s.rowsPending = 0;
        return true;
    }
    return false;
}

uint32_t PCSX::MDEC::macroblockWords() const {
    return MDECDecoder::wordsPerRow(static_cast<MDECDecoder::Depth>((m_state.command >> 27) & 3)) * DSIZE * 4;
}

// Where the n-th word of a macroblock goes. They leave the chip one 8x8 block after the other, and DMA1 puts
// each where it belongs in the 16x16 picture. It counts from the word the transfer starts with.
uint32_t PCSX::MDEC::wordOffset(uint32_t n) const {
    if (!isColour()) return n;
    const uint32_t row = MDECDecoder::wordsPerRow(static_cast<MDECDecoder::Depth>((m_state.command >> 27) & 3));
    const uint32_t blockWords = row * DSIZE;
    const uint32_t block = n / blockWords % 4;
    return n / (blockWords * 4) * (blockWords * 4) + (block / 2) * blockWords * 2 + n / row % DSIZE * row * 2 +
           (block & 1) * row + n % row;
}

uint32_t PCSX::MDEC::popWord() {
    auto &s = m_state;
    // Reading on with nothing left repeats old output on some models and gives noise on others.
    if (s.outCount == 0) return s.lastOut;
    s.lastOut = s.out[s.outPos];
    s.outPos = (s.outPos + 1) % std::size(s.out);
    s.outCount--;
    if (isColour()) s.outIndex = (s.outIndex + 1) % macroblockWords();
    return s.lastOut;
}

bool PCSX::MDEC::runDMA0() {
    auto &s = m_state;
    auto &dma = s.dma0;
    bool moved = false;
    while (dma.active) {
        if (!g_emulator->m_mem->isDMABusy<0>()) {
            dma.active = 0;
            break;
        }
        // The request is looked at between blocks.
        if ((dma.inBlock == 0) && (!(s.enables & c_enableIn) || !canAccept())) break;
        if (s.remaining) {
            if (!canAccept()) break;
            uint32_t word;
            readStream(&word, dma.address, 1);
            acceptWord(SWAP_LE32(word));
        }
        moved = true;
        dma.address += 4;
        if (++dma.inBlock < dma.blockSize) continue;
        dma.inBlock = 0;
        if (--dma.blocks == 0) dma.active = 0;
    }
    return moved;
}

bool PCSX::MDEC::runDMA1() {
    auto &s = m_state;
    auto &dma = s.dma1;
    if (!dma.active || !(s.enables & c_enableOut)) return false;
    auto &mem = g_emulator->m_mem;
    if (!mem->isDMABusy<1>()) {
        dma.active = 0;
        return false;
    }
    bool moved = false;
    uint32_t from = wordOffset(s.outIndex);
    while (dma.left) {
        // A transfer that asks for more than the decode gives still ends.
        const bool over = (s.outCount == 0) && (dma.left != dma.words) && (s.kind == Decode) && inputEnded() &&
                          !s.waiting && !s.rowsPending;
        if ((s.outCount == 0) && !over) return moved;
        const uint32_t to = over ? from + 1 : wordOffset(s.outIndex + 1);
        const uint32_t word = popWord();
        if (!mem->dmaReaches(dma.address)) {
            dma.stopped = 1;
            break;
        }
        if (auto *p = mem->getPointer<uint32_t>(dma.address)) *p = SWAP_LE32(word);
        mem->msanDmaWrite(dma.address, 4);
        dma.address += (to - from) * 4;
        if (!over && isColour()) from = s.outIndex ? to : 0;
        dma.left--;
        moved = true;
    }
    dma.active = 0;
    dma.finishing = 1;
    const double bytes = dma.words * 4.0;
    /* define the power of mdec */
    /* I guess the memory speed is limitating */
    scheduleMDECOUTDMAIRQ(uint32_t(std::min<double>(bytes * double(MDEC_BIAS), INT32_MAX)));
    return true;
}

void PCSX::MDEC::run() {
    const bool wasActive = m_state.dma0.active != 0;
    bool moved;
    do {
        moved = runDMA0();
        moved |= runDecoder();
        moved |= runDMA1();
    } while (moved);
    if (wasActive && !m_state.dma0.active && g_emulator->m_mem->isDMABusy<0>()) {
        // The last of the input goes in as the output leaves.
        const uint32_t words =
            m_state.dma1.finishing ? uint32_t(m_state.dma1.words * 4 * MDEC_BIAS) : m_state.dma0.words;
        scheduleMDECINDMAIRQ(std::max<uint32_t>(words, 1));
    }
}

void PCSX::MDEC::write0(uint32_t data) {
    if (m_state.remaining == 0) {
        startCommand(data);
    } else if (canAccept()) {
        acceptWord(data);
    }
    run();
}

uint32_t PCSX::MDEC::read0(void) {
    const uint32_t word = popWord();
    run();
    return word;
}

void PCSX::MDEC::write1(uint32_t data) {
    auto &s = m_state;
    if (data & c_reset) {
        // The tables stay, and so does what the input and the block buffers hold.
        State fresh = {};
        memcpy(fresh.fifo, s.fifo, sizeof(s.fifo));
        memcpy(fresh.luma, s.luma, sizeof(s.luma));
        memcpy(fresh.chroma, s.chroma, sizeof(s.chroma));
        fresh.lastOut = s.lastOut;
        // The DMA channels are not part of it: one that was started goes on once the MDEC asks again
        // (SCPH-1000, 5501 and 7001, with DMA0 and DMA1 both waiting).
        fresh.dma0 = s.dma0;
        fresh.dma1 = s.dma1;
        s = fresh;
        // Enable bits that come with a reset are lost.
        return;
    }
    s.enables = data & (c_enableIn | c_enableOut);
    run();
}

uint32_t PCSX::MDEC::read1(void) {
    static constexpr uint8_t c_field[6] = {4, 5, 0, 1, 2, 3};
    const auto &s = m_state;
    uint32_t v = s.counter | (c_field[s.block] << 16) | ((s.command & 0x1e000000) >> 2);
    if (s.outCount == 0) v |= c_outEmpty;
    const bool more = s.waiting || s.draining || s.rowsPending;
    if (s.remaining || more || s.outCount || s.codeCount || s.block || s.dma1.finishing) v |= c_busy;
    if (s.draining || (s.remaining && !canAccept())) v |= c_inFull;
    if ((s.enables & c_enableIn) && canAccept()) v |= c_inRequest;
    // At the end of the input the last words are asked for too, all but one.
    const bool request = more || (s.outCount > (s.remaining ? c_outLevel : 1));
    if ((s.enables & c_enableOut) && s.outCount && request) v |= c_outRequest;
    return v;
}

void PCSX::MDEC::dma0(uint32_t adr, uint32_t bcr, uint32_t chcr) {
    if (chcr != 0x01000201) return;

    const uint32_t blocks = Memory::dmaCount(bcr >> 16);
    const uint32_t blockSize = Memory::dmaCount(bcr & 0xffff);
    const uint64_t words = uint64_t(blocks) * blockSize;
    if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
        g_emulator->m_debug->checkDMA(0, adr, words * 4, false);
    }

    // Past the end of the window the channel stops, and the MDEC waits for words that never come: DMA1
    // gets nothing until a reset. HW::dmaExec sets MADR, BCR and the error.
    if ((adr < Memory::c_dmaWindow) && (adr + words * 4 > Memory::c_dmaWindow)) {
        m_state.dma0 = {};
        scheduleMDECINDMAIRQ(uint32_t(std::min<uint64_t>(words / 4, INT32_MAX)));
        return;
    }

    g_emulator->m_cpu->unschedule(Schedule::MDECINDMA);
    m_state.dma0 = {1, adr, blocks, blockSize, 0, uint32_t(std::min<uint64_t>(words, INT32_MAX))};
    run();
}

// Software stopped the channel: what it was about to report must not end the next transfer.
void PCSX::MDEC::dmaStopped(unsigned channel) {
    if (channel == 0) {
        m_state.dma0.active = 0;
        g_emulator->m_cpu->unschedule(Schedule::MDECINDMA);
    } else {
        m_state.dma1.active = m_state.dma1.finishing = 0;
        g_emulator->m_cpu->unschedule(Schedule::MDECOUTDMA);
    }
}

void PCSX::MDEC::scheduledCallback0() {
    auto &mem = g_emulator->m_mem;
    mem->clearDMABusy<0>();
    mem->dmaInterrupt<0>();
}

uint32_t PCSX::MDEC::dma1Blocks(uint32_t adr, uint32_t bcr) const {
    const uint32_t blocks = Memory::dmaCount(bcr >> 16);
    const uint32_t blockSize = bcr & 0xffff;
    if ((adr >= Memory::c_dmaWindow) || (adr + uint64_t(blocks) * blockSize * 4 <= Memory::c_dmaWindow)) return blocks;
    const uint32_t room = (Memory::c_dmaWindow - adr) / 4;
    const uint32_t start = wordOffset(m_dma1Start);
    for (uint32_t n = 0; n < blocks * blockSize; n++) {
        const uint32_t to = wordOffset(m_dma1Start + n) - start;
        if (to >= room) return n / blockSize;
    }
    return blocks;
}

void PCSX::MDEC::dma1(uint32_t adr, uint32_t bcr, uint32_t chcr) {
    if (chcr != 0x01000200) return;

    const uint32_t words = Memory::dmaCount(bcr >> 16) * (bcr & 0xffff);
    const uint64_t bytes = uint64_t(words) * 4;
    if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
        g_emulator->m_debug->checkDMA(1, adr, bytes, true);
    }

    m_dma1Start = m_state.outIndex;
    // With no output yet, it waits for the next decode.
    m_state.dma1 = {1, adr, words, words, 0, 0};
    run();
}

uint32_t PCSX::MDEC::dma1End(uint32_t madr) const {
    const auto &dma = m_state.dma1;
    return (dma.finishing && !dma.stopped) ? dma.address : madr;
}

void PCSX::MDEC::scheduledCallback1() {
    auto &mem = g_emulator->m_mem;
    auto &dma = m_state.dma1;
    if (!dma.finishing) return;
    dma.finishing = 0;
    // Inside a macroblock it stops where the next word goes, not at the end of what it moved.
    if (!dma.stopped) mem->setMADR<1>(dma.address);
    mem->clearDMABusy<1>();
    mem->dmaInterrupt<1>();
    run();
}

// What indexes an array must be in range, whatever file it came from.
void PCSX::MDEC::sanitizeState() {
    auto &s = m_state;
    if ((s.fifoCount > 32) || (!s.draining && (s.fifoCount == 32)) || (s.fifoPos > 64) || (s.codeCount > 63) ||
        (s.coefficient > 63) || (s.codeCount > s.coefficient + 1) || (s.block > 5) || (!isColour() && s.block) ||
        (s.writeBuffer > 1) || (s.readBuffer > 1) || (s.outPos >= std::size(s.out)) || (s.outCount > c_macroblockMax) ||
        (s.outIndex >= c_macroblockMax)) {
        s = {};
    }
    s.dma0.address &= ~3;
    s.dma1.address &= ~3;
}

void PCSX::MDEC::restoreOldState(uint32_t reg0, uint32_t reg1, uint32_t rl, uint32_t rlEnd, uint32_t taken,
                                 const uint8_t *macroblock, uint32_t pendingAddress, uint32_t pendingBcr) {
    auto &s = m_state;
    s = {};
    s.enables = c_enableIn | c_enableOut;
    s.counter = 0xffff;
    // The end of the stream can leave some of the input as it was, and that must not read as a block.
    std::fill(std::begin(s.fifo), std::end(s.fifo), c_padding << 16 | c_padding);
    const bool decoding = (reg1 & 0x20000000) && ((reg0 >> 29) == 1);
    if (decoding && (rlEnd <= rl)) {
        // All of it was decoded, and DMA0 was only going to end together with the DMA1 that is still running.
        s.dma0 = {1, rl, 1, 2, 1, 1};
    } else if (decoding) {
        // It was reading the stream straight out of memory, and could stop at an odd halfword.
        const uint32_t from = rl & ~3;
        const uint32_t words = (rlEnd - from + 3) / 4;
        startCommand((reg0 & 0xffff0000) | std::min<uint32_t>(words, 0xffff));
        s.dma0 = {1, from, s.remaining, 1, 0, s.remaining};
        if (rl & 2) {
            uint32_t first;
            readStream(&first, from, 1);
            acceptWord((SWAP_LE32(first) & 0xffff0000) | c_padding);
            s.dma0.address += 4;
            // That was all of it, and DMA0 only has to end.
            if (--s.dma0.blocks == 0) s.dma0 = {1, s.dma0.address, 1, 2, 1, 1};
        }
        const uint32_t size = macroblockWords();
        taken /= 4;
        if (taken && (taken < size)) {
            // The rest of a macroblock that was half sent.
            s.outIndex = taken;
            for (uint32_t i = taken; (i < size) && (s.outCount < std::size(s.out)); i++) {
                uint32_t word;
                memcpy(&word, macroblock + wordOffset(i) * 4, 4);
                s.out[s.outCount++] = SWAP_LE32(word);
            }
        }
    }
    if (pendingAddress) {
        const uint32_t words = (pendingBcr >> 16) * (pendingBcr & 0xffff);
        s.dma1 = {1, pendingAddress & ~3, words, words, 0, 0};
    } else {
        s.dma1.finishing = g_emulator->m_mem->isDMABusy<1>();
        s.dma1.stopped = 1;
    }
}
