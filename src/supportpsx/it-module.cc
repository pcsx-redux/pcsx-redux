/*

MIT License

Copyright (c) 2026 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#include "supportpsx/it-module.h"

#include <algorithm>
#include <utility>

namespace {

uint16_t u16(const uint8_t* p) { return p[0] | (p[1] << 8); }
uint32_t u32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }
std::string str(const uint8_t* p, size_t n) {
    std::string s(reinterpret_cast<const char*>(p), n);
    s.resize(s.find('\0') == std::string::npos ? n : s.find('\0'));
    return s;
}

void readEnvelope(const uint8_t* p, PCSX::ITModule::Envelope& e) {
    e.flags = p[0];
    e.count = std::min<uint8_t>(p[1], 25);
    e.loopStart = p[2];
    e.loopEnd = p[3];
    e.sustainStart = p[4];
    e.sustainEnd = p[5];
    for (unsigned i = 0; i < 25; i++) {
        e.nodes[i].value = int8_t(p[6 + i * 3]);
        e.nodes[i].tick = u16(p + 7 + i * 3);
    }
}

// Reads bits from an IT214 block, least significant first. Reading past the end gives zeroes and is
// remembered.
struct BitReader {
    const uint8_t* p;
    const uint8_t* end;
    uint32_t buffer = 0;
    unsigned available = 0;
    bool overrun = false;
    uint32_t read(unsigned bits) {
        while (available < bits) {
            if (p < end) {
                buffer |= uint32_t(*p++) << available;
            } else {
                overrun = true;
            }
            available += 8;
        }
        const uint32_t v = buffer & ((1u << bits) - 1);
        buffer >>= bits;
        available -= bits;
        return v;
    }
};

// Decompresses `length` samples of an IT214 sample, or IT215 with `twice`: blocks of 32 KiB of output,
// each a 16-bit size and a stream of deltas whose width in bits the stream itself changes. IT215 takes
// the deltas of the deltas. Moves `offset` past the blocks.
bool decompress(const uint8_t* data, size_t size, size_t& offset, uint32_t length, bool sixteen, bool twice,
                std::vector<int16_t>& out) {
    const unsigned maxWidth = sixteen ? 17 : 9;
    const uint32_t blockLength = sixteen ? 0x4000 : 0x8000;
    while (length) {
        if (offset + 2 > size) return false;
        const size_t blockSize = u16(data + offset);
        offset += 2;
        if (blockSize > size - offset) return false;
        BitReader bits{data + offset, data + offset + blockSize};
        offset += blockSize;
        const uint32_t count = std::min(length, blockLength);
        unsigned width = maxWidth;
        uint32_t d1 = 0, d2 = 0;
        for (uint32_t i = 0; i < count;) {
            uint32_t v = bits.read(width);
            if (bits.overrun) return false;
            unsigned newWidth = 0;
            if (width < 7) {
                // the lowest negative value announces a new width, in 3 or 4 more bits
                if (v == 1u << (width - 1)) {
                    newWidth = bits.read(sixteen ? 4 : 3) + 1;
                    if (newWidth >= width) newWidth++;
                }
            } else if (width < maxWidth) {
                // a few values in the middle of the range do
                const uint32_t border = ((sixteen ? 0xffffu : 0xffu) >> (maxWidth - width)) - (sixteen ? 8 : 4);
                if (v > border && v <= border + (sixteen ? 16 : 8)) {
                    newWidth = v - border;
                    if (newWidth >= width) newWidth++;
                }
            } else if (v & (1u << (width - 1))) {
                newWidth = (v & 0xff) + 1;
            }
            if (newWidth) {
                if (newWidth > maxWidth) return false;
                width = newWidth;
                continue;
            }
            const unsigned valueBits = std::min(width, maxWidth - 1);
            const int32_t delta = int32_t(v << (32 - valueBits)) >> (32 - valueBits);
            d1 += delta;
            d2 += d1;
            const uint32_t s = twice ? d2 : d1;
            out.push_back(sixteen ? int16_t(s) : int16_t(s << 8));
            i++;
        }
        length -= count;
    }
    return true;
}

// In samples, all of the song's together: 256MB once decoded. The SPU has 512kB.
constexpr uint64_t c_maxPcm = 128 * 1024 * 1024;

}  // namespace

bool PCSX::ITModule::load(const uint8_t* data, size_t size, Module& m) {
    m = {};
    auto fail = [&](std::string why) {
        m.error = std::move(why);
        return false;
    };
    auto within = [&](size_t offset, size_t length) { return offset <= size && length <= size - offset; };
    if (!within(0, 0xc0) || u32(data) != 0x4d504d49) return fail("not an IT file (no IMPM signature)");
    m.title = str(data + 4, 26);
    unsigned numOrders = u16(data + 0x20), numInstruments = u16(data + 0x22), numSamples = u16(data + 0x24),
             numPatterns = u16(data + 0x26);
    // orders and key maps are bytes; past this, a small file could ask for gigabytes
    if (numPatterns > 254) return fail("too many patterns");
    if (numSamples > 255 || numInstruments > 255) return fail("too many samples or instruments");
    m.cwt = u16(data + 0x28);
    m.cmwt = u16(data + 0x2a);
    m.flags = u16(data + 0x2c);
    m.special = u16(data + 0x2e);
    m.globalVolume = data[0x30];
    m.mixVolume = data[0x31];
    m.speed = data[0x32];
    m.tempo = data[0x33];
    m.separation = data[0x34];
    m.pwd = data[0x35];
    std::copy(data + 0x40, data + 0x80, m.channelPan);
    std::copy(data + 0x80, data + 0xc0, m.channelVolume);
    size_t tables = 0xc0 + numOrders + 4 * (numInstruments + numSamples + numPatterns);
    if (!within(0, tables)) return fail("truncated header tables");
    m.orders.assign(data + 0xc0, data + 0xc0 + numOrders);
    const uint8_t* insPtr = data + 0xc0 + numOrders;
    const uint8_t* smpPtr = insPtr + 4 * numInstruments;
    const uint8_t* patPtr = smpPtr + 4 * numSamples;

    // Optional blocks follow the tables: the edit history, then the MIDI macros, 32 characters each,
    // nine of which belong to the tracker's MIDI output.
    if ((m.special & 8) || (m.flags & 0x80)) {
        size_t o = tables;
        if ((m.special & 2) && within(o, 2)) {
            const size_t history = 2 + 8 * size_t(u16(data + o));
            if (!within(o, history)) return fail("truncated edit history");
            o += history;
        }
        if (within(o, 153 * 32)) {
            for (unsigned i = 9; i < 153; i++) m.macros.push_back(str(data + o + i * 32, 32));
        } else if (m.special & 8) {
            return fail("truncated macros");
        }
    }

    if (m.cmwt < 0x200 && numInstruments && (m.flags & 4))
        return fail("the instruments are in the format of trackers before 2.00, save it again with a newer one");
    // a song in sample mode doesn't use its instruments
    if (!(m.flags & 4)) numInstruments = 0;
    for (unsigned i = 0; i < numInstruments; i++) {
        uint32_t o = u32(insPtr + 4 * i);
        if (!within(o, 0x226) || u32(data + o) != 0x49504d49) return fail("bad instrument " + std::to_string(i + 1));
        const uint8_t* p = data + o;
        Instrument ins;
        ins.nna = p[0x11];
        ins.dct = p[0x12];
        ins.dca = p[0x13];
        ins.fadeout = u16(p + 0x14);
        ins.pitchPanSeparation = int8_t(p[0x16]);
        ins.pitchPanCenter = p[0x17];
        ins.globalVolume = p[0x18];
        ins.defaultPan = p[0x19];
        ins.randomVolume = p[0x1a];
        ins.randomPan = p[0x1b];
        ins.name = str(p + 0x20, 26);
        ins.filterCutoff = p[0x3a];
        ins.filterResonance = p[0x3b];
        for (unsigned n = 0; n < 120; n++) {
            ins.keymap[n][0] = p[0x40 + 2 * n];
            ins.keymap[n][1] = p[0x41 + 2 * n];
        }
        readEnvelope(p + 0x130, ins.vol);
        readEnvelope(p + 0x182, ins.pan);
        readEnvelope(p + 0x1d4, ins.pitch);
        m.instruments.push_back(std::move(ins));
    }

    uint64_t totalPcm = 0;
    for (unsigned i = 0; i < numSamples; i++) {
        uint32_t o = u32(smpPtr + 4 * i);
        if (!within(o, 0x50) || u32(data + o) != 0x53504d49) return fail("bad sample " + std::to_string(i + 1));
        const uint8_t* p = data + o;
        Sample s;
        s.globalVolume = p[0x11];
        s.flags = p[0x12];
        s.volume = p[0x13];
        s.name = str(p + 0x14, 26);
        s.convert = p[0x2e];
        s.defaultPan = p[0x2f];
        s.length = u32(p + 0x30);
        s.loopStart = u32(p + 0x34);
        s.loopEnd = u32(p + 0x38);
        s.c5speed = u32(p + 0x3c);
        if (s.c5speed == 0) s.c5speed = 8363;
        s.sustainStart = u32(p + 0x40);
        s.sustainEnd = u32(p + 0x44);
        s.dataOffset = u32(p + 0x48);
        s.vibSpeed = p[0x4c];
        s.vibDepth = p[0x4d];
        s.vibRate = p[0x4e];
        s.vibType = p[0x4f];
        if ((s.flags & 1) && s.length) {
            const std::string where = " sample " + std::to_string(i + 1);
            const unsigned channels = s.stereo() ? 2 : 1;
            const unsigned width = s.sixteenBit() ? 2 : 1;
            // one channel after the other
            std::vector<int16_t> channel[2];
            size_t offset = s.dataOffset;
            // a bit of the stream is one sample at the very least
            if (offset > size || s.length > (size - offset) * 8) return fail("truncated" + where);
            // several samples can share their data
            totalPcm += uint64_t(s.length) * channels;
            if (totalPcm > c_maxPcm) return fail("too much sample data");
            for (unsigned c = 0; c < channels; c++) {
                auto& pcm = channel[c];
                pcm.reserve(s.length);
                if (s.compressed()) {
                    if (!decompress(data, size, offset, s.length, s.sixteenBit(), s.convert & 4, pcm)) {
                        return fail("bad compressed data in" + where);
                    }
                    continue;
                }
                if (!within(offset, size_t(s.length) * width)) return fail("truncated" + where);
                const uint8_t* d = data + offset;
                offset += size_t(s.length) * width;
                const bool isSigned = s.convert & 1, bigEndian = s.convert & 2, delta = s.convert & 4;
                uint32_t previous = 0;
                for (uint32_t k = 0; k < s.length; k++) {
                    uint32_t v = width == 1 ? d[k] : bigEndian ? (d[2 * k] << 8) | d[2 * k + 1] : u16(d + 2 * k);
                    if (width == 1) v *= 256;
                    if (delta) v = previous += v;
                    // deltas have no sign of their own
                    if (!isSigned && !delta) v ^= 0x8000;
                    pcm.push_back(int16_t(v));
                }
            }
            s.pcm = std::move(channel[0]);
            if (channels == 2) {
                for (uint32_t k = 0; k < s.length; k++) s.pcm[k] = int16_t((s.pcm[k] + channel[1][k]) / 2);
            }
        }
        m.samples.push_back(std::move(s));
    }

    for (unsigned i = 0; i < numPatterns; i++) {
        uint32_t o = u32(patPtr + 4 * i);
        Pattern pat;
        if (o == 0) {
            pat.cells.resize(64 * 64);
            m.patterns.push_back(std::move(pat));
            continue;
        }
        if (!within(o, 8)) return fail("bad pattern " + std::to_string(i));
        unsigned length = u16(data + o), rows = u16(data + o + 2);
        if (!within(o + 8, length) || rows == 0 || rows > 200) return fail("bad pattern " + std::to_string(i));
        pat.rows = rows;
        pat.cells.resize(rows * 64);
        const uint8_t* p = data + o + 8;
        const uint8_t* end = p + length;
        uint8_t lastMask[64] = {};
        Cell last[64];
        unsigned row = 0;
        while (row < rows) {
            if (p >= end) return fail("pattern " + std::to_string(i) + " data runs out");
            uint8_t cv = *p++;
            if (cv == 0) {
                row++;
                continue;
            }
            unsigned ch = (cv - 1) & 63;
            if (cv & 0x80) {
                if (p >= end) return fail("pattern " + std::to_string(i) + " data runs out");
                lastMask[ch] = *p++;
            }
            uint8_t mask = lastMask[ch];
            Cell& c = pat.cells[row * 64 + ch];
            unsigned need = !!(mask & 1) + !!(mask & 2) + !!(mask & 4) + 2 * !!(mask & 8);
            if (size_t(end - p) < need) return fail("pattern " + std::to_string(i) + " data runs out");
            if (mask & 1) {
                c.note = last[ch].note = *p++;
                c.hasNote = true;
            }
            if (mask & 2) c.instrument = last[ch].instrument = *p++;
            if (mask & 4) c.volume = last[ch].volume = *p++;
            if (mask & 8) {
                c.effect = last[ch].effect = *p++;
                c.param = last[ch].param = *p++;
            }
            if (mask & 0x10) {
                c.note = last[ch].note;
                c.hasNote = true;
            }
            if (mask & 0x20) c.instrument = last[ch].instrument;
            if (mask & 0x40) c.volume = last[ch].volume;
            if (mask & 0x80) {
                c.effect = last[ch].effect;
                c.param = last[ch].param;
            }
        }
        m.patterns.push_back(std::move(pat));
    }
    return true;
}
