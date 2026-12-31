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
#include <iterator>

#include "support/protobuf.h"

namespace PCSX {

namespace SPU {

// A voice's way through its sample: the cursors into sound RAM and the samples it has decoded.
//
// The SPU reads ADPCM data a halfword at a time, 4 samples, into a ring of 12. It looks once per output
// sample, before the voice takes any, and reads another halfword if no more than 4 are left. The
// feedback of the filters comes from the ring as well. A key-on starts over at the beginning of the
// ring, so its first samples take what is at the end of it, whatever that is.
//
// The header is not kept. The SPU reads it again for every output sample, and goes by what it finds:
// - shift and filter for the halfword it reads,
// - the loop-start flag at any time until it goes to the next block,
// - the end flag when it reads the last halfword, for ENDX, and when it goes to the next block, for where
//   that is,
// - the end flag without the repeat one from the last halfword until the next block, to end the voice.
// Measured on SCPH-1001, 5501 and 7001 (nugget tests/spu/read-ahead, keyon-decode and header).
//
// A start or repeat address in the middle of a block, the lowest bit of its register set, skips the first half
// and the halfword after it: 12 samples of the block are left. That halfword is the header for the first four of
// them, for the loop-start flag and for the interrupt when the voice gets there. After that it is the block's own
// (SCPH-1001, 5501, 7001).
//
// The flags' effects on the voice, ENDX and the SPU interrupt stay in the mixer, which owns them.
class AdpcmDecoder {
  public:
    // Key-on: back to the start address. The place in the ring follows with startReadout(). An interrupt that is
    // owed stays.
    void keyOn() {
        m_curr = m_start;
        m_block = nullptr;
        m_group = 0;
        m_endPending = m_endsNext = m_midway = m_midwayHeader = false;
    }

    // Key-on timeline. A KEY ON write reaching the mixer at sample `applied` is serviced
    // on the first odd sample after it. The voice then stays silent for four samples: on
    // each of the first three it fetches the header of the first block and applies its
    // loop-start flag, ENDX is cleared on the first, and the envelope's first step comes on the
    // fifth. The readout starts two samples before that and runs unheard. A CPU write to the
    // repeat address only stops loop-start flags from replacing it once the third fetch has
    // passed. A start address written on the first two of them still counts (SCPH-1001, 5501, 7001).
    static constexpr int kKeyOnHeaderFetches = 3;
    static constexpr int kKeyOnStartReads = 2;
    static constexpr int kKeyOnSilentSamples = 4;
    static constexpr int kKeyOnReadoutLead = 2;
    static constexpr uint64_t keyOnServiceSample(uint64_t applied) { return (applied + 1) | 1; }

    // Key-offs are taken in the same two sample slots, and act on the sample before the one a
    // key-on written together with them would be serviced on.
    static constexpr uint64_t keyOffSample(uint64_t applied) { return keyOnServiceSample(applied) - 1; }
    // A voice does not see key-ons and key-offs written in the slot of its last key-on or in the one
    // after. In one slot the key-on wins, whichever was written first. SCPH-1000, 5501 and 7001.
    static constexpr bool keyIgnored(uint64_t applied, uint64_t lastService) {
        const uint64_t service = keyOnServiceSample(applied);
        return service == lastService || service == lastService + 2;
    }

