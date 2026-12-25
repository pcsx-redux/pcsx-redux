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

#include "spu/xa-resampler.h"

#include <cstdlib>

// The interpolator, in 1/256 units: the oldest of 14 inputs first, one row per seventh of a sample
// after the seventh of them.
static const int32_t s_interpolate[7][14] = {
    {1, -2, 4, -7, 10, -13, 252, -13, 10, -7, 4, -2, 1, 0},  {1, -2, 5, -11, 19, -37, 242, 24, -4, -1, 2, -1, 1, 0},
    {1, -2, 5, -11, 23, -48, 214, 71, -20, 7, -2, 0, 0, 0},  {0, -1, 4, -9, 21, -46, 173, 123, -36, 15, -6, 2, 0, 0},
    {0, 0, 2, -6, 15, -36, 123, 173, -46, 21, -9, 4, -1, 0}, {0, 0, 0, -2, 7, -20, 71, 214, -48, 23, -11, 5, -2, 1},
    {0, 1, -1, 2, -1, -4, 24, 242, -37, 19, -11, 5, -2, 1},
};

// The CD-DA interpolator, in 1/256 units: one half of a symmetric filter at 132.3 kHz, center first.
static const int32_t s_interpolateCDDA[25] = {
    232, 194, 101, 7, -44, -40, -6, 22, 24, 6, -12, -15, -5, 8, 10, 4, -4, -6, -2, 3, 5, 3, 0, -4, 0,
};

// The output filter, in 1/256 units: the first 24 of 47 symmetric coefficients.
static const int32_t s_decimate[24] = {
    1, -1, -1, 0, 1, 1, 0, -2, -2, 1, 4, 3, -3, -6, -3, 5, 10, 4, -11, -18, -4, 32, 70, 87,
};

int16_t PCSX::SPU::XAResampler::step(Channel& channel, bool emphasis) const {
    const int32_t* const coefficients = s_interpolate[state.phase];
    int32_t sum = 0;
    for (unsigned i = 0; i < 14; i++) {
        sum += (channel.inputs[(state.inputPos - 14 + i) % kInputs] * coefficients[i]) >> 3;
    }
    const int16_t sample = clamp(sum >> 5);
    // The 50/15 us de-emphasis curve.
    const int32_t filtered =
        ((sample * 90) >> 3) + ((channel.emphasisIn * -54) >> 3) + ((channel.emphasisOut * 220) >> 3);
    channel.emphasisIn = sample;
    channel.emphasisOut = clamp(filtered >> 5);
    return emphasis ? channel.emphasisOut : sample;
}

int16_t PCSX::SPU::XAResampler::stepCDDA(const Channel& channel, unsigned third) const {
    int32_t sum = 0;
    for (int i = 0; i < 16; i++) {
        const int32_t coefficient = s_interpolateCDDA[std::abs(3 * (i - 8) + int(third))];
        sum += (channel.inputs[(state.inputPos - 1 - i) % kInputs] * coefficient) >> 3;
    }
    return clamp(sum >> 5);
}

int16_t PCSX::SPU::XAResampler::decimate(const Channel& channel) const {
    int32_t sum = 8;
    for (unsigned i = 0; i < 47; i++) {
        sum += (channel.steps[(state.stepPos - 1 - i) % kSteps] * s_decimate[i < 24 ? i : 46 - i]) >> 4;
    }
    return clamp(sum >> 4);
}
