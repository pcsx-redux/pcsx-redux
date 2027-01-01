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

#include "spu/registers.h"

#include <algorithm>
#include <utility>

#include "core/logger.h"
#include "core/psxdma.h"
#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/spulogger.h"
#include "spu/externals.h"
#include "spu/interface.h"

namespace {
// Hardware runs the SPU at 44100 Hz off the 33.8688 MHz CPU clock: 768 cycles per
// sample, exactly. Derived rather than spelled out so it tracks a reconfigured clock.
uint32_t cyclesPerSample() { return PCSX::g_emulator->m_psxClockSpeed / 44100; }
// The reader's own cycle. Every reconstruction below is evaluated against this and
// nothing else, which is the whole point: the SPU thread's position stops being an
// input to what a CPU read returns.
uint64_t readerCycle() { return PCSX::g_emulator->m_cpu->m_regs.cycle; }
}  // namespace

uint64_t PCSX::SPU::impl::cycleToSample(uint64_t cycle) const { return cycle / cyclesPerSample(); }

int PCSX::SPU::impl::takenCycle(uint32_t r) {
    switch (r) {
        case H_SPUrvolL:
            return 744;
        case H_SPUrvolR:
            return 724;
        // In the reverb input, SCPH-5501 and 7001.
        case H_CDLeft:
            return 552;
        case H_CDRight:
            return 576;
    }
    return 0;
}

uint64_t PCSX::SPU::impl::sampleToCycle(uint64_t sample) const { return sample * cyclesPerSample(); }

// Evaluate voice `ch`'s envelope at `cycle` by stepping a COPY forward from the
// key-on checkpoint. The mixer's own adsr.step() in synthesizeVoice is untouched;
// this is a second, read-only walk that happens to use the same arithmetic.
//
// Cost is O(samples since the last read of this voice), so it is O(1) amortised
// over a polling guest and O(total emulated samples) over a session - the same
// order as the mixer's own envelope work. A single read after a long silence walks
// the whole gap in one call, which is a hitch and not unbounded growth.
uint16_t PCSX::SPU::impl::reconstructEnvelope(int ch, uint64_t cycle) {
    auto& cp = m_envelopeCheckpoint[ch];
    // Never keyed on, or a read stamped before the key-on: hardware reads 0 here.
    if (!cp.keyedOn || cycle < cp.keyOnCycle) return 0;

    // The envelope's first step is the mixer's sample serviceSample + kKeyOnSilentSamples
    // (see AdpcmDecoder::startKeyOn), and a step taken at sample s is visible from cycle
    // s * cyclesPerSample on, or from the voice's turn after that. Everything below counts STEPS TAKEN, not samples
    // elapsed, so the frozen prefix stays out of the cache and out of the key-off comparison.
    const uint64_t last = shownSample(ch, cycle);
    const uint64_t firstStep = cp.firstStep();
    // It reads 0 from its turn on while the SPU is off, but may not be over yet: its samples count all the same.
    const bool off = !(m_ctrlShadow & ControlFlags::Enable) && last >= offSample(ch);
    uint64_t steps = last >= firstStep ? last - firstStep + 1 : 0;
    // It can be a step ahead: from a loaded state, or after a write to the rates, which come before the step shows.
    const bool ahead = steps + 1 == cp.cachedSample;
    if (ahead) steps = cp.cachedSample;

    // Copy the CPU-side shadow of the envelope for its CONFIGURATION only - attack/
    // decay/sustain/release rates, the exponential flags, the sustain level - as of
    // the last register write, which the mixer's own copy may not have applied yet.
    // Every dynamic field is overwritten below.
    AdsrEnvelope walk = m_adsrShadow[ch];

    if (steps < cp.cachedSample) {
        // Cycles went backwards under us. Rebuild from key-on rather than trust it.
        // Pitch changes since key-on are lost here, the walk replays the current one.
        walk.keyOn();
        cp.cachedSample = 0;
        cp.cachedState = walk.ex().get<exState>().value;
        cp.cachedVol = cp.volBefore = 0;
        cp.cachedOn = true;
        resetReadoutWalk(ch);
    }

    // An end block without repeat stops the voice: Release, envelope 0, and nothing
    // the envelope does afterwards can bring it back short of another KEY ON.
    walkReadoutTo(ch, last);
    const bool over = cp.ended && steps > cp.endStep;
    if (over && cp.cachedSample > cp.endStep) {
        cp.cachedSample = steps;
        return ahead && !off && steps == cp.endStep + 1 ? (uint16_t)cp.volBefore : 0;
    }

    walk.ex().get<exState>().value = cp.cachedState;
    walk.ex().get<exEnvelopeVol>().value = cp.cachedVol;

    // Key-off is a state transition at a known cycle, so the walk can cross it.
    // Expressed in STEPS, not samples, so it stays aligned with the frozen prefix.
    uint64_t releaseAt = UINT64_MAX;
    if (cp.keyOffCycle > cp.keyOnCycle) {
        const uint64_t keyOff = AdpcmDecoder::keyOffSample(sampleAfter(cp.keyOffCycle));
        releaseAt = keyOff > firstStep ? keyOff - firstStep : 0;
    }

    bool on = cp.cachedOn;
    // The step that ends it has no level of its own.
    for (uint64_t s = cp.cachedSample; s < (over ? cp.endStep : steps); s++) {
        cp.volBefore = walk.ex().get<exEnvelopeVol>().value;
        walk.step(s >= releaseAt, on, firstStep + s);
    }
    if (over) cp.volBefore = walk.ex().get<exEnvelopeVol>().value;

    cp.cachedSample = steps;
    cp.cachedState = walk.ex().get<exState>().value;
    cp.cachedVol = walk.ex().get<exEnvelopeVol>().value;
    cp.cachedOn = on;
    return off || over ? 0 : (uint16_t)(ahead ? cp.volBefore : cp.cachedVol);
}

// The readout's part of that walk, up to and with sample `last`. It can get a sample ahead of the envelope, which
// shows only from the voice's turn on.
void PCSX::SPU::impl::walkReadoutTo(int ch, uint64_t last) {
    auto& cp = m_envelopeCheckpoint[ch];
    // A pitch-modulated voice's rate depends on the voice below it and is not
    // modelled. Once a voice has been a modulation target since its key-on, its
    // cursor position is unknown, so it stops being walked and keeps reading its
    // envelope until the next KEY ON.
    if (m_fmodShadow[ch] == 1) cp.untracked = true;
    if (cp.untracked || cp.ended) return;

    // The voice reads the first header at each of the first samples after a key-on, and the readout starts
    // before the envelope does. No sample ends that early.
    const uint64_t firstStep = cp.firstStep();
    for (; cp.lead && last + cp.lead >= firstStep; cp.lead--) {
        takeLateAddresses(cp, firstStep - cp.lead);
        cp.loopBefore = cp.loop;
        if (cp.lead > AdpcmDecoder::kKeyOnReadoutLead) {
            cp.jumped = false;
            latchHeader(cp);
        } else {
            // By its third read of the header it is in the block.
            if (cp.block & AdpcmDecoder::kHalfBlock) {
                cp.block &= ~0xf;
                cp.group = AdpcmDecoder::kMidwayGroup;
            }
            walkReadout(cp);
        }
    }

    const uint64_t steps = last >= firstStep ? last - firstStep + 1 : 0;
    while (cp.readoutSteps < steps) {
        const uint64_t step = cp.readoutSteps++;
        takeLateAddresses(cp, firstStep + step);
        if (!walkReadout(cp)) continue;
        cp.ended = true;
        cp.endStep = step;
        return;
    }
}

// One of the first samples after a key-on reads the header of the first block.
void PCSX::SPU::impl::latchHeader(EnvelopeCheckpoint& cp) {
    if ((spuRamBase[cp.block + 1] & 4) && !cp.ignoreLoop) cp.loop = cp.block & ~0xf;
}