    // Seed the timeline for a key-on that reached the mixer at sample `applied`.
    void startKeyOn(uint64_t applied) {
        m_keyOnAge = 0;
        m_keyOnService = static_cast<int>(keyOnServiceSample(applied) - applied);
        m_keepsPlace = false;
    }
    // The timeline is active until the first audible sample.
    bool startupDelayActive() const { return m_keyOnAge < m_keyOnService + kKeyOnSilentSamples; }
    // Samples since key-on reached the mixer, and how many of them precede the service.
    int keyOnAge() const { return m_keyOnAge; }
    int keyOnService() const { return m_keyOnService; }
    void tickStartupDelay() {
        if (startupDelayActive()) m_keyOnAge++;
    }
    // Whether the readout is already running unheard on the coming sample.
    bool readoutLeads() const {
        return startupDelayActive() && m_keyOnAge >= m_keyOnService + kKeyOnSilentSamples - kKeyOnReadoutLead;
    }
    // At its turns from the sample before the service to the one 3 after it, the SPU sets a voice's place in the
    // ring back to the beginning, and then steps on. A voice whose turn comes while SPUCNT bit 15 is 0 only steps,
    // and one that is switched off from the service on is over: none of the later turns sets it back either. So it
    // goes on in the ring from the last time it was set back, or from where the old note was (SCPH-1001).
    bool keepsPlace() const { return m_keepsPlace; }
    void keepPlace(bool keep) { m_keepsPlace = keep; }
    // The place of the next sample to take, until startReadout(). `window` is how many samples the interpolation
    // starts with.
    int place(int window) const { return m_write - m_queued - window; }
    void setBack(int window) { m_queued = (m_write + kRingSize - window) % kRingSize; }
    // How far such a voice is from where the others are, from its place in the ring at the last turn before the
    // readout and the step after that. All of it 16.16. The first group is there to be read, and for the rest it
    // waits for the write to come around.
    static constexpr int32_t shift(int64_t placeBefore, int32_t step) {
        constexpr int64_t ring = int64_t(kRingSize) << 16;
        const int64_t at = (placeBefore % ring + ring) % ring;
        return at + step - (at < int64_t(kSamplesPerGroup) << 16 ? 0 : ring);
    }
    void startReadout() { m_write = m_queued = 0; }
    // On how many samples it has run already, 2 for that many or more.
    int readouts() const {
        return std::clamp(m_keyOnAge - m_keyOnService - (kKeyOnSilentSamples - kKeyOnReadoutLead), 0, 2);
    }
    // Whether a key-on or key-off landing now is lost on this voice.
    bool ignoresKeys() const { return startupDelayActive() && m_keyOnAge <= m_keyOnService + 1; }
    // Whether a repeat address write landing now holds against loop-start flags.
    bool repeatWriteLatches() const {
        return !startupDelayActive() || m_keyOnAge >= m_keyOnService + kKeyOnHeaderFetches;
    }

    // Clear all decode state (voice wipe).
    void reset() {
        m_start = nullptr;
        m_curr = nullptr;
        m_loop = nullptr;
        m_block = nullptr;
        m_group = m_write = m_queued = 0;
        m_loopBefore = nullptr;
        m_endPending = m_irqPending = m_endsNext = m_midway = m_midwayHeader = m_jumped = false;
        std::fill(std::begin(m_ring), std::end(m_ring), 0);
    }

    // The cursor after an end block, until the repeat address is taken at the next read. A deliberately
    // invalid, non-null pointer, distinct from the nullptr "wiped" state. The savestate bridge
    // stores it as kStoppedOffset.
    inline static uint8_t *const kStopped = reinterpret_cast<uint8_t *>(~uintptr_t(0));
    bool stopped() const { return m_curr == kStopped; }
    static constexpr int32_t kNullOffset = -1;
    static constexpr int32_t kStoppedOffset = -2;
    static constexpr int32_t kRamSize = 512 * 1024;

    // Decode cursor accessors (raw pointers into sound RAM).
    uint8_t *start() const { return m_start; }
    uint8_t *curr() const { return m_curr; }
    uint8_t *loop() const { return m_loop; }
    // The 16-byte block being read, or nullptr before the first read. curr() is the one after it. Key-on has
    // the start address here for its first header fetches, middle of a block or not.
    uint8_t *block() const { return m_block; }
    void setBlock(uint8_t *p) { m_block = p; }
    int group() const { return m_group; }
    // How many samples of block() the voice has taken. While the last ones of the block before it are still in the
    // ring, none.
    int position() const { return std::max(0, m_group * kSamplesPerGroup - m_queued); }
    void setStart(uint8_t *p) { m_start = p; }
    void setCurr(uint8_t *p) { m_curr = p; }
    void setLoop(uint8_t *p) { m_loop = p; }
    // The block an address in sound RAM is in, and whether it is in the middle of it.
    static constexpr uint32_t kHalfBlock = 8;
    static bool isMidway(const uint8_t *p, const uint8_t *ramBase) { return (p - ramBase) & kHalfBlock; }
    static uint8_t *blockOf(uint8_t *p, const uint8_t *ramBase) { return isMidway(p, ramBase) ? p - kHalfBlock : p; }
    // The first group after the halfword in the middle.
    static constexpr int kMidwayGroup = 4;
    // The last header fetch of a key-on: from here on the voice is in the block.
    void enterFirstBlock(uint8_t *ramBase) {
        m_block = blockOf(m_curr, ramBase);
        if (m_block == m_curr) return;
        m_group = kMidwayGroup;
        m_midwayHeader = true;
        m_curr = nextBlock(ramBase);
    }

