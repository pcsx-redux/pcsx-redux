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

#include "spu/reverb.h"

#include <string.h>

#include <algorithm>
#include <cstdint>
#include <iterator>

////////////////////////////////////////////////////////////////////////

////////////////////////////////////////////////////////////////////////

// Helper for Neill's reverb: re-initializes the reverb mixing buffer.
void PCSX::SPU::ReverbUnit::init(int nssize) { memset(mixStart, 0, nssize * 2 * 4); }

////////////////////////////////////////////////////////////////////////

// Resolve a work-area offset to a sample index. Offsets arrive in 8 byte units,
// hence the * 4. The hardware wraps once, at the top of sound RAM, and never checks
// the result against the bottom of the work area: an offset larger than the area, or
// a negative one, lands below it. Measured on SCPH-1001, 5501, 7001 and 9002.
int PCSX::SPU::ReverbUnit::wrapOffset(int offset, int extraSample) const {
    constexpr int kRamSamples = 0x40000;
    int index = rvb.CurrAddr + ((offset * 4 + extraSample) & (kRamSamples - 1));
    if (index >= kRamSamples) index = (index - kRamSamples + rvb.StartAddr) & (kRamSamples - 1);
    if (index == irqIndex) irqHit = true;
    return index;
}

int PCSX::SPU::ReverbUnit::getBuffer(int offset, uint16_t* spuMem) const {
    return reinterpret_cast<int16_t*>(spuMem)[wrapOffset(offset, 0)];
}

template <int ExtraSample>
void PCSX::SPU::ReverbUnit::setBuffer(int offset, int value, uint16_t* spuMem) {
    reinterpret_cast<int16_t*>(spuMem)[wrapOffset(offset, ExtraSample)] =
        static_cast<int16_t>(std::clamp(value, -32768, 32767));
}

////////////////////////////////////////////////////////////////////////

namespace {
// psx-spx "Reverb Buffer Resampling": input to and output from the reverb unit are
// resampled with this 39-tap FIR.
//
// Down, all 39 taps count, and they add up to 7FFEh. Up, every other input is a zero: one
// phase is the centre tap alone, which passes the sample, and the other is the even taps,
// which add up to 3FFEh.
constexpr int kFir[39] = {
    -0x0001, 0x0000, 0x0002, 0x0000,  -0x000A, 0x0000, 0x0023, 0x0000, -0x0067, 0x0000,  0x010A, 0x0000, -0x0268,
    0x0000,  0x0534, 0x0000, -0x0B90, 0x0000,  0x2806, 0x4000, 0x2806, 0x0000,  -0x0B90, 0x0000, 0x0534, 0x0000,
    -0x0268, 0x0000, 0x010A, 0x0000,  -0x0067, 0x0000, 0x0023, 0x0000, -0x000A, 0x0000,  0x0002, 0x0000, -0x0001,
};
// The histories it runs over are per-unit state (ReverbUnit::m_h44L and friends).

// The arithmetic is the hardware's, bit for bit: every product keeps one bit below the result,
// they are added up in full width, and the sum is halved and clamped once at the end of each
// stage. Measured by reading back a work area filled with noise (nugget tests/spu/reverb-core),
// SCPH-1001, 5501 and 7001.
inline int product(int a, int b) { return (a * b) >> 14; }
inline int finish(int sum) { return std::clamp(sum >> 1, -32768, 32767); }
// The all-pass coefficients also count negated, and -(-8000h) does not fit.
inline int negated(int coefficient) { return std::min(-coefficient, 32767); }
inline int firDecimate(const int* h) {
    int sum = 0;
    for (int i = 0; i < 39; i++) sum += product(kFir[i], h[i]);
    return finish(sum);
}
inline int firInterp(const int* h) {
    int sum = 0;
    for (int i = 0; i < 39; i += 2) sum += (kFir[i] * h[i / 2]) >> 13;
    return finish(sum);
}
// The one pole filter in front of each reflection. -8000h, which would be 2 for the old value,
// gives -2 instead, and nothing when the old value is -8000h too.
inline int reflect(int input, int previous, int alpha) {
    const int feedback = alpha != -0x8000      ? product(previous, (0x8000 - alpha) & ~1)
                         : previous == -0x8000 ? 0
                                               : -4 * previous;
    return finish(product(input, alpha) + feedback);
}
}  // namespace

void PCSX::SPU::ReverbUnit::resetFilterState() {
    static_assert(std::size(kFir) == kFirTaps);
    std::fill(std::begin(m_h44L), std::end(m_h44L), 0);
    std::fill(std::begin(m_h44R), std::end(m_h44R), 0);
    std::fill(std::begin(m_h22L), std::end(m_h22L), 0);
    std::fill(std::begin(m_h22R), std::end(m_h22R), 0);
    m_altLeftTick = false;
}

