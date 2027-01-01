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

#include "spu/interpolation.h"

#include <algorithm>

#include "spu/gauss.h"

namespace PCSX::SPU {
// The four-tap gaussian/cubic window is four int16 samples packed into m_state[1]
// and m_state[2], addressed as a ring by the index in m_state[0].
int16_t &PCSX::SPU::Interpolator::gaussWindow(int index) { return reinterpret_cast<int16_t *>(&m_state[1])[index & 3]; }
}  // namespace PCSX::SPU

////////////////////////////////////////////////////////////////////////
// Helpers for simple interpolation.

//
// Easy interpolation on upsampling, with no special filter: the "Pete's common sense" approach.
//
// Instead of having n equal sample values in a row, like:
//       ____
//           |____
//
// we compare the current delta change with the next delta change.
//
// If curr_delta is positive,
//
//  - and the next delta is smaller (or changes direction):
//         \.
//          -__
//
//  - and the next delta is significantly (at least twice) bigger:
//         --_
//            \.
//
//  - and the next delta is nearly the same:
//          \.
//           \.
//
//
// If curr_delta is negative,
//
//  - and the next delta is smaller (or changes direction):
//          _--
//         /
//
//  - and the next delta is significantly (at least twice) bigger:
//            /
//         __-
//
//  - and the next delta is nearly the same:
//           /
//          /
//

void PCSX::SPU::Interpolator::interpolateUp() {
    if (m_state[4] == 1) {
        // Flag 1: calculate the step and set the flag, without changing the value in this pass.
        // Current delta, to the next value.
        const int id1 = m_state[2] - m_state[1];
        // Next delta, to the value after that.
        const int id2 = m_state[3] - m_state[2];

        m_state[4] = 0;

        // Current delta positive.
        if (id1 > 0) {
            if (id2 < id1) {
                m_state[0] = id1;
                m_state[4] = 2;
            } else if (id2 < (id1 << 1))
                m_state[0] = (id1 * m_sinc) / 0x10000L;
            else
                m_state[0] = (id1 * m_sinc) / 0x20000L;
        } else {
            // Current delta negative.
            if (id2 > id1) {
                m_state[0] = id1;
                m_state[4] = 2;
            } else if (id2 > (id1 << 1))
                m_state[0] = (id1 * m_sinc) / 0x10000L;
            else
                m_state[0] = (id1 * m_sinc) / 0x20000L;
        }
    } else if (m_state[4] == 2) {
        // Flag 2: apply the step that the previous pass computed.
        m_state[4] = 0;

        m_state[0] = (m_state[0] * m_sinc) / 0x20000L;
        if (m_sinc <= 0x8000)
            m_state[1] = m_state[2] - (m_state[0] * ((0x10000 / std::max(1, m_sinc)) - 1));
        else
            m_state[1] += m_state[0];
    } else
        // No flags: add the bigger value if possible, calculate the smaller step and set flag 1.
        m_state[1] += m_state[0];
}

//
// Even easier interpolation on downsampling, also with no special filter: again the "Pete's common sense" approach.
//

void PCSX::SPU::Interpolator::interpolateDown() {
    // Would we skip at least one value?
    if (m_sinc >= 0x20000L) {
        // Add the easy weight.
        m_state[1] += (m_state[2] - m_state[1]) / 2;
        // Would we skip even more values? Then add the next weight as well.
        if (m_sinc >= 0x30000L) m_state[1] += (m_state[3] - m_state[2]) / 2;
    }
}

////////////////////////////////////////////////////////////////////////

void PCSX::SPU::Interpolator::storeVal(int fa, int interpolationType) {
    // The floor is -32768, not -32767: an ADPCM block can decode to the bottom of the int16
    // range, and clamping one short of it shaves an LSB that then rides into every
    // interpolation window the sample appears in.
    fa = std::clamp(fa, -32768, 32767);
    m_history[m_historyAt++ % kHistory] = fa;

    if (interpolationType >= 2) {
        // Gauss/cubic interpolation.
        int gpos = m_state[0];
        gaussWindow(gpos) = fa;
        gpos = (gpos + 1) & 3;
        m_state[0] = gpos;
    } else if (interpolationType == 1) {
        // Simple interpolation. Helpers for simple linear interpolation: delay the real value for two slots and
        // calculate the two deltas, for a look at the future behavior.
        m_state[0] = 0;
        m_state[1] = m_state[2];
        m_state[2] = m_state[3];
        m_state[3] = fa;
        // Flag a new interpolation calculation.
        m_state[4] = 1;
    } else
        // No interpolation.
        m_state[1] = fa;
}

