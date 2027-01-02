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

#include <algorithm>
#include <cstring>
#include <iterator>
#include <memory>

#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/spulogger.h"
#include "core/sstate.h"
#include "spu/externals.h"
#include "spu/interface.h"
#include "spu/registers.h"

// Set in ECPReadout by every state that has it.
static constexpr uint32_t c_readoutPresent = 1 << 24;
static constexpr uint32_t c_readoutEndsNext = 1 << 25;
// The readout has walked a sample more than the envelope.
static constexpr uint32_t c_readoutAhead = 1 << 26;

// Whether the voice's next fetch goes by its start address still.
bool PCSX::SPU::impl::readsStartAddress(int ch) const {
    const auto &adpcm = s_chan[ch].adpcm;
    return m_envelopeCheckpoint[ch].keyedOn && adpcm.startupDelayActive() &&
           adpcm.keyOnAge() - adpcm.keyOnService() < AdpcmDecoder::kKeyOnStartReads;
}

void PCSX::SPU::impl::save(SaveStates::SPU &spu) {
    settleTransfer(PCSX::g_emulator->m_cpu->m_regs.cycle);
    // Mix up to the CPU's cycle so every queued write is applied: the saved voice state is
    // then the state at that cycle, and the queue itself never needs saving.
    catchUp(PCSX::g_emulator->m_cpu->m_regs.cycle);
    const bool running = m_mixerRunning;
    if (running) RemoveThread();
    // Without a mixer thread the writes that are due are still queued.
    applyDueEvents();
    auto &late = spu.get<SaveStates::SPULateField>();
    saveLateWrites(spu);
    late.get<SaveStates::SPUStopFrom>().value = m_stopFrom + 1;
    late.get<SaveStates::SPUWasOff>().value = m_wasOff;
    late.get<SaveStates::SPUWasOffBefore>().value = m_wasOffBefore;
    late.get<SaveStates::SPUOffCycle>().value = m_offCycle;
    uint32_t loops = 0;
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        if (isLoopWaiting(ch, PCSX::g_emulator->m_cpu->m_regs.cycle)) loops |= 1u << ch;
    }
    late.get<SaveStates::SPULoopsWritten>().value = loops;
    settleKeys(PCSX::g_emulator->m_cpu->m_regs.cycle);
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        // A state has the envelope and the readout of the ENVX walk no more than a sample apart.
        reconstructEnvelope(ch, PCSX::g_emulator->m_cpu->m_regs.cycle);
        // The addresses that the mixer has got, for the walks. Those still to come are late writes.
        auto &cp = m_envelopeCheckpoint[ch];
        if (cp.lateStart.sample > m_mixPos && cp.lateLoop.sample > m_mixPos) continue;
        walkToMixer(ch, PCSX::g_emulator->m_cpu->m_regs.cycle);
        takeLateAddresses(cp, m_mixPos);
    }

    // Capture buffer.
    spu.get<SaveStates::CBCDLeft>().copyFrom(reinterpret_cast<uint8_t *>(captureBuffer.CDCapLeft));
    spu.get<SaveStates::CBCDRight>().copyFrom(reinterpret_cast<uint8_t *>(captureBuffer.CDCapRight));
    spu.get<SaveStates::CBCurrIndex>().value = captureBuffer.currIndex;
    spu.get<SaveStates::CBEndIndex>().value = captureBuffer.endIndex;
    spu.get<SaveStates::CBStartIndex>().value = captureBuffer.startIndex;
    spu.get<SaveStates::CBVoiceIndex>().value = capBufVoiceIndex;

    spu.get<SaveStates::SPURam>().copyFrom(reinterpret_cast<uint8_t *>(spuMem));
    spu.get<SaveStates::SPUPorts>().copyFrom(reinterpret_cast<uint8_t *>(regArea));
    auto &xa = spu.get<SaveStates::XAField>();
    // CD audio is still there when a loaded state is saved again before the next sector. States are used again for
    // rewinding, so this is always written.
    xa.get<SaveStates::XAFrequency>().value = m_cdIsCDDA ? 44100 : 0;
    if (xapGlobal) {
        xa.get<SaveStates::XAFrequency>().value = xapGlobal->freq;
        xa.get<SaveStates::XANBits>().value = xapGlobal->nbits;
        xa.get<SaveStates::XANSamples>().value = xapGlobal->nsamples;
        xa.get<SaveStates::XAStereo>().value = xapGlobal->stereo;
        auto &left = xa.get<SaveStates::XAADPCMLeft>();
        left.get<SaveStates::ADPCMDecodeY0>().value = xapGlobal->left.y0;
        left.get<SaveStates::ADPCMDecodeY1>().value = xapGlobal->left.y1;
        auto &right = xa.get<SaveStates::XAADPCMRight>();
        right.get<SaveStates::ADPCMDecodeY0>().value = xapGlobal->right.y0;
        right.get<SaveStates::ADPCMDecodeY1>().value = xapGlobal->right.y1;
        xa.get<SaveStates::XAPCM>().copyFrom(reinterpret_cast<uint8_t *>(xapGlobal->pcm));
    }
    spu.get<SaveStates::SPUIrq>().value = spuIrq;
    if (irqAddress) spu.get<SaveStates::SPUIrqPtr>().value = uintptr_t(irqAddress - spuRamBase);

    for (unsigned i = 0; i < MAXCHAN; i++) {
        auto &channel = spu.get<SaveStates::Channels>().value[i];
        auto &data = channel.get<SaveStates::Data>();
        data = s_chan[i].data;
        channel.get<SaveStates::ADSRInfo>() = s_chan[i].adsr.legacy();
        channel.get<SaveStates::ADSRInfoEx>() = s_chan[i].adsr.ex();
        // Each per-voice helper owns the conversion between its runtime state and
        // its savestate-mirror fields; we just hand it the fields.
        s_chan[i].adpcm.saveTo(data.get<Chan::s_1>(), data.get<Chan::s_2>(), data.get<Chan::StartPtr>(),
                               data.get<Chan::CurrPtr>(), data.get<Chan::LoopPtr>(), spuRamBase,
                               data.get<Chan::SB>().value.data(), data.get<Chan::SBPos>());
        s_chan[i].volume.saveTo(data.get<Chan::LeftVolume>(), data.get<Chan::RightVolume>(),
                                data.get<Chan::LeftVolRaw>(), data.get<Chan::RightVolRaw>());
        s_chan[i].interp.saveTo(data.get<Chan::SB>().value.data(), data.get<Chan::spos>(), data.get<Chan::sinc>());
        saveUnheard(i, data.get<Chan::SB>().value.data());
    }

    spu.get<SaveStates::SPUAddr>().value = spuAddr;
    spu.get<SaveStates::SPUCtrl>().value = spuCtrl;
    spu.get<SaveStates::SPUStat>().value = spuStat;
    spu.get<SaveStates::SPUEndx>().value = spuEndx;
    spu.get<SaveStates::SPUTransferKind>().value = static_cast<uint32_t>(m_transfer.kind);
    spu.get<SaveStates::SPUTransferStart>().value = m_transfer.start;
    spu.get<SaveStates::SPUTransferCount>().value = m_transfer.count;
    spu.get<SaveStates::SPUTransferBlock>().value = m_transfer.block;
    spu.get<SaveStates::SPUTransferRefill>().value = m_transfer.refill;
    spu.get<SaveStates::SPUTransferEnd>().value = m_transfer.end;
    spu.get<SaveStates::SPUTransferSince>().value = m_transfer.since;
    spu.get<SaveStates::SPUFifoCount>().value = m_fifoCount;
    auto &fifo = spu.get<SaveStates::SPUFifo>();
    fifo.count = Transfer::kFifoSize;
    for (unsigned i = 0; i < Transfer::kFifoSize; i++) fifo.value[i].value = m_fifo[i];
    if ((m_ctrlShadow & ControlFlags::RAMTransferModeMask) == ControlFlags::TransferDMAWrite) {
        // The FIFO takes nothing by hand in this mode: what a DMA write replaced goes there.
        spu.get<SaveStates::SPUFifoCount>().value = m_replacedCount;
        for (unsigned i = 0; i < Transfer::kFifoSize; i++) fifo.value[i].value = m_replaced[i];
    }
    spu.get<SaveStates::SPUCtrlBefore>().value = m_ctrlBefore;
    spu.get<SaveStates::SPUCtrlCycle>().value = m_ctrlCycle;
    const bool owed = m_transferIrqCycle && PCSX::g_emulator->m_cpu->m_regs.cycle >= m_transferMatchCycle;
    spu.get<SaveStates::SPUTransferIrqCycle>().value = owed ? m_transferIrqCycle : 0;
    spu.get<SaveStates::SPUDMAWaiting>().value = m_dmaWaiting;
    spu.get<SaveStates::SPUMainVolWritten>().value = mixVolumeWrittenMask();
    spu.get<SaveStates::SPUMainLevelL>().value = m_mainVolume.leftLevel();
    spu.get<SaveStates::SPUMainLevelR>().value = m_mainVolume.rightLevel();

    m_noise.saveTo(spu.get<SaveStates::SPUNoiseClock>(), spu.get<SaveStates::SPUNoiseCount>(),
                   spu.get<SaveStates::SPUNoiseVal>(), spu.get<SaveStates::SPUNoisePosition>());

    saveEnvelopeCheckpoints(spu);
    const Keys keys = m_keysPending ? m_keys : m_keySlot.pending ? m_keySlot.keys : Keys{};
    spu.get<SaveStates::SPUKeysOn>().value = keys.on[0] | uint32_t(keys.on[1] & 0xff) << 16;
    spu.get<SaveStates::SPUKeysOff>().value = keys.off[0] | uint32_t(keys.off[1] & 0xff) << 16;
    spu.get<SaveStates::SPUKeysCycle>().value = m_keySlot.cycle;

    m_reverb.saveTo(spu.get<SaveStates::SPUReverbFirInL>(), spu.get<SaveStates::SPUReverbFirInR>(),
                    spu.get<SaveStates::SPUReverbFirOutL>(), spu.get<SaveStates::SPUReverbFirOutR>());
    spu.get<SaveStates::SPUReverbCurrAddr>().value = m_reverb.rvb.CurrAddr;

    const auto &xaState = xaResampler.state;
    static_assert(XAResampler::kInputs == 32 && XAResampler::kSteps == 64);
    auto put = [](auto &field, const auto &from) {
        field.count = std::size(from);
        for (unsigned i = 0; i < std::size(from); i++) field.value[i].value = from[i];
    };
    put(spu.get<SaveStates::SPUXARingL>(), xaState.left.inputs);
    put(spu.get<SaveStates::SPUXARingR>(), xaState.right.inputs);
    put(spu.get<SaveStates::SPUXAStepsL>(), xaState.left.steps);
    put(spu.get<SaveStates::SPUXAStepsR>(), xaState.right.steps);
    const int16_t emphasis[4] = {xaState.left.emphasisIn, xaState.left.emphasisOut, xaState.right.emphasisIn,
                                 xaState.right.emphasisOut};
    put(spu.get<SaveStates::SPUXAEmphasis>(), emphasis);
    spu.get<SaveStates::SPUXARingPos>().value = xaState.inputPos;
    spu.get<SaveStates::SPUXAStepPos>().value = xaState.stepPos;
    spu.get<SaveStates::SPUXAPhase>().value = xaState.phase;
    spu.get<SaveStates::SPUXAStepsTaken>().value = xaState.stepsTaken;
    spu.get<SaveStates::SPUCDFeedCycle>().value = cdFeedCycle;

    if (running) SetupThread();
}