void PCSX::SPU::ReverbUnit::firPushIn(int l, int r) {
    for (int i = kFirTaps - 1; i > 0; i--) {
        m_h44L[i] = m_h44L[i - 1];
        m_h44R[i] = m_h44R[i - 1];
    }
    m_h44L[0] = l;
    m_h44R[0] = r;
}

// The FIR histories are reverb-unit state too; a reset that left them would replay the previous tail through h22[9].
void PCSX::SPU::ReverbUnit::reset() {
    memset((void*)&rvb, 0, sizeof(REVERBInfo));
    resetFilterState();
}

int PCSX::SPU::ReverbUnit::mixLeft(int ns, uint64_t position, uint16_t* spuMem, bool writeEnabled) {
    // This function is called at 44.1 kHz.
    // psx-spx: the unit spends "one 44100h cycle on left calculations, and the next on
    // right". A complete 22.05kHz iteration is therefore two 44.1kHz cycles, each half
    // running the same formula against that channel's half of the register set, and the
    // work address advancing only once both have run.
    // The unit keeps reading the work area and producing output even when the
    // master enable bit is clear. That bit only gates writes into the buffer.
    // Games that stream audio into the work area depend on this.
    firPushIn(finish(mixStart[ns << 1]), finish(mixStart[(ns << 1) + 1]));
    // Consoles take a voice keyed on into the left side on the same one of its samples every time:
    // the turns and the key-on service run off one clock (nugget tests/spu/reverb-core).
    m_altLeftTick = (position & 1) == 0;
    const int in = firDecimate(m_altLeftTick ? m_h44L : m_h44R);
    const int sSame = m_altLeftTick ? rvb.IIR_SRC_A0 : rvb.IIR_SRC_A1;
    const int dSame = m_altLeftTick ? rvb.IIR_DEST_A0 : rvb.IIR_DEST_A1;
    const int sDiff = m_altLeftTick ? rvb.IIR_SRC_B0 : rvb.IIR_SRC_B1;
    const int dDiff = m_altLeftTick ? rvb.IIR_DEST_B0 : rvb.IIR_DEST_B1;
    const int inCoef = m_altLeftTick ? rvb.IN_COEF_L : rvb.IN_COEF_R;
    const int c1 = m_altLeftTick ? rvb.ACC_SRC_A0 : rvb.ACC_SRC_A1;
    const int c2 = m_altLeftTick ? rvb.ACC_SRC_B0 : rvb.ACC_SRC_B1;
    const int c3 = m_altLeftTick ? rvb.ACC_SRC_C0 : rvb.ACC_SRC_C1;
    const int c4 = m_altLeftTick ? rvb.ACC_SRC_D0 : rvb.ACC_SRC_D1;
    const int mA = m_altLeftTick ? rvb.MIX_DEST_A0 : rvb.MIX_DEST_A1;
    const int mB = m_altLeftTick ? rvb.MIX_DEST_B0 : rvb.MIX_DEST_B1;
    auto at = [&](int off, int extra) { return (int)reinterpret_cast<int16_t*>(spuMem)[wrapOffset(off, extra)]; };
    const int inSame = finish(product(in, inCoef) + product(getBuffer(sSame, spuMem), rvb.IIR_COEF));
    const int inDiff = finish(product(in, inCoef) + product(getBuffer(sDiff, spuMem), rvb.IIR_COEF));
    // psx-spx stores the IIR result at [mLSAME] and reads the previous value back
    // from [mLSAME-2], i.e. the destination cell itself one 16-bit sample earlier -
    // hence the -1 extraSample on the read and none on the store.
    if (!writeEnabled) {
        touch(dSame, -1);
        touch(dSame, 0);
        touch(dDiff, -1);
        touch(dDiff, 0);
    } else {
        setBuffer<0>(dSame, reflect(inSame, at(dSame, -1), rvb.IIR_ALPHA), spuMem);
    }
    // The order of reads and writes counts where two addresses are the same: the first comb tap is read before the
    // second reflection is written, and the tap of the second all-pass before the first one is written
    // (SCPH-5501 and 7001).
    const int comb1 = getBuffer(c1, spuMem);
    if (writeEnabled) setBuffer<0>(dDiff, reflect(inDiff, at(dDiff, -1), rvb.IIR_ALPHA), spuMem);
    // psx-spx "SPU Reverb Formula", the four comb taps, then APF1 and APF2. What an all-pass
    // stage hands on is never clamped by itself: it is a part of the next stage's sum.
    const int comb = product(comb1, rvb.ACC_COEF_A) + product(getBuffer(c2, spuMem), rvb.ACC_COEF_B) +
                     product(getBuffer(c3, spuMem), rvb.ACC_COEF_C) + product(getBuffer(c4, spuMem), rvb.ACC_COEF_D);
    const int tapA = getBuffer(mA - rvb.FB_SRC_A, spuMem);
    const int tapB = getBuffer(mB - rvb.FB_SRC_B, spuMem);
    int out = finish(comb + product(tapA, negated(rvb.FB_ALPHA)));
    if (writeEnabled) {
        setBuffer<0>(mA, out, spuMem);
    } else {
        touch(mA, 0);
    }
    out = finish(product(out, rvb.FB_ALPHA) + 2 * tapA + product(tapB, negated(rvb.FB_X)));
    if (writeEnabled) {
        setBuffer<0>(mB, out, spuMem);
    } else {
        touch(mB, 0);
    }
    out = finish(product(out, rvb.FB_X) + 2 * tapB);
    int* const history = m_altLeftTick ? m_h22L : m_h22R;
    for (int i = kFirOutTaps - 1; i > 0; i--) history[i] = history[i - 1];
    history[0] = out;
    if (!m_altLeftTick) {
        // Address advances once per COMPLETE 22.05kHz iteration, after both halves.
        nextAddress();
    }
    // Emit the even (interpolating) polyphase on this channel's own compute cycle
    // and the centre-tap passthrough on the other one, which puts the wet output one
    // phase earlier than pairing them the obvious way round. h22[9] and not h22[10]:
    // on the off cycle h22[10] is 21 ticks old, so the parity swap on its own would
    // jitter the group delay between 19 and 21. The output volume comes after the filter.
    // registers.cc assigns it from a uint16_t with no cast, unlike the coefficients.
    return product(m_altLeftTick ? firInterp(m_h22L) : m_h22L[9], static_cast<int16_t>(rvb.VolLeft));
}