// CPU side of a write to ENVX. The mixer's next sample goes on from it.
void PCSX::SPU::impl::SetEnvelope(int ch, uint16_t val, uint64_t cycle) {
    auto& cp = m_envelopeCheckpoint[ch];
    reconstructEnvelope(ch, cycleFor(cycle, kRatesTaken));
    // Ended by an end block or with the SPU off: nothing but a key-on brings the voice back. An end that does not
    // show yet comes after this.
    if (!cp.keyedOn || (cp.ended && cp.cachedSample > cp.endStep)) return;
    // The level is held at 0 until the first step after a key-on (SCPH-1001, 5501, 7001).
    if (sampleAfter(cycle) < cp.serviceSample + AdpcmDecoder::kKeyOnSilentSamples) return;
    AdsrEnvelope envelope;
    envelope.restore(cp.cachedState, cp.cachedVol);
    envelope.setLevel(static_cast<int16_t>(val));
    cp.cachedOn = true;
    cp.cachedState = envelope.state();
    cp.cachedVol = cp.volBefore = envelope.level();
}

// CPU side of SPUCNT bit 15. It ends every voice at its turn, and every key-on that is serviced while it is 0.
// Off and on again between two turns goes unnoticed.
void PCSX::SPU::impl::setEnabled(bool enabled, uint64_t cycle) {
    const bool was = m_ctrlShadow & ControlFlags::Enable;
    if (was == enabled) return;
    if (!enabled) {
        m_offCycle = cycle;
        return;
    }
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        auto& cp = m_envelopeCheckpoint[ch];
        if (cp.keyedOn && offSample(ch) <= shownSample(ch, cycle)) {
            cp.ended = true;
            cp.endStep = 0;
        }
    }
}

// Before the ENVX walk gets to `sample`: the addresses that the voice has by then.
void PCSX::SPU::impl::takeLateAddresses(EnvelopeCheckpoint& cp, uint64_t sample) {
    if (sample >= cp.lateStart.sample) {
        cp.block = cp.lateStart.address;
        cp.lateStart = {};
    }
    if (sample >= cp.lateLoop.sample) {
        cp.loop = cp.lateLoop.address;
        // Same rule as the mixer: the write holds once the third header fetch is past.
        cp.ignoreLoop |= cp.lateLoop.sample >= cp.serviceSample + AdpcmDecoder::kKeyOnHeaderFetches;
        cp.lateLoop = {};
    }
}

// The ENVX walk's readout, readVoice() without the samples. Returns true when it reads the end of a
// sample that does not repeat, which is where the mixer turns the voice off.
bool PCSX::SPU::impl::walkReadout(EnvelopeCheckpoint& cp) {
    const auto flags = [&] { return spuRamBase[cp.block + 1]; };
    const auto latchLoopStart = [&] {
        if ((flags() & 4) && !cp.ignoreLoop) cp.loop = cp.block & ~0xf;
    };
    const auto wantsGroup = [&] { return cp.queued <= AdpcmDecoder::kSamplesPerGroup + readAhead(); };
    cp.jumped = false;
    if (cp.group) latchLoopStart();
    bool ended = cp.group == AdpcmDecoder::kGroupsPerBlock && !wantsGroup() && AdpcmDecoder::silences(flags());
    if (cp.endsNext && wantsGroup()) {
        cp.endsNext = false;
        ended = true;
    }
    while (wantsGroup()) {
        if (cp.group == AdpcmDecoder::kGroupsPerBlock) {
            cp.jumped = AdpcmDecoder::ends(flags());
            cp.block = cp.jumped ? cp.loop : (cp.block + 16) % sizeof(spuMem);
            cp.group = 0;
        }
        if (cp.group == 0) {
            latchLoopStart();
            if (cp.block & AdpcmDecoder::kHalfBlock) {
                cp.block &= ~0xf;
                cp.group = AdpcmDecoder::kMidwayGroup;
            }
        }
        cp.queued += AdpcmDecoder::kSamplesPerGroup;
        if (++cp.group == AdpcmDecoder::kGroupsPerBlock && AdpcmDecoder::silences(flags())) ended = true;
    }
    const int taken = std::max(cp.pos >> 16, 0);
    cp.queued -= taken;
    cp.pos += cp.pitchStep - (taken << 16);
    return ended;
}

// Put the readout half of the walk back at KEY ON: the start address, an empty ring, the pitch counter
// seeded the way Interpolator::keyOn seeds it, and the current pitch. The addresses are the ones
// SoundOn recorded.
void PCSX::SPU::impl::resetReadoutWalk(int ch) {
    auto& cp = m_envelopeCheckpoint[ch];
    cp.block = cp.keyOnBlock;
    cp.loop = cp.keyOnLoop == EnvelopeCheckpoint::kNoLoop ? 0 : cp.keyOnLoop;
    cp.ignoreLoop = false;
    cp.lateStart = cp.lateLoop = {};
    cp.group = cp.queued = 0;
    cp.lead = AdpcmDecoder::kKeyOnSilentSamples;
    cp.pos = settings.get<Interpolation>() >= 2 ? Interpolator::kGaussKeyOnPosition : 0x10000;
    cp.pitchStep = m_pitchShadow[ch] << 4;
    cp.ended = cp.endsNext = cp.jumped = false;
    cp.loopBefore = cp.loop;
    cp.readoutSteps = cp.endStep = 0;
    cp.untracked = m_fmodShadow[ch] == 1;
}

// ADSR time values in milliseconds, by James Higgs; see the end of the adsr.c source for details. The original values
// were ATTACK_MS 514, DECAYHALF_MS 292, DECAY_MS 584, SUSTAIN_MS 450 and RELEASE_MS 446. The timebase here is
// 1.020408 ms rather than 1 ms, so the values below are adjusted.
#define ATTACK_MS 494L
#define DECAYHALF_MS 286L
#define DECAY_MS 572L
#define SUSTAIN_MS 441L
#define RELEASE_MS 437L

// Decode the two ADSR configuration registers into an envelope. Shared by the mixer's
// voice and the CPU-side shadow the ENVX walk reads.
void PCSX::SPU::impl::decodeAdsrLow(AdsrEnvelope& adsr, uint16_t val) {
    adsr.ex().get<exAttackModeExp>().value = (val & ADSRFlags::AttackMode) ? 1 : 0;
    adsr.ex().get<exAttackRate>().value = (val & (ADSRFlags::AttackShiftMask | ADSRFlags::AttackStepMask)) >> 8;
    adsr.ex().get<exDecayRate>().value = (val & ADSRFlags::DecayShiftMask) >> 4;
    adsr.ex().get<exSustainLevel>().value = val & ADSRFlags::SustainLevelMask;

    // The code below is only for debug mode.

    adsr.legacy().get<AttackModeExp>().value = (val & ADSRFlags::AttackMode) ? 1 : 0;

    // Attack time to run from 0 to 100% volume.
    uint32_t lx = (val & ADSRFlags::AttackShiftMask) >> 10;
    // No overflow on shift.
    lx = std::min(31U, lx);
    if (lx) {
        lx = (1 << lx);
        if (lx < 2147483) {
            // Another overflow check.
            lx = (lx * ATTACK_MS) / 10000L;
        } else {
            lx = (lx / 10000L) * ATTACK_MS;
        }
        if (!lx) {
            lx = 1;
        }
    }
    adsr.legacy().get<AttackTime>().value = lx;

    // The ADSR volume runs from 0 to 1024, so scale the sustain level.
    adsr.legacy().get<SustainLevel>().value = (1024 * (val & ADSRFlags::SustainLevelMask)) / 15;

    // Decay.
    lx = (val & ADSRFlags::DecayShiftMask) >> 4;
    // The constant decay value is the time it takes to run from 100% to 0% of volume.
    if (lx) {
        lx = ((1 << (lx)) * DECAY_MS) / 10000L;
        if (!lx) {
            lx = 1;
        }
    }
    // Calculate how long it takes to run from 100% to the wanted sustain level.
    adsr.legacy().get<DecayTime>().value = (lx * (1024 - adsr.legacy().get<SustainLevel>().value)) / 1024;
}

