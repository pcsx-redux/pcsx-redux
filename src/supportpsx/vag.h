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

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace PCSX {

namespace VAG {

// A .VAG file is a 48-byte header followed by SPU-ADPCM blocks, 16 bytes each:
//   0x00  "VAGp"
//   0x04  version, big endian
//   0x08  reserved, zero
//   0x0c  size of the ADPCM data following the header, big endian
//   0x10  sample rate in Hz, big endian
//   0x14  reserved, zero, 12 bytes
//   0x20  name, 16 bytes, zero padded, not necessarily zero terminated
//   0x30  ADPCM data
// The writer always emits version 3.
constexpr uint32_t c_headerSize = 48;
constexpr uint32_t c_version = 3;
constexpr unsigned c_nameSize = 16;
constexpr unsigned c_blockSize = 16;
constexpr unsigned c_samplesPerBlock = 28;

// A loop, in samples of the input: from start, included, to end, excluded.
struct Loop {
    uint32_t start = 0;
    uint32_t end = 0;
};

struct Options {
    uint32_t sampleRate = 44100;
    std::string name;
    std::optional<Loop> loop;
    // Without the header, the output is the bare SPU-ADPCM data, as uploaded to sound RAM.
    bool header = true;
    // The SPU loops on whole blocks of 28 samples. A loop whose length isn't a multiple of 28 is
    // repeated the fewest times that make it one, which keeps its period exact, unless that would
    // not fit in sound RAM; otherwise, or when this is false, it is rounded to the nearest block.
    bool unrollLoop = true;
};

struct Result {
    std::vector<uint8_t> data;
    // Zero samples written in front of the input, so the loop start lands on a block boundary.
    unsigned pad = 0;
    // Times the loop is written out in a row; the loop period is exact unless `exact` is false.
    unsigned unroll = 1;
    bool exact = true;
    // Byte offset of the loop start block in the ADPCM data, from the start of that data.
    uint32_t loopOffset = 0;
};

// Encodes 16-bit mono samples. The ADPCM data starts with a silent block, then:
// - a one-shot sample has the loop start flag on its first audio block, the end flag on its last,
//   and the 16-byte trailer below;
// - a looped sample has the repeat flag on every block, the loop start flag on the block the loop
//   starts on, and the end flag on its last block. Anything after the loop end is never heard and
//   is dropped.
// Throws std::invalid_argument if the loop isn't within the samples, or the name is too long.
Result encode(std::span<const int16_t> samples, const Options& options);

// The block a one-shot VAG ends with. It is not part of the sound, and must not be: it decodes to a
// constant 28672 (filter 0, shift 0, every nibble 7). The end flag without the repeat flag on the block
// before it stops the voice first. It stays in the file because it is part of the one-shot layout a
// VAG reader sizes and walks: it is counted in the header's data size, and its flags (start, end and
// repeat) end a walk over the blocks whichever flag the walk stops on.
constexpr uint8_t c_oneShotTrailer[16] = {0x00, 0x07, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77,
                                          0x77, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77, 0x77};

// Reads a VAG header. Returns nothing if the data is too short or doesn't start with "VAGp".
struct Header {
    uint32_t version = 0;
    uint32_t dataSize = 0;
    uint32_t sampleRate = 0;
    std::string name;
};
std::optional<Header> parseHeader(std::span<const uint8_t> data);

}  // namespace VAG

}  // namespace PCSX