////////////////////////////////////////////////////////////////////////

// The addresses are those of mixLeft(), left and right. Each comes by the index once per lap of CurrAddr
// that it can reach it, from above or from below the top of RAM.
uint64_t PCSX::SPU::ReverbUnit::samplesUntil(int index, uint64_t position) const {
    constexpr int kRamSamples = 0x40000;
    constexpr int kMask = kRamSamples - 1;
    const struct {
        int offset, extraSample;
    } taps[] = {
        {rvb.IIR_SRC_A0, 0},   {rvb.IIR_SRC_A1, 0},   {rvb.IIR_SRC_B0, 0},   {rvb.IIR_SRC_B1, 0},
        {rvb.IIR_DEST_A0, 0},  {rvb.IIR_DEST_A1, 0},  {rvb.IIR_DEST_B0, 0},  {rvb.IIR_DEST_B1, 0},
        {rvb.IIR_DEST_A0, -1}, {rvb.IIR_DEST_A1, -1}, {rvb.IIR_DEST_B0, -1}, {rvb.IIR_DEST_B1, -1},
        {rvb.ACC_SRC_A0, 0},   {rvb.ACC_SRC_A1, 0},   {rvb.ACC_SRC_B0, 0},   {rvb.ACC_SRC_B1, 0},
        {rvb.ACC_SRC_C0, 0},   {rvb.ACC_SRC_C1, 0},   {rvb.ACC_SRC_D0, 0},   {rvb.ACC_SRC_D1, 0},
        {rvb.MIX_DEST_A0, 0},  {rvb.MIX_DEST_A1, 0},  {rvb.MIX_DEST_B0, 0},  {rvb.MIX_DEST_B1, 0},
        {rvb.MIX_DEST_A0 - rvb.FB_SRC_A, 0},          {rvb.MIX_DEST_A1 - rvb.FB_SRC_A, 0},
        {rvb.MIX_DEST_B0 - rvb.FB_SRC_B, 0},          {rvb.MIX_DEST_B1 - rvb.FB_SRC_B, 0},
    };
    uint64_t least = UINT64_MAX;
    const auto reaches = [&](int address) {
        int steps = address - rvb.CurrAddr;
        if (steps < 0) {
            if (address < rvb.StartAddr) return;
            steps += kRamSamples - rvb.StartAddr;
        }
        least = std::min<uint64_t>(least, steps);
    };
    for (const auto& tap : taps) {
        const int offset = (tap.offset * 4 + tap.extraSample) & kMask;
        if (index >= offset) reaches(index - offset);
        const int wrapped = (index - rvb.StartAddr - offset) & kMask;
        if (wrapped + offset >= kRamSamples) reaches(wrapped);
    }
    if (least == UINT64_MAX) return least;
    // Two samples make a step, and the first of this one may be gone.
    const uint64_t gone = position & 1;
    return least ? least * 2 - gone : 0;
}

