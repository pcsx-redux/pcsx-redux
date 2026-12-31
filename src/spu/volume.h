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

#include "spu/adsr.h"
#include "support/protobuf.h"

namespace PCSX {

namespace SPU {

// Per-voice left/right output volume: the raw register value last written,
// and the current level (VOLXL/VOLXR, -8000h..+7FFFh). In fixed mode the level
// is the decoded register value. In sweep mode it is an envelope stepped once
// per output sample.
//
// The level is kept twice. The mix track is stepped by the SPU thread, one
// sample at a time, and is what the mixer and reverb multiply by; register
// writes reach it from the event queue at the sample they were stamped with.
// The reader track belongs to the CPU thread: it takes each write as the CPU
// makes it and is advanced lazily to the sample clock of the access, so a VOLX
// read answers at the reader's cycle. Neither thread touches the other's track.
// Both tracks run the same step function from the same writes.
//
// The SPU impl also keeps one instance for the global main L/R volume, which
// shares this register format.
class VoiceVolume {
  public:
    // The register is looked at once per sample. A fixed level is taken then, and a sweep steps from the level there
    // is: one written right after a fixed level goes on from the level before that (SCPH-5501 and 7001).

    // CPU thread: a left/right volume register write, at SPU sample `nowSample`.
    void setLeft(int16_t raw, uint64_t nowSample) { write(m_left, raw, nowSample); }
    void setRight(int16_t raw, uint64_t nowSample) { write(m_right, raw, nowSample); }

    // SPU thread: the same write, applied to the mix track at its sample.
    void applyLeft(int16_t raw) { apply(m_left, raw); }
    void applyRight(int16_t raw) { apply(m_right, raw); }
    // The last of these.
    uint16_t appliedLeft() const { return m_left.mixRaw; }
    uint16_t appliedRight() const { return m_right.mixRaw; }

    // SPU thread: both sides at output sample `sample`, the SPU-wide index of it.
    void step(uint64_t sample) {
        for (Side *side : {&m_left, &m_right}) {
            if (!isSweep(side->mixRaw)) {
                side->mix.level = decodeFixed(side->mixRaw);
            } else if (ends(side->mix, side->mixRaw)) {
                side->mix.level = 0;
            } else if (lands(side->mix, side->mixRaw, sample)) {
                stepTrack(side->mix, side->mixRaw);
            }
        }
    }

    // SPU thread: a fixed level counts now, before a write that comes a sample later.
    void take() {
        for (Side *side : {&m_left, &m_right}) {
            if (!isSweep(side->mixRaw)) side->mix.level = decodeFixed(side->mixRaw);
        }
    }

    // The same level as the register takes it, -0x4000..0x3fff.
    // Negative means the voice is phase inverted on that side.
    int left() const { return m_left.mix.level >> 1; }
    int right() const { return m_right.mix.level >> 1; }

    // What the mixer multiplies by, -0x8000..0x7fff.
    int leftLevel() const { return m_left.mix.level; }
    int rightLevel() const { return m_right.mix.level; }

    // CPU thread: VOLXL/VOLXR at SPU sample `nowSample`.
    uint16_t currentLeft(uint64_t nowSample) { return readAt(m_left, nowSample); }
    uint16_t currentRight(uint64_t nowSample) { return readAt(m_right, nowSample); }

    void reset() {
        m_left = Side{};
        m_right = Side{};
    }

    // Savestate bridge (freeze.cc only). The saved level is the effective one,
    // as before, and its lowest bit is above the raw value. The reader's sample clock is not saved: it
    // starts at the first access after the load.
    void saveTo(Protobuf::Int32 &left, Protobuf::Int32 &right, Protobuf::Int32 &leftRaw,
                Protobuf::Int32 &rightRaw) const {
        left.value = this->left();
        right.value = this->right();
        leftRaw.value = m_left.mixRaw | (m_left.mix.level & 1) << 16;
        rightRaw.value = m_right.mixRaw | (m_right.mix.level & 1) << 16;
    }
    void loadFrom(const Protobuf::Int32 &left, const Protobuf::Int32 &right, const Protobuf::Int32 &leftRaw,
                  const Protobuf::Int32 &rightRaw) {
        m_left = Side{};
        m_right = Side{};
        m_left.raw = m_left.mixRaw = leftRaw.value;
        m_right.raw = m_right.mixRaw = rightRaw.value;
        m_left.mix.level = m_left.reader.level = left.value * 2 + ((leftRaw.value >> 16) & 1);
        m_right.mix.level = m_right.reader.level = right.value * 2 + ((rightRaw.value >> 16) & 1);
    }

    // The same for main volume, whose registers were written again before: the level a sweep had.
    void resumeSweeps(int32_t left, int32_t right) {
        if (isSweep(m_left.mixRaw)) m_left.mix.level = m_left.reader.level = m_left.readerBefore = left;
        if (isSweep(m_right.mixRaw)) m_right.mix.level = m_right.reader.level = m_right.readerBefore = right;
    }

  private:
    struct Track {
        int32_t level = 0;  // current volume, -0x8000..0x7fff
    };
    struct Side {
        uint16_t raw = 0;     // last write the CPU made, drives the reader track
        uint16_t mixRaw = 0;  // last write the SPU thread applied, drives the mix track
        Track mix;
        Track reader;
        uint64_t readerSample = 0;
        int32_t readerBefore = 0;  // its level a sample earlier
        bool readerValid = false;
    };

    // Fixed-mode register value to level.
    static int32_t decodeFixed(uint16_t raw);
    static constexpr bool isSweep(uint16_t raw) { return raw & 0x8000; }
    // Whether a sweep steps at all, how many samples its steps are apart, and whether one is now.
    static bool moves(uint16_t raw);
    static uint64_t period(const Track &track, uint16_t raw);
    static bool lands(const Track &track, uint16_t raw, uint64_t sample) {
        return moves(raw) && StepCounter::lands(period(track, raw), sample);
    }
    // Whether a decreasing sweep is at zero or past it.
    static bool ends(const Track &track, uint16_t raw);
    // One step of a sweep.
    static void stepTrack(Track &track, uint16_t raw);
    // Every step after sample `from`, up to `to`.
    static void advanceTrack(Track &track, uint16_t raw, uint64_t from, uint64_t to);
    static void advanceReader(Side &side, uint64_t nowSample);
    static void write(Side &side, int16_t raw, uint64_t nowSample);
    static void apply(Side &side, int16_t raw);
    static uint16_t readAt(Side &side, uint64_t nowSample);

    Side m_left;
    Side m_right;
};

}  // namespace SPU

}  // namespace PCSX