    // The loop-start flag at one of these fetches. A write to the start address can come before the last of them, after
    // it is mixed here (applyAddressBefore).
    void latchHeader(uint8_t *ramBase, bool ignoreLoop) {
        m_loopBefore = m_loop;
        if ((flags() & 4) && !ignoreLoop) m_loop = blockOf(m_block, ramBase);
    }
    uint8_t *loopBeforeFetch() const { return m_loopBefore; }
    // Which one the last sample had, or -1.
    int lastHeaderFetch() const {
        const int fetch = m_keyOnAge - m_keyOnService - 1;
        return fetch < kKeyOnHeaderFetches ? std::max(fetch, -1) : -1;
    }
    // Whether it went to the repeat address.
    bool jumped() const { return m_jumped; }
    // Whether the last sample was the first of a key-on: what it read, it read for the old note.
    bool readForOldNote() const { return m_keyOnAge == 1; }
    // Whether it read nothing but headers, or not even that.
    bool readsNoSamples() const { return startupDelayActive() && !readouts(); }

    // Savestate bridge (freeze.cc only). Encode/decode this decoder's runtime
    // state - the ring of samples and the three sound-RAM cursors - into
    // the per-channel savestate fields. The fields are passed in rather than the
    // whole channel message because adpcm.h cannot include types.h (it is
    // included by it). `ramBase` is spuRamBase; each cursor is stored as a byte
    // offset, with kNullOffset for a null pointer and kStoppedOffset for kStopped.
    void saveTo(Protobuf::Int32 &history1, Protobuf::Int32 &history2, Protobuf::Int32 &startOffset,
                Protobuf::Int32 &currOffset, Protobuf::Int32 &loopOffset, uint8_t *ramBase, Protobuf::Int32 *sb,
                Protobuf::Int32 &sbPos) const;
    void loadFrom(const Protobuf::Int32 &history1, const Protobuf::Int32 &history2, const Protobuf::Int32 &startOffset,
                  const Protobuf::Int32 &currOffset, const Protobuf::Int32 &loopOffset, uint8_t *ramBase,
                  const Protobuf::Int32 *sb, const Protobuf::Int32 &sbPos);

    static constexpr int kSamplesPerGroup = 4;
    static constexpr int kGroupsPerBlock = 7;
    static constexpr int kRingSize = 12;
    // With this many samples left the voice reads on. `ahead` is what an interpolation with a shorter
    // window than the SPU's leaves in the ring, so that it does not change when things are read.
    bool wantsGroup(int ahead) const { return m_queued <= kSamplesPerGroup + ahead; }
    int queued() const { return m_queued; }
    int32_t takeSample() {
        const int at = m_write - m_queued--;
        return m_ring[at < 0 ? at + kRingSize : at];
    }

