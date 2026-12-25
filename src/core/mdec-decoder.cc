/***************************************************************************
 *   Copyright (C) 2010 Gabriele Gorla                                     *
 *   Copyright (C) 2007 Ryan Schultz, PCSX-df Team, PCSX team              *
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
#include "core/mdec-decoder.h"

#include <string.h>

#include <algorithm>
#include <bit>
#include <utility>

#include "supportpsx/dct.h"

using PCSX::MDECDecoder::DSIZE;
using PCSX::MDECDecoder::DSIZE2;

// The stream and the 15-bit pixels are little-endian wherever they live: guest
// memory, a file. The scale and quant tables are host order by the time they get
// here.
static inline uint16_t SWAP_LE16(uint16_t v) {
    if constexpr (std::endian::native == std::endian::big) return static_cast<uint16_t>((v >> 8) | (v << 8));
    return v;
}

static const int zscan[DSIZE2] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,   // 00
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,  // 10
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,  // 20
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,  // 30
};

static const int aanscales[DSIZE2] = {
    1048576, 1454417, 1370031, 1232995, 1048576, 823861,  567485, 289301,  // 00
    1454417, 2017334, 1900287, 1710213, 1454417, 1142728, 787125, 401273,  // 08
    1370031, 1900287, 1790031, 1610986, 1370031, 1076426, 741455, 377991,  // 10
    1232995, 1710213, 1610986, 1449849, 1232995, 968758,  667292, 340183,  // 18
    1048576, 1454417, 1370031, 1232995, 1048576, 823861,  567485, 289301,  // 20
    823861,  1142728, 1076426, 968758,  823861,  647303,  445870, 227303,  // 28
    567485,  787125,  741455,  667292,  567485,  445870,  307121, 156569,  // 30
    289301,  401273,  377991,  340183,  289301,  227303,  156569, 79818    // 38
};

// What the quant tables of old save states are multiplied with.
static inline int prescale(unsigned i) { return (aanscales[zscan[i]] + 8) >> 4; }

#define RLE_RUN(a) ((a) >> 10)
#define RLE_VAL(a) (((int)(a) << (sizeof(int) * 8 - 10)) >> (sizeof(int) * 8 - 10))

// The scale matrix every known PSX game uploads, straight out of psx-spx's
// set_scale_table section. Signed halfwords, 14 fractional bits.
static const int16_t c_standardScaleTable[DSIZE2] = {
    (int16_t)0x5A82, (int16_t)0x5A82, (int16_t)0x5A82, (int16_t)0x5A82, (int16_t)0x5A82, (int16_t)0x5A82,
    (int16_t)0x5A82, (int16_t)0x5A82, (int16_t)0x7D8A, (int16_t)0x6A6D, (int16_t)0x471C, (int16_t)0x18F8,
    (int16_t)0xE707, (int16_t)0xB8E3, (int16_t)0x9592, (int16_t)0x8275, (int16_t)0x7641, (int16_t)0x30FB,
    (int16_t)0xCF04, (int16_t)0x89BE, (int16_t)0x89BE, (int16_t)0xCF04, (int16_t)0x30FB, (int16_t)0x7641,
    (int16_t)0x6A6D, (int16_t)0xE707, (int16_t)0x8275, (int16_t)0xB8E3, (int16_t)0x471C, (int16_t)0x7D8A,
    (int16_t)0x18F8, (int16_t)0x9592, (int16_t)0x5A82, (int16_t)0xA57D, (int16_t)0xA57D, (int16_t)0x5A82,
    (int16_t)0x5A82, (int16_t)0xA57D, (int16_t)0xA57D, (int16_t)0x5A82, (int16_t)0x471C, (int16_t)0x8275,
    (int16_t)0x18F8, (int16_t)0x6A6D, (int16_t)0x9592, (int16_t)0xE707, (int16_t)0x7D8A, (int16_t)0xB8E3,
    (int16_t)0x30FB, (int16_t)0x89BE, (int16_t)0x7641, (int16_t)0xCF04, (int16_t)0xCF04, (int16_t)0x7641,
    (int16_t)0x89BE, (int16_t)0x30FB, (int16_t)0x18F8, (int16_t)0xB8E3, (int16_t)0x6A6D, (int16_t)0x8275,
    (int16_t)0x7D8A, (int16_t)0x9592, (int16_t)0x471C, (int16_t)0xE707,
};

const int16_t *PCSX::MDECDecoder::standardScaleTable() { return c_standardScaleTable; }

void PCSX::MDECDecoder::Tables::setQuant(const uint8_t *y, const uint8_t *uv) {
    memcpy(qtY, y, sizeof(qtY));
    memcpy(qtUV, uv, sizeof(qtUV));
}

void PCSX::MDECDecoder::Tables::setScale(const int16_t *table) { memcpy(scale, table, sizeof(scale)); }

void PCSX::MDECDecoder::Tables::clearScale() { memset(scale, 0, sizeof(scale)); }

void PCSX::MDECDecoder::Tables::setStandard() {
    // The standard quant table is what nearly every game uploads.
    setQuant(PCSX::DCT::standardQuantTable(), PCSX::DCT::standardQuantTable());
    setScale(c_standardScaleTable);
}

// Everything from here to the pixels reproduces the console bit for bit. It was measured with random blocks,
// quant tables and levels on SCPH-1000, 5501 and 7001. All the shifts round down.

// Coefficients are in half units and always odd: an even one goes one step towards zero, the DC too. Then
// they saturate.
static inline int oddAndSaturated(int w) {
    if (w && !(w & 1)) w -= w > 0 ? 1 : -1;
    return std::clamp(w, -2047, 2047);
}

// The last step of the IDCT and of the colour stage: a sum with 8 fractional bits wraps to 17 bits, is rounded,
// and saturates to a signed byte. A pixel that is far too bright comes out black.
static inline int toLevel(int v) {
    v = ((v & 0x1ffff) ^ 0x10000) - 0x10000;
    return std::clamp((v + 128) >> 8, -128, 127);
}

// Two passes of a matrix multiplication, columns first, and the chip has no idea that the matrix holds cosines.
// Every product is cut before it is added. The first pass uses 13 bits of a table entry and the second 12.
static void idct(int *block, const int *w, const int16_t *scale) {
    int columns[DSIZE][DSIZE] = {};
    bool used[DSIZE] = {};
    for (unsigned i = 0; i < DSIZE2; i++) {
        if (!w[i]) continue;
        const int16_t *row = scale + (i & ~7);
        int *column = columns[i % DSIZE];
        used[i % DSIZE] = true;
        for (unsigned y = 0; y < DSIZE; y++) column[y] += (w[i] * (row[y] >> 3)) >> 7;
    }
    int sums[DSIZE2] = {};
    for (unsigned u = 0; u < DSIZE; u++) {
        if (!used[u]) continue;
        int row[DSIZE];
        for (unsigned x = 0; x < DSIZE; x++) row[x] = scale[u * DSIZE + x] >> 4;
        for (unsigned y = 0; y < DSIZE; y++) {
            const int d = (((columns[u][y] >> 4) & 0x1fff) ^ 0x1000) - 0x1000;  // 13 bits, and it wraps
            for (unsigned x = 0; x < DSIZE; x++) sums[y * DSIZE + x] += (d * row[x]) >> 7;
        }
    }
    for (unsigned i = 0; i < DSIZE2; i++) block[i] = toLevel(sums[i]);
}

void PCSX::MDECDecoder::prescaleQuantTable(int *iqtab, const uint8_t *qt) {
    for (unsigned i = 0; i < DSIZE2; i++) {
        iqtab[i] = qt[i] * prescale(i);
    }
}

void PCSX::MDECDecoder::quantTableFromPrescaled(uint8_t *qt, const int *iqtab) {
    for (unsigned i = 0; i < DSIZE2; i++) {
        qt[i] = static_cast<uint8_t>(iqtab[i] / prescale(i));
    }
}

#define MDEC_END_OF_DATA 0xfe00

const uint16_t *PCSX::MDECDecoder::decodeBlock(int *blk, const uint16_t *mdec_rl, const Tables &tables, bool luma,
                                               const uint16_t *end, Status *status) {
    const uint8_t *qt = luma ? tables.qtY : tables.qtUV;

    // The bound and the anomaly report are for callers decoding a file. With no
    // bound and no anomaly this is the emulator's walk, read for read.
    auto report = [status](Anomaly anomaly, bool atHeader) {
        if (status && status->anomaly == Anomaly::None) *status = {anomaly, status->block, atHeader};
    };
    auto exhausted = [&mdec_rl, end]() { return end && mdec_rl >= end; };

    int w[DSIZE2] = {};
    memset(blk, 0, DSIZE2 * sizeof(int));
    if (exhausted()) {
        report(Anomaly::Exhausted, true);
        return mdec_rl;
    }
    uint16_t rl = SWAP_LE16(*mdec_rl++);
    // The scale does not apply to the DC. A scale of 0 is another mode, with no quant table and no zigzag,
    // where the coefficients stay even.
    const int q_scale = RLE_RUN(rl);
    w[0] = q_scale ? oddAndSaturated(RLE_VAL(rl) * qt[0] * 2) : RLE_VAL(rl) * 4;
    for (unsigned k = 0;;) {
        if (exhausted()) {
            report(Anomaly::Exhausted, false);
            return mdec_rl;
        }
        rl = SWAP_LE16(*mdec_rl++);
        if (rl == MDEC_END_OF_DATA) break;
        k += RLE_RUN(rl) + 1;
        if (k > 63) {
            report(Anomaly::RunPast63, false);
            break;
        }
        if (q_scale) {
            w[zscan[k]] = oddAndSaturated((RLE_VAL(rl) * qt[k] * q_scale) >> 2);
        } else {
            w[k] = RLE_VAL(rl) * 4;
        }
    }
    idct(blk, w, tables.scale);
    return mdec_rl;
}

const uint16_t *PCSX::MDECDecoder::decodeMacroblock(int *blk, const uint16_t *mdec_rl, const Tables &tables,
                                                    const uint16_t *end, Status *status) {
    memset(blk, 0, BLOCKS * DSIZE2 * sizeof(int));
    // Cr, Cb, Y1, Y2, Y3, Y4.
    for (unsigned i = 0; i < BLOCKS; i++, blk += DSIZE2) {
        Status one;
        one.block = i;
        mdec_rl = decodeBlock(blk, mdec_rl, tables, i >= 2, end, &one);
        if (one.anomaly == Anomaly::None) continue;
        if (status && status->anomaly == Anomaly::None) *status = one;
        if (one.anomaly == Anomaly::Exhausted) break;
    }
    return mdec_rl;
}

static inline uint8_t component(int luma, int chroma) {
    return static_cast<uint8_t>(toLevel(luma * 256 + chroma) + 128);
}
// What a chroma pair adds to each component, in 1/256.
struct Chroma {
    Chroma(int cr, int cb) : r(359 * cr), g(((-88 * cb) & ~31) - 183 * cr), b(454 * cb) {}
    int r, g, b;
};
// A 15-bit component is the 8-bit one rounded to nearest, and stops at the maximum.
static inline int round5(int c8) { return std::min((c8 + 4) >> 3, 31); }

template <typename Put>
static void forEachPixel(const int *blk, bool mono, Put put) {
    for (unsigned y = 0; y < 16; y++) {
        for (unsigned x = 0; x < 16; x++) {
            const int luma = blk[DSIZE2 * (2 + (y & 8) / 4 + (x & 8) / 8) + (y & 7) * DSIZE + (x & 7)];
            const unsigned at = y / 2 * DSIZE + x / 2;
            const Chroma c = mono ? Chroma(0, 0) : Chroma(blk[at], blk[DSIZE2 + at]);
            put(component(luma, c.r), component(luma, c.g), component(luma, c.b));
        }
    }
}

void PCSX::MDECDecoder::toRGB15(const int *blk, uint16_t *image, bool mono, bool stp) {
    forEachPixel(blk, mono, [&](uint8_t r, uint8_t g, uint8_t b) {
        *image++ =
            SWAP_LE16(static_cast<uint16_t>((stp ? 0x8000 : 0) | (round5(b) << 10) | (round5(g) << 5) | round5(r)));
    });
}

void PCSX::MDECDecoder::toRGB24(const int *blk, uint8_t *image, bool mono) {
    forEachPixel(blk, mono, [&](uint8_t r, uint8_t g, uint8_t b) {
        *image++ = r;
        *image++ = g;
        *image++ = b;
    });
}

unsigned PCSX::MDECDecoder::wordsPerRow(Depth depth) {
    static constexpr unsigned c_words[4] = {1, 2, 6, 4};
    return c_words[static_cast<unsigned>(depth)];
}

void PCSX::MDECDecoder::toWords(uint32_t *out, const int *luma, const int *chroma, unsigned quadrant, unsigned firstRow,
                                unsigned rows, const Output &format) {
    const bool colour = format.depth >= Depth::RGB24;
    const uint8_t flip = format.isSigned ? 0x80 : 0;
    for (unsigned y = firstRow; y < firstRow + rows; y++) {
        uint8_t bytes[24];
        unsigned n = 0;
        for (unsigned x = 0; x < DSIZE; x++) {
            const int Y = luma[y * DSIZE + x];
            if (!colour) {
                const uint8_t level = component(Y, 0);
                if (format.depth == Depth::Mono8) {
                    bytes[n++] = level ^ flip;
                } else {
                    const uint8_t nibble = std::min((level + 8) >> 4, 15) ^ (flip >> 4);
                    if (x & 1) {
                        bytes[n++] |= nibble << 4;
                    } else {
                        bytes[n] = nibble;
                    }
                }
                continue;
            }
            const unsigned at = ((y / 2) + (quadrant & 2) * 2) * DSIZE + x / 2 + (quadrant & 1) * 4;
            const Chroma c = format.grey ? Chroma(0, 0) : Chroma(chroma[at], chroma[DSIZE2 + at]);
            const uint8_t r = component(Y, c.r), g = component(Y, c.g), b = component(Y, c.b);
            if (format.depth == Depth::RGB24) {
                bytes[n++] = r ^ flip;
                bytes[n++] = g ^ flip;
                bytes[n++] = b ^ flip;
            } else {
                unsigned pixel = round5(r) | (round5(g) << 5) | (round5(b) << 10);
                if (format.isSigned) pixel ^= 0x4210;
                if (format.bit15) pixel |= 0x8000;
                bytes[n++] = pixel & 0xff;
                bytes[n++] = pixel >> 8;
            }
        }
        for (unsigned i = 0; i < n; i += 4) {
            *out++ = bytes[i] | (bytes[i + 1] << 8) | (bytes[i + 2] << 16) | (uint32_t(bytes[i + 3]) << 24);
        }
    }
}

PCSX::MDECDecoder::FrameStatus PCSX::MDECDecoder::decodeFrame(const uint16_t *rl, unsigned words, const Tables &tables,
                                                              unsigned width, unsigned height, bool columnMajor,
                                                              uint8_t *rgb24) {
    FrameStatus frame;
    const uint16_t *pos = rl;
    const uint16_t *end = rl + words;
    const unsigned mbx = width / 16, mby = height / 16;
    // decodeMacroblock reads a null end as "no bound", and an empty stream can
    // hand us a null rl, so an empty input is reported here before any read.
    if (words == 0 && mbx != 0 && mby != 0) {
        frame.status = {Anomaly::Exhausted, 0, true};
        return frame;
    }
    for (unsigned outer = 0; outer < (columnMajor ? mbx : mby); outer++) {
        for (unsigned inner = 0; inner < (columnMajor ? mby : mbx); inner++) {
            const unsigned mx = columnMajor ? outer : inner;
            const unsigned my = columnMajor ? inner : outer;
            int blk[BLOCKS * DSIZE2];
            uint8_t pixels[16 * 16 * 3];
            pos = decodeMacroblock(blk, pos, tables, end, &frame.status);
            frame.consumed = static_cast<unsigned>(pos - rl);
            if (frame.status.anomaly != Anomaly::None) {
                frame.mbX = mx;
                frame.mbY = my;
                return frame;
            }
            toRGB24(blk, pixels);
            for (unsigned py = 0; py < 16; py++) {
                memcpy(rgb24 + ((my * 16 + py) * width + mx * 16) * 3, pixels + py * 16 * 3, 16 * 3);
            }
        }
    }
    return frame;
}
