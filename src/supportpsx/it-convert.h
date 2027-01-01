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

#include <functional>
#include <string_view>

#include "support/file.h"

namespace PCSX {

namespace ITConvert {

struct Options {
    unsigned amplification = 224;  // of the samples, in 1/256ths; the default leaves headroom for ADPCM overshoot
    bool fit = false;              // halve the rate of the largest samples until they fit in SPU memory
    bool dropUnused = false;       // leave out the samples no note in the song plays
    int reverb = 0;                // index in c_reverbPresets, 0 for none
    std::function<void(std::string_view)> log;  // what the conversion does and why it fails, in pieces of lines
};

// Converts an Impulse Tracker .it module into the two files used by nugget's itplayer: a song file with the
// patterns, instruments and sample headers, and a sample file with the SPU ADPCM data to upload. The song file
// format is described in itplayer.h in nugget, and is written here field by field. Version 1. Returns false on
// failure, with the reason in the log; the outputs are then not to be used. What the song has and the player
// can't do is listed in the log too.
bool convert(IO<File> input, IO<File> song, IO<File> samples, const Options& options = {});

}  // namespace ITConvert

}  // namespace PCSX
