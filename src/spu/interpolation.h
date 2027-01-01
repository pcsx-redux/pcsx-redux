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

// Self-contained per-voice resampler. Owns the fractional pitch position and
// step, takes the freshly decoded ADPCM samples, and produces one output at the
// emulator's 44.1kHz mixing rate, in one of four modes (none / "Pete's common
// sense" linear / hardware-accurate gaussian / cubic). Extracted out of the
// MainThread synthesis loop and the SPU impl; the math is unchanged.
//
// The working set is five int32 slots that the two mode families alias
// differently: gauss/cubic pack a four-tap int16 window into m_state[1] and
// m_state[2] and use m_state[0] as the ring index, while the linear modes use
// m_state[0] as the step, m_state[1..3] as delay slots and m_state[4] as a
// recompute flag. That overlap is deliberate, which is why they stay one block
// rather than becoming five named members.
//
// The slots used to live in the tail of the per-voice sample buffer, SB[28..32],
// so that the whole thing serialized as one savestate field. They are members
// now and saveTo()/loadFrom() mirror them back into those same SB indices, so
// the savestate format is unchanged. Nothing else here touches the channel: the
// four-tap window is our own, so storeVal()/getVal() need no buffer passed in
// and this class only mentions Protobuf in the savestate mirrors.
class Interpolator {
  public:
    // Gauss/cubic: the first output sample already has four decoded samples in its window,
    // the newest of them at the pitch counter. Matches silicon captures at pitch 2000h, 1300h
    // and 1500h, which a three-sample start puts one source sample behind.
    static constexpr int32_t kGaussKeyOnPosition = 0x40000;

    // Key-on: clear the interpolation window and seed the fractional pitch
    // position for the active mode, exactly as StartSound used to do inline.
    void keyOn(int interpolationType) {
        m_advanced[0] = m_advanced[1] = kNotAdvanced;
        // Initialize the interpolation helpers.
        m_state[1] = 0;
        m_state[2] = 0;
        std::fill(std::begin(m_history), std::end(m_history), 0);

        if (interpolationType >= 2) {
            m_spos = kGaussKeyOnPosition;
            m_state[0] = 0;
        } else {
            // No/simple interpolation starts with one 44100Hz decode.
            m_spos = 0x10000L;
            m_state[3] = 0;
        }
    }

    // How many samples a key-on starts with.
    static constexpr int window(int interpolationType) { return interpolationType >= 2 ? 4 : 1; }
    // On, or back, by this much. Back means that it takes no samples until it is there again.
    void shift(int32_t by) { m_spos += by; }
    // The position was 0 this many steps ago, 2 or 3. Of the one before the last two there is no record.
    void setBack(int steps) {
        const int32_t last = std::max(m_advanced[0], 0);
        m_spos = last + (steps - 1) * (m_advanced[1] == kNotAdvanced ? last : m_advanced[1]);
    }
    int32_t positionBefore() const { return m_spos - std::max(m_advanced[0], 0); }

    // The fastest step is 3FFFh. An unmodulated voice saturates its pitch register there.
    static constexpr int kMaxPitch = 0x3fff;
    static constexpr int clampPitch(int pitch) { return pitch > kMaxPitch ? kMaxPitch : pitch; }

    // The step of a pitch modulated voice, from its pitch register and the output of the voice
    // below. The register is signed here and saturates only after the multiplication, which
    // leaves 16 bits, and bit 0 of the modulator does not count. Matches silicon captures of a
    // noise modulated voice at every pitch tried, 0000h to FFFFh (nugget tests/spu/pitch-mod).
    static constexpr int modulatedPitch(uint16_t pitch, int modulator) {
        const int factor = (modulator + 0x8000) & ~1;
        return clampPitch(((static_cast<int16_t>(pitch) * factor) >> 15) & 0xffff);
    }

    // Pitch stepping. The counter is 16.16 fixed point, so kUnity == one whole
    // source sample consumed; the voice pulls a new decoded sample for as long as
    // it owes one, emits at the current fractional position, then advances.
    static constexpr int32_t kUnity = 0x10000;
    bool owesSample() const { return m_spos >= kUnity; }
    void tookSample() { m_spos -= kUnity; }
    void advance() {
        m_spos += m_sinc;
        m_advanced[1] = m_advanced[0];
        m_advanced[0] = m_sinc;
    }
    // The last `count` calls of advance(), one or two, should have been by these, the last one first. Only
    // before the next sample is taken. Returns how much more that is. The position can end up before samples already
    // taken, which getVal() still has.
    int32_t advanceAgain(const int32_t *steps, int count) {
        int32_t more = 0;
        for (int i = 0; i < count && m_advanced[i] != kNotAdvanced; i++) {
            more += steps[i] - m_advanced[i];
            m_advanced[i] = steps[i];
        }
        m_spos += more;
        return more;
    }
    // How many samples more, or fewer, the last output would have taken if its step had been the one
    // advanceAgain() has put there. What the voice reads next goes by that.
    int32_t takenShort() const { return m_advanced[0] == kNotAdvanced ? 0 : (m_spos - m_advanced[0]) >> 16; }
    // After loadFrom(), for a voice that has advanced `count` times since its key-on, or twice and more. An
    // older state has neither the steps nor the samples before the window.
    void loadedAdvanced(int count, int interpolationType);
    // How many samples from the next one on it takes until `count` of the voice's have been used, at this
    // pitch step. The one that uses the last of them does not count.
    uint64_t samplesToUse(int64_t count, int32_t step) const {
        const int64_t missing = count * kUnity - m_spos;
        if (missing <= 0) return 0;
        return step > 0 ? uint64_t((missing + step - 1) / step) : UINT64_MAX;
    }
    void setStep(int32_t step) { m_sinc = step; }
    int32_t step() const { return m_sinc; }
    // The last one it took, for a pitch that was written since.
    int32_t lastStep() const { return m_advanced[0] == kNotAdvanced ? m_sinc : m_advanced[0]; }
    int32_t position() const { return m_spos; }