// What the mixer goes by now, in a register that a load writes again as the CPU sees it.
uint16_t PCSX::SPU::impl::valueBefore(const LateWrite &write) const {
    if (write.voices == LateWrite::ToReverb) return m_reverb.value(write.reg);
    switch (write.reg) {
        case H_SPUmvolL:
            return m_mainVolume.appliedLeft();
        case H_SPUmvolR:
            return m_mainVolume.appliedRight();
        case H_CDLeft:
            return m_cdVolumeLeft;
        case H_CDRight:
            return m_cdVolumeRight;
        case H_SPUctrl: {
            const bool unmuted = write.voices & LateWrite::Send      ? m_sends
                                 : write.voices & LateWrite::MixLeft ? m_mixesLeft
                                                                     : m_mixesRight;
            return unmuted ? ControlFlags::Mute : 0;
        }
    }
    return m_reverb.value(write.reg);
}

void PCSX::SPU::impl::saveLateWrites(SaveStates::SPU &spu) const {
    auto &field = spu.get<SaveStates::SPULateField>().get<SaveStates::SPULateWrites>();
    field.reset();
    for (const auto &write : m_late) {
        auto &out = field.value.emplace_back();
        out.get<SaveStates::SPULateSample>().value = write.sample;
        out.get<SaveStates::SPULateReg>().value = write.reg;
        out.get<SaveStates::SPULateValue>().value = write.value;
        out.get<SaveStates::SPULateBefore>().value = valueBefore(write);
        out.get<SaveStates::SPULateVoices>().value = write.voices;
        out.get<SaveStates::SPULatePhase>().value = write.phase;
    }
    field.count = field.value.size();
}

