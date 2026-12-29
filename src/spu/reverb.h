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
#include <span>

#include "spu/types.h"
#include "support/protobuf.h"

namespace PCSX {

namespace SPU {

// The SPU's single global reverb unit. Holds the register-mapped reverb work
// state (REVERBInfo) and the reverb mixing buffer pointers. The unit was
// extracted from the Pete/Neill implementation in the SPU impl, but the DSP is
// no longer that code: it implements the reverb formula psx-spx documents. Sound
// RAM and NSSIZE are passed in as parameters so the unit owns only reverb state.
//
// Like the noise generator this is a single per-SPU instance and lives in the
// impl rather than in SPUCHAN. The `rvb`, `sRVB*` and `iReverb*` members keep
// their original names.
class ReverbUnit {
  public:
    // Reverb work state, see write().
    REVERBInfo rvb;

    // Reverb mixing buffer (allocated/freed by the impl, which stores the pointer
    // here). One interleaved stereo pair per sample of the batch.
    int *mixStart = 0;

    // Zero the reverb work state (was memset(&rvb, 0, sizeof(REVERBInfo))).
    void reset();

    // Re-init the mixing buffer each block (was impl::InitREVERB).
    void init(int nssize);
    // Add to the input of sample `ns` of the batch, in half units like the mixer's sum.
    void send(int ns, int left, int right) {
        mixStart[ns << 1] += left;
        mixStart[(ns << 1) + 1] += right;
    }
    // A register of the unit, SPUCNT for its bit 7, or an output volume.
    void write(uint32_t reg, uint16_t value);
    // The same registers as they are now, of SPUCNT only that bit.
    uint16_t value(uint32_t reg) const;
    struct Write {
        int cycle;
        uint32_t reg;
        uint16_t value;
    };
    // The unit takes nothing before this cycle of a sample, and goes to the next address at the other one.
    static constexpr int kFirstCycle = 612;
    static constexpr int kStepCycle = 764;
    // Produce the left/right wet-out sample, in half units. `position` counts samples like key-on does. `writes` are
    // those that come from kFirstCycle on in this sample, in order.
    int mixLeft(int ns, uint64_t position, uint16_t *spuMem, std::span<const Write> writes);
    int mixRight();
    void nextAddress() {
        rvb.CurrAddr++;
        if (rvb.CurrAddr > 0x3ffff) rvb.CurrAddr = rvb.StartAddr;
    }

    // SPU IRQ9 from the work area. The caller sets irqIndex to the halfword index of
    // the IRQ address (-1 for none) before mixLeft; every work-area access compares
    // against it and sets irqHit. On hardware all 28 accesses of a 22.05kHz step
    // match, reads and writes alike, and the write slots match even when the master
    // enable bit stops the writes (nugget tests/spu/revirq).
    int irqIndex = -1;
    // How many samples from `position` on cannot set irqHit for this index, as the registers are now.
    uint64_t samplesUntil(int index, uint64_t position) const;
    // Whether what it writes stays in the work area. An offset larger than that lands below it.
    bool writesInArea() const;
    mutable bool irqHit = false;

    // Savestate bridge (freeze.cc only): mirror the resampling filter state to/from the
    // SPU-level savestate fields. A state saved without them carries zeroes, which is a
    // reset filter.
    template <typename InL, typename InR, typename OutL, typename OutR>
    void saveTo(InL &inL, InR &inR, OutL &outL, OutR &outR) const {
        saveHistory(m_h44L, inL);
        saveHistory(m_h44R, inR);
        saveHistory(m_h22L, outL);
        saveHistory(m_h22R, outR);
    }
    template <typename InL, typename InR, typename OutL, typename OutR>
    void loadFrom(const InL &inL, const InR &inR, const OutL &outL, const OutR &outR) {
        loadHistory(m_h44L, inL);
        loadHistory(m_h44R, inR);
        loadHistory(m_h22L, outL);
        loadHistory(m_h22R, outR);
    }

  private:
    static constexpr int kFirTaps = 39;
    static constexpr int kFirOutTaps = (kFirTaps + 1) / 2;

    template <int N, typename Field>
    static void saveHistory(const int (&history)[N], Field &field) {
        for (int i = 0; i < N; i++) field.value[i].value = history[i];
        field.count = N;
    }
    template <int N, typename Field>
    static void loadHistory(int (&history)[N], const Field &field) {
        // Older states kept the input before its clamp.
        for (int i = 0; i < N; i++) history[i] = std::clamp<int>(field.value[i].value, -0x8000, 0x7fff);
    }

    // The input/output resampling FIR (psx-spx "Reverb Buffer Resampling").
    // m_h44[k] = the 44.1kHz reverb input k samples ago; m_h22[k] = the 22.05kHz output k ticks
    // ago, before the output volume.
    int m_h44L[kFirTaps] = {};
    int m_h44R[kFirTaps] = {};
    int m_h22L[kFirOutTaps] = {};
    int m_h22R[kFirOutTaps] = {};
    bool m_writes = false;       // SPUCNT bit 7, whether it writes to sound RAM
    bool m_altLeftTick = false;  // which half of the 22.05kHz iteration this 44.1kHz cycle runs

    void resetFilterState();
    void firPushIn(int l, int r);

    // The reverb work area is a circular window in sound RAM. Offsets are counted
    // in 32-bit units from CurrAddr, wrap at the top of RAM back to StartAddr, and
    // are the one piece of arithmetic every work-area access shares. ExtraSample is
    // the half-sample stagger the IIR destinations write at; it is a template
    // parameter because it is always 0 since the reverb moved to the psx-spx IIR offsets and it selects the whole
    // access.
    int wrapOffset(int offset, int extraSample) const;
    // A write slot that writes nothing because the master enable is clear still
    // addresses the work area, so it can still match the IRQ address.
    void touch(int offset, int extraSample) const { wrapOffset(offset, extraSample); }
    int getBuffer(int offset, uint16_t *spuMem) const;
    template <int ExtraSample>
    void setBuffer(int offset, int value, uint16_t *spuMem);
};

}  // namespace SPU

}  // namespace PCSX