void PCSX::SPU::impl::decodeAdsrHigh(AdsrEnvelope& adsr, uint16_t val) {
    adsr.ex().get<exSustainModeExp>().value = (val & ADSRFlags::SustainMode) ? 1 : 0;
    adsr.ex().get<exSustainIncrease>().value = (val & ADSRFlags::SustainDirection) ? 0 : 1;
    adsr.ex().get<exSustainRate>().value = (val & (ADSRFlags::SustainShiftMask | ADSRFlags::SustainStepMask)) >> 6;
    adsr.ex().get<exReleaseModeExp>().value = (val & ADSRFlags::ReleaseMode) ? 1 : 0;
    adsr.ex().get<exReleaseRate>().value = val & ADSRFlags::ReleaseShiftMask;

    // The code below is only for debug mode.

    adsr.legacy().get<SustainModeExp>().value = (val & ADSRFlags::SustainMode) ? 1 : 0;
    adsr.legacy().get<ReleaseModeExp>().value = (val & ADSRFlags::ReleaseMode) ? 1 : 0;

    // Sustain time. Very high values are often used to hold the volume until a sound stop occurs. Due to
    // the overflow checking below, the highest value reached is 94704 seconds, which is 1578 minutes, or
    // 26 hours. That is assumed to be enough; a stop that does not come within that time span is not
    // accounted for.
    uint32_t lx = (val & ADSRFlags::SustainShiftMask) >> 8;
    lx = std::min(31U, lx);
    if (lx) {
        lx = (1 << lx);
        if (lx < 2147483) {
            lx = (lx * SUSTAIN_MS) / 10000L;
        } else {
            lx = (lx / 10000L) * SUSTAIN_MS;
        }
        if (!lx) {
            lx = 1;
        }
    }
    adsr.legacy().get<SustainTime>().value = lx;

    lx = (val & ADSRFlags::ReleaseShiftMask);
    adsr.legacy().get<ReleaseVal>().value = lx;
    // Release time from 100% to 0%. Note that the release time is adjusted when a stop is coming, so at
    // that point the ADSR volume runs from the current volume to 0%.
    if (lx) {
        lx = (1 << lx);
        if (lx < 2147483) {
            lx = (lx * RELEASE_MS) / 10000L;
        } else {
            lx = (lx / 10000L) * RELEASE_MS;
        }
        if (!lx) {
            lx = 1;
        }
    }
    adsr.legacy().get<ReleaseTime>().value = lx;

    // Add/decrement flag.
    if (val & 0x4000) {
        adsr.legacy().get<SustainModeDec>().value = -1;
    } else {
        adsr.legacy().get<SustainModeDec>().value = 1;
    }
}

////////////////////////////////////////////////////////////////////////
// Write registers: called by the main emulator.
////////////////////////////////////////////////////////////////////////

// The CPU-side half of a register write. Everything a later CPU read or the ENVX walk
// needs is updated here, at the write's own cycle; the rest is queued for the mixer,
// which applies it at the matching sample (applyRegister).
void PCSX::SPU::impl::writeRegister(uint32_t reg, uint16_t val) {
    const uint32_t r = reg & 0xfff;
    const uint64_t cycle = readerCycle();
    publishHorizon(cycle);
    settleKeys(cycle);

    g_emulator->m_spuLogger->logRegWrite(r - 0xc00, val, regArea);
    const uint16_t before = std::exchange(regArea[(r - 0xc00) >> 1], val);

    if (r >= 0x0c00 && r < 0x0d80) {
        const int ch = (r >> 4) - 0xc0;
        switch (r & 0x0f) {
            case 0:
                s_chan[ch].volume.setLeft(val, shownSample(ch, cycleFor(cycle, kVolumeTaken)));
                break;
            case 2:
                s_chan[ch].volume.setRight(val, shownSample(ch, cycleFor(cycle, kVolumeTaken)));
                break;
            case 4:
                SetPitch(ch, val, cycleFor(cycle, kPitchTaken));
                if (val > before) lookForIrq(cycle);
                break;
            // The ENVX walk runs with the old rates up to this write.
            case 8:
                if (m_envelopeCheckpoint[ch].keyedOn) reconstructEnvelope(ch, cycleFor(cycle, kRatesTaken));
                decodeAdsrLow(m_adsrShadow[ch], val);
                if (ch + 1 < MAXCHAN && m_fmodShadow[ch + 1]) lookForIrq(cycle);
                break;
            case 10:
                if (m_envelopeCheckpoint[ch].keyedOn) reconstructEnvelope(ch, cycleFor(cycle, kRatesTaken));
                decodeAdsrHigh(m_adsrShadow[ch], val);
                if (ch + 1 < MAXCHAN && m_fmodShadow[ch + 1]) lookForIrq(cycle);
                break;
            case 12:
                SetEnvelope(ch, val, cycle);
                if (ch + 1 < MAXCHAN && m_fmodShadow[ch + 1]) lookForIrq(cycle);
                break;
            case 6:
                // Logged post-truncation, with the raw register value kept alongside, so a game
                // setting a start address off the block grid stays visible.
                g_emulator->m_spuLogger->log(SPULogger::Kind::VoiceStart, (uint32_t)((val << 3) & ~0xf), 0, val, ch);
                moveKeyOn(ch, cycle);
                lookForIrq(cycle);
                break;
            case 14: {
                lookForIrq(cycle);
                g_emulator->m_spuLogger->log(SPULogger::Kind::VoiceLoop, (uint32_t)((val << 3) & ~0xf), 0, val, ch);
                moveLoop(ch, cycle, uint32_t(val) << 3);
            } break;
        }
    } else {
        switch (r) {
            case H_SPUaddr:
                setTransferAddress((uint32_t)val * 8, cycle);
                g_emulator->m_spuLogger->log(SPULogger::Kind::TransferAddr, spuAddr, 0, val);
                return;

            case H_SPUdata:
                pushFifo(val, cycle);
                return;

            case H_SPUctrl:
                setEnabled(val & ControlFlags::Enable, cycle);
                setTransferMode(val, cycle);
                if (cycleToSample(cycle) != cycleToSample(m_ctrlCycle)) m_ctrlBefore = m_ctrlShadow;
                m_ctrlCycle = cycle;
                m_ctrlShadow = val;
                if (!irqEnabled(val)) m_irqAcksPending++;
                if (m_dmaWaiting) dma4Resume();
                lookForIrq(cycle);
                armEvents();
                break;

            case H_SPUmvolL:
                m_mainVolume.setLeft(val, mixedSample(cycle, kMixLeftCycle));
                break;
            case H_SPUmvolR:
                m_mainVolume.setRight(val, mixedSample(cycle, kMixRightCycle));
                break;

            case H_SPUirqAddr:
                spuIrq = val;
                lookForIrq(cycle);
                armEvents();
                break;

            // SPUSTAT is read-only: a write changes nothing, the IRQ9 flag included.
            case H_SPUstat:
                return;
            case H_SPUReverbAddr:
                // The mixer applies the base later; log the byte offset it will settle on.
                g_emulator->m_spuLogger->log(SPULogger::Kind::ReverbAddr, (uint32_t)val << 3, 0, val);
                lookForIrq(cycle);
                break;

            // CD audio volume: the mixer applies it to the CD input (applyRegister).
            case H_CDLeft:
                iLeftXAVol = val & 0x7fff;
                if (cddavCallback) {
                    cddavCallback(0, val);
                }
                break;

            case H_CDRight:
                iRightXAVol = val & 0x7fff;
                if (cddavCallback) {
                    cddavCallback(1, val);
                }
                break;

            case H_SPUon1:
            case H_SPUon2:
            case H_SPUoff1:
            case H_SPUoff2:
                writeKeys(r, val, cycle);
                if (r == H_SPUon1 || r == H_SPUon2) lookForIrq(cycle);
                break;
            case H_FMod1:
                FModOn(0, 16, val, cycle);
                lookForIrq(cycle);
                break;
            case H_FMod2:
                FModOn(16, 24, val, cycle);
                lookForIrq(cycle);
                break;
            case H_Noise1:
            case H_Noise2:
                // It can change the pitch of a modulated voice.
                lookForIrq(cycle);
                break;
            default:
                if (r >= H_Reverb && r < H_Reverb + 0x40) lookForIrq(cycle);
                break;
        }
    }

    pushEvent(cycle, r, val);
}