// After the registers have been written again. That was a sample or two early for these.
void PCSX::SPU::impl::loadLateWrites(const SaveStates::SPU &spu) {
    const auto &field = spu.get<SaveStates::SPULateField>().get<SaveStates::SPULateWrites>();
    for (const auto &in : field.value) {
        LateWrite write{in.get<SaveStates::SPULateSample>().value, in.get<SaveStates::SPULateReg>().value,
                        in.get<SaveStates::SPULateValue>().value, in.get<SaveStates::SPULateVoices>().value};
        write.phase = std::min(in.get<SaveStates::SPULatePhase>().value, 767u);
        // Nothing else is ever put off, or for longer.
        if (write.sample <= m_mixPos || write.sample > m_mixPos + kHeardAfter) continue;
        const uint32_t r = write.reg;
        const uint32_t which = r & 0x0f;
        const bool toReverb = write.voices == LateWrite::ToReverb;
        const LateWrite before{m_mixPos, r, in.get<SaveStates::SPULateBefore>().value, write.voices};
        if (r >= 0x0c00 && r < 0x0d80 && !toReverb) {
            // The voice came with what it goes by.
            if (which != 0 && which != 2 && which != 6 && which != 14) continue;
        } else if (r == H_Noise1 || r == H_Noise2) {
            const uint32_t mask = r == H_Noise2 ? 0xff0000 : 0xffff;
            m_noiseTaken = (m_noiseTaken & ~mask) | ((uint32_t(write.value) << (r == H_Noise2 ? 16 : 0)) & mask);
        } else if (r == H_SPUmvolL || r == H_SPUmvolR || r == H_CDLeft || r == H_CDRight) {
            // One that was never written before has not been written again either.
            const bool written = r == H_SPUmvolL   ? m_mainLeftWritten
                                 : r == H_SPUmvolR ? m_mainRightWritten
                                 : r == H_CDLeft   ? m_cdLeftWritten
                                                   : m_cdRightWritten;
            if (written) {
                applyLate(before);
                if (r == H_SPUmvolL) m_mainVolume.setLeft(before.value, m_mixPos);
                if (r == H_SPUmvolR) m_mainVolume.setRight(before.value, m_mixPos);
            }
        } else if (r == H_SPUctrl || (!(r & 1) && (r == H_SPUReverbAddr || r == H_SPUrvolL || r == H_SPUrvolR ||
                                                   (r >= H_Reverb && r < H_Reverb + 64)))) {
            applyLate(before);
        } else if (r != H_RVBon1 && r != H_RVBon2) {
            continue;
        }
        m_late.push_back(write);
    }
}

// The noise is the same for all of them.
void PCSX::SPU::impl::saveUnheard(int ch, Protobuf::Int32 *sb) const {
    const auto &unheard = m_unheard[ch];
    sb[kUnheardSlot].value = unheard.steps + 1;
    sb[kUnheardSlot + 1].value = unheard.state;
    for (int i = 0; i < kHeardAfter; i++) {
        sb[kUnheardSlot + 2 + i].value = unheard.sample[i];
        sb[kUnheardSlot + 4 + i].value = unheard.envelope[i];
        sb[kUnheardSlot + 6 + i].value = noiseLevel[i];
    }
}

void PCSX::SPU::impl::loadUnheard(int ch, const Protobuf::Int32 *sb) {
    auto &unheard = m_unheard[ch];
    unheard = {};
    if (sb[kUnheardSlot].value) {
        unheard.steps = std::clamp(sb[kUnheardSlot].value - 1, 0, kHeardAfter);
        unheard.state = sb[kUnheardSlot + 1].value;
        for (int i = 0; i < kHeardAfter; i++) {
            // Cubic interpolation goes past 16 bits. The limit is for a damaged state: an envelope times it has to
            // fit in 32 bits.
            unheard.sample[i] = std::clamp(sb[kUnheardSlot + 2 + i].value, -0xffff, 0xffff);
            unheard.envelope[i] = static_cast<int16_t>(sb[kUnheardSlot + 4 + i].value);
            noiseLevel[i] = static_cast<int16_t>(sb[kUnheardSlot + 6 + i].value);
        }
        return;
    }
    // An older state: the voice as it is, for these samples too.
    auto &voice = s_chan[ch];
    for (int i = 0; i < kHeardAfter; i++) noiseLevel[i] = m_noise.getVal();
    if (!voice.data.get<Chan::On>().value || voice.adpcm.startupDelayActive()) return;
    for (int i = 0; i < kHeardAfter; i++) {
        unheard.sample[i] = voice.interp.valueBefore(kHeardAfter - i, settings.get<Interpolation>());
        unheard.envelope[i] = voice.adsr.level();
    }
}

