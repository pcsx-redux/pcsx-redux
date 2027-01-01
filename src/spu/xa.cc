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

#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "spu/externals.h"
#include "spu/interface.h"

void PCSX::SPU::impl::FeedXA(xa_decode_t *xap) {
    if (!spuIsOpen) return;

    // Store the info for save states.
    xapGlobal = xap;

    const uint64_t cycle = PCSX::g_emulator->m_cpu->m_regs.cycle;
    // The mixer takes these frames out of the queue. When it is so late that they may not fit, wait for
    // it, or frames that weren't played yet would go. 18.9 kHz makes the most of them, 7 for 3 samples.
    const auto full = [this, xap]() {
        std::lock_guard<std::mutex> lock(cbMtx);
        return m_cdQueue.pushed - m_cdQueue.popped + xap->nsamples * 7 / 3 + 1 > CdAudioQueue::kSize;
    };
    if (full()) catchUp(cycle);

    // The lock is needed for the capture buffers, the CD input queue and mixIrqAddress, all
    // shared with the mixer thread. Taken unconditionally: gating it on an unlocked read of
    // mixIrqAddress is itself a race, and could pair a skipped lock with a later unlock.
    std::lock_guard<std::mutex> cbLock(cbMtx);
    cdFeedCycle = cycle;
    // One frame per sample, from where the stream stands when the CD delivers the sector.
    uint64_t stamp = m_cdQueue.start(sampleAfter(cycle));
    // After a gap, or going between CD-DA and XA, the filters hold nothing of what played before.
    const bool cdda = xap->freq == 44100;
    if (cdda != m_cdIsCDDA || m_cdQueue.startedAfterGap) xaResampler.silence();
    m_cdIsCDDA = cdda;

    auto output = [&](int16_t l, int16_t r) {
        if (mixIrqAddress) {
            captureBuffer.CDCapLeft[captureBuffer.endIndex] = (uint16_t)l;
            captureBuffer.CDCapRight[captureBuffer.endIndex] = (uint16_t)r;
            captureBuffer.endIndex = (captureBuffer.endIndex + 1) % CaptureBuffer::CB_SIZE;
            if (captureBuffer.endIndex == captureBuffer.startIndex) {
                g_system->log(LogClass::SPU, "Capture buffer is overflowing. Increase CB_SIZE.\n");
            }
        }
        m_cdQueue.push(l, r, stamp++);
    };

    if (cdda) {
        for (int i = 0; i < xap->nsamples; i++) {
            xaResampler.pushCDDA(xap->pcm[i * 2], xap->pcm[i * 2 + 1], xaAtv, output);
        }
        return;
    }

    for (int i = 0; i < xap->nsamples; i++) {
        // Mono XA plays on both sides.
        const int16_t l = xap->stereo ? xap->pcm[i * 2] : xap->pcm[i];
        const int16_t r = xap->stereo ? xap->pcm[i * 2 + 1] : l;
        xaResampler.push(l, r, xap->freq == 18900, xap->emphasis, xaAtv, output);
    }
}