void PCSX::SPU::Interpolator::loadedAdvanced(int count, int interpolationType) {
    // The oldest of them do not say when the key-on was. A position that is not one step after a sample is
    // the one the key-on set.
    const int32_t before = m_spos - m_sinc;
    if (m_advanced[0] != kNotAdvanced || count == 0 || before < 0 || before >= kUnity) return;
    m_advanced[0] = m_sinc;
    if (count > 1) m_advanced[1] = m_sinc;
    for (int i = 0; i < 4; i++) {
        m_history[(m_historyAt - 4 + i) % kHistory] = interpolationType >= 2   ? gaussWindow(m_state[0] + i)
                                                      : interpolationType == 0 ? m_state[1]
                                                                               : m_state[std::max(i, 1)];
    }
}

void PCSX::SPU::Interpolator::storeAgain(int back, int fa) {
    fa = std::clamp(fa, -32768, 32767);
    m_history[(m_historyAt + ~back) % kHistory] = fa;
    gaussWindow(m_state[0] + ~back) = fa;
}

int PCSX::SPU::Interpolator::valueBefore(int count, int interpolationType) {
    // The ramp of the simple one has no way back.
    if (interpolationType == 1) return m_state[1];
    const int32_t now = m_spos;
    for (int i = 0; i < count && m_advanced[i] != kNotAdvanced; i++) m_spos -= m_advanced[i];
    const int value = getVal(interpolationType);
    m_spos = now;
    return value;
}

////////////////////////////////////////////////////////////////////////

int PCSX::SPU::Interpolator::getVal(int interpolationType) {
    int fa;
    // How far a pitch write put the position back before the window (advanceAgain).
    const int back = m_spos < 0 ? -(m_spos >> 16) : 0;
    // Oldest to newest, 0 to 3.
    const auto tap = [this, back](int t) -> int {
        return back ? m_history[(m_historyAt - 4 - back + t) % kHistory] : gaussWindow(m_state[0] + t);
    };

    switch (interpolationType) {
        //--------------------------------------------------//
        case 3:  // cubic interpolation
        {
            const int64_t xd = ((m_spos & 0xffff) >> 1) + 1;

            fa = tap(3) - 3 * tap(2) + 3 * tap(1) - tap(0);
            fa *= (xd - (2 << 15)) / 6;
            fa >>= 15;
            fa += tap(2) - tap(1) - tap(1) + tap(0);
            fa *= (xd - (1 << 15)) >> 1;
            fa >>= 15;
            fa += tap(1) - tap(0);
            fa *= xd;
            fa >>= 15;
            fa = fa + tap(0);
        } break;
        //--------------------------------------------------//
        case 2:  // gauss interpolation
        {
            // Hardware-canonical PSX SPU gaussian (no$psx): four taps from the
            // 512-entry gauss512 table indexed by the 8-bit fractional position
            // i = bits 8..15 of the 16.16 pitch counter. Each product is shifted
            // down 14 rather than 15, so one bit below its LSB survives into the
            // sum, and the accumulator drops that guard bit once all four taps are
            // in. Shifting per tap instead discards it four times over and lands
            // consistently one LSB low. The window holds oldest..newest at
            // gpos..gpos+3. This replaces Pete Bernert's approximation (per-tap
            // `& ~2047` quantize then `>> 11` over the over-unity SNES-logged
            // table), which ran ~0.4% hot; gauss512's four coefficients sum to
            // ~0x7F80, matching hardware's slight attenuation.
            const int i = (m_spos >> 8) & 0xFF;
            int vr = (Gauss::gauss512[0x0FF - i] * tap(0)) >> 14;
            vr += (Gauss::gauss512[0x1FF - i] * tap(1)) >> 14;
            vr += (Gauss::gauss512[0x100 + i] * tap(2)) >> 14;
            vr += (Gauss::gauss512[0x000 + i] * tap(3)) >> 14;
            fa = vr >> 1;
        } break;
        //--------------------------------------------------//
        case 1:  // simple interpolation
        {
            // The current sample is the third from the newest. One before it is held as it was.
            if (back) return m_history[(m_historyAt - 3 - back) % kHistory];
            // Upsampling, or else downsampling.
            if (m_sinc < 0x10000L)
                interpolateUp();
            else
                interpolateDown();
            fa = m_state[1];
        } break;
        //--------------------------------------------------//
        default:  // no interpolation
        {
            fa = back ? m_history[(m_historyAt - 1 - back) % kHistory] : m_state[1];
        } break;
            //--------------------------------------------------//
    }

    return fa;
}