// The mixer-side half of a register write, run on the mixer thread when the write comes due
// (or on the CPU thread with the mixer stopped).
// The mixer-side half of a main volume or CD volume write. Returns false for any other register.
bool PCSX::SPU::impl::applyMixVolume(uint32_t r, uint16_t val) {
    switch (r) {
        case H_SPUmvolL:
            m_mainVolume.applyLeft(val);
            m_mainLeftWritten = true;
            return true;
        case H_SPUmvolR:
            m_mainVolume.applyRight(val);
            m_mainRightWritten = true;
            return true;
        case H_CDLeft:
            m_cdVolumeLeft = static_cast<int16_t>(val);
            m_cdLeftWritten = true;
            return true;
        case H_CDRight:
            m_cdVolumeRight = static_cast<int16_t>(val);
            m_cdRightWritten = true;
            return true;
    }
    return false;
}

void PCSX::SPU::impl::applyRegister(uint32_t reg, uint16_t val, int phase) {
    const uint32_t r = reg & 0xfff;
    const unsigned turns = phase == kTooLate ? kAllTurns : turnsTakenAt(phase);
    const unsigned rates = phase == kTooLate ? kAllTurns : turnsTakenAt(phase, kRatesTaken);
    // What counts for one voice after the other, for those whose turn is still to come now, and for the
    // others a sample later.
    const auto forVoices = [&](unsigned done) {
        const uint32_t taken = (1u << std::min<unsigned>(done, MAXCHAN)) - 1;
        applyLate({m_mixPos, r, val, ~taken});
        if (taken) m_late.push_back({m_mixPos + 1, r, val, taken});
    };

    // Check if this is one of the voice configuration registers.
    if (r >= 0x0c00 && r < 0x0d80) {
        // Figure out which voice it is.
        int ch = (r >> 4) - 0xc0;
        const auto isBefore = [&](Taken what) {
            return phase != kTooLate && static_cast<unsigned>(ch) >= turnsTakenAt(phase, what);
        };
        switch (r & 0x0f) {
            // Left volume.
            case 0:
            // Right volume.
            case 2:
                m_late.push_back({m_mixPos + (isBefore(kVolumeTaken) ? 1 : 2), r, val});
                break;
            // Pitch.
            case 4:
                SetPitchApply(ch, val, isBefore(kPitchTaken));
                break;
            // Sample start address, and the loop address.
            case 6:
            case 14:
                if (phase != kTooLate && isAddressLate(ch, phase)) {
                    m_late.push_back({m_mixPos + 1, r, val});
                } else if (phase != kTooLate && isAddressEarly(ch, phase)) {
                    applyAddressBefore(ch, r, val);
                } else {
                    applyAddress(ch, r, val);
                }
                break;
            // Attack/Decay/Sustain/Release (ADSR).
            case 8:
                rewriteRates(ch, isBefore(kRatesTaken), [&](AdsrEnvelope& adsr) { decodeAdsrLow(adsr, val); });
                break;
            case 10:
                rewriteRates(ch, isBefore(kRatesTaken), [&](AdsrEnvelope& adsr) { decodeAdsrHigh(adsr, val); });
                break;
            // ENVX. A voice released down to 0 is heard again, one that was killed is not.
            case 12: {
                auto& voice = s_chan[ch];
                if (voice.adsr.killed()) break;
                if (voice.data.get<Chan::New>().value || voice.adpcm.startupDelayActive()) break;
                if (!voice.adpcm.start() || !voice.adpcm.curr()) break;
                rewriteEnvelope(ch, val, isBefore(kRatesTaken));
            } break;
        }

        return;
    }

    if (r == H_SPUmvolL || r == H_SPUmvolR) {
        const bool taken = phase >= (r == H_SPUmvolL ? kMixLeftCycle : kMixRightCycle);
        m_late.push_back({m_mixPos + kMainHeardAfter + (taken ? 1 : 0), r, val});
        return;
    }
    if (r == H_SPUrvolL || r == H_SPUrvolR || r == H_CDLeft || r == H_CDRight) {
        const LateWrite write{m_mixPos + 1, r, val};
        phase >= takenCycle(r) ? m_late.push_back(write) : applyLate(write);
        return;
    }
    if (r == H_SPUReverbAddr || (r >= H_Reverb && r < H_Reverb + 64)) {
        // In the middle of the unit's turn or after it. The unit takes it when it comes to that place.
        if (phase >= ReverbUnit::kFirstCycle) {
            m_late.push_back({m_mixPos + 1, r, val, LateWrite::ToReverb, phase});
        } else {
            m_reverb.write(r, val);
        }
        return;
    }

    switch (r) {
        case H_SPUctrl: {
            // Writing IRQ9 Enable = 0 is the acknowledge: only that, or SPU Enable = 0, clears
            // the SPUSTAT flag, and having both at 1 again re-arms the interrupt. One that is still to show
            // is gone too (SCPH-1001, 5501, 7001).
            if (!irqEnabled(val)) {
                spuStat &= ~StatusFlags::IRQFlag;
                for (auto& voice : s_chan) voice.adpcm.setIrqPending(false);
            }
            switchVoices(val, turns);
            spuCtrl = val;
            // Bit 14 cuts the reverb input after the last voice, and the mix where main volume is taken. Bit 7 lets
            // the reverb unit write.
            const auto put = [&](uint32_t where, bool taken) {
                const LateWrite write{m_mixPos + (taken ? 1 : 0), r, val, where};
                taken ? m_late.push_back(write) : applyLate(write);
            };
            put(LateWrite::Send, turns >= kAllTurns);
            put(LateWrite::MixLeft, phase >= kMixLeftCycle);
            put(LateWrite::MixRight, phase >= kMixRightCycle);
            if (phase >= ReverbUnit::kFirstCycle) {
                m_late.push_back({m_mixPos + 1, r, val, LateWrite::ToReverb, phase});
            } else {
                m_reverb.write(r, val);
            }
            if (!irqEnabled(val)) m_irqAcksPending--;
            m_noise.setClock((spuCtrl & (ControlFlags::NoiseShiftMask | ControlFlags::NoiseStepMask)) >> 8);
            break;
        }

        case H_SPUirqAddr:
            irqAddress = spuRamBase + ((uint32_t)val << 3);
            break;

        case H_ExtLeft:
            break;

        case H_ExtRight:
            break;

        // ENDX. A write clears all 16 bits, whatever the value (SCPH-1001, 5501, 7001).
        case H_SPUMute1:
            spuEndx &= 0xffff0000;
            break;

        case H_SPUMute2:
            spuEndx &= 0xffff;
            break;

        case H_SPUon1:
        case H_SPUon2:
        case H_SPUoff1:
        case H_SPUoff2:
            m_keys.half(r) = val;
            m_keysPending = true;
            break;

        case H_FMod1:
            FModOnApply(0, 16, val, rates);
            break;

        case H_FMod2:
            FModOnApply(16, 24, val, rates);
            break;

        case H_Noise1:
        case H_Noise2: {
            const unsigned first = r == H_Noise2 ? 16 : 0;
            const uint32_t mask = first ? 0xff0000 : 0xffff;
            const uint32_t taken = (m_noiseTaken & ~mask) | ((uint32_t(val) << first) & mask);
            const uint32_t changed = taken ^ m_noiseTaken;
            m_noiseTaken = taken;
            forVoices(turns);
            // What a voice puts out modulates the one above.
            for (unsigned ch = first; ch < first + 16 && ch + 1 < MAXCHAN; ch++) {
                if (!(changed & (1u << ch))) continue;
                if (!(s_chan[ch].data.get<Chan::FMod>().value & static_cast<int>(FModRole::Source))) continue;
                redoSteps(ch + 1, ch >= turns);
            }
            break;
        }
        case H_RVBon1:
        case H_RVBon2:
            forVoices(rates);
            break;
    }
}

////////////////////////////////////////////////////////////////////////
// Read register: called by the main emulator.
////////////////////////////////////////////////////////////////////////

