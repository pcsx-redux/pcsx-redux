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

#include "spu/volume.h"

#include <algorithm>

namespace {
constexpr uint16_t kSweepExponential = 1 << 14;  // 14 0=Linear, 1=Exponential
constexpr uint16_t kSweepDecrease = 1 << 13;     // 13 0=Increase, 1=Decrease
constexpr uint16_t kSweepNegative = 1 << 12;     // 12 0=Positive, 1=Negative phase
constexpr int32_t kLevelMin = -0x8000;
constexpr int32_t kLevelMax = 0x7fff;
constexpr int32_t kExponentialKnee = 0x6000;
constexpr int kMaxShift = 26;

// The exponential rise is slower from here on, on either side of zero.
bool isPastKnee(int32_t level) { return (level ^ (level >> 31)) >= kExponentialKnee; }
}  // namespace

// Fixed mode: bits 0-14 are the level/2, bit 14 the sign.
int32_t PCSX::SPU::VoiceVolume::decodeFixed(uint16_t raw) {
    int32_t v = raw & 0x7fff;
    if (v & 0x4000) v -= 0x8000;
    return v * 2;
}

bool PCSX::SPU::VoiceVolume::moves(uint16_t raw) {
    // An all-ones rate never steps.
    return isSweep(raw) && (raw & 0x7f) != 0x7f;
}

// The sweep steps at the ADSR envelope's rate for the same shift, on the same counter: on silicon,
// shift 12 adds +7 every other sample, shift 16 every 32nd sample, and shift 13 step 3 adds +4
// every 4th sample. The exponential increase slows by 4 above 6000h like an ADSR exponential
// attack, and below -6000h too. As there, no rate steps less often than every 32768 samples, and past
// the knee shifts 30 and 31 overflow and step like 16 and 17.
uint64_t PCSX::SPU::VoiceVolume::period(const Track &track, uint16_t raw) {
    int shift = (raw >> 2) & 31;
    if ((raw & kSweepExponential) && !(raw & kSweepDecrease) && isPastKnee(track.level)) {
        shift += shift < 30 ? 2 : -14;
    }
    return shift > 11 ? uint64_t(1) << (std::min(shift, kMaxShift) - 11) : 1;
}

// A decrease ends at zero: what is on the other side of it goes to zero with the next sample, not the
// next step, a rate of all ones included. So the last step of a linear one may go past zero for one
// sample. In negative phase the sides are swapped, but an exponential decrease goes on from either there.
bool PCSX::SPU::VoiceVolume::ends(const Track &track, uint16_t raw) {
    if (!isSweep(raw) || !(raw & kSweepDecrease)) return false;
    if (!(raw & kSweepNegative)) return track.level <= 0;
    return !(raw & kSweepExponential) && track.level >= 0;
}

// Exponential decrease ignores the phase bit: the step is -(8-step)*level>>15, which parks a
// negative level at -0FFFh where the scaled step rounds to zero. SCPH-1001, 5501 and 7001 go through
// the same levels, step by step, in every mode at shifts 0 to 16 (nugget tests/spu/sweep-steps).
void PCSX::SPU::VoiceVolume::stepTrack(Track &track, uint16_t raw) {
    const bool exponential = raw & kSweepExponential;
    const bool decrease = raw & kSweepDecrease;
    const bool negative = raw & kSweepNegative;
    int shift = (raw >> 2) & 31;
    const int step = raw & 3;

    const int32_t level = track.level;
    if (exponential && !decrease && isPastKnee(level)) shift += 2;
    int32_t delta = (decrease != negative) ? -8 + step : 7 - step;
    if (exponential && decrease) delta = -8 + step;
    if (shift < 11) delta *= 1 << (11 - shift);

    if (exponential && decrease) delta = (delta * level) >> 15;
    track.level = std::clamp(level + delta, kLevelMin, kLevelMax);
}

void PCSX::SPU::VoiceVolume::advanceReader(Side &side, uint64_t nowSample) {
    // A reset, a load or a jump back in time restarts the reader's clock where
    // it stands; its level is already that of the last write.
    // A write counts until a little after a read shows the step it changes.
    if (side.readerValid && nowSample + 1 == side.readerSample) side.reader.level = side.readerBefore;
    if (!side.readerValid || nowSample < side.readerSample) {
        side.readerSample = nowSample;
        side.readerBefore = side.reader.level;
        side.readerValid = true;
        return;
    }
    if (nowSample == side.readerSample) return;
    advanceTrack(side.reader, side.raw, side.readerSample, nowSample - 1);
    side.readerBefore = side.reader.level;
    advanceTrack(side.reader, side.raw, nowSample - 1, nowSample);
    side.readerSample = nowSample;
}

// Same result as step() at every one of these samples, one step per iteration instead of one
// sample. A step that leaves the level unchanged means it is clamped or parked, and nothing later
// can move it until the register is written again.
void PCSX::SPU::VoiceVolume::advanceTrack(Track &track, uint16_t raw, uint64_t from, uint64_t to) {
    if (!isSweep(raw)) {
        if (from < to) track.level = decodeFixed(raw);
        return;
    }
    while (true) {
        if (ends(track, raw)) {
            if (from < to) track.level = 0;
            return;
        }
        if (!moves(raw)) return;
        from = StepCounter::next(period(track, raw), from);
        if (from > to) return;
        const int32_t before = track.level;
        stepTrack(track, raw);
        if (track.level == before) return;
    }
}

void PCSX::SPU::VoiceVolume::write(Side &side, int16_t raw, uint64_t nowSample) {
    advanceReader(side, nowSample);
    side.raw = static_cast<uint16_t>(raw);
}

void PCSX::SPU::VoiceVolume::apply(Side &side, int16_t raw) { side.mixRaw = static_cast<uint16_t>(raw); }

uint16_t PCSX::SPU::VoiceVolume::readAt(Side &side, uint64_t nowSample) {
    advanceReader(side, nowSample);
    return static_cast<uint16_t>(side.reader.level);
}
