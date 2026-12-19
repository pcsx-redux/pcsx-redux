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
#include <string>
#include <vector>

#include "support/file.h"

namespace PCSX {

namespace WAV {

// A loop from a `smpl` chunk, in sample frames: from start, included, to end, excluded. The chunk
// itself stores the last frame of the loop, which is played.
struct Loop {
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t type = 0;  // 0 forward, 1 alternating, 2 backward
};

struct Info {
    uint16_t format = 0;  // 1 for integer PCM, 3 for float; WAVE_FORMAT_EXTENSIBLE is resolved to its subformat
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    uint16_t blockAlign = 0;
    uint64_t dataOffset = 0;
    uint64_t dataSize = 0;
    // The first loop of the `smpl` chunk, if there is one.
    std::optional<Loop> loop;
    uint64_t frames() const { return blockAlign ? dataSize / blockAlign : 0; }
};

// Walks the chunks of a RIFF WAVE file, for its format, its data and the loop points of its `smpl`
// chunk, which FFmpeg does not report. A chunk with an odd size is followed by a pad byte that its
// size does not count. A data chunk that claims to run past the end of the file, as written by
// some streaming recorders, is cut at the end of the file. Returns nothing, and sets error if it
// isn't null, if this isn't a WAVE file, or it has no format or data chunk.
std::optional<Info> parse(IO<File> file, std::string* error = nullptr);

// Reads the data of an integer PCM file of 8, 16, 24 or 32 bits, or a float file of 32 bits, as
// 16-bit samples, averaging the channels down to one. Returns an empty vector for other formats.
std::vector<int16_t> readMono16(IO<File> file, const Info& info);

}  // namespace WAV

}  // namespace PCSX
