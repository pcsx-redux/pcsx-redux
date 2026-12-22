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

#include "spu/adpcm.h"

#include <algorithm>
#include <iterator>

void PCSX::SPU::AdpcmDecoder::saveTo(Protobuf::Int32 &history1, Protobuf::Int32 &history2, Protobuf::Int32 &startOffset,
                                     Protobuf::Int32 &currOffset, Protobuf::Int32 &loopOffset, uint8_t *ramBase,
                                     Protobuf::Int32 *sb, Protobuf::Int32 &sbPos) const {
    history1.value = m_s1;
    history2.value = m_s2;
    auto storeOffset = [ramBase](uint8_t *ptr, Protobuf::Int32 &offset) {
        if (!ptr) {
            offset.value = kNullOffset;
        } else if (ptr == kStopped) {
            offset.value = kStoppedOffset;
        } else {
            offset.value = ptr - ramBase;
        }
    };
    storeOffset(m_start, startOffset);
    storeOffset(m_curr, currOffset);
    storeOffset(m_loop, loopOffset);
    for (int i = 0; i < kSamplesPerBlock; i++) sb[i].value = m_samples[i];
    for (int i = 0; i < kTailSamples; i++) sb[kTailSlot + i].value = m_tail[i];
    sb[kTakenSlot].value = m_taken;
    sbPos.value = m_pos;
}

void PCSX::SPU::AdpcmDecoder::loadFrom(const Protobuf::Int32 &history1, const Protobuf::Int32 &history2,
                                       const Protobuf::Int32 &startOffset, const Protobuf::Int32 &currOffset,
                                       const Protobuf::Int32 &loopOffset, uint8_t *ramBase, const Protobuf::Int32 *sb,
                                       const Protobuf::Int32 &sbPos) {
    m_s1 = history1.value;
    m_s2 = history2.value;
    // Anything outside sound RAM other than the null marker restores as stopped. That covers
    // kStoppedOffset, and also states written before it existed, which stored kStopped as a
    // truncated pointer difference.
    auto restore = [ramBase](const Protobuf::Int32 &offset) -> uint8_t * {
        if (offset.value == kNullOffset) return nullptr;
        if (offset.value < 0 || offset.value >= kRamSize) return kStopped;
        return offset.value + ramBase;
    };
    m_start = restore(startOffset);
    m_curr = restore(currOffset);
    m_loop = restore(loopOffset);
    for (int i = 0; i < kSamplesPerBlock; i++) m_samples[i] = sb[i].value;
    m_pos = sbPos.value;
    m_block = nullptr;
    for (int i = 0; i < kTailSamples; i++) m_tail[i] = sb[kTailSlot + i].value;
    m_taken = sb[kTakenSlot].value;
    // An older state has no count. Take the block being played for the first one.
    if (m_taken == 0 && m_pos < kSamplesPerBlock) m_taken = m_pos;
}

PCSX::SPU::AdpcmDecoder::DecodeResult PCSX::SPU::AdpcmDecoder::decodeBlock(uint8_t *block) {
    m_block = block;
    std::copy(std::end(m_samples) - kTailSamples, std::end(m_samples), m_tail);
    const History history = decodeSamples(block, {m_s1, m_s2}, m_samples);
    m_s1 = history.s1;
    m_s2 = history.s2;
    // The caller reads this block from the top.
    m_pos = 0;
    return {block + 16, block[1]};
}

PCSX::SPU::AdpcmDecoder::History PCSX::SPU::AdpcmDecoder::decodeSamples(const uint8_t *block, History history,
                                                                        int32_t *out) {
    // Header byte 0: high nibble selects the IIR predictor, low nibble is the
    // per-sample right shift. Byte 1 holds the loop/repeat/end flags.
    // Only five filters exist: 5..15 decode without any feedback, like filter 0.
    const int rawPredictor = block[0] >> 4;
    const int predictor = rawPredictor < kFilterCount ? rawPredictor : 0;
    const int shift = block[0] & 0xf;

    // Decode one 4-bit sample already positioned at bits 12..15 and sign-extended
    // to 16 bits: shift it down, then add the predictor's feedback. Each feedback
    // term keeps one guard bit and only their sum is rounded to a whole sample. The
    // history holds the clamped output. Shifts 13..15 leave just -128 or 0.
    // Measured on SCPH-1000, 1001, 5501 and 9002 (nugget tests/spu/adpcm-decode).
    auto decodeSample = [&](int sample) {
        const int residual = shift < 13 ? sample >> shift : (sample < 0 ? -128 : 0);
        const int feedback = ((history.s1 * kFilterCoeff[predictor][0]) >> kGuardedCoeffShift) +
                             ((history.s2 * kFilterCoeff[predictor][1]) >> kGuardedCoeffShift);
        const int sum = std::clamp(residual + (feedback >> 1), -32768, 32767);
        history = {sum, history.s1};
        return sum;
    };

    for (int n = 0; n < kSamplesPerBlock; n += 2) {
        const int nibbles = block[2 + n / 2];
        out[n] = decodeSample(static_cast<int16_t>((nibbles & 0x0f) << 12));
        out[n + 1] = decodeSample(static_cast<int16_t>((nibbles & 0xf0) << 8));
    }
    return history;
}

// The hardware decodes 12 samples at a time, counted from key-on, and a key-on leaves the
// history at the end of one of these groups: the one that ends between 3 samples before and
// 8 samples after the last one played. Ours is at the end of a 28 sample block, so look the
// two samples up, in the block before or the block after when they are not in this one.
// Measured on SCPH-1000 and SCPH-5501.
void PCSX::SPU::AdpcmDecoder::holdHistory(int pending) {
    // Nothing decoded since the last key-on: the history it left still stands.
    if (m_taken == 0) return;
    constexpr int kGroup = 12;
    const int64_t played = int64_t(m_taken) + pending;
    // The first group is decoded before the voice is heard, however little of it was played.
    const int64_t groupEnd = std::max<int64_t>((played + 8) / kGroup, 1) * kGroup;
    int32_t window[kTailSamples + 2 * kSamplesPerBlock];
    auto block = std::copy(std::begin(m_tail), std::end(m_tail), window);
    auto next = std::copy(std::begin(m_samples), std::end(m_samples), block);
    const auto newest = block + m_pos + (groupEnd - m_taken) - 1;
    if (newest >= next) {
        // After an end block the hardware reads on from the repeat address.
        const uint8_t *following = stopped() ? m_loop : m_curr;
        if (!following) return;
        decodeSamples(following, {m_s1, m_s2}, next);
    }
    if (newest - 1 < window || newest >= next + kSamplesPerBlock) return;
    m_s1 = newest[0];
    m_s2 = newest[-1];
}
