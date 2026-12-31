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
#include <array>

#include "supportpsx/adpcm.h"

void PCSX::SPU::AdpcmDecoder::saveTo(Protobuf::Int32 &history1, Protobuf::Int32 &history2, Protobuf::Int32 &startOffset,
                                     Protobuf::Int32 &currOffset, Protobuf::Int32 &loopOffset, uint8_t *ramBase,
                                     Protobuf::Int32 *sb, Protobuf::Int32 &sbPos) const {
    // Where older versions look for the filters' history.
    history1.value = m_ring[(m_write + kRingSize - 1) % kRingSize];
    history2.value = m_ring[(m_write + kRingSize - 2) % kRingSize];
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
    for (int i = 0; i < kSamplesPerBlock; i++) sb[i].value = i < kRingSize ? m_ring[i] : 0;
    sb[kVersionSlot].value = kVersion;
    sb[kWriteSlot].value = m_write;
    sb[kQueuedSlot].value = m_queued;
    sb[kGroupSlot].value = m_group;
    sb[kPendingSlot].value = m_endPending | m_irqPending << 1 | m_endsNext << 2 | m_keepsPlace << 3 | m_jumped << 4;
    if (m_loopBefore) sb[kPendingSlot].value |= ((m_loopBefore - ramBase) / kHalfBlock + 1) << 5;
    sb[kBlockSlot].value = m_block ? m_block - ramBase + 1 : 0;
    // One sample longer than it is silent: SPUCNT bit 15 can still reach back to the last of these.
    const bool starting = m_keyOnAge <= m_keyOnService + kKeyOnSilentSamples;
    sb[kKeyOnAgeSlot].value = starting ? m_keyOnAge + 1 : 0;
    sb[kKeyOnServiceSlot].value = starting ? m_keyOnService : 0;
    sbPos.value = kSamplesPerBlock;
}

void PCSX::SPU::AdpcmDecoder::loadFrom(const Protobuf::Int32 &history1, const Protobuf::Int32 &history2,
                                       const Protobuf::Int32 &startOffset, const Protobuf::Int32 &currOffset,
                                       const Protobuf::Int32 &loopOffset, uint8_t *ramBase, const Protobuf::Int32 *sb,
                                       const Protobuf::Int32 &sbPos) {
    // Anything outside sound RAM other than the null marker restores as stopped. That covers
    // kStoppedOffset, and also states written before it existed, which stored kStopped as a
    // truncated pointer difference.
    auto restore = [ramBase](const Protobuf::Int32 &offset) -> uint8_t * {
        if (offset.value == kNullOffset) return nullptr;
        if (offset.value < 0 || offset.value >= kRamSize) return kStopped;
        return (offset.value & ~7) + ramBase;
    };
    // Only the cursor can be stopped. A null start address has the caller look at the register.
    m_start = restore(startOffset);
    if (m_start == kStopped) m_start = nullptr;
    m_curr = restore(currOffset);
    m_loop = restore(loopOffset);
    if (m_loop == kStopped) m_loop = nullptr;
    // Older states do not tell a voice that is starting, and start it there and then.
    const int age = sb[kKeyOnAgeSlot].value;
    m_keyOnAge = age > 0 ? age - 1 : kPlaying;
    m_keyOnService = age > 0 ? std::clamp<int>(sb[kKeyOnServiceSlot].value, 1, 2) : 0;
    // In the middle of a block only for a voice that has yet to get to its samples.
    const int32_t block = (sb[kBlockSlot].value - 1) & ~(readsNoSamples() ? 7 : 15);
    m_block = block >= 0 && block < kRamSize ? ramBase + block : nullptr;
    m_endPending = m_irqPending = m_endsNext = m_midway = m_midwayHeader = m_keepsPlace = m_jumped = false;
    m_loopBefore = nullptr;
    if (sb[kVersionSlot].value == kVersion) {
        for (int i = 0; i < kRingSize; i++) m_ring[i] = sb[i].value;
        m_write = std::clamp(sb[kWriteSlot].value / kSamplesPerGroup, 0, 2) * kSamplesPerGroup;
        m_queued = std::clamp<int>(sb[kQueuedSlot].value, 0, kRingSize - 1);
        m_group = m_block ? std::clamp<int>(sb[kGroupSlot].value, 0, kGroupsPerBlock) : 0;
        m_endPending = sb[kPendingSlot].value & 1;
        m_irqPending = sb[kPendingSlot].value & 2;
        m_endsNext = sb[kPendingSlot].value & 4;
        m_keepsPlace = sb[kPendingSlot].value & 8;
        m_jumped = sb[kPendingSlot].value & 16;
        const int32_t loopBefore = (sb[kPendingSlot].value >> 5) - 1;
        if (loopBefore >= 0 && loopBefore < kRamSize / int32_t(kHalfBlock)) {
            m_loopBefore = ramBase + loopBefore * kHalfBlock;
        }
        return;
    }
    // An older state has all 28 samples of the block being played, how many of them are taken, and
    // the block to go to next, which is none if the voice ends with this one. Take from it the groups
    // the SPU would have read by now.
    const int taken = std::clamp<int>(sbPos.value, 0, kSamplesPerBlock);
    int groups = std::min(taken / kSamplesPerGroup + 2, kGroupsPerBlock);
    const int decoded = groups * kSamplesPerGroup;
    m_queued = std::max(decoded - taken, 0);
    m_write = decoded % kRingSize;
    for (int i = 1; i <= kRingSize; i++) {
        m_ring[(m_write + kRingSize - i) % kRingSize] = decoded >= i ? sb[decoded - i].value : 0;
    }
    // The block itself is not in there. It is the one before the next, but for a loop or the end. A loop
    // goes on early with what is next, and so does the end, which silences the voice first.
    m_group = 0;
    m_endsNext = stopped();
    if (groups == kGroupsPerBlock || !m_curr || stopped() || m_curr == m_loop || m_curr - ramBase < 16) return;
    m_block = blockOf(m_curr, ramBase) - 16;
    m_group = groups;
}

bool PCSX::SPU::AdpcmDecoder::readGroup(uint8_t *ramBase, bool ignoreLoop) {
    if (blockDone()) {
        m_curr = nextBlock(ramBase);
        m_group = 0;
    }
    // The block with the halfword in its middle for the header.
    std::array<uint8_t, 16> midway;
    if (m_group == 0) {
        m_jumped = stopped();
        uint8_t *from = stopped() ? (m_loop ? m_loop : ramBase) : m_curr ? m_curr : ramBase;
        m_block = blockOf(from, ramBase);
        m_midway = m_midwayHeader = m_block != from;
        if ((from[1] & 4) && !ignoreLoop) m_loop = m_block;
        m_curr = nextBlock(ramBase);
        if (m_midway) m_group = kMidwayGroup;
    }
    if (m_midwayHeader) {
        std::copy_n(m_block, midway.size(), midway.begin());
        midway[0] = m_block[kHalfBlock];
    }
    const auto before = [this](int n) { return m_ring[(m_write + kRingSize - n) % kRingSize]; };
    std::array<int32_t, 2> history = {before(1), before(2)};
    ADPCM::Decoder::decodeSPUGroup(m_midwayHeader ? midway.data() : m_block, m_group, history, m_ring + m_write);
    m_write = (m_write + kSamplesPerGroup) % kRingSize;
    m_queued += kSamplesPerGroup;
    m_midwayHeader = false;
    return ++m_group == kGroupsPerBlock;
}
