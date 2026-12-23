/***************************************************************************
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

#pragma once

#include "core/mdec-decoder.h"
#include "core/psxdma.h"
#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/r3000a.h"

namespace PCSX {

struct SaveStateWrapper;

class MDEC {
   public:
    void init();
    void write0(uint32_t data);
    void write1(uint32_t data);
    uint32_t read0();
    uint32_t read1();
    void dma0(uint32_t madr, uint32_t bcr, uint32_t chcr);
    void dma1(uint32_t madr, uint32_t bcr, uint32_t chcr);
    // How many blocks of that DMA1 land in the window in full. The first one that does not stops it.
    uint32_t dma1Blocks(uint32_t madr, uint32_t bcr) const;
    // Where the DMA1 that just started ended, if it is done moving. Otherwise the address given, until it is.
    uint32_t dma1End(uint32_t madr) const;
    void dmaStopped(unsigned channel);
    void scheduledCallback0();
    void scheduledCallback1();

    static const unsigned DSIZE = MDECDecoder::DSIZE;
    static const unsigned DSIZE2 = MDECDecoder::DSIZE2;

    void serialize(SaveStateWrapper *);
    void deserialize(const SaveStateWrapper *);

    // The form old save states have quant tables in: each entry times a constant of its position, and back.
    static void iqtab_init(int *iqtab, const unsigned char *qt);
    static void qtab_fromIqtab(unsigned char *qt, const int *iqtab);

   private:
    /* memory speed is 1 byte per MDEC_BIAS psx clock
     * That mean (PCSX::g_emulator->m_psxClockSpeed / MDEC_BIAS) B/s
     * MDEC_BIAS = 2.0 => ~16MB/s
     * MDEC_BIAS = 3.0 => ~11MB/s
     * and so on ...
     * I guess I have 50 images in 50Hz ... (could be 25 images ?)
     * 320x240x24@50Hz => 11.52 MB/s
     * 320x240x24@60Hz => 13.824 MB/s
     * 320x240x16@50Hz => 7.68 MB/s
     * 320x240x16@60Hz => 9.216 MB/s
     * so 2.0 to 4.0 should be fine.
     */
    static inline const float MDEC_BIAS = 2.0f;

    enum : uint32_t { None, Decode, Quant, Scale };
    // The words of a macroblock at 24 bits, the largest there is.
    static constexpr uint32_t c_macroblockMax = 192;

    // All of it 32-bit words, so that a save state can hold it as it is.
    struct State {
        uint32_t command;  // The last one written: the status shows bits 25-28.
        uint32_t kind;     // Which of the above the parameters are for.
        uint32_t enables;  // Bits 29 and 30 of the last MDEC1 write.
        // Parameter words still to come, and the low half of the status, which is that minus one, or
        // bits 0-15 of a command that takes none.
        uint32_t remaining;
        uint32_t counter;

        // The input is used 32 words at a time. What a short count leaves in place of the last ones is
        // whatever was there before.
        uint32_t fifo[32];
        uint32_t fifoCount;
        uint32_t fifoPos;   // In halfwords.
        uint32_t draining;  // It is full, or has the last parameter, and the decoder is reading it.

        // The block being read, a header and up to 63 codes.
        uint32_t codes[64];
        uint32_t codeCount;
        uint32_t coefficient;
        uint32_t block;    // 0 to 5 for Cr, Cb and Y1 to Y4. Always 0 in mono.
        uint32_t waiting;  // This luma block is decoded, and there is no room for it yet.

        int32_t chroma[2 * 64];
        // Luma goes through two buffers in turn. The writing side starts over with each decode and the
        // reading side only with a reset, so after an odd number of blocks they are not the same.
        int32_t luma[2][64];
        uint32_t writeBuffer;
        uint32_t readBuffer;
        uint32_t late;         // They are not: rows 2 to 8 are read a block later than the first.
        uint32_t rowsPending;  // And these rows are still to be read.

        // Room for a whole macroblock of an old save state, on top of what the chip holds.
        uint32_t out[256];
        uint32_t outPos;
        uint32_t outCount;
        uint32_t lastOut;
        uint32_t outIndex;  // Words sent of the current macroblock.

        struct {
            uint32_t active;
            uint32_t address;
            uint32_t blocks;
            uint32_t blockSize;
            uint32_t inBlock;
            uint32_t words;
        } dma0;
        struct {
            uint32_t active;
            uint32_t address;
            uint32_t left;
            uint32_t words;
            uint32_t finishing;  // All moved, and the time that takes is running.
            uint32_t stopped;    // At the end of the RAM window.
        } dma1;
    } m_state = {};
    // Where in a macroblock the last DMA1 started. HW::dmaExec asks about that transfer right after it.
    uint32_t m_dma1Start = 0;

    // The quant tables and the MDEC(3) matrix. The decoder that reads them is shared with tools/mdec.
    MDECDecoder::Tables m_tables;
    // The hardware does NOT initialise the scale matrix: measured 2026-09-14 on
    // real consoles, a decode with no MDEC(3) upload returns flat mid-grey for
    // every pixel. We reproduce that rather than silently substituting the
    // standard constants, and say so once in the log, because the alternative is
    // homebrew that works here and shows a grey rectangle on console.
    bool scaleTableUploaded = false;
    bool warnedNoScaleTable = false;

    void scaletable_init();
    void standardTables_init();
    void readStream(void *dest, uint32_t address, uint32_t words) const;

    bool isColour() const { return (m_state.command & 0x10000000) != 0; }
    bool canAccept() const;
    bool roomForLuma() const;
    bool inputEnded() const { return (m_state.remaining == 0) && !m_state.draining; }
    void startCommand(uint32_t command);
    void acceptWord(uint32_t word);
    void finishTable();
    void readCode(uint16_t code);
    void finishBlock();
    void emitLuma();
    void emitRows(unsigned buffer, unsigned first, unsigned rows);
    uint32_t popWord();
    void run();
    bool runDMA0();
    bool runDecoder();
    bool runDMA1();
    uint32_t macroblockWords() const;
    uint32_t wordOffset(uint32_t word) const;
    void sanitizeState();
    // For save states from before the chip had more to it than two registers.
    void restoreOldState(uint32_t reg0, uint32_t reg1, uint32_t rl, uint32_t rlEnd, uint32_t taken,
                         const uint8_t *macroblock, uint32_t pendingAddress, uint32_t pendingBcr);
};

}  // namespace PCSX