    // A psx-pitch change happened: in simple-interpolation mode, flag that the
    // step must be recomputed on the next pass.
    void onFrequencyChanged(int interpolationType) {
        if (interpolationType == 1) m_state[4] = 1;
    }

    // Store one freshly decoded sample `fa` into the interpolation window so a
    // later getVal() can weight it.
    void storeVal(int fa, int interpolationType);

    // Another value for one that is stored, `back` samples before the last one. For the interpolations with four
    // samples: the others take none in the sample they are read in.
    void storeAgain(int back, int fa);

    // Produce one resampled output sample at the current fractional pitch
    // position (gauss/cubic) / pitch increment (linear).
    int getVal(int interpolationType);

    // What it was, or would have been, `count` calls of advance() ago, one or two.
    int valueBefore(int count, int interpolationType);

    // The slots of the buffer that older states do not have: the last two steps and the samples taken.
    static constexpr int kSteppedSlot = 41;
    static constexpr int kHistorySlot = 43;
    static constexpr unsigned kSavedHistory = 8;

    // Savestate mirrors: the slots ride in SB[28..32] on the wire, where they
    // used to live, so old states keep loading.
    void saveTo(Protobuf::Int32 *sb, Protobuf::Int32 &spos, Protobuf::Int32 &sinc) const {
        for (int i = 0; i < kStateSlots; i++) sb[28 + i].value = m_state[i];
        for (int i = 0; i < 2; i++) sb[kSteppedSlot + i].value = m_advanced[i] + 1;
        for (unsigned i = 0; i < kSavedHistory; i++)
            sb[kHistorySlot + i].value = m_history[(m_historyAt + ~i) % kHistory];
        spos.value = m_spos;
        sinc.value = m_sinc;
    }
    void loadFrom(const Protobuf::Int32 *sb, const Protobuf::Int32 &spos, const Protobuf::Int32 &sinc) {
        for (int i = 0; i < kStateSlots; i++) m_state[i] = sb[28 + i].value;
        // Ahead by the two steps that advanceAgain() can put in the place of others, at most. A key-on adds steps
        // that take nothing, 5 at most, and shift() goes back by up to 8 samples.
        m_spos = std::clamp<int32_t>(spos.value, -(kMaxPitch << 5) - 8 * kUnity, kUnity + 6 * (kMaxPitch << 4));
        m_sinc = std::clamp<int32_t>(sinc.value, 0, kMaxPitch << 4);
        // Older states have neither, see loadedAdvanced().
        for (int i = 0; i < 2; i++)
            m_advanced[i] = std::clamp<int32_t>(sb[kSteppedSlot + i].value - 1, kNotAdvanced, kMaxPitch << 4);
        for (unsigned i = 0; i < kSavedHistory; i++)
            m_history[(m_historyAt + ~i) % kHistory] = sb[kHistorySlot + i].value;
    }
    // Post-load fixup. A state does not record which interpolation mode wrote it.
    // Under gauss/cubic, m_state[0] is the ring write index, saved with the window
    // it addresses, and must survive the load; the taps mask it (& 3), so any
    // value is in bounds. Under the linear modes it is a per-output delta, and a
    // ring index from another mode would ramp the output, so it is cleared.
    void resetAfterLoad(int interpolationType) {
        if (interpolationType < 2) m_state[0] = 0;
    }

  private:
    int16_t &gaussWindow(int index);
    void interpolateUp();
    void interpolateDown();

    static constexpr int kStateSlots = 5;
    int32_t m_state[kStateSlots] = {};
    int32_t m_spos = 0;  // fractional pitch position, 16.16
    int32_t m_sinc = 0;  // pitch step per output sample, 16.16
    static constexpr int32_t kNotAdvanced = -1;
    // The steps of the last two advance() since the key-on, the last one first.
    int32_t m_advanced[2] = {kNotAdvanced, kNotAdvanced};
    // The last samples taken, for a position that went back. That is by two steps of less than 4 at most,
    // one of which has not been taken yet. shift() goes back further, for a voice that nobody hears.
    static constexpr unsigned kHistory = 16;
    int16_t m_history[kHistory] = {};
    unsigned m_historyAt = 0;
};

}  // namespace SPU

}  // namespace PCSX
