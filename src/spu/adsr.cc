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

#include "spu/adsr.h"

#include <stdint.h>

#include <algorithm>

#include "support/table-generator.h"

// The ADSR rate/level model derives from Neill Corlett's PlayStation SPU
// envelope-timing notes; psx-spx (soundprocessingunitspu.md) is the
// authoritative hardware reference. The live envelope level goes from 0 to 0x7fff,
// and is negative for a sample at the end of a fall, or when ENVX is written so. The
// legacy volume factor is that level shifted down to 10 bits.

namespace EnvelopeTables {
// The rate tables are built at compile time (consteval; table math by Nic).
// They encode the classic SPU rate curve whose period doubles every four rate
// steps: a phase counts samples in the fraction accumulator up to
// denominator[rate], then steps the level by numerator_increase[rate] (rising)
// or numerator_decrease[rate] (falling, negative).
// The hardware adds 0x8000 >> (shift - 11) to its step counter each sample and clamps
// that increment to at least 1, so every shift from 26 up steps once per 32768 samples
// (psx-spx: "a rate of 0x76 behaves like 0x6A").
constexpr int kMaxEffectiveShift = 26;
struct DenominatorGenerator {
    static consteval int32_t calculateValue(std::size_t rate) {
        const int shift = static_cast<int>(rate >> 2);
        return (rate < 48) ? 1 : (1 << (std::min(shift, kMaxEffectiveShift) - 11));
    }
};

struct NumeratorIncreaseGenerator {
    static consteval int32_t calculateValue(std::size_t rate) {
        return (rate < 48) ? (7 - (rate & 3)) << (11 - (rate >> 2)) : (7 - (rate & 3));
    }
};

struct NumeratorDecreaseGenerator {
    static consteval int32_t calculateValue(std::size_t rate) {
        return (rate < 48) ? (-8 + (rate & 3)) << (11 - (rate >> 2)) : (-8 + (rate & 3));
    }
};

constexpr auto denominator = PCSX::generateTable<128, DenominatorGenerator>();
constexpr auto numerator_increase = PCSX::generateTable<128, NumeratorIncreaseGenerator>();
constexpr auto numerator_decrease = PCSX::generateTable<128, NumeratorDecreaseGenerator>();

static_assert(denominator.data[0x6a] == 32768);
static_assert(denominator.data[0x76] == denominator.data[0x6a]);
static_assert(denominator.data[0x7c] == 32768);
}  // namespace EnvelopeTables

namespace {
constexpr int32_t kEnvelopeMax = 0x7fff;       // 15-bit envelope ceiling (32767)
constexpr int kEnvelopeToLevelShift = 5;       // 15-bit level -> 10-bit volume factor
constexpr int32_t kExponentialKnee = 0x6000;   // from here the exponential rise flattens, see pastKnee
constexpr int kExponentialDecreaseShift = 15;  // Q15 scale for an exponential decrease
constexpr int kCoarseRateScale = 4;            // decay/release rate -> fine rate-table index
constexpr int kSustainLevelShift = 11;         // top four bits of the level...
constexpr int32_t kSustainLevelMask = 0xf;     // ...compared against the 0..15 sustain level
constexpr int kRateCount = 128;
// A rate field of all ones (step and shift bits together) never steps. That is 0x7f for
// attack and sustain and 0x1f for release, tested on the register value before the knee.
constexpr int kFrozenRate = 0x7f;
constexpr int kFrozenCoarseRate = 0x1f;

// An exponential rise is slower from this level on, on either side of zero: ENVX can be written negative.
bool isPastKnee(int32_t level) { return (level ^ (level >> 31)) >= kExponentialKnee; }

// An exponential rise goes on with a shift larger by 2 from the knee. Shifts 30 and 31 overflow
// there and step like 16 and 17, far faster than below it (SCPH-1001, 5501, 7001).
int pastKnee(int rateIndex) {
    rateIndex += 2 << 2;
    return rateIndex < kRateCount ? rateIndex : rateIndex - (16 << 2);
}

bool stepLands(int rateIndex, uint64_t sample) {
    return PCSX::SPU::StepCounter::lands(EnvelopeTables::denominator.data[rateIndex], sample);
}
}  // namespace

// Write the freshly computed envelope state back and return the full 15-bit
// envelope volume, up to 0x7fff. The mixer applies it as `sample * envelope >> 15`,
// matching the hardware SPU. The 0..0x400 `exVolume` mirror (envelope >> 5) is
// still maintained for the voice register / debugger, but it is no longer the
// value handed to the mixer (that lossy 10-bit gain + /1023 divide ran enveloped
// samples ~0.1% high and discarded the envelope's low 5 bits).
int PCSX::SPU::AdsrEnvelope::commit(int32_t envelopeVol) {
    const int level = envelopeVol >> kEnvelopeToLevelShift;
    m_adsrx.get<exEnvelopeVol>().value = envelopeVol;
    m_adsrx.get<exVolume>().value = level;
    return envelopeVol;
}

int PCSX::SPU::AdsrEnvelope::Attack(uint64_t sample) {
    int rateIndex = m_adsrx.get<exAttackRate>().value;
    int32_t envelopeVol = m_adsrx.get<exEnvelopeVol>().value;
    const bool exponential = m_adsrx.get<exAttackModeExp>().value != 0;

    // The top is noticed a sample after it is reached, or written to ENVX, and decays from there at once.
    if (envelopeVol >= kEnvelopeMax) {
        m_adsrx.get<exState>().value = ADSRState::Decay;
        return Decay(sample);
    }

    if (rateIndex == kFrozenRate) return commit(envelopeVol);

    // Past the knee the exponential attack curve flattens to a slower rate.
    if (exponential && isPastKnee(envelopeVol)) {
        rateIndex = pastKnee(rateIndex);
    }

    if (stepLands(rateIndex, sample)) {
        envelopeVol += EnvelopeTables::numerator_increase.data[rateIndex];
    }

    return commit(std::min(envelopeVol, kEnvelopeMax));
}