uint16_t PCSX::SPU::impl::readRegister(uint32_t reg) {
    const uint32_t r = reg & 0xfff;

    // VOLXL/VOLXR: the current per-voice volume, answered at the reader's cycle.
    if (r >= 0x0e00 && r < 0x0e60) {
        const int ch = (r - 0x0e00) >> 2;
        const uint64_t now = shownSample(ch, readerCycle());
        const uint16_t volx = (r & 2) ? s_chan[ch].volume.currentRight(now) : s_chan[ch].volume.currentLeft(now);
        return volx;
    }

    if (r >= 0x0c00 && r < 0x0d80) {
        switch (r & 0x0f) {
            // Get the ADSR volume.
            case 12: {
                const int ch = (r >> 4) - 0xc0;

                // ENVX is the live envelope level and nothing else (up to 7FFFh). A voice that
                // has been keyed on but has not stepped its envelope yet reads 0, exactly
                // like an idle one - software keys on and then spins on ENVX until it goes
                // nonzero to synchronise with the SPU's own sample clock. The old "started
                // but not processed, return 1" fudge broke that: the spin exited at key-on
                // instead of at the first envelope step, so every subsequent read landed one
                // envelope period early.
                //
                // Answered at the READER'S cycle, not from the live value. The live
                // value is wherever the SPU thread's batch loop happened to be, which
                // is why the same assertion reads a different number every run.
                settleKeys(readerCycle());
                const uint16_t envx = reconstructEnvelope(ch, readerCycle());
                return envx;
            }

            // Get the loop address.
            case 14: {
                const int ch = (r >> 4) - 0xc0;
                if (isLoopWaiting(ch, readerCycle())) return regArea[(r - 0xc00) >> 1];
                // The mixer latches this from the sample data as it plays.
                catchUp(readerCycle());
                // One that the voice has yet to take reads back all the same.
                const uint32_t loop = repeatAddress(ch);
                return loop == EnvelopeCheckpoint::kNoLoop ? 0 : uint16_t(loop >> 3);
            }
        }
    }

    switch (r) {
        // ENDX low 16 voices (read-only).
        // ENDX is latched by the mixer as each voice reads an end block.
        case H_SPUMute1:
            catchUp(readerCycle());
            return (uint16_t)(spuEndx & 0xffff);

        // ENDX high 8 voices (read-only).
        case H_SPUMute2:
            catchUp(readerCycle());
            return (uint16_t)((spuEndx >> 16) & 0xff);

        case H_SPUctrl: {
            const uint16_t ctrl = readCtrl();
            return ctrl;
        }

        case H_SPUstat: {
            // Bit 11 (CBIndex) is reconstructed on the SAME clock as ENVX above, and
            // that pairing is the load-bearing part. Guests sync their ENVX polls on
            // this bit's edges, so if the two come off different clocks the read
            // INSTANT is chosen by one ruler and the read VALUE computed against
            // another. The SPU thread's own copy of this bit advances a whole NSSIZE
            // batch at a time (spu.cc, capBufVoiceIndex), so an edge it publishes can
            // sit up to 45 samples from the true 0x100-sample boundary.
            // Bit 6 (the IRQ9 flag) is the mixer's. If a CTRL write that clears it has not reached the
            // mixer yet, wait for it. While IRQ9 is enabled and the flag is clear, wait for the mixer too:
            // the flag has to rise at the cycle the voice reaches the IRQ address, not whenever the mixer
            // thread gets there in host time.
            // Otherwise SPUSTAT is polled freely.
            if (m_irqAcksPending.load() || (irqEnabled(readCtrl()) && !(spuStat & StatusFlags::IRQFlag))) {
                catchUp(readerCycle());
            }
            raiseTransferIrq(readerCycle());
            const uint64_t half = cycleToSample(readerCycle()) % kCaptureRegionSamples;
            uint16_t stat = (spuStat & StatusFlags::IRQFlag) | transferStatus(readerCycle());
            if (half & kCaptureHalfMarker) {
                stat |= StatusFlags::CBIndex;
            } else {
                stat &= ~StatusFlags::CBIndex;
            }
            return stat;
        }

        // The transfer address and the data port read back what the CPU wrote there last. No read goes to
        // sound RAM, whatever the transfer mode (SCPH-1001, SCPH-5501, SCPH-7001).
        case H_SPUaddr:
        case H_SPUdata:
            break;

        case H_SPUirqAddr:
            return spuIrq;

        // Main volume as it is now, a sweep's level included.
        case H_SPUmvolxL:
            return m_mainVolume.currentLeft(mixedSample(readerCycle(), kMixLeftCycle));
        case H_SPUmvolxR:
            return m_mainVolume.currentRight(mixedSample(readerCycle(), kMixRightCycle));
    }

    return regArea[(r - 0xc00) >> 1];
}

uint16_t& PCSX::SPU::impl::Keys::half(uint32_t reg) {
    switch (reg) {
        case H_SPUon1:
            return on[0];
        case H_SPUon2:
            return on[1];
        case H_SPUoff1:
            return off[0];
        default:
            return off[1];
    }
}

// Mixer side: the SPU's look at KON and KOFF. A voice in both is keyed on.
void PCSX::SPU::impl::latchKeys() {
    if (!m_keysPending) return;
    SoundOffApply(0, 16, m_keys.off[0]);
    SoundOffApply(16, 24, m_keys.off[1]);
    SoundOnApply(0, 16, m_keys.on[0]);
    SoundOnApply(16, 24, m_keys.on[1]);
    m_keys = {};
    m_keysPending = false;
}

// CPU side of KON and KOFF.
void PCSX::SPU::impl::writeKeys(uint32_t reg, uint16_t val, uint64_t cycle) {
    if (!m_keySlot.pending) {
        m_keySlot = {};
        m_keySlot.pending = true;
    }
    m_keySlot.cycle = cycle;
    m_keySlot.keys.half(reg) = val;
    if (!val) return;
    if (reg == H_SPUon1 || reg == H_SPUon2) {
        // The repeat address is latched by the mixer from the sample data, so bring it up to here
        // before reading that.
        catchUp(cycle);
        readRepeatAddresses();
    }
    logKeys(reg, val, cycle);
}

void PCSX::SPU::impl::readRepeatAddresses() {
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        m_keySlot.loop[ch] = repeatAddress(ch);
    }
}

uint32_t PCSX::SPU::impl::repeatAddress(int ch) const {
    const uint32_t reg = 0xc0e + ch * 0x10;
    const auto late = std::find_if(m_late.rbegin(), m_late.rend(), [reg](const auto& w) { return w.reg == reg; });
    if (late != m_late.rend()) return uint32_t(late->value) << 3;
    const uint8_t* loop = s_chan[ch].adpcm.loop();
    return loop ? uint32_t(loop - spuRamBase) : EnvelopeCheckpoint::kNoLoop;
}

bool PCSX::SPU::impl::keysLookedAt(uint64_t cycle) const {
    return sampleAfter(cycle) >= AdpcmDecoder::keyOnServiceSample(sampleAfter(m_keySlot.cycle));
}

// Has the ENVX walks take the keys written last, if the SPU has looked at them by `cycle`.
void PCSX::SPU::impl::settleKeys(uint64_t cycle) {
    if (!m_keySlot.pending || !keysLookedAt(cycle)) return;
    m_keySlot.pending = false;
    const auto& keys = m_keySlot.keys;
    if (keys.on[0] || keys.on[1]) {
        // The old note of a voice may have come to a loop start since the write.
        catchUp(cycle);
        const uint64_t service = AdpcmDecoder::keyOnServiceSample(sampleAfter(m_keySlot.cycle));
        for (unsigned ch = 0; ch < MAXCHAN; ch++) {
            const auto& started = m_started[ch];
            if (started.sample + 1 == service) m_keySlot.loop[ch] = started.loop;
        }
    }
    SoundOff(0, 16, keys.off[0], m_keySlot.cycle);
    SoundOff(16, 24, keys.off[1], m_keySlot.cycle);
    SoundOn(0, 16, keys.on[0], m_keySlot.cycle);
    SoundOn(16, 24, keys.on[1], m_keySlot.cycle);
}

