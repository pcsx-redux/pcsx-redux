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

#include <span>
#include <string>

#include "supportpsx/adpcm.h"
#include "supportpsx/iec-60908b.h"

namespace PCSX {

namespace XA {

// XA-ADPCM audio the way the CD-ROM controller plays it straight off the disc:
// Mode 2 Form 2 sectors, each holding 18 sound groups of 128 bytes.

struct Settings {
    unsigned channels = 2;  // 1 or 2
    unsigned rate = 37800;  // 37800 or 18900
    unsigned bits = 4;      // 4 or 8
    uint8_t fileNumber = 0;
    uint8_t channelNumber = 0;
};

// Why the settings cannot be written, or empty when they can.
std::string check(const Settings &settings);

// The subheader's coding byte: stereo in bit 0, 18900 Hz in bit 2, 8 bits a sample in bit 4.
uint8_t codingInfo(const Settings &settings);

// How many sample frames (one sample a channel) one sector holds:
// 4032 for 4-bit mono, 2016 for 4-bit stereo or 8-bit mono, 1008 for 8-bit stereo.
unsigned framesPerSector(const Settings &settings);

// Writes audio sectors one at a time. The ADPCM encoder carries its history
// from one sector to the next, so one Writer writes one stream, in order.
class Writer {
  public:
    // The settings must pass check().
    explicit Writer(const Settings &settings);

    const Settings &settings() const { return m_settings; }
    unsigned framesPerSector() const { return m_framesPerSector; }

    // Writes one complete raw sector of FRAMESIZE_RAW bytes: sync, the header
    // at `msf` in Mode 2, both copies of the subheader (audio, Form 2, real
    // time, and end of file when `eof` is set), the 18 sound groups, and the
    // EDC. Encodes the first framesPerSector() frames of `pcm`, interleaved
    // left first in stereo, and silence for any it is short of.
    void writeSector(std::span<const int16_t> pcm, IEC60908b::MSF msf, uint8_t *sector, bool eof = false);

    // Sets the end of file bit in both copies of an already written sector's
    // subheader, and its EDC to match: the last sector of a stream is often
    // only known to be last once the stream has ended.
    static void markEndOfFile(uint8_t *sector);

  private:
    Settings m_settings;
    unsigned m_framesPerSector;
    ADPCM::Encoder m_encoder;
};

}  // namespace XA

}  // namespace PCSX