void PCSX::SPU::impl::load(const SaveStates::SPU &spu) {
    PCSX::g_emulator->m_spuLogger->stateLoaded();
    // Processing is stopped while the state is restored.
    const bool running = m_mixerRunning;
    if (running) RemoveThread();
    // Writes still queued from before the load belong to the state being replaced.
    m_eventsApplied = m_eventsPushed.load();
    m_late.clear();
    // So does its transfer: the replay of SPUCNT below must not finish it over the sound RAM of the state.
    forgetTransfer();
    // The CPU registers are already restored: restart the mixer clock at their cycle.
    resync(PCSX::g_emulator->m_cpu->m_regs.cycle);

    spu.get<SaveStates::CBCDLeft>().copyTo(reinterpret_cast<uint8_t *>(captureBuffer.CDCapLeft));
    spu.get<SaveStates::CBCDRight>().copyTo(reinterpret_cast<uint8_t *>(captureBuffer.CDCapRight));
    captureBuffer.currIndex = spu.get<SaveStates::CBCurrIndex>().value;
    captureBuffer.endIndex = uint32_t(spu.get<SaveStates::CBEndIndex>().value) % CaptureBuffer::CB_SIZE;
    captureBuffer.startIndex = uint32_t(spu.get<SaveStates::CBStartIndex>().value) % CaptureBuffer::CB_SIZE;
    capBufVoiceIndex = spu.get<SaveStates::CBVoiceIndex>().value;

    spu.get<SaveStates::SPURam>().copyTo(reinterpret_cast<uint8_t *>(spuMem));
    // A replacement playhead is not saved, so loaded voices play their original samples.
    for (auto &voice : s_chan) voice.overlay.reset();
    spu.get<SaveStates::SPUPorts>().copyTo(reinterpret_cast<uint8_t *>(regArea));

#if 0
// The xa_decode pointer is grabbed here, which is messy. This needs to be fixed up later.
    if (pF->xa.nsamples <= 4032)  // Start XA again.
        playADPCMchannel(&pF->xa);
#endif

    xapGlobal = 0;
    m_cdIsCDDA = spu.get<SaveStates::XAField>().get<SaveStates::XAFrequency>().value == 44100;

    spuIrq = spu.get<SaveStates::SPUIrq>().value;
    const auto &pSpuIrqIn = spu.get<SaveStates::SPUIrqPtr>().value;
    // 0 is an address like any other.
    irqAddress = spuRamBase + pSpuIrqIn;

    m_noise.loadFrom(spu.get<SaveStates::SPUNoiseClock>(), spu.get<SaveStates::SPUNoiseCount>(),
                     spu.get<SaveStates::SPUNoiseVal>(), spu.get<SaveStates::SPUNoisePosition>());

    for (unsigned i = 0; i < MAXCHAN; i++) {
        const auto &channel = spu.get<SaveStates::Channels>().value[i];
        const auto &data = channel.get<SaveStates::Data>();
        s_chan[i].data = data;
        s_chan[i].adsr.legacy() = channel.get<SaveStates::ADSRInfo>();
        // A voice's envelope loads as saved, as the rest of the voice does, so a voice whose ADSR was
        // never written keeps the envelope it was opened with. Each rate is held to the range the
        // ADSR registers' decode gives it, since adsr.cc indexes its tables with them.
        auto &ex = s_chan[i].adsr.ex();
        ex = channel.get<SaveStates::ADSRInfoEx>();
        ex.get<exAttackRate>().value &= (ADSRFlags::AttackShiftMask | ADSRFlags::AttackStepMask) >> 8;
        ex.get<exDecayRate>().value &= ADSRFlags::DecayShiftMask >> 4;
        ex.get<exSustainRate>().value &= (ADSRFlags::SustainShiftMask | ADSRFlags::SustainStepMask) >> 6;
        ex.get<exReleaseRate>().value &= ADSRFlags::ReleaseShiftMask;
        // A state saved before f4d80dcb holds a never-written voice's sustain level on the old
        // envelope scale, 0xf << 27. Decay() treats it as 15, and it loads as 15.
        auto &sustainLevel = ex.get<exSustainLevel>().value;
        sustainLevel = std::clamp<int32_t>(sustainLevel, 0, ADSRFlags::SustainLevelMask);
        s_chan[i].adpcm.loadFrom(data.get<Chan::s_1>(), data.get<Chan::s_2>(), data.get<Chan::StartPtr>(),
                                 data.get<Chan::CurrPtr>(), data.get<Chan::LoopPtr>(), spuRamBase,
                                 data.get<Chan::SB>().value.data(), data.get<Chan::SBPos>());
        // Older states have none for a voice that was never given one, and the start of the block for one that
        // starts in the middle. One written just now has yet to get there.
        const uint32_t startRegister = 0xc06 + i * 0x10;
        const auto &late = spu.get<SaveStates::SPULateField>().get<SaveStates::SPULateWrites>().value;
        const bool waits = std::any_of(late.begin(), late.end(), [startRegister](const auto &write) {
            return write.template get<SaveStates::SPULateReg>().value == startRegister;
        });
        if (!waits || !s_chan[i].adpcm.start()) s_chan[i].adpcm.setStart(spuRamBase + startAddress(i));
        // A voice that is starting has a block to look at.
        auto &adpcm = s_chan[i].adpcm;
        if (adpcm.startupDelayActive() && (!adpcm.curr() || adpcm.stopped())) adpcm.setCurr(adpcm.start());
        s_chan[i].volume.loadFrom(data.get<Chan::LeftVolume>(), data.get<Chan::RightVolume>(),
                                  data.get<Chan::LeftVolRaw>(), data.get<Chan::RightVolRaw>());
        s_chan[i].interp.loadFrom(data.get<Chan::SB>().value.data(), data.get<Chan::spos>(), data.get<Chan::sinc>());
        s_chan[i].interp.loadedAdvanced(s_chan[i].adpcm.readouts(), settings.get<Interpolation>());
        loadUnheard(i, data.get<Chan::SB>().value.data());
        // Older states hold the pitch saturated at 3FFFh. The register file has it as written.
        const uint16_t pitch = regArea[(i * 0x10 + 4) >> 1];
        auto &rawPitch = s_chan[i].data.get<Chan::RawPitch>().value;
        if (rawPitch == Interpolator::kMaxPitch && pitch > Interpolator::kMaxPitch) rawPitch = pitch;
        s_chan[i].data.get<Chan::Mute>().value = false;
        s_chan[i].data.get<Chan::Solo>().value = false;
        s_chan[i].data.get<Chan::IrqDone>().value = 0;
    }

    spuCtrl = spu.get<SaveStates::SPUCtrl>().value;
    // Only the IRQ9 flag and the capture-half bit are the SPU's own; older states can carry
    // whatever a guest wrote over the rest.
    spuStat = spu.get<SaveStates::SPUStat>().value & (StatusFlags::IRQFlag | StatusFlags::CBIndex);
    spuEndx = spu.get<SaveStates::SPUEndx>().value & 0xffffff;
    m_dmaWaiting = false;

    // Older states lack the XA resampler and the CD feed cycle, and load them as an SPU just opened
    // has them.
    auto &xaState = xaResampler.state;
    auto take = [](auto &to, const auto &field) {
        for (unsigned i = 0; i < std::size(to); i++) to[i] = field.value[i].value;
    };
    take(xaState.left.inputs, spu.get<SaveStates::SPUXARingL>());
    take(xaState.right.inputs, spu.get<SaveStates::SPUXARingR>());
    take(xaState.left.steps, spu.get<SaveStates::SPUXAStepsL>());
    take(xaState.right.steps, spu.get<SaveStates::SPUXAStepsR>());
    int16_t emphasis[4];
    take(emphasis, spu.get<SaveStates::SPUXAEmphasis>());
    xaState.left.emphasisIn = emphasis[0];
    xaState.left.emphasisOut = emphasis[1];
    xaState.right.emphasisIn = emphasis[2];
    xaState.right.emphasisOut = emphasis[3];
    xaState.inputPos = spu.get<SaveStates::SPUXARingPos>().value;
    xaState.stepPos = spu.get<SaveStates::SPUXAStepPos>().value;
    // The interpolator's table has 7 rows and an output takes 3 steps.
    xaState.phase = std::min(spu.get<SaveStates::SPUXAPhase>().value, 6u);
    xaState.stepsTaken = std::min(spu.get<SaveStates::SPUXAStepsTaken>().value, 2u);
    cdFeedCycle = spu.get<SaveStates::SPUCDFeedCycle>().value;

    // Repair some globals. The reverb unit is reset first so nothing from before the load
    // survives; the filter history comes from the state (zero, a reset filter, when
    // it predates them) and the register replay below rebuilds its configuration.
    m_reverb.reset();
    m_reverb.loadFrom(spu.get<SaveStates::SPUReverbFirInL>(), spu.get<SaveStates::SPUReverbFirInR>(),
                      spu.get<SaveStates::SPUReverbFirOutL>(), spu.get<SaveStates::SPUReverbFirOutR>());
    for (unsigned i = 0; i <= 62; i += 2) writeRegister(H_Reverb + i, regArea[(H_Reverb + i - 0xc00) >> 1]);
    writeRegister(H_SPUReverbAddr, regArea[(H_SPUReverbAddr - 0xc00) >> 1]);
    writeRegister(H_SPUrvolL, regArea[(H_SPUrvolL - 0xc00) >> 1]);
    writeRegister(H_SPUrvolR, regArea[(H_SPUrvolR - 0xc00) >> 1]);
    replayMixVolumes(spu.get<SaveStates::SPUMainVolWritten>().value);

    writeRegister(H_SPUctrl, regArea[(H_SPUctrl - 0xc00) >> 1]);
    const int interpolation = settings.get<Interpolation>();
    for (unsigned i = 0; i < MAXCHAN; i++) s_chan[i].interp.resetAfterLoad(interpolation);

    m_noiseTaken = 0;
    for (unsigned i = 0; i < MAXCHAN; i++) {
        if (s_chan[i].data.get<Chan::Noise>().value) m_noiseTaken |= 1u << i;
        // A voice modulates the one above it and no other, whatever the state says.
        constexpr int target = static_cast<int>(FModRole::Target), source = static_cast<int>(FModRole::Source);
        const auto modulated = [&](unsigned ch) {
            return ch > 0 && ch < MAXCHAN && (s_chan[ch].data.get<Chan::FMod>().value & target);
        };
        s_chan[i].data.get<Chan::FMod>().value = (modulated(i) ? target : 0) | (modulated(i + 1) ? source : 0);
    }

    m_stopFrom = MAXCHAN;
    m_wasOff = m_wasOffBefore = spuCtrl & ControlFlags::Enable ? 0 : ~0u;
    // The replays above were queued: apply them now, with the mixer stopped.
    drainEventsNow();
    loadLateWrites(spu);
    if (const uint32_t stopFrom = spu.get<SaveStates::SPULateField>().get<SaveStates::SPUStopFrom>().value) {
        m_stopFrom = std::min<uint32_t>(stopFrom - 1, MAXCHAN);
        m_wasOff = spu.get<SaveStates::SPULateField>().get<SaveStates::SPUWasOff>().value;
        m_wasOffBefore = spu.get<SaveStates::SPULateField>().get<SaveStates::SPUWasOffBefore>().value;
    }
    m_mainVolume.resumeSweeps(static_cast<int16_t>(spu.get<SaveStates::SPUMainLevelL>().value),
                              static_cast<int16_t>(spu.get<SaveStates::SPUMainLevelR>().value));
    // The reverb address replay moved the work-area address back to the start of the area. A
    // state that saved the address puts it back; one from before that field carries zero, and
    // keeps the start.
    const int currAddr = spu.get<SaveStates::SPUReverbCurrAddr>().value;
    if (currAddr >= m_reverb.rvb.StartAddr && currAddr <= 0x3ffff) {
        m_reverb.rvb.CurrAddr = currAddr;
    }
    // The sweeps the CPU side reads go on from here. The mixer is behind with their steps, by those that are
    // not heard yet.
    const uint64_t stepped = m_mixPos - std::min<uint64_t>(m_mixPos, kHeardAfter + 1);
    for (auto &voice : s_chan) {
        voice.volume.currentLeft(stepped);
        voice.volume.currentRight(stepped);
    }
    m_mainVolume.currentLeft(stepped);
    m_mainVolume.currentRight(stepped);
    // Volumes that wait: the CPU side has them from the last sample it could see at the write.
    for (const auto &write : m_late) {
        const uint64_t seen = write.sample - std::min<uint64_t>(write.sample, kHeardAfter + 1);
        const bool voice = write.reg < 0x0d80;
        if (write.voices == LateWrite::ToReverb || (!voice && write.reg != H_SPUmvolL && write.reg != H_SPUmvolR)) {
            continue;
        }
        auto &volume = voice ? s_chan[(write.reg >> 4) - 0xc0].volume : m_mainVolume;
        const uint32_t which = write.reg & 0x0f;
        if (which == 0) volume.setLeft(write.value, seen);
        if (which == 2) volume.setRight(write.value, seen);
    }
    rebuildShadows();
    for (unsigned ch = 0; ch < MAXCHAN; ch++) publishVoiceStart(ch);
    loadEnvelopeCheckpoints(spu);
    // Older states have the start of the block for a voice that is about to start in the middle of it.
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        auto &cp = m_envelopeCheckpoint[ch];
        const bool starts = readsStartAddress(ch);
        if (starts) cp.keyOnBlock = cp.block = s_chan[ch].adpcm.start() - spuRamBase;
        for (const auto &write : m_late) {
            const uint32_t address = uint32_t(write.value) << 3;
            if (starts && write.reg == 0xc06 + ch * 0x10 &&
                write.sample < cp.serviceSample + AdpcmDecoder::kKeyOnStartReads) {
                cp.keyOnBlock = address;
                cp.lateStart = {write.sample, address};
            }
            if (cp.keyedOn && write.reg == 0xc0e + ch * 0x10) cp.lateLoop = {write.sample, address};
        }
    }
    const uint32_t on = spu.get<SaveStates::SPUKeysOn>().value, off = spu.get<SaveStates::SPUKeysOff>().value;
    m_keys = {{uint16_t(on), uint16_t(on >> 16)}, {uint16_t(off), uint16_t(off >> 16)}};
    m_keysPending = on || off;
    m_keySlot = {};
    const uint32_t loops = spu.get<SaveStates::SPULateField>().get<SaveStates::SPULoopsWritten>().value;
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        m_loopWritten[ch] = loops & (1u << ch) ? PCSX::g_emulator->m_cpu->m_regs.cycle + 1 : 0;
    }
    m_keySlot.cycle = spu.get<SaveStates::SPUKeysCycle>().value;
    m_keySlot.keys = m_keys;
    m_keySlot.pending = m_keysPending && !keysLookedAt(PCSX::g_emulator->m_cpu->m_regs.cycle);
    readRepeatAddresses();

    // After the replay of SPUCNT above, which would start a transfer.
    m_dmaWaiting = spu.get<SaveStates::SPUDMAWaiting>().value;
    // openWith() used to start the transfer address at 0xffffffff, so a state saved before the guest
    // set it holds that, outside sound RAM. It loads as 0, where an SPU opened now starts.
    const uint32_t savedAddr = spu.get<SaveStates::SPUAddr>().value;
    spuAddr = savedAddr < c_spuRamSize ? savedAddr : 0;
    m_transfer = {};
    const uint32_t kind = spu.get<SaveStates::SPUTransferKind>().value;
    const uint32_t block = spu.get<SaveStates::SPUTransferBlock>().value;
    if (kind <= static_cast<uint32_t>(Transfer::Kind::Read) && block <= Transfer::kFifoSize) {
        m_transfer.kind = static_cast<Transfer::Kind>(kind);
        m_transfer.start = spu.get<SaveStates::SPUTransferStart>().value;
        // BCR counts no more blocks than this.
        m_transfer.count = std::min(spu.get<SaveStates::SPUTransferCount>().value, 0xffff * Transfer::kFifoSize);
        m_transfer.block = block;
        m_transfer.refill = spu.get<SaveStates::SPUTransferRefill>().value;
        m_transfer.end = spu.get<SaveStates::SPUTransferEnd>().value & Transfer::kAddressMask;
        m_transfer.landed = m_transfer.landing(m_transfer.count);
        m_transfer.since = spu.get<SaveStates::SPUTransferSince>().value;
    }
    m_fifoCount = std::min(spu.get<SaveStates::SPUFifoCount>().value, Transfer::kFifoSize);
    for (unsigned i = 0; i < Transfer::kFifoSize; i++) m_fifo[i] = spu.get<SaveStates::SPUFifo>().value[i].value;
    // save() has put into sound RAM what had moved by then.
    m_fifoMoving = m_transfer.kind == Transfer::Kind::Manual
                       ? std::min(m_transfer.left(PCSX::g_emulator->m_cpu->m_regs.cycle), m_fifoCount)
                       : 0;
    m_replacedCount = 0;
    if ((m_ctrlShadow & ControlFlags::RAMTransferModeMask) == ControlFlags::TransferDMAWrite) {
        std::copy(std::begin(m_fifo), std::end(m_fifo), m_replaced);
        m_replacedCount = m_fifoCount;
        m_fifoCount = m_fifoMoving = 0;
    }
    m_ctrlBefore = spu.get<SaveStates::SPUCtrlBefore>().value;
    m_ctrlCycle = spu.get<SaveStates::SPUCtrlCycle>().value;
    m_offCycle = spu.get<SaveStates::SPULateField>().get<SaveStates::SPUOffCycle>().value;
    // An IRQ9 that is owed already shows at the end of this sample.
    m_transferMatchCycle = 0;
    m_transferIrqCycle = std::min(spu.get<SaveStates::SPUTransferIrqCycle>().value,
                                  sampleToCycle(sampleAfter(PCSX::g_emulator->m_cpu->m_regs.cycle)));
    lookForIrq(PCSX::g_emulator->m_cpu->m_regs.cycle);
    armEvents();
    for (unsigned i = 0; i < MAXCHAN; i++) {
        publishVoicePosition(i);
    }

    // Start sound processing again.
    if (running) SetupThread();
}