// Before sound RAM changes: the ENVX walks go by the headers the voices have read, not by new ones.
void PCSX::SPU::impl::settleWalks(uint64_t cycle) {
    settleKeys(cycle);
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        const auto& cp = m_envelopeCheckpoint[ch];
        if (cp.keyedOn && !cp.ended && !cp.untracked) walkToMixer(ch, cycle);
    }
}

// A start address written right after a key-on still counts. The ENVX walk has not left the first
// block then. A header the voice has fetched at the old address may have moved the repeat address.
void PCSX::SPU::impl::moveKeyOn(int ch, uint64_t cycle) {
    auto& cp = m_envelopeCheckpoint[ch];
    const uint64_t taken = addressTaken(ch, cycle);
    if (!cp.keyedOn || taken >= cp.serviceSample + AdpcmDecoder::kKeyOnStartReads) return;
    const uint64_t next = std::min(taken, sampleAfter(cycle));
    if (cycle >= cp.keyOnCycle) walkReadoutTo(ch, next - 1);
    // One from the sample before counts by now.
    takeLateAddresses(cp, next);
    cp.keyOnBlock = startAddress(ch);
    cp.lateStart = {taken, cp.keyOnBlock};
    takeLateAddresses(cp, next);
    // With the header of that sample read already (settleWalks), it is read again.
    if (taken < cp.serviceSample || cp.next() <= taken) return;
    cp.loop = cp.loopBefore;
    latchHeader(cp);
}

// The ENVX walk's side of a repeat address write.
void PCSX::SPU::impl::moveLoop(int ch, uint64_t cycle, uint32_t address) {
    m_keySlot.loop[ch] = address;
    m_loopWritten[ch] = cycle + 1;
    auto& cp = m_envelopeCheckpoint[ch];
    if (!cp.keyedOn) return;
    const uint64_t taken = addressTaken(ch, cycle), next = std::min(taken, sampleAfter(cycle));
    if (cycle >= cp.keyOnCycle) walkReadoutTo(ch, next - 1);
    takeLateAddresses(cp, next);
    cp.lateLoop = {taken, address};
    takeLateAddresses(cp, next);
    // The same as in applyAddressBefore(), if the walk has been there already (settleWalks).
    if (taken < cp.serviceSample || cp.next() <= taken) return;
    if (taken < cp.serviceSample + AdpcmDecoder::kKeyOnHeaderFetches) {
        cp.loopBefore = cp.loop;
        latchHeader(cp);
    } else if (cp.jumped) {
        cp.block = address & ~0xf;
        cp.group = address & AdpcmDecoder::kHalfBlock ? AdpcmDecoder::kMidwayGroup + 1 : 1;
    }
}

bool PCSX::SPU::impl::keysIgnored(int ch, uint64_t cycle) const {
    const auto& cp = m_envelopeCheckpoint[ch];
    return cp.keyedOn && AdpcmDecoder::keyIgnored(sampleAfter(cycle), cp.serviceSample);
}

// One entry per voice and slot, at the write, for the keys the voice will not ignore.
void PCSX::SPU::impl::logKeys(uint32_t reg, uint16_t val, uint64_t cycle) {
    const bool on = reg == H_SPUon1 || reg == H_SPUon2;
    uint32_t& logged = on ? m_keySlot.loggedOn : m_keySlot.loggedOff;
    const uint32_t voices = (reg == H_SPUon2 || reg == H_SPUoff2 ? uint32_t(val & 0xff) << 16 : val) & ~logged;
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        if (!(voices & (1u << ch)) || keysIgnored(ch, cycle)) continue;
        const auto& cp = m_envelopeCheckpoint[ch];
        if (on) {
            const uint32_t loop = m_keySlot.loop[ch];
            // It carries the block the voice is about to decode from: the only sample entry point
            // that is ground truth rather than inference. The value is the pitch the voice starts
            // at, and the loop is where a sample with no loop-start flag of its own will repeat to
            // unless the game moves it. Either address can be in the middle of the block.
            g_emulator->m_spuLogger->logKeyOn(startAddress(ch) & ~0xf, m_pitchShadow[ch],
                                              loop == EnvelopeCheckpoint::kNoLoop ? SPULogger::c_noLoop : loop & ~0xf,
                                              ch);
        } else {
            if (!cp.keyedOn || cp.keyOffCycle) continue;
            // The decode cursor belongs to the mixer thread; the released sample is named by the
            // start address it was keyed on with.
            g_emulator->m_spuLogger->log(SPULogger::Kind::KeyOff, cp.keyOnBlock & ~0xf, 0, 0, ch);
        }
        logged |= 1u << ch;
    }
}

// Start ADSR for voices [start, end] depending on val. CPU side: stamp the ENVX walk.
void PCSX::SPU::impl::SoundOn(int start, int end, uint16_t val, uint64_t cycle) {
    for (int ch = start; ch < end; ch++, val >>= 1) {
        if (!(val & 1) || keysIgnored(ch, cycle)) continue;
        // Everything the read-time reconstruction does is measured from this cycle.
        auto& cp = m_envelopeCheckpoint[ch];
        cp.keyOnBlock = startAddress(ch);
        cp.keyOnLoop = m_keySlot.loop[ch];
        cp.keyOnCycle = cycle;
        cp.serviceSample = AdpcmDecoder::keyOnServiceSample(sampleAfter(cycle));
        cp.keyOffCycle = 0;
        cp.keyedOn = true;
        cp.cachedSample = 0;
        cp.cachedState = 0;  // AdsrEnvelope's Attack
        cp.cachedVol = cp.volBefore = 0;
        cp.cachedOn = true;
        resetReadoutWalk(ch);
    }
}

// Mixer side of KEY ON: the voice starts at this sample.
void PCSX::SPU::impl::SoundOnApply(int start, int end, uint16_t val) {
    for (int ch = start; ch < end; ch++, val >>= 1) {
        if ((val & 1) && s_chan[ch].adpcm.start()) {
            if (s_chan[ch].data.get<Chan::New>().value || s_chan[ch].adpcm.ignoresKeys()) continue;
            s_chan[ch].data.get<Chan::New>().value = true;
            // Bitfield for faster testing.
            newChannelMask |= (1 << ch);
        }
    }
}

// Stop sound for voices [start, end] if the corresponding bit in val is set to 1.
void PCSX::SPU::impl::SoundOffApply(int start, int end, uint16_t val) {
    for (int ch = start; ch < end; ch++, val >>= 1) {
        if ((val & 1) && !s_chan[ch].data.get<Chan::New>().value && !s_chan[ch].adpcm.ignoresKeys()) {
            s_chan[ch].data.get<Chan::Stop>().value = true;
        }
    }
}

// CPU side of KEY OFF. Release is a state transition at a known cycle, so the reconstruction walk can
// cross it. First key-off after a key-on wins; a repeat is not a second transition. SoundOn clears this.
void PCSX::SPU::impl::SoundOff(int start, int end, uint16_t val, uint64_t cycle) {
    for (int ch = start; ch < end; ch++, val >>= 1) {
        auto& cp = m_envelopeCheckpoint[ch];
        if ((val & 1) && cp.keyedOn && !cp.keyOffCycle && !keysIgnored(ch, cycle)) cp.keyOffCycle = cycle;
    }
}

// Set pitch modulation for voices [start, end] depending on val.
// CPU side of pitch modulation: the shadow the ENVX walk reads.
void PCSX::SPU::impl::FModOn(int start, int end, uint16_t val, uint64_t cycle) {
    for (int ch = start; ch < end; ch++, val >>= 1) {
        if (val & 1) {
            // Pitch modulation does not work for voice 0.
            if (ch > 0) {
                // Sound channel. Its ADPCM position stops being knowable to the ENVX walk,
                // so bring the walk up to this write first: an end block reached before it
                // still stops the voice.
                auto& cp = m_envelopeCheckpoint[ch];
                if (cp.keyedOn && !cp.untracked && m_fmodShadow[ch] != 1) reconstructEnvelope(ch, cycle);
                m_fmodShadow[ch] = 1;
                if (cp.keyedOn) cp.untracked = true;
            }
        } else {
            // A target that was modulated during this play stays untracked until its next KEY ON.
            m_fmodShadow[ch] = 0;
        }
    }
}