int PCSX::SPU::AdsrEnvelope::Decay(uint64_t sample) {
    const int rateIndex = m_adsrx.get<exDecayRate>().value * kCoarseRateScale;
    int32_t envelopeVol = m_adsrx.get<exEnvelopeVol>().value;

    // Decay has no mode bit of its own: psx-spx lists it as "Fixed, always Exponential".
    // The release mode bit only governs Release.
    // The sustain level is compared with four bits of the level on every sample, the sign left out,
    // but 0x7fff never counts as there: a slow decay with sustain level 15 holds it until its first
    // step, and moves to Sustain from 0x7ff7. All from ENVX writes on SCPH-1001, 5501 and 7001.
    if (envelopeVol != kEnvelopeMax &&
        ((envelopeVol >> kSustainLevelShift) & kSustainLevelMask) <= m_adsrx.get<exSustainLevel>().value) {
        m_adsrx.get<exState>().value = ADSRState::Sustain;
        return Sustain(sample);
    }

    if (envelopeVol <= 0) {
        envelopeVol = 0;
    } else if (stepLands(rateIndex, sample)) {
        envelopeVol += (EnvelopeTables::numerator_decrease.data[rateIndex] * envelopeVol) >> kExponentialDecreaseShift;
    }

    return commit(envelopeVol);
}

int PCSX::SPU::AdsrEnvelope::Sustain(uint64_t sample) {
    int rateIndex = m_adsrx.get<exSustainRate>().value;
    int32_t envelopeVol = m_adsrx.get<exEnvelopeVol>().value;
    const bool exponential = m_adsrx.get<exSustainModeExp>().value != 0;
    const bool increase = m_adsrx.get<exSustainIncrease>().value != 0;

    // A fall may go past zero with its last step, and is heard there for one sample, whatever the rate,
    // all ones included (SCPH-1001, 5501, 7001; nugget tests/spu/sweep-steps).
    if (!increase && envelopeVol <= 0) return commit(0);

    if (rateIndex == kFrozenRate) return commit(envelopeVol);

    if (increase) {
        // Past the knee the exponential rise flattens to a slower rate.
        if (exponential && isPastKnee(envelopeVol)) {
            rateIndex = pastKnee(rateIndex);
        }

        if (stepLands(rateIndex, sample)) {
            envelopeVol += EnvelopeTables::numerator_increase.data[rateIndex];
        }

        envelopeVol = std::min(envelopeVol, kEnvelopeMax);
    } else {
        if (stepLands(rateIndex, sample)) {
            envelopeVol += exponential ? (EnvelopeTables::numerator_decrease.data[rateIndex] * envelopeVol) >>
                                             kExponentialDecreaseShift
                                       : EnvelopeTables::numerator_decrease.data[rateIndex];
        }
    }

    return commit(envelopeVol);
}

int PCSX::SPU::AdsrEnvelope::Release(bool &channelOn, uint64_t sample) {
    const int rateIndex = m_adsrx.get<exReleaseRate>().value * kCoarseRateScale;
    int32_t envelopeVol = m_adsrx.get<exEnvelopeVol>().value;
    const bool exponential = m_adsrx.get<exReleaseModeExp>().value != 0;

    // As in Sustain, the last step may go past zero for one sample.
    if (envelopeVol <= 0) {
        m_adsrx.get<exState>().value = ADSRState::Stopped;
        channelOn = false;
        return commit(0);
    }

    if (m_adsrx.get<exReleaseRate>().value == kFrozenCoarseRate) return commit(envelopeVol);

    if (stepLands(rateIndex, sample)) {
        envelopeVol += exponential ? (EnvelopeTables::numerator_decrease.data[rateIndex] * envelopeVol) >>
                                         kExponentialDecreaseShift
                                   : EnvelopeTables::numerator_decrease.data[rateIndex];
    }

    return commit(envelopeVol);
}

void PCSX::SPU::AdsrEnvelope::keyOn() {
    // Reset the live envelope to the very start of the Attack phase. The level is
    // genuinely zero until the first Attack step lands; ENVX reads it as such.
    m_adsrx.get<exVolume>().value = 0;
    m_adsrx.get<exState>().value = ADSRState::Attack;
    m_adsrx.get<exEnvelopeVol>().value = 0;
}

void PCSX::SPU::AdsrEnvelope::kill() {
    m_adsrx.get<exState>().value = ADSRState::Killed;
    commit(0);
}

void PCSX::SPU::AdsrEnvelope::setLevel(int16_t level) {
    auto &state = m_adsrx.get<exState>().value;
    if (state == ADSRState::Killed) return;
    if (state == ADSRState::Stopped) state = ADSRState::Release;
    commit(level);
}

int PCSX::SPU::AdsrEnvelope::step(bool stopRequested, bool &channelOn, uint64_t sample) {
    if (stopRequested) keyOff();

    switch (m_adsrx.get<exState>().value) {
        case ADSRState::Attack:
            return Attack(sample);
        case ADSRState::Decay:
            return Decay(sample);
        case ADSRState::Sustain:
            return Sustain(sample);
        case ADSRState::Release:
            return Release(channelOn, sample);
    }

    return 0;
}