// Loads a blank state, so a hard reset clears everything a state load restores: registers, voices,
// the reverb unit, the capture buffers and the queued writes. Sound RAM gets the value main RAM
// is filled with. The blank state's envelopes are all zero, and load() takes them as they are.
// Two values a fresh SPU starts with
// are not zero, the voices' sustain level and the noise generator's seed, so they are set again
// as a new SPU has them. The mixer is stopped from the load on, since load() would restart it
// before they are set.
void PCSX::SPU::impl::reset() {
    auto blank = std::make_unique<SaveStates::SPU>();
    auto &ram = blank->get<SaveStates::SPURam>();
    ram.allocate();
    memset(ram.value, g_emulator->settings.get<Emulator::SettingMemoryFillValue>().value, c_spuRamSize);
    const bool running = m_mixerRunning;
    if (running) RemoveThread();
    load(*blank);
    setVoiceDefaults();
    m_noise = NoiseGenerator();
    if (running) SetupThread();
}

void PCSX::SPU::impl::loadEnvelopeCheckpoints(const SaveStates::SPU &spu) {
    const auto &checkpoints = spu.get<SaveStates::EnvelopeCheckpoints>();
    // Offsets into sound RAM, or the value that says there is none: a damaged state must not point past it.
    auto offset = [](uint32_t value, uint32_t none) { return value < c_spuRamSize ? value & ~1 : none; };
    const uint64_t now = cycleToSample(PCSX::g_emulator->m_cpu->m_regs.cycle);
    for (unsigned i = 0; i < MAXCHAN; i++) {
        auto &cp = m_envelopeCheckpoint[i];
        cp = EnvelopeCheckpoint{};
        // For a walk that is where the mixer is.
        cp.jumped = s_chan[i].adpcm.jumped();
        if (const uint8_t *loop = s_chan[i].adpcm.loopBeforeFetch()) cp.loopBefore = loop - spuRamBase;
        // Older states count whole blocks in the walk. Theirs only serves for a voice that is about to start.
        const bool present = checkpoints.count == MAXCHAN;
        const uint32_t readout = present ? checkpoints.value[i].get<SaveStates::ECPReadout>().value : 0;
        if (present && ((readout & c_readoutPresent) || s_chan[i].data.get<Chan::New>().value)) {
            const auto &in = checkpoints.value[i];
            cp.keyOnCycle = in.get<SaveStates::ECPKeyOnCycle>().value;
            cp.serviceSample = in.get<SaveStates::ECPServiceSample>().value;
            cp.keyOffCycle = in.get<SaveStates::ECPKeyOffCycle>().value;
            cp.keyedOn = in.get<SaveStates::ECPKeyedOn>().value;
            cp.cachedSample = in.get<SaveStates::ECPCachedSample>().value;
            cp.cachedState = in.get<SaveStates::ECPCachedState>().value;
            cp.cachedVol = cp.volBefore = in.get<SaveStates::ECPCachedVol>().value;
            const uint32_t volBefore = in.get<SaveStates::ECPVolBefore>().value;
            if (volBefore) cp.volBefore = static_cast<int16_t>(volBefore - 1);
            cp.cachedOn = in.get<SaveStates::ECPCachedOn>().value;
            cp.block = offset(in.get<SaveStates::ECPBlock>().value, 0);
            cp.loop = offset(in.get<SaveStates::ECPLoop>().value, 0);
            cp.ignoreLoop = in.get<SaveStates::ECPIgnoreLoop>().value;
            // In a damaged state these could keep the walk busy for a long time.
            constexpr int32_t most = Interpolator::kMaxPitch << 4;
            cp.queued = std::clamp<int32_t>(in.get<SaveStates::ECPLeft>().value, -64, 64);
            cp.pos = std::clamp<int32_t>(in.get<SaveStates::ECPPos>().value, -16 * most, 16 * most);
            cp.pitchStep = std::clamp<int32_t>(in.get<SaveStates::ECPPitchStep>().value, 0, most);
            cp.ended = in.get<SaveStates::ECPEnded>().value;
            cp.untracked = in.get<SaveStates::ECPUntracked>().value;
            cp.keyOnBlock = offset(in.get<SaveStates::ECPKeyOnBlock>().value, 0);
            cp.keyOnLoop = offset(in.get<SaveStates::ECPKeyOnLoop>().value, EnvelopeCheckpoint::kNoLoop);
            // A voice plays the sample of its key-on, wherever its start register points by now.
            if (cp.keyedOn) m_voiceStarts[i].store(cp.keyOnBlock, std::memory_order_relaxed);
            cp.group = std::min<int>(readout & 0xff, AdpcmDecoder::kGroupsPerBlock);
            cp.lead = std::min<int>((readout >> 16) & 0xff, AdpcmDecoder::kKeyOnSilentSamples);
            cp.endsNext = readout & c_readoutEndsNext;
            cp.readoutSteps = cp.cachedSample + (readout & c_readoutAhead ? 1 : 0);
            // With the readout ahead, it has just found the end.
            cp.endStep = readout & c_readoutAhead ? cp.cachedSample : 0;
            if (cp.ended && volBefore && cp.cachedSample && !(readout & c_readoutAhead)) {
                cp.endStep = cp.cachedSample - 1;
            }
            if (!(readout & c_readoutPresent)) {
                cp.cachedSample = 0;
                cp.cachedState = cp.cachedVol = cp.volBefore = 0;
                cp.cachedOn = true;
                resetReadoutWalk(i);
            }
            continue;
        }
        // A state saved without the walk: re-anchor it on the restored voice, one step taken at the load
        // sample.
        const bool on = s_chan[i].data.get<Chan::On>().value;
        // A voice released down to 0 is still keyed: a write to ENVX brings it back.
        if (!on && !(present && checkpoints.value[i].get<SaveStates::ECPKeyedOn>().value)) continue;
        const auto &ex = s_chan[i].adsr.ex();
        cp.keyedOn = true;
        cp.serviceSample = now >= AdpcmDecoder::kKeyOnSilentSamples ? now - AdpcmDecoder::kKeyOnSilentSamples : 0;
        cp.cachedSample = 1;
        cp.cachedState = ex.get<exState>().value;
        cp.cachedVol = cp.volBefore = ex.get<exEnvelopeVol>().value;
        cp.cachedOn = on;
        cp.readoutSteps = 1;
        cp.ended = s_chan[i].adsr.killed();
        cp.untracked = m_fmodShadow[i] == 1;
        const auto &adpcm = s_chan[i].adpcm;
        const auto offset = [this](const uint8_t *p) {
            return p && p != AdpcmDecoder::kStopped ? static_cast<uint32_t>(p - spuRamBase) : 0;
        };
        cp.loop = offset(adpcm.loop());
        cp.block = adpcm.group() ? offset(adpcm.block()) : adpcm.stopped() ? cp.loop : offset(adpcm.curr());
        cp.group = adpcm.group();
        // The readout of a voice that is starting has the beginning of the ring to come.
        const bool reading = !adpcm.startupDelayActive() || adpcm.readouts();
        cp.queued = reading ? adpcm.queued() : 0;
        cp.endsNext = adpcm.endsNext();
        cp.ignoreLoop = s_chan[i].data.get<Chan::IgnoreLoop>().value;
        cp.pos = reading ? s_chan[i].interp.position()
                         : Interpolator::window(settings.get<Interpolation>()) * Interpolator::kUnity;
        cp.pitchStep = m_pitchShadow[i] << 4;
        cp.keyOnBlock = cp.block;
        cp.keyOnLoop = cp.loop;
    }
}