// Set pitch modulation for voices [start, end] depending on val. The FMod field is a
// bit set (see FModRole): bit 0 is this voice's own PMON bit, bit 1 says the next voice
// has its PMON bit set and reads this voice's output. A voice in the middle of a chain
// carries both. Each PMON write only covers half the voices, so the source bits are
// rebuilt from the target bits of all voices afterwards.
void PCSX::SPU::impl::FModOnApply(int start, int end, uint16_t val, unsigned turns) {
    uint32_t changed = 0;
    for (int ch = start; ch < end; ch++, val >>= 1) {
        auto& fmod = s_chan[ch].data.get<Chan::FMod>().value;
        // Pitch modulation does not work for voice 0.
        const bool target = (val & 1) && ch > 0;
        if (target != ((fmod & static_cast<int>(FModRole::Target)) != 0)) changed |= 1u << ch;
        if (!target && (fmod & static_cast<int>(FModRole::Target))) {
            // Back to the programmed pitch: the modulated one would otherwise stick
            // until the next pitch write.
            auto& voice = s_chan[ch];
            int NP = (44100L * Interpolator::clampPitch(voice.data.get<Chan::RawPitch>().value)) / 4096L;
            if (NP < 1) NP = 1;
            voice.data.get<Chan::ActFreq>().value = NP;
            voice.data.get<Chan::UsedFreq>().value = 0;
        }
        fmod = (fmod & ~static_cast<int>(FModRole::Target)) | (target ? static_cast<int>(FModRole::Target) : 0);
    }
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        auto& fmod = s_chan[ch].data.get<Chan::FMod>().value;
        const bool source =
            ch + 1 < MAXCHAN && (s_chan[ch + 1].data.get<Chan::FMod>().value & static_cast<int>(FModRole::Target));
        fmod = (fmod & static_cast<int>(FModRole::Target)) | (source ? static_cast<int>(FModRole::Source) : 0);
    }
    for (int ch = start; ch < end; ch++) {
        // The SPU takes the bit at the turn of the voice below, which is the one that modulates.
        if (changed & (1u << ch)) redoSteps(ch, static_cast<unsigned>(ch) > turns);
    }
}

// The registers that decide what becomes of a sample that is about to be heard.
void PCSX::SPU::impl::applyLate(const LateWrite& write) {
    const uint32_t r = write.reg;
    if (write.voices == LateWrite::ToReverb || r == H_SPUrvolL || r == H_SPUrvolR) {
        m_reverb.write(r, write.value);
        return;
    }
    if (r < 0x0d80) {
        const int ch = (r >> 4) - 0xc0;
        if ((r & 0x0f) >= 6) {
            applyAddress(ch, r, write.value);
            return;
        }
        auto& volume = s_chan[ch].volume;
        (r & 0x0f) ? volume.applyRight(write.value) : volume.applyLeft(write.value);
        return;
    }
    if (r == H_SPUctrl) {
        const bool unmuted = write.value & ControlFlags::Mute;
        if (write.voices & LateWrite::Send) m_sends = unmuted;
        if (write.voices & LateWrite::MixLeft) m_mixesLeft = unmuted;
        if (write.voices & LateWrite::MixRight) m_mixesRight = unmuted;
        return;
    }
    if (applyMixVolume(r, write.value)) return;
    const bool noise = r == H_Noise1 || r == H_Noise2;
    const unsigned first = r == H_Noise2 || r == H_RVBon2 ? 16 : 0;
    for (unsigned ch = first; ch < std::min(first + 16, unsigned(MAXCHAN)); ch++) {
        if (!(write.voices & (1u << ch))) continue;
        auto& data = s_chan[ch].data;
        (noise ? data.get<Chan::Noise>().value : data.get<Chan::Reverb>().value) = (write.value >> (ch - first)) & 1;
    }
}

// A voice's start or repeat address. Both can be in the middle of a block, see AdpcmDecoder.
void PCSX::SPU::impl::applyAddress(int ch, uint32_t r, uint16_t val) {
    auto& voice = s_chan[ch];
    uint8_t* address = spuRamBase + (uint32_t(val) << 3);
    if ((r & 0x0f) == 6) {
        voice.adpcm.setStart(address);
        return;
    }
    voice.adpcm.setLoop(address);
    // Until a new voice's third header fetch, the next loop-start flag still wins.
    if (!voice.data.get<Chan::New>().value && voice.adpcm.repeatWriteLatches()) {
        voice.data.get<Chan::IgnoreLoop>().value = true;
    }
}

// The same for one that the voice took in the sample before, which is mixed already. What it read there by the old
// address is read again.
void PCSX::SPU::impl::applyAddressBefore(int ch, uint32_t r, uint16_t val) {
    auto& voice = s_chan[ch];
    auto& adpcm = voice.adpcm;
    uint8_t* address = spuRamBase + (uint32_t(val) << 3);
    auto& ignoreLoop = voice.data.get<Chan::IgnoreLoop>().value;
    const bool isNew = voice.data.get<Chan::New>().value;
    // Which header fetch of a key-on it was, if any.
    const int fetch = isNew ? -1 : adpcm.lastHeaderFetch();
    if ((r & 0x0f) == 6) {
        adpcm.setStart(address);
        if (fetch < 0 || fetch >= AdpcmDecoder::kKeyOnStartReads || adpcm.curr() == address) return;
        adpcm.setCurr(address);
        adpcm.setBlock(address);
        startOverlay(&voice);
        adpcm.setLoop(adpcm.loopBeforeFetch());
        adpcm.latchHeader(spuRamBase, ignoreLoop);
    } else if (fetch >= 0) {
        adpcm.setLoop(address);
        adpcm.latchHeader(spuRamBase, ignoreLoop);
        return;
    } else {
        adpcm.setLoop(address);
        if (!isNew && adpcm.repeatWriteLatches()) ignoreLoop = true;
        if (!isNew && adpcm.readsNoSamples()) {
            if (!adpcm.readForOldNote()) return;
            // The interrupt of that read is left to come, and the new note starts with its samples for the filter.
            auto old = adpcm;
            if (old.jumpAgain(spuRamBase) < 0) return;
            adpcm.takeRing(old);
            adpcm.setIrqPending(irqEnabled(spuCtrl) && old.reads(irqAddress));
            return;
        }
        const int taken = adpcm.jumpAgain(spuRamBase);
        if (taken < 0) return;
        const int interpolation = settings.get<Interpolation>();
        for (int i = 0; i < taken; i++) voice.interp.storeAgain(taken - 1 - i, adpcm.lastRead(i));
        if (taken && m_unheard[ch].steps) {
            m_unheard[ch].sample[1] = voice.interp.valueBefore(1, interpolation);
            if (voice.data.get<Chan::FMod>().value & static_cast<int>(FModRole::Source)) redoSteps(ch + 1, false);
        }
    }
    watchVoiceIrq(&voice);
}

// ENVX. The voice's next turn uses the level as it is written, and steps from it after that.
void PCSX::SPU::impl::rewriteEnvelope(int ch, uint16_t val, bool before) {
    auto& voice = s_chan[ch];
    auto& unheard = m_unheard[ch];
    auto& on = voice.data.get<Chan::On>().value;
    // Before the turn, the step of the sample before is still to come.
    const int count = !unheard.steps ? 0 : before ? 2 : 1;
    if (!on) {
        for (int i = 1; i <= count; i++) {
            unheard.sample[kHeardAfter - i] = voice.interp.valueBefore(i, settings.get<Interpolation>());
            unheard.overlay[kHeardAfter - i] = Unheard::kNoOverlay;
        }
    }
    on = true;
    if (count > 1) voice.adsr.restore(unheard.state, voice.adsr.level());
    voice.adsr.setLevel(static_cast<int16_t>(val));
    if (count == 0) return;
    unheard.envelope[kHeardAfter - count] = static_cast<int16_t>(val);
    if (count > 1) {
        unheard.state = voice.adsr.state();
        unheard.envelope[1] = voice.adsr.step(false, on, m_mixPos - 1);
    }
    if (voice.data.get<Chan::FMod>().value & static_cast<int>(FModRole::Source)) redoSteps(ch + 1, count > 1);
}

