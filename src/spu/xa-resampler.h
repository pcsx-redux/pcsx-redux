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

#include <algorithm>

namespace PCSX {

namespace SPU {

// The CD decoder's path from XA and CD-DA samples to the SPU. It works at 132.3 kHz: a 37.8 kHz stream
// is interpolated to 7/2 of its rate, an 18.9 kHz one to 7 times its rate, with the same filter, and
// CD-DA to 3 times its rate with a filter of its own. Each 132.3 kHz step is clamped, goes through the
// de-emphasis filter when the coding info asks for it, then through the ATV matrix, and is clamped again.
// A last filter keeps one output for three steps. psx-spx's seven zigzag tables are the product of the two
// filters, which is right until a step clamps.
//
// Every shift drops bits as the consoles do. SCPH-5501, SCPH-7001 and SCPH-9002 give the same
// samples as this, bit for bit, while a sector sent through the sound map plays, read back from
// the SPU's CD capture ring. So does CD-DA on a SCPH-9002, at fifteen ATV settings. A console goes on with
// silence when the stream ends, so the last samples ring for 14 or 15 outputs more. This stops with its
// last input.
class XAResampler {
  public:
    // The last 32 stream samples, of which the interpolator looks at 14, or 16 for CD-DA.
    static constexpr unsigned kInputs = 32;
    // The last 64 steps, of which the output filter looks at 47.
    static constexpr unsigned kSteps = 64;

    struct Channel {
        int16_t inputs[kInputs] = {};
        int16_t steps[kSteps] = {};
        // The de-emphasis filter's last input and output.
        int16_t emphasisIn = 0;
        int16_t emphasisOut = 0;
    };

    struct State {
        Channel left, right;
        // Where the next input and the next step go. Both only count up.
        uint32_t inputPos = 0;
        uint32_t stepPos = 0;
        // The next step's position after the interpolator's center input, in sevenths of a sample.
        uint32_t phase = 0;
        // Steps taken since the last output, 0 to 2.
        uint32_t stepsTaken = 0;
    };

    State state;

    // Forgets the samples: after a gap the filters of a SCPH-7001 hold only silence. Where the next
    // sample falls between outputs is not modelled, it can be any of the six places there.
    void silence() { state.left = state.right = {}; }

    // Takes one stereo sample and calls output(left, right) for each 44.1 kHz sample it completes.
    // atv is L to L, L to R, R to R, R to L, with 80h for unity.
    template <typename Output>
    void push(int16_t left, int16_t right, bool halfRate, bool emphasis, const uint8_t atv[4], Output&& output) {
        state.left.inputs[state.inputPos % kInputs] = left;
        state.right.inputs[state.inputPos % kInputs] = right;
        state.inputPos++;
        for (; state.phase < 7; state.phase += halfRate ? 1 : 2) {
            const int32_t l = step(state.left, emphasis);
            const int32_t r = step(state.right, emphasis);
            state.left.steps[state.stepPos % kSteps] = matrix(l, atv[0], r, atv[3]);
            state.right.steps[state.stepPos % kSteps] = matrix(r, atv[2], l, atv[1]);
            state.stepPos++;
            if (++state.stepsTaken < 3) continue;
            state.stepsTaken = 0;
            output(decimate(state.left), decimate(state.right));
        }
        state.phase -= 7;
    }

    // One CD-DA sample in, one sample out, 15 or 16 samples behind. The outputs fall on the same one of the
    // three steps as long as CD-DA plays, and on a console not on the same one in every run.
    template <typename Output>
    void pushCDDA(int16_t left, int16_t right, const uint8_t atv[4], Output&& output) {
        state.left.inputs[state.inputPos % kInputs] = left;
        state.right.inputs[state.inputPos % kInputs] = right;
        state.inputPos++;
        for (unsigned third = 0; third < 3; third++) {
            const int32_t l = stepCDDA(state.left, third);
            const int32_t r = stepCDDA(state.right, third);
            state.left.steps[state.stepPos % kSteps] = matrix(l, atv[0], r, atv[3]);
            state.right.steps[state.stepPos % kSteps] = matrix(r, atv[2], l, atv[1]);
            state.stepPos++;
            if (++state.stepsTaken < 3) continue;
            state.stepsTaken = 0;
            output(decimate(state.left), decimate(state.right));
        }
    }

  private:
    static int16_t clamp(int32_t v) { return std::clamp(v, int32_t(-0x8000), int32_t(0x7fff)); }
    // The matrix drops two bits of each product and adds in 22 bits: a sum above double volume wraps
    // before the clamp.
    static int16_t matrix(int32_t a, uint8_t volumeA, int32_t b, uint8_t volumeB) {
        const int32_t sum = ((a * volumeA) >> 2) + ((b * volumeB) >> 2);
        return clamp(int32_t(uint32_t(sum) << 10) >> 15);
    }
    int16_t step(Channel& channel, bool emphasis) const;
    int16_t stepCDDA(const Channel& channel, unsigned third) const;
    int16_t decimate(const Channel& channel) const;
};

}  // namespace SPU

}  // namespace PCSX