void PCSX::SPU::impl::saveEnvelopeCheckpoints(SaveStates::SPU &spu) {
    auto &checkpoints = spu.get<SaveStates::EnvelopeCheckpoints>();
    for (unsigned i = 0; i < MAXCHAN; i++) {
        const auto &cp = m_envelopeCheckpoint[i];
        auto &out = checkpoints.value[i];
        const bool ahead = cp.readoutSteps > cp.cachedSample && (!cp.ended || cp.endStep >= cp.cachedSample);
        out.get<SaveStates::ECPKeyOnCycle>().value = cp.keyOnCycle;
        out.get<SaveStates::ECPServiceSample>().value = cp.serviceSample;
        out.get<SaveStates::ECPKeyOffCycle>().value = cp.keyOffCycle;
        out.get<SaveStates::ECPKeyedOn>().value = cp.keyedOn;
        out.get<SaveStates::ECPCachedSample>().value = cp.cachedSample;
        out.get<SaveStates::ECPCachedState>().value = cp.cachedState;
        out.get<SaveStates::ECPCachedVol>().value = cp.cachedVol;
        const bool over = cp.ended && cp.cachedSample > cp.endStep + 1;
        out.get<SaveStates::ECPVolBefore>().value = over ? 0 : uint32_t(uint16_t(cp.volBefore)) + 1;
        out.get<SaveStates::ECPCachedOn>().value = cp.cachedOn;
        out.get<SaveStates::ECPBlock>().value = cp.block;
        out.get<SaveStates::ECPLoop>().value = cp.loop;
        out.get<SaveStates::ECPIgnoreLoop>().value = cp.ignoreLoop;
        out.get<SaveStates::ECPLeft>().value = cp.queued;
        out.get<SaveStates::ECPReadout>().value = c_readoutPresent | (cp.endsNext ? c_readoutEndsNext : 0) |
                                                  (ahead ? c_readoutAhead : 0) | cp.lead << 16 | cp.group;
        out.get<SaveStates::ECPPos>().value = cp.pos;
        out.get<SaveStates::ECPPitchStep>().value = cp.pitchStep;
        out.get<SaveStates::ECPEnded>().value = cp.ended;
        out.get<SaveStates::ECPUntracked>().value = cp.untracked;
        out.get<SaveStates::ECPKeyOnBlock>().value = cp.keyOnBlock;
        out.get<SaveStates::ECPKeyOnLoop>().value = cp.keyOnLoop;
    }
    // Only deserialisation counts elements; load() reads a zero count as a state saved without them.
    checkpoints.count = MAXCHAN;
}