// SPUCNT bit 15 before the voice's turn: the sample before has no envelope either.
void PCSX::SPU::impl::stopVoice(int ch) {
    auto& voice = s_chan[ch];
    auto& unheard = m_unheard[ch];
    const auto& adpcm = voice.adpcm;
    m_wasOff |= 1u << ch;
    // A key-on the SPU has yet to look at is not there to stop.
    if (voice.data.get<Chan::New>().value) return;
    // Where it was in that sample.
    const int fetch = adpcm.keyOnAge() - adpcm.keyOnService() - 1;
    if (adpcm.startupDelayActive() && fetch < 0) return;
    if (!unheard.steps && fetch < AdpcmDecoder::kKeyOnSilentSamples) {
        stopStart(&voice, fetch, (m_wasOffBefore >> ch) & 1, true);
        return;
    }
    voice.adsr.kill();
    if (!unheard.steps) return;
    unheard.envelope[kHeardAfter - 1] = 0;
    if (voice.data.get<Chan::FMod>().value & static_cast<int>(FModRole::Source)) redoSteps(ch + 1, false);
}

// The same for one that is starting, `fetch` samples after the service. `advanced` if it has gone on from there.
void PCSX::SPU::impl::stopStart(SPUCHAN* voice, int fetch, bool offBefore, bool advanced) {
    if (voice->adsr.killed()) return;
    voice->adsr.kill();
    const int start = AdpcmDecoder::kKeyOnSilentSamples - AdpcmDecoder::kKeyOnReadoutLead;
    if (fetch < start || (fetch == start && !advanced)) {
        voice->adpcm.keepPlace(true);
        // The turn before this one was the last to set it back. The position is the one of the turn after this.
        if (fetch > 0 || !offBefore) {
            voice->adpcm.setBack(Interpolator::window(settings.get<Interpolation>()));
            voice->interp.setBack(advanced ? 3 : 2);
        }
        return;
    }
    // The readout runs already.
    const int32_t step = voice->interp.lastStep();
    moveInRing(voice, fetch == start ? step : 0, step);
}

void PCSX::SPU::impl::moveInRing(SPUCHAN* voice, int64_t placeBefore, int32_t step) {
    voice->interp.shift(AdpcmDecoder::shift(placeBefore, step));
}

// SPUCNT bit 15, before the rest of spuCtrl. It stops the voices whose turn comes while it is 0.
void PCSX::SPU::impl::switchVoices(uint16_t val, unsigned turns) {
    if (!((spuCtrl ^ val) & ControlFlags::Enable)) return;
    const unsigned next = std::min<unsigned>(turns, MAXCHAN);
    if (val & ControlFlags::Enable) {
        stopVoices(next);
    } else {
        m_stopFrom = next;
    }
    spuCtrl ^= ControlFlags::Enable;
}

void PCSX::SPU::impl::stopVoices(unsigned end) {
    for (unsigned ch = m_stopFrom; ch < end; ch++) stopVoice(ch);
    m_stopFrom = MAXCHAN;
}

// The ADSR registers. The envelope of the sample before has stepped already, and does so again if the write
// came before the voice's turn.
template <typename Decode>
void PCSX::SPU::impl::rewriteRates(int ch, bool before, Decode decode) {
    auto& voice = s_chan[ch];
    auto& unheard = m_unheard[ch];
    auto& on = voice.data.get<Chan::On>().value;
    decode(voice.adsr);
    if (!before || !unheard.steps || !on || voice.adsr.killed() || voice.data.get<Chan::New>().value) return;
    voice.adsr.restore(unheard.state, unheard.envelope[0]);
    unheard.envelope[1] = voice.adsr.step(false, on, m_mixPos - 1);
    if (voice.data.get<Chan::FMod>().value & static_cast<int>(FModRole::Source)) redoSteps(ch + 1, false);
}

// CPU side of a pitch write. The ENVX walk runs the old pitch up to this write and the new
// one after it.
void PCSX::SPU::impl::SetPitch(int ch, uint16_t val, uint64_t cycle) {
    auto& cp = m_envelopeCheckpoint[ch];
    if (cp.keyedOn) reconstructEnvelope(ch, cycle);
    const int NP = Interpolator::clampPitch(val);
    m_pitchShadow[ch] = NP;
    if (cp.keyedOn) {
        // The step to the next sample is by this pitch already, as in redoSteps(), and so is the one before if the
        // readout is a sample ahead.
        const uint64_t readouts =
            AdpcmDecoder::kKeyOnReadoutLead - std::min(cp.lead, +AdpcmDecoder::kKeyOnReadoutLead) + cp.readoutSteps;
        const uint64_t next = cp.firstStep() + cp.readoutSteps - cp.lead;
        const uint64_t steps = next > shownSample(ch, cycle) + 1 ? 2 : 1;
        cp.pos += ((NP << 4) - cp.pitchStep) * static_cast<int32_t>(std::min(steps, readouts));
    }
    cp.pitchStep = NP << 4;
}

// The pitch counter runs ahead of what is heard. After a write that changes a voice's pitch - its own
// register, its PMON bit, what the voice below puts out - the step to the next sample goes by it already,
// and so does the one before if the write came before the voice's turn (SCPH-1001, 5501 and 7001, both in
// the sound and in when IRQ9 comes).
void PCSX::SPU::impl::redoSteps(int ch, bool before) {
    auto& voice = s_chan[ch];
    const int pitch = voice.data.get<Chan::RawPitch>().value;
    const bool target = voice.data.get<Chan::FMod>().value & static_cast<int>(FModRole::Target);
    int32_t steps[kHeardAfter];
    for (int i = 0; i < kHeardAfter; i++) {
        steps[i] = (target ? Interpolator::modulatedPitch(pitch, unheardOutput(ch - 1, kHeardAfter - 1 - i))
                           : Interpolator::clampPitch(pitch))
                   << 4;
    }
    const int32_t more = voice.interp.advanceAgain(steps, before ? 2 : 1);
    // A replacement starts with the readout.
    const auto& adpcm = voice.adpcm;
    if (voice.overlay.active() && (!adpcm.startupDelayActive() || adpcm.readouts())) voice.overlay.advance(more);
    if (!before || !m_unheard[ch].steps) return;
    // The sample that is not heard yet is another one with it.
    takeOwed(&voice);
    m_unheard[ch].sample[1] = voice.interp.valueBefore(1, settings.get<Interpolation>());
    if (voice.overlay.active()) m_unheard[ch].overlay[1] = voice.overlay.valueBefore(steps[0]);
    if (voice.data.get<Chan::FMod>().value & static_cast<int>(FModRole::Source)) redoSteps(ch + 1, false);
}

// Set the pitch for voice ch.
void PCSX::SPU::impl::SetPitchApply(int ch, uint16_t val, bool beforeVoice) {
    // Kept as written: pitch modulation multiplies the whole register.
    s_chan[ch].data.get<Chan::RawPitch>().value = val;
    int NP = Interpolator::clampPitch(val);
    redoSteps(ch, beforeVoice);

    // Calculate the frequency.
    NP = (44100L * NP) / 4096L;
    // Some security.
    if (NP < 1) {
        NP = 1;
    }
    // Store the frequency.
    s_chan[ch].data.get<Chan::ActFreq>().value = NP;
}

// SPUCNT as the CPU sees it: the last value written. Nothing on the SPU side changes it.
uint16_t PCSX::SPU::impl::readCtrl() { return m_ctrlShadow; }

void PCSX::SPU::impl::rebuildShadows() {
    for (unsigned ch = 0; ch < MAXCHAN; ch++) {
        m_adsrShadow[ch] = s_chan[ch].adsr;
        m_pitchShadow[ch] = Interpolator::clampPitch(s_chan[ch].data.get<Chan::RawPitch>().value);
        m_fmodShadow[ch] = s_chan[ch].data.get<Chan::FMod>().value & static_cast<int>(FModRole::Target);
    }
    m_ctrlShadow = spuCtrl;
    m_offCycle = 0;
    m_irqAcksPending = 0;
}