bool PCSX::SPU::ReverbUnit::writesInArea() const {
    constexpr int kRamSamples = 0x40000;
    const int heads[] = {rvb.IIR_DEST_A0, rvb.IIR_DEST_A1, rvb.IIR_DEST_B0, rvb.IIR_DEST_B1,
                         rvb.MIX_DEST_A0, rvb.MIX_DEST_A1, rvb.MIX_DEST_B0, rvb.MIX_DEST_B1};
    return std::all_of(std::begin(heads), std::end(heads), [this](int offset) {
        return ((offset * 4) & (kRamSamples - 1)) < kRamSamples - rvb.StartAddr;
    });
}

////////////////////////////////////////////////////////////////////////

int PCSX::SPU::ReverbUnit::mixRight() {
    // The mirror of the left output stage: mixLeft has already run for this 44.1kHz
    // cycle and left m_altLeftTick set, so the right channel takes the interpolating
    // polyphase on its own compute cycle and the passthrough on the other one.
    return product(m_altLeftTick ? m_h22R[9] : firInterp(m_h22R), static_cast<int16_t>(rvb.VolRight));
}

////////////////////////////////////////////////////////////////////////

/*
-----------------------------------------------------------------------------
PSX reverb hardware notes
by Neill Corlett
-----------------------------------------------------------------------------

Yadda yadda disclaimer yadda probably not perfect yadda well it's okay anyway
yadda yadda.

-----------------------------------------------------------------------------

Basics
------

- The reverb buffer is 22khz 16-bit mono PCM.
- It starts at the reverb address given by 1DA2, extends to
  the end of sound RAM, and wraps back to the 1DA2 address.

Setting the address at 1DA2 resets the current reverb work address.

This work address ALWAYS increments every 1/22050 sec., regardless of
whether reverb is enabled (bit 7 of 1DAA set).

And the contents of the reverb buffer ALWAYS play, scaled by the
"reverberation depth left/right" volumes (1D84/1D86).
(which, by the way, appear to be scaled so 3FFF=approx. 1.0, 4000=-1.0)

-----------------------------------------------------------------------------

Register names
--------------

These are probably not their real names.
These are probably not even correct names.
We will use them anyway, because we can.

1DC0: FB_SRC_A       (offset)
1DC2: FB_SRC_B       (offset)
1DC4: IIR_ALPHA      (coef.)
1DC6: ACC_COEF_A     (coef.)
1DC8: ACC_COEF_B     (coef.)
1DCA: ACC_COEF_C     (coef.)
1DCC: ACC_COEF_D     (coef.)
1DCE: IIR_COEF       (coef.)
1DD0: FB_ALPHA       (coef.)
1DD2: FB_X           (coef.)
1DD4: IIR_DEST_A0    (offset)
1DD6: IIR_DEST_A1    (offset)
1DD8: ACC_SRC_A0     (offset)
1DDA: ACC_SRC_A1     (offset)
1DDC: ACC_SRC_B0     (offset)
1DDE: ACC_SRC_B1     (offset)
1DE0: IIR_SRC_A0     (offset)
1DE2: IIR_SRC_A1     (offset)
1DE4: IIR_DEST_B0    (offset)
1DE6: IIR_DEST_B1    (offset)
1DE8: ACC_SRC_C0     (offset)
1DEA: ACC_SRC_C1     (offset)
1DEC: ACC_SRC_D0     (offset)
1DEE: ACC_SRC_D1     (offset)
1DF0: IIR_SRC_B1     (offset)
1DF2: IIR_SRC_B0     (offset)
1DF4: MIX_DEST_A0    (offset)
1DF6: MIX_DEST_A1    (offset)
1DF8: MIX_DEST_B0    (offset)
1DFA: MIX_DEST_B1    (offset)
1DFC: IN_COEF_L      (coef.)
1DFE: IN_COEF_R      (coef.)

The coefficients are signed fractional values.
-32768 would be -1.0
 32768 would be  1.0 (if it were possible... the highest is of course 32767)

The offsets are (byte/8) offsets into the reverb buffer.
i.e. you multiply them by 8, you get byte offsets.
You can also think of them as (samples/4) offsets.
They appear to be signed.  They can be negative.
None of the documented presets make them negative, though.

Yes, 1DF0 and 1DF2 appear to be backwards.  Not a typo.
*/