void PCSX::SPU::impl::replayMixVolumes(uint32_t writtenMask) {
    // Replay only the sides software wrote, so an unwritten side stays at unity. A state saved
    // without a written mask (presence bit clear) treats a nonzero register as written.
    struct Side {
        uint32_t reg;
        uint32_t written;
        uint32_t present;
    };
    static constexpr Side c_sides[] = {{H_SPUmvolL, 1, 4}, {H_SPUmvolR, 2, 4}, {H_CDLeft, 8, 32}, {H_CDRight, 16, 32}};
    m_mainVolume.reset();
    m_mainLeftWritten = m_mainRightWritten = false;
    m_cdVolumeLeft = m_cdVolumeRight = kCdVolumeUnity;
    m_cdLeftWritten = m_cdRightWritten = false;
    for (const auto &side : c_sides) {
        const uint16_t value = regArea[(side.reg - 0xc00) >> 1];
        const bool written = (writtenMask & side.present) ? (writtenMask & side.written) != 0 : value != 0;
        if (written) writeRegister(side.reg, value);
    }
}

// Bits 0-1: main volume sides written, bit 2: that mask is present. Bits 3-4: the same for CD
// volume, with bit 5 its presence bit. replayMixVolumes reads it back.
uint32_t PCSX::SPU::impl::mixVolumeWrittenMask() const {
    uint32_t mask = 4 | 32;
    if (m_mainLeftWritten) mask |= 1;
    if (m_mainRightWritten) mask |= 2;
    if (m_cdLeftWritten) mask |= 8;
    if (m_cdRightWritten) mask |= 16;
    return mask;
}
