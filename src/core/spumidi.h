/***************************************************************************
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

#pragma once

#include <stdint.h>

#include <array>
#include <map>
#include <string>
#include <vector>

#include "core/spulogger.h"

namespace PCSX {

// Turns the key-ons, key-offs and voice register writes of an SPU capture into a MIDI file, one track
// per voice. The notes are the ones the voices sounded: the pitch register against the note the sample
// has at pitch 1000h, whatever the game's own sequence format was.
namespace SPUMidi {

constexpr unsigned c_voices = 24;

// What a sample start address plays.
struct Instrument {
    uint16_t program = 0;  // from 0, 128 per bank, as in a SoundFont exported from the same samples
    double note = 60.0;    // the note at pitch 1000h, fractional
    uint32_t length = 0;   // in samples, for a one-shot; 0 when it goes on until its key-off
};

struct Onset {
    double seconds = 0.0;
    unsigned voice = 0;
    double weight = 1.0;  // how much this voice's onsets say about the beat; 0 for not at all
};

struct Beat {
    double seconds = 0.0;
    double beat = 0.0;  // quarter notes from the start of the score
};

struct Grid {
    // The tempo map: both fields strictly increasing, two entries at least. The tempo between two
    // entries is constant, and the first and last ones extend on either side.
    std::vector<Beat> beats;
    // For each onset, in the order they were given, the beat it belongs on.
    std::vector<double> snapped;
};

// Finds the beat in a capture. Without one, the file is in raw time: 120 beats per minute throughout,
// and every note at the time it was played.
class Quantizer {
  public:
    virtual ~Quantizer() = default;
    // Onsets are sorted by time.
    virtual Grid quantize(const std::vector<Onset>& onsets) = 0;
};

struct Options {
    std::map<uint32_t, Instrument> instruments;  // by sample start address
    double clock = 33868800.0;                   // cycles per second
    std::array<uint16_t, 0x100> registers{};     // the register file before the first event
    Quantizer* quantizer = nullptr;
    std::array<double, c_voices> weights;  // by voice, for the quantizer
    Options() { weights.fill(1.0); }
};

struct Result {
    std::vector<uint8_t> data;  // empty when there was no note to write
    unsigned notes = 0;
    unsigned noise = 0;    // key-ons of voices in noise mode, left out
    unsigned unknown = 0;  // key-ons of samples with no instrument, left out
};

// The file starts with the first note.
Result write(const std::vector<SPULogger::Event>& events, const Options& options);

}  // namespace SPUMidi

}  // namespace PCSX