    // Reads the next group. `ramBase` is the start of sound RAM. True for the last one of a block.
    bool readGroup(uint8_t *ramBase, bool ignoreLoop);
    // If the last sample went to the repeat address, it does so again. Returns how many of the samples that it reads
    // there are taken already, or -1 if it did not go there.
    int jumpAgain(uint8_t *ramBase) {
        if (!m_jumped) return -1;
        const int queued = m_queued;
        m_write = (m_write + kRingSize - kSamplesPerGroup) % kRingSize;
        m_group = 0;
        m_curr = kStopped;
        readGroup(ramBase, true);
        m_queued = queued;
        return std::max(kSamplesPerGroup - queued, 0);
    }
    // The samples of a copy.
    void takeRing(const AdpcmDecoder &from) { std::copy(std::begin(from.m_ring), std::end(from.m_ring), m_ring); }
    // One of the samples read last, from 0 on.
    int32_t lastRead(int i) const { return m_ring[(m_write + kRingSize - kSamplesPerGroup + i) % kRingSize]; }
    // The flags of the block being read, as they are in RAM now.
    int flags() const { return m_block ? m_block[1] : 0; }
    static constexpr bool ends(int flags) { return (flags & 1) != 0; }
    // Without the repeat flag the end of the block silences the voice. The other bits do not matter: 0x07
    // makes the block itself the loop and repeats it, and 0x0b or 0x83 repeat like 0x03 (nugget
    // tests/spu/flag07).
    static constexpr bool silences(int flags) { return (flags & 3) == 1; }
    // Once per output sample, before anything is read.
    void latchLoopStart(bool ignoreLoop) {
        m_midway = m_jumped = false;
        if (m_group && (flags() & 4) && !ignoreLoop) m_loop = m_block;
    }
    // A voice from an older state that ends with the block it was in. Which block is not known, so it ends
    // once it is out of samples.
    bool endsNext() const { return m_endsNext; }
    bool takeEndsNext() {
        const bool ends = m_endsNext;
        m_endsNext = false;
        return ends;
    }
    // Whether the block has been read to its end, and the next has not been started.
    bool blockDone() const { return m_group == kGroupsPerBlock; }

    // ENDX comes one sample after the last group of an end block is read.
    void setEndPending() { m_endPending = true; }
    bool takeEndPending() {
        const bool pending = m_endPending;
        m_endPending = false;
        return pending;
    }
    // So does the interrupt. Whether it is enabled counts when the voice reads (SCPH-1001, 5501, 7001).
    void setIrqPending(bool pending) { m_irqPending = pending; }
    bool irqPending() const { return m_irqPending; }

    static constexpr int kSamplesPerBlock = 28;
    // Slots of the savestate's per-voice sample buffer. The ring is at 0 and the interpolator uses 28
    // to 32. Older states have a whole block of samples there, and 0 in the version.
    static constexpr int kVersionSlot = 33;
    static constexpr int kWriteSlot = 34;
    static constexpr int kQueuedSlot = 35;
    static constexpr int kGroupSlot = 36;
    static constexpr int kPendingSlot = 37;   // 1 for ENDX, 2 for the interrupt, 4 for endsNext(), 8 for keepsPlace(),
                                              // 16 for a jump in the last sample; from bit 5 on
                                              // loopBeforeFetch(), 0 for none
    static constexpr int kBlockSlot = 38;     // 0 for none, or one more than the offset
    static constexpr int kKeyOnAgeSlot = 39;  // 0 once the voice plays, or one more than the age
    static constexpr int kKeyOnServiceSlot = 40;
    static constexpr int kSavedSlots = 41;
    static constexpr int kVersion = 0x10000;  // no sample
    // How many more groups the voice has to read until reads(address) can turn true, or fewer. It follows the
    // loop flags as they are in RAM now, up to the first block that `fixed` says something writes to. From
    // there the voice can only go on in a straight line, or jump to where it can jump to already.
    template <typename Fixed>
    uint64_t groupsUntil(const uint8_t *address, const uint8_t *ramBase, bool ignoreLoop, Fixed fixed) const {
        const uint8_t *block = m_block;
        const uint8_t *loop = m_loop;
        const auto after = [&loop, ramBase](const uint8_t *from) {
            if (ends(from[1])) return loop ? loop : ramBase;
            return ramBase + (uint32_t(from - ramBase) + 16) % kRamSize;
        };
        // From the middle of a block it is fewer groups to all others.
        const auto groupsFrom = [address, ramBase](const uint8_t *from) -> uint64_t {
            const uint8_t *start = from ? from : ramBase;
            const uint32_t blocks =
                (uint32_t((address - ramBase) & ~15) - uint32_t((start - ramBase) & ~15)) % kRamSize / 16;
            return blocks ? blocks * kGroupsPerBlock - (isMidway(start, ramBase) ? kMidwayGroup : 0) : 0;
        };
        const uint8_t *next;
        uint64_t groups = 1;
        if (m_group && block) {
            if (address == block) return 0;
            if (address == block + 8 && m_group <= 4) return 4 - m_group;
            groups += kGroupsPerBlock - m_group;
            if (!fixed(uint32_t(block - ramBase))) {
                const uint8_t *straight = ramBase + (uint32_t(block - ramBase) + 16) % kRamSize;
                return groups + std::min({groupsFrom(straight), groupsFrom(loop), groupsFrom(block)});
            }
            if ((block[1] & 4) && !ignoreLoop) loop = block;
            next = after(block);
        } else {
            next = stopped() ? (loop ? loop : ramBase) : m_curr ? m_curr : ramBase;
        }
        for (int i = 0; i < kLookahead; i++) {
            if (address == next) return groups;
            const bool midway = isMidway(next, ramBase);
            const uint64_t groupsHere = midway ? kGroupsPerBlock - kMidwayGroup : kGroupsPerBlock;
            const uint64_t straight = groupsFrom(next);
            if (midway) next -= kHalfBlock;
            // The start of a block entered in the middle is read one sample later, with the same group.
            if (address == next) return groups;
            if (address == next + 8) return groups + 3;
            if (!fixed(uint32_t(next - ramBase))) return groups + std::min(straight, groupsHere + groupsFrom(loop));
            if (((next[1] | (midway ? next[9] : 0)) & 4) && !ignoreLoop) loop = next;
            next = after(next);
            groups += groupsHere;
        }
        return groups;
    }
    static constexpr int kLookahead = 64;

