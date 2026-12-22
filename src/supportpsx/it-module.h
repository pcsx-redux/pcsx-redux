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

#pragma once

#include <stdint.h>

#include <string>
#include <vector>

// Reads an Impulse Tracker .it module from memory into a plain model. Only parsing and sample
// decompression happen here: no conversion, no layout.

namespace PCSX {

namespace ITModule {

struct Cell {
    bool hasNote = false;
    uint8_t note = 0;               // 0..119 C-0..B-9, 254 note cut, 255 note off, 120..253 note fade
    uint8_t instrument = 0;         // 0 none
    uint8_t volume = 0xff;          // volume column byte, 0xff none
    uint8_t effect = 0, param = 0;  // effect 1 = A ... 26 = Z, 0 none
};

struct Pattern {
    unsigned rows = 64;
    std::vector<Cell> cells;  // rows * 64
};

struct EnvelopeNode {
    int8_t value;
    uint16_t tick;
};

struct Envelope {
    uint8_t flags = 0;  // bit 0 on, bit 1 loop, bit 2 sustain loop, bit 3 carry, bit 7 filter (pitch envelope only)
    uint8_t count = 0, loopStart = 0, loopEnd = 0, sustainStart = 0, sustainEnd = 0;
    EnvelopeNode nodes[25] = {};
};

struct Instrument {
    std::string name;
    uint8_t nna = 0, dct = 0, dca = 0;
    uint16_t fadeout = 0;
    int8_t pitchPanSeparation = 0;
    uint8_t pitchPanCenter = 60;
    uint8_t globalVolume = 128, defaultPan = 32 | 128;  // bit 7 set: pan not used
    uint8_t randomVolume = 0, randomPan = 0;
    uint8_t filterCutoff = 0, filterResonance = 0;
    uint8_t keymap[120][2] = {};  // note played, sample (1-based, 0 none)
    Envelope vol, pan, pitch;
};

struct Sample {
    std::string name;
    uint8_t globalVolume = 64, flags = 0, volume = 64, convert = 0, defaultPan = 32;
    uint32_t length = 0, loopStart = 0, loopEnd = 0, c5speed = 8363, sustainStart = 0, sustainEnd = 0;
    uint32_t dataOffset = 0;
    uint8_t vibSpeed = 0, vibDepth = 0, vibRate = 0, vibType = 0;
    bool compressed() const { return flags & 8; }
    bool sixteenBit() const { return flags & 2; }
    bool stereo() const { return flags & 4; }
    std::vector<int16_t> pcm;  // mono: a stereo sample is mixed down
};

struct Module {
    std::string title;
    uint16_t cwt = 0, cmwt = 0, flags = 0, special = 0;
    uint8_t globalVolume = 128, mixVolume = 48, speed = 6, tempo = 125, separation = 128, pwd = 0;
    uint8_t channelPan[64] = {}, channelVolume[64] = {};
    std::vector<uint8_t> orders;  // 254 skip, 255 end
    std::vector<Instrument> instruments;
    std::vector<Sample> samples;
    std::vector<Pattern> patterns;
    // the MIDI macros, when the file carries its own: SF0 to SFF, then Z80 to ZFF
    std::vector<std::string> macros;
    std::string error;
};

// Fills `m`. Returns false on a file that isn't a module or is damaged, with the reason in m.error.
bool load(const uint8_t* data, size_t size, Module& m);

}  // namespace ITModule

}  // namespace PCSX