    // Whether the SPU is reading `address`, a multiple of 8, as the interrupt compares it. It reads the
    // header at every sample, so the start of the block matches until the next one is read. The other
    // halfword that can match is the one at + 8, the fourth of the data (nugget tests/spu/irq-position). In the
    // sample in which the voice gets to the middle of a block it is that one alone.
    bool reads(const uint8_t *address) const {
        if (!m_block) return false;
        if (m_midway) return address == m_block + kHalfBlock;
        return address == m_block || (address == m_block + 8 && m_group == 4);
    }

  private:
    // The address counter is 19 bits wide: a stream with no end flag runs off the top of the 512KiB
    // sound RAM and continues from address 0. After an end block the voice goes on at the repeat
    // address as it is then.
    uint8_t *nextBlock(uint8_t *ramBase) const {
        return ends(flags()) ? kStopped : ramBase + (uint32_t(m_block - ramBase) + 16) % kRamSize;
    }

    uint8_t *m_start = nullptr;      // start pointer into sound RAM
    uint8_t *m_curr = nullptr;       // current position in sound RAM
    uint8_t *m_loop = nullptr;       // loop pointer into sound RAM
    uint8_t *m_block = nullptr;      // block being read
    int m_group = 0;                 // groups of the block already read, 0 for one at m_curr
    int32_t m_ring[kRingSize] = {};  // decoded samples
    int m_write = 0;                 // where the next one goes
    int m_queued = 0;                // how many before that are still to be taken
    bool m_endPending = false;
    bool m_irqPending = false;
    bool m_endsNext = false;
    bool m_midway = false;                    // the voice has jumped to the middle of a block in this sample
    bool m_midwayHeader = false;              // the next group has its header there
    bool m_jumped = false;                    // the voice has gone to the repeat address in this sample
    uint8_t *m_loopBefore = nullptr;          // the repeat address before the last header fetch of a key-on
    static constexpr int kPlaying = 1 << 30;  // an age past any key-on
    int m_keyOnAge = kPlaying;                // samples since key-on reached the mixer
    int m_keyOnService = 0;                   // samples from that to the key-on service
    bool m_keepsPlace = false;
};

}  // namespace SPU

}  // namespace PCSX
