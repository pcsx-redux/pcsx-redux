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
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "spu/adsr.h"
#include "spu/externals.h"
#include "spu/interface.h"
#include "spu/registers.h"
#include "supportpsx/spusample.h"

namespace {
// The ADSR step returns the full envelope volume, up to 0x7fff; the
// enveloped sample is `sample * envelope >> 15`, exactly as the hardware applies
// it (a signed arithmetic shift, SAR 15).
constexpr int kAdsrEnvelopeShift = 15;
// Volumes multiply as 16 bit levels. A product keeps one bit below the sample until everything
// is added up, so the mix accumulators are in half units.
constexpr int kVolumeShift = 14;
// The level that leaves a sample as it is, for a volume that was never written.
constexpr int kVolumeUnity = 0x8000;
// The capture area mirrors are 0x200 samples each; voice 1 lands at +0x400 and
// voice 3 at +0x600 (half-word sample indices into spuMem). The write pointer
// wraps every 0x200 samples and bit 11 of SPUSTAT tracks which half it is in.
// kCaptureRegionSamples / kCaptureHalfMarker moved to impl in interface.h - the
// SPUSTAT read path reconstructs bit 11 from them too, and two copies of a
// period would rot apart silently.
constexpr int kCaptureVoice1Offset = 0x400;
constexpr int kCaptureVoice3Offset = 0x600;
// The post-ADSR sample saturates to the signed 16-bit capture cell before it lands in
// the capture mirror; anything wider would wrap on the uint16_t store.
constexpr int kCaptureSampleMin = -32768;
constexpr int kCaptureSampleMax = 32767;
}  // namespace

// Called by the main thread to set up a new sound on a channel.
inline void PCSX::SPU::impl::StartSound(SPUCHAN *voice) {
    voice->adsr.keyOn();

    // The old sample was heard up to the sample before this one, and read once more for it. A loop start
    // read there moves the repeat address, and a write to that holds against it, before the key-on or
    // after (SCPH-1001, 5501, 7001).
    auto &ignoreLoop = voice->data.get<Chan::IgnoreLoop>().value;
    checkVoiceIrq(voice);
    voice->adpcm.latchLoopStart(ignoreLoop);
    if (voice->adpcm.wantsGroup(takeOwed(voice))) voice->adpcm.readGroup(spuRamBase, ignoreLoop);
    watchVoiceIrq(voice);
    ignoreLoop = false;
    const int ch = voice - s_chan;
    m_started[ch] = {m_mixPos, repeatAddress(ch)};
    voice->adpcm.keyOn();
    // Key-on reaches the mixer at the head of this chunk; see AdpcmDecoder::startKeyOn.
    voice->adpcm.startKeyOn(m_mixPos);

    // Initialize the channel flags.
    voice->data.get<Chan::New>().value = false;
    voice->data.get<Chan::Stop>().value = false;
    voice->data.get<Chan::On>().value = true;

    startOverlay(voice);
}

// Called each time the start of a voice's sound is set.
// Look the sample being keyed on up in the overlay pack, by the signature of its blocks.
void PCSX::SPU::impl::startOverlay(SPUCHAN *voice) {
    publishVoiceStart(voice - s_chan);
    voice->overlay.reset();
    auto overlay = getOverlay();
    uint8_t *start = voice->adpcm.start();
    // A sample that starts in the middle of a block is not one of the pack's.
    if (!overlay || !start || AdpcmDecoder::isMidway(start, spuRamBase)) return;
    const auto extent = SPUSample::walk(spuRamBase, uint32_t(start - spuRamBase));
    if (extent.truncated) return;
    // The walk is cheap and the hash is not: a size no record carries cannot match.
    if (!overlay->mayReplace(extent.end - extent.start)) return;
    const uint64_t signature = SPUSample::signature(spuRamBase, extent);
    const auto *entry = overlay->find(signature, extent.end - extent.start);
    if (!entry) return;
    voice->overlay.start(std::move(overlay), entry, entry->originalNote);
}

////////////////////////////////////////////////////////////////////////
// Helpers.
////////////////////////////////////////////////////////////////////////

// Both frequency paths end the same way: install the new 16.16 pitch step, and tell the
// interpolator the frequency moved so simple mode recomputes. A step of 0
// stops the readout, and the voice holds the sample it is on.
inline void PCSX::SPU::impl::setPitchStep(SPUCHAN *voice, int32_t step) {
    voice->interp.setStep(step);
    voice->interp.onFrequencyChanged(settings.get<Interpolation>());
}

inline void PCSX::SPU::impl::VoiceChangeFrequency(SPUCHAN *voice) {
    auto &actFreq = voice->data.get<Chan::ActFreq>().value;
    // Take the new frequency and recompute the pitch step.
    voice->data.get<Chan::UsedFreq>().value = actFreq;
    setPitchStep(voice, Interpolator::clampPitch(voice->data.get<Chan::RawPitch>().value) << 4);
}

////////////////////////////////////////////////////////////////////////

inline void PCSX::SPU::impl::FModChangeFrequency(SPUCHAN *voice, int factor) {
    const int NP = Interpolator::modulatedPitch(voice->data.get<Chan::RawPitch>().value, factor);

    // Frequency in Hz, kept for the debugger.
    const int freq = (44100L * NP) / 4096L;
    voice->data.get<Chan::ActFreq>().value = freq;
    voice->data.get<Chan::UsedFreq>().value = freq;
    // The step is the register pitch in 16.16, as VoiceChangeFrequency installs it. Only a
    // change is passed on: telling the interpolator restarts its linear ramp.
    const int32_t step = NP << 4;
    if (step != voice->interp.step()) setPitchStep(voice, step);
}

// Voice 1 and voice 3 mirror their post-ADSR / pre-volume output into the capture area (voice 1 at +0x800
// bytes, voice 3 at +0xc00), at the place the emulated sample clock gives.
void PCSX::SPU::impl::captureVoice(int ch, const int16_t *samples, int n) {
    std::lock_guard<std::mutex> lock(cbMtx);
    if (!mixIrqAddress) return;
    uint16_t *const ring = spuMem + (ch == 1 ? kCaptureVoice1Offset : kCaptureVoice3Offset);
    for (int ns = 0; ns < n; ns++) ring[(m_mixPos + ns) % kCaptureRegionSamples] = samples[ns];
}

// Raise SPU IRQ9. A match latches the SPUSTAT bit 6 flag and leaves SPUCNT bit 6 set;
// while the flag is set, further matches raise nothing, however many times a voice
// passes the address. Writing SPUCNT bit 6 = 0 is the acknowledge that clears the flag,
// and the next match after the enable is written back to 1 fires again.
void PCSX::SPU::impl::triggerIrq() {
    if (!irqEnabled(spuCtrl)) return;
    if (spuStat & StatusFlags::IRQFlag) return;
    spuStat |= StatusFlags::IRQFlag;
    // Notify the main emulator.
    scheduleInterrupt();
}

// IRQ9 when the voice reads the interrupt address.
void PCSX::SPU::impl::watchVoiceIrq(SPUCHAN *voice) {
    voice->adpcm.setIrqPending(irqEnabled(spuCtrl) && voice->adpcm.reads(irqAddress));
}

void PCSX::SPU::impl::checkVoiceIrq(SPUCHAN *voice) {
    if (!irqEnabled(spuCtrl) || !voice->adpcm.irqPending()) return;
    // Debug flag.
    voice->data.get<Chan::IrqDone>().value = 1;
    triggerIrq();
}

uint64_t PCSX::SPU::impl::samplesWithoutIrq() const {
    if (!irqEnabled(spuCtrl) || !irqAddress || (spuStat & StatusFlags::IRQFlag)) return UINT64_MAX;
    // A key-on takes a few samples, and a write to the reverb unit may not count yet.
    if (m_keysPending || !m_late.empty()) return 0;
    // The capture buffers are written to all the time, and so is what the reverb writes to.
    const uint32_t written = !(spuCtrl & ControlFlags::ReverbMasterEnable) ? AdpcmDecoder::kRamSize
                             : m_reverb.writesInArea()                     ? m_reverb.rvb.StartAddr * 2
                                                                           : 0;
    const auto fixed = [written](uint32_t offset) { return offset >= 0x1000 && offset < written; };
    uint64_t least = m_reverb.samplesUntil(static_cast<int>((irqAddress - spuRamBase) >> 1), m_mixPos);
    for (size_t ch = 0; ch < MAXCHAN; ch++) {
        const auto &voice = s_chan[ch];
        const auto &data = voice.data;
        const auto &adpcm = voice.adpcm;
        if (data.get<Chan::New>().value || adpcm.startupDelayActive() || adpcm.irqPending()) return 0;
        const uint64_t groups = adpcm.groupsUntil(irqAddress, spuRamBase, data.get<Chan::IgnoreLoop>().value, fixed);
        if (groups == 0) return 0;
        const int role = data.get<Chan::FMod>().value;
        const bool modulated =
            role == static_cast<int>(FModRole::Target) || role == static_cast<int>(FModRole::TargetAndSource);
        // Modulation can no more than double a pitch, and one from 8000h up is negative before it.
        const int pitch = data.get<Chan::RawPitch>().value;
        const int32_t step = Interpolator::clampPitch(!modulated ? pitch : pitch < 0x8000 ? pitch * 2 : 0xffff) << 4;
        // It reads on once there is no more than a group left, after the samples it takes for this one.
        const int64_t used = adpcm.queued() + (int64_t(groups) - 2) * AdpcmDecoder::kSamplesPerGroup - readAhead();
        const uint64_t until = used <= 0 ? 0 : voice.interp.samplesToUse(used, step);
        if (until == UINT64_MAX) continue;
        // The interrupt shows the read of the sample before.
        least = std::min(least, used <= 0 ? 1 : until + 2);
    }
    return least;
}

// A pitch written before the voice's turn changes a step that is taken already (SetPitchApply). Takes what
// the sample before would have had with it, and returns the readAhead() that makes up for what it would not.
int PCSX::SPU::impl::takeOwed(SPUCHAN *voice) {
    int owed = voice->interp.takenShort();
    for (; owed > 0 && voice->adpcm.queued() > 0; owed--) {
        voice->interp.storeVal(voice->adpcm.takeSample(), settings.get<Interpolation>());
        voice->interp.tookSample();
    }
    return readAhead() + std::min(owed, 0);
}

// The part of an output sample that a voice always does, heard or not: read on in sound RAM and move the
// samples it owes into the interpolation window. IRQ9 and ENDX show the read of the sample before.
void PCSX::SPU::impl::readVoice(int ch, SPUCHAN *voice) {
    auto &adpcm = voice->adpcm;
    if (adpcm.takeEndPending()) spuEndx |= 1u << ch;
    checkVoiceIrq(voice);
    const bool ignoreLoop = voice->data.get<Chan::IgnoreLoop>().value;
    adpcm.latchLoopStart(ignoreLoop);
    const int ahead = takeOwed(voice);
    // The voice is silent from this very sample on, with the last ones of the block still to come.
    const auto end = [&] {
        if (AdpcmDecoder::silences(adpcm.flags())) voice->adsr.kill();
    };
    if (adpcm.blockDone() && !adpcm.wantsGroup(ahead)) end();
    if (adpcm.endsNext() && adpcm.wantsGroup(ahead)) {
        adpcm.takeEndsNext();
        adpcm.setEndPending();
        voice->adsr.kill();
    }
    const auto read = [&] {
        if (!adpcm.readGroup(spuRamBase, ignoreLoop)) return;
        if (AdpcmDecoder::ends(adpcm.flags())) adpcm.setEndPending();
        end();
    };
    while (adpcm.wantsGroup(ahead)) read();
    while (voice->interp.owesSample()) {
        // After a damaged state there can be too few.
        if (adpcm.queued() <= 0) read();
        voice->interp.storeVal(adpcm.takeSample(), settings.get<Interpolation>());
        voice->interp.tookSample();
    }
    watchVoiceIrq(voice);
}

// The readout half of a voice that is not being synthesized. Only a step of 0 stops it.
// The pitch is live, modulation included (nugget tests/spu/silent-pitch): `modulator` is the voice below for
// a modulated one, and null for the others. The samples go into the window, since a write to ENVX can
// make the voice heard again.
void PCSX::SPU::impl::walkSilentVoice(int ch, SPUCHAN *voice, int n, const int *modulator) {
    for (int ns = 0; ns < n; ns++) {
        if (modulator) FModChangeFrequency(voice, modulator[ns]);
        readVoice(ch, voice);
        voice->interp.advance();
    }
}

////////////////////////////////////////////////////////////////////////
// The voice's side of this NSSIZE-sample batch: start a pending voice, advance
// and decode its ADPCM stream, interpolate, step the ADSR envelope, and for an
// FMod source fill fmodInput. The samples and the envelope go to m_voiceSample
// and m_voiceEnvelope, for mixVoice(). Returns true, with nothing there, for a
// voice that is silent all along.
//
// The body is templated on the mode axis declared in interface.h and
// synthesizeChannel below is the dispatcher that resolves it.
////////////////////////////////////////////////////////////////////////

template <PCSX::SPU::FModRole Role>
bool PCSX::SPU::impl::synthesizeVoice(int ch, SPUCHAN *voice, int n) {
    // A pitch-mod source hands its post-ADSR, pre-volume output to the next voice
    // through fmodInput, and is mixed like any other voice. A voice in a chain is
    // both: it reads the voice below before overwriting the buffer for the one above.
    constexpr bool kIsFModTarget = (static_cast<int>(Role) & static_cast<int>(FModRole::Target)) != 0;
    constexpr bool kIsFModSource = (static_cast<int>(Role) & static_cast<int>(FModRole::Source)) != 0;

    int modulator[NSSIZE];
    if constexpr (kIsFModTarget) std::copy(std::begin(fmodInput), std::end(fmodInput), std::begin(modulator));
    // A source that is off, in its key-on delay, or stops mid-batch writes no sample for
    // those slots; zero the whole batch up front so the target never reads a stale one.
    if constexpr (kIsFModSource) std::fill(std::begin(fmodInput), std::end(fmodInput), 0);

    auto &unheard = m_unheard[ch];
    const auto put = [&](int ns, int32_t sample, int32_t envelope, int32_t overlay) {
        m_voiceSample[kHeardAfter + ns] = sample;
        m_voiceEnvelope[kHeardAfter + ns] = envelope;
        m_voiceOverlay[kHeardAfter + ns] = overlay;
    };

    // The mixing state still lives in the savestate protobuf, so bind it once here
    // instead of spelling the accessor out at every use. Register writes are applied
    // by this thread between chunks, never during one.
    auto &isNew = voice->data.get<Chan::New>().value;
    auto &on = voice->data.get<Chan::On>().value;
    auto &stop = voice->data.get<Chan::Stop>().value;
    auto &actFreq = voice->data.get<Chan::ActFreq>().value;
    auto &usedFreq = voice->data.get<Chan::UsedFreq>().value;

    if (isNew) {
        // Start the new sound.
        StartSound(voice);
        // Clear the new-channel bit.
        newChannelMask &= ~(1 << ch);
    }

    // SPUCNT bit 15 at 0 keeps every envelope at 0, and a voice does not come back when the bit does.
    // Everything else runs on: the readout, key-on included, the capture buffers, noise, volume
    // sweeps, the reverb (SCPH-1001, 5501 and 7001, nugget tests/spu/spu-off).
    const bool enabled = (spuCtrl & ControlFlags::Enable) != 0;
    // Whether the bit is back before the voice's turn in the last sample here is known with the next chunk,
    // see stopVoices().
    const auto stopped = [&](int ns) { return !enabled && ns + 1 < n; };

    // Whether it was so in the sample before this one.
    bool wasOff = (m_wasOff >> ch) & 1;
    m_wasOff &= ~(1u << ch);

    // A new PSX frequency was programmed.
    if (actFreq != usedFreq) VoiceChangeFrequency(voice);

    if (!on) {
        if (stopped(0)) voice->adsr.kill();
        // Silent is not stopped. "All voices are permanently reading data from SPU RAM -
        // even in Noise mode, even if the Voice Volume is zero, and even if the ADSR
        // pattern has finished the Release period - so even inaudible voices can trigger
        // IRQs" (psx-spx, SPU Interrupt / Voice Interrupt). The noise path below says the
        // same thing about a voice whose samples are discarded, and this is the same case.
        walkSilentVoice(ch, voice, n, kIsFModTarget ? modulator : nullptr);
        // For a write to ENVX, which can bring it back.
        unheard.steps = std::min(unheard.steps + n, kHeardAfter);
        unheard.state = voice->adsr.state();
        return true;
    }

    // Collect this chunk of the channel's audio.
    for (int ns = 0; ns < n; ns++) {
        if (stop && AdpcmDecoder::keyOffSample(m_mixPos + ns) == m_mixPos + ns) voice->adsr.keyOff();

        if constexpr (kIsFModTarget) {
            // Modulated by the voice below us. A silent modulator is a factor of 1,
            // which puts the voice back on its programmed pitch.
            FModChangeFrequency(voice, modulator[ns]);
        }

        // Key-on timeline: silence until the voice is serviced and has fetched its first header
        // three times. The readout already runs on the last samples of it.
        if (voice->adpcm.startupDelayActive()) {
            const int fetch = voice->adpcm.keyOnAge() - voice->adpcm.keyOnService();
            // A voice whose turn comes while the SPU is off, from the service on, starts the readout and not the
            // envelope (SCPH-1001, 5501 and 7001).
            const bool off = stopped(ns);
            if (off && fetch >= 0) stopStart(voice, fetch, wasOff, false);
            // For the last sample stopVoice() knows, and wants the one before.
            if (ns + 1 < n) {
                wasOff = off;
            } else {
                m_wasOffBefore = (m_wasOffBefore & ~(1u << ch)) | uint32_t(wasOff) << ch;
            }
            if (fetch >= 0 && fetch < AdpcmDecoder::kKeyOnHeaderFetches) {
                // Key-on clears this voice's ENDX bit when it is serviced.
                if (fetch == 0) {
                    spuEndx &= ~(1u << ch);
                    voice->adpcm.takeEndPending();
                }
                if (fetch < AdpcmDecoder::kKeyOnStartReads && voice->adpcm.curr() != voice->adpcm.start()) {
                    voice->adpcm.setCurr(voice->adpcm.start());
                    startOverlay(voice);
                }
                uint8_t *first = voice->adpcm.curr();
                if (fetch < AdpcmDecoder::kKeyOnStartReads) {
                    voice->adpcm.setBlock(first);
                } else {
                    voice->adpcm.enterFirstBlock(spuRamBase);
                    first = voice->adpcm.block();
                }
                // These reads raise the interrupt too, three samples before the envelope's first step at
                // the earliest (SCPH-1001, 5501, 7001). From the third on it is up to readVoice().
                if (!voice->adpcm.readoutLeads()) {
                    checkVoiceIrq(voice);
                    watchVoiceIrq(voice);
                }
                if ((first[1] & 4) && !voice->data.get<Chan::IgnoreLoop>().value) {
                    voice->adpcm.setLoop(AdpcmDecoder::blockOf(first, spuRamBase));
                }
            }
            // Until the readout starts the voice is where the old note left it, but for the steps it takes.
            if (!voice->adpcm.readoutLeads()) {
                voice->interp.advance();
            } else {
                const bool starts = voice->adpcm.readouts() == 0;
                const bool keepsPlace = starts && voice->adpcm.keepsPlace();
                const int interpolation = settings.get<Interpolation>();
                const int64_t placeBefore =
                    int64_t(voice->adpcm.place(Interpolator::window(interpolation))) * Interpolator::kUnity +
                    voice->interp.positionBefore();
                const int32_t step = voice->interp.position() - voice->interp.positionBefore();
                if (starts) {
                    voice->adpcm.startReadout();
                    voice->interp.keyOn(interpolation);
                }
                readVoice(ch, voice);
                if (voice->overlay.active()) voice->overlay.next(voice->interp.step());
                voice->interp.advance();
                if (keepsPlace) moveInRing(voice, placeBefore, step);
            }
            voice->adpcm.tickStartupDelay();
            put(ns, 0, 0, Unheard::kNoOverlay);
            unheard.steps = 0;
            continue;
        }

        // A noise voice still reads its ADPCM stream, with all that comes of it, and mixVoice() throws the
        // samples away.
        readVoice(ch, voice);
        if (stopped(ns) || voice->adsr.killed()) {
            // The voice was killed, or has just read the end of its sample. It is silent now.
            on = false;
            voice->adsr.kill();
            for (int rest = ns; rest < n; rest++) put(rest, 0, 0, Unheard::kNoOverlay);
            unheard.steps = 0;
            // The readout keeps running for the rest of the chunk.
            voice->interp.advance();
            walkSilentVoice(ch, voice, n - ns - 1, kIsFModTarget ? modulator + ns + 1 : nullptr);
            // Done with this channel.
            return false;
        }

        // Apply the ADSR envelope (hardware: sample*env>>15).
        const int32_t sample = voice->interp.getVal(settings.get<Interpolation>());
        unheard.steps = std::min(unheard.steps + 1, kHeardAfter);
        unheard.state = voice->adsr.state();
        const int32_t envelope = voice->adsr.step(false, on, m_mixPos + ns);
        // An overlaid voice is heard through its replacement. The capture mirror keeps the original sample.
        put(ns, sample, envelope,
            voice->overlay.active() ? voice->overlay.next(voice->interp.step()) : Unheard::kNoOverlay);

        // Hand the sample to the voice above us to modulate with (VxOUTX, 16 bits).
        if constexpr (kIsFModSource) {
            fmodInput[ns] = output((m_noiseTaken >> ch) & 1 ? noiseLevel[kHeardAfter + ns] : sample, envelope);
        }

        voice->interp.advance();
    }
    return false;
}

int32_t PCSX::SPU::impl::output(int32_t sample, int32_t envelope) {
    return std::clamp((envelope * sample) >> kAdsrEnvelopeShift, kCaptureSampleMin, kCaptureSampleMax);
}

int32_t PCSX::SPU::impl::unheardOutput(int ch, int i) const {
    const auto &unheard = m_unheard[ch];
    return output((m_noiseTaken >> ch) & 1 ? noiseLevel[i] : unheard.sample[i], unheard.envelope[i]);
}

// The other side: what the voices had kHeardAfter samples ago goes into the capture buffers, the stereo mix
// and the reverb input, by the registers of now.
void PCSX::SPU::impl::mixVoice(int ch, SPUCHAN *voice, int n, bool silent) {
    auto &unheard = m_unheard[ch];
    auto &sval = voice->data.get<Chan::sval>().value;
    const bool captured = ch == 1 || ch == 3;
    int16_t capture[NSSIZE] = {};

    if (silent) {
        if (!unheard.envelope[0] && !unheard.envelope[1]) {
            // The volume sweep runs whether or not the voice is playing, and the capture mirror keeps filling.
            for (int ns = 0; ns < n; ns++) stepVolume(voice->volume, m_mixPos + ns);
            if (captured) captureVoice(ch, capture, n);
            return;
        }
        std::fill_n(m_voiceSample + kHeardAfter, n, 0);
        std::fill_n(m_voiceEnvelope + kHeardAfter, n, 0);
        std::fill_n(m_voiceOverlay + kHeardAfter, n, Unheard::kNoOverlay);
    }
    std::copy_n(unheard.sample, kHeardAfter, m_voiceSample);
    std::copy_n(unheard.envelope, kHeardAfter, m_voiceEnvelope);
    std::copy_n(unheard.overlay, kHeardAfter, m_voiceOverlay);

    const bool noise = voice->data.get<Chan::Noise>().value;
    // The debugger's mute.
    const bool heard = !voice->data.get<Chan::Mute>().value || voice->data.get<Chan::Solo>().value;
    const bool reverb = voice->data.get<Chan::Reverb>().value;

    for (int ns = 0; ns < n; ns++) {
        stepVolume(voice->volume, m_mixPos + ns);
        const int32_t envelope = m_voiceEnvelope[ns];
        const int32_t sample = noise ? noiseLevel[ns] : m_voiceSample[ns];
        sval = (envelope * sample) >> kAdsrEnvelopeShift;
        recordScope(ScopeRaw, ch, ns, sample);
        recordScope(ScopeEnveloped, ch, ns, sval);
        // The capture mirror holds the voice 1/3 sample after ADSR but before volume.
        capture[ns] = output(sample, envelope);
        if (!noise && m_voiceOverlay[ns] != Unheard::kNoOverlay) {
            sval = (envelope * m_voiceOverlay[ns]) >> kAdsrEnvelopeShift;
        }
        const int32_t left = (sval * voice->volume.leftLevel()) >> kVolumeShift;
        const int32_t right = (sval * voice->volume.rightLevel()) >> kVolumeShift;
        // The scope shows what the voice sends, whatever the debug mute says.
        recordScope(ScopeLeft, ch, ns, m_mixesLeft ? left >> 1 : 0);
        recordScope(ScopeRight, ch, ns, m_mixesRight ? right >> 1 : 0);
        if (!heard) {
            sval = 0;
            continue;
        }
        // SPUCNT bit 14 takes the voices out of the mix and the reverb input, from one sample to the
        // next. The capture buffers go on, and so does what is in the reverb (SCPH-1001, 5501, 7001).
        if (m_mixesLeft) SSumL[ns] += left;
        if (m_mixesRight) SSumR[ns] += right;
        // The send follows EON sample by sample, whatever it was at key-on. SPUCNT bit 7 does
        // not stop it, only the writes to the work area. Measured on SCPH-1001, 5501 and 7001.
        if (reverb && m_sends) m_reverb.send(ns, left, right);
    }
    if (captured) captureVoice(ch, capture, n);

    std::copy_n(m_voiceSample + n, kHeardAfter, unheard.sample);
    std::copy_n(m_voiceEnvelope + n, kHeardAfter, unheard.envelope);
    std::copy_n(m_voiceOverlay + n, kHeardAfter, unheard.overlay);
}

// Read the voice's mode and pick the matching instantiation. Anything other than 1, 2 or 3 in the FMod
// field means the voice takes no part in pitch modulation.
void PCSX::SPU::impl::synthesizeChannel(int ch, SPUCHAN *voice, int n) {
    bool silent;
    switch (voice->data.get<Chan::FMod>().value) {
        case static_cast<int>(FModRole::Target):
            silent = synthesizeVoice<FModRole::Target>(ch, voice, n);
            break;
        case static_cast<int>(FModRole::Source):
            silent = synthesizeVoice<FModRole::Source>(ch, voice, n);
            break;
        case static_cast<int>(FModRole::TargetAndSource):
            silent = synthesizeVoice<FModRole::TargetAndSource>(ch, voice, n);
            break;
        default:
            silent = synthesizeVoice<FModRole::None>(ch, voice, n);
            break;
    }
    mixVoice(ch, voice, n, silent);
}

////////////////////////////////////////////////////////////////////////
// Emulated time. See interface.h, "Emulated time".
////////////////////////////////////////////////////////////////////////

void PCSX::SPU::impl::publishHorizon(uint64_t cycle) {
    // A reset or a savestate load moves the CPU clock backwards, and nothing moves it forwards by
    // more than a few scanlines between two calls. Either kind of jump is a discontinuity: the
    // mixer clock is moved to the new time instead of being run up to it.
    const uint64_t maxForwardJump = PCSX::g_emulator->m_psxClockSpeed;
    if (cycle < m_lastHorizon || cycle - m_lastHorizon > maxForwardJump) {
        resync(cycle);
        return;
    }
    m_lastHorizon = cycle;
    m_horizonCycle.store(cycle);
    // The mixer only works in whole NSSIZE batches unless the CPU is waiting on it, so there is
    // nothing to wake it for until a batch is available. Waking it per scanline instead costs
    // both threads a round trip for 2-3 samples of work.
    if (m_mixerWaiting.load() && sampleAfter(cycle) >= m_mixedSamples.load() + NSSIZE) {
        std::lock_guard<std::mutex> lock(m_syncMutex);
        m_mixerWake.notify_one();
    }
}

void PCSX::SPU::impl::catchUp(uint64_t cycle) {
    publishHorizon(cycle);
    if (!m_mixerRunning.load()) return;
    const uint64_t target = sampleAfter(cycle);
    auto done = [this, target]() {
        return m_mixedSamples.load() >= target && m_eventsApplied.load() == m_eventsPushed.load();
    };
    if (done()) return;
    std::unique_lock<std::mutex> lock(m_syncMutex);
    m_cpuWaiting.store(true);
    m_mixerWake.notify_one();
    while (!done()) m_cpuWake.wait_for(lock, std::chrono::milliseconds(10));
    m_cpuWaiting.store(false);
}

void PCSX::SPU::impl::resync(uint64_t cycle) {
    const bool running = m_mixerRunning.load();
    if (running) RemoveThread();
    drainEventsNow();
    m_mixPos = sampleAfter(cycle);
    {
        // The queued CD audio is stamped on the clock being left behind.
        std::lock_guard<std::mutex> lock(cbMtx);
        m_cdQueue.clear();
    }
    m_mixedSamples.store(m_mixPos);
    m_lastHorizon = cycle;
    m_horizonCycle.store(cycle);
    if (running) SetupThread();
}

void PCSX::SPU::impl::pushEvent(uint64_t cycle, uint32_t reg, uint16_t value) {
    const uint64_t pushed = m_eventsPushed.load(std::memory_order_relaxed);
    if (pushed - m_eventsApplied.load() >= kEventQueueSize) {
        // Full. Running the mixer up to here applies everything queued.
        if (m_mixerRunning.load()) {
            catchUp(cycle);
        } else {
            drainEventsNow();
        }
    }
    auto &event = m_events[pushed & (kEventQueueSize - 1)];
    event.sample = sampleAfter(cycle);
    event.reg = reg;
    event.value = value;
    event.phase = phaseOf(cycle);
    m_eventsPushed.store(pushed + 1, std::memory_order_release);
}

void PCSX::SPU::impl::drainEventsNow() {
    uint64_t applied = m_eventsApplied.load();
    const uint64_t pushed = m_eventsPushed.load();
    uint64_t keyService = AdpcmDecoder::keyOnServiceSample(m_mixPos);
    uint64_t sample = m_mixPos;
    flushLateWrites();
    for (; applied != pushed; applied++) {
        const auto &event = m_events[applied & (kEventQueueSize - 1)];
        if (event.sample != sample) flushLateWrites();
        // The mixer is not there to look at KON and KOFF between two of these.
        const uint64_t service = AdpcmDecoder::keyOnServiceSample(event.sample);
        if (service != keyService) latchKeys();
        keyService = service;
        if (event.sample != sample && !(spuCtrl & ControlFlags::Enable)) {
            stopVoices(MAXCHAN);
            m_stopFrom = 0;
            if (event.sample > sample + 1) stopVoices(MAXCHAN);
        }
        sample = event.sample;
        // Bit 15 of SPUCNT still goes by the turns.
        if (event.reg == H_SPUctrl) switchVoices(event.value, turnsTakenAt(event.phase));
        applyRegister(event.reg, event.value);
    }
    m_eventsApplied.store(applied);
    flushLateWrites();
    if (!(spuCtrl & ControlFlags::Enable)) m_stopFrom = 0;
}

// What applyRegister() has put off, up to this sample.
void PCSX::SPU::impl::applyLateWrites() {
    if (m_late.empty()) return;
    for (const auto &write : m_late) {
        if (write.sample <= m_mixPos) applyLate(write);
    }
    std::erase_if(m_late, [this](const LateWrite &write) { return write.sample <= m_mixPos; });
}

void PCSX::SPU::impl::flushLateWrites() {
    while (!m_late.empty()) {
        uint64_t sample = UINT64_MAX;
        for (const auto &write : m_late) sample = std::min(sample, write.sample);
        // The volumes of the samples before have been taken by then.
        for (auto &voice : s_chan) voice.volume.take();
        m_mainVolume.take();
        for (const auto &write : m_late) {
            if (write.sample == sample) applyLate(write);
        }
        std::erase_if(m_late, [sample](const LateWrite &write) { return write.sample == sample; });
    }
}

uint64_t PCSX::SPU::impl::untilLateWrite(uint64_t n) const {
    for (const auto &write : m_late) n = std::min(n, write.sample - m_mixPos);
    return n;
}

void PCSX::SPU::impl::applyDueEvents() {
    applyLateWrites();
    uint64_t applied = m_eventsApplied.load(std::memory_order_relaxed);
    const uint64_t pushed = m_eventsPushed.load(std::memory_order_acquire);
    while (applied != pushed) {
        const auto &event = m_events[applied & (kEventQueueSize - 1)];
        if (event.sample > m_mixPos) break;
        applyRegister(event.reg, event.value, event.sample == m_mixPos ? event.phase : kTooLate);
        applied++;
    }
    m_eventsApplied.store(applied);
}

void PCSX::SPU::impl::waitForWork() {
    std::unique_lock<std::mutex> lock(m_syncMutex);
    m_mixerWaiting.store(true);
    // The timeout only bounds the cost of a missed wakeup; every producer notifies.
    m_mixerWake.wait_for(lock, std::chrono::milliseconds(10), [this]() {
        if (endThread.load()) return true;
        if (m_cpuWaiting.load()) return true;
        if (sampleAfter(m_horizonCycle.load()) >= m_mixPos + NSSIZE) return true;
        const uint64_t applied = m_eventsApplied.load(std::memory_order_relaxed);
        if (applied == m_eventsPushed.load()) return false;
        return m_events[applied & (kEventQueueSize - 1)].sample <= m_mixPos;
    });
    m_mixerWaiting.store(false);
}

void PCSX::SPU::impl::publishProgress() {
    m_mixedSamples.store(m_mixPos);
    if (m_cpuWaiting.load()) {
        std::lock_guard<std::mutex> lock(m_syncMutex);
        m_cpuWake.notify_one();
    }
}

// The SPU looks at KON and KOFF at every even sample. Returns how much of a chunk of n samples there
// is until then, if they were written.
uint64_t PCSX::SPU::impl::lookAtKeys(uint64_t n) {
    if (!m_keysPending) return n;
    if (AdpcmDecoder::keyOffSample(m_mixPos) != m_mixPos) return 1;
    latchKeys();
    return n;
}

////////////////////////////////////////////////////////////////////////
// Main SPU job handler. This is where the sound processing happens.
////////////////////////////////////////////////////////////////////////

void PCSX::SPU::impl::MainThread() {
    while (!endThread) {
        applyDueEvents();
        // Read the horizon before the queue: every write stamped before this horizon is then
        // visible below, so the chunk cannot run past one.
        const uint64_t limit = sampleAfter(m_horizonCycle.load());
        // Mix in whole NSSIZE batches, and short of one only when the CPU is waiting to read.
        if (m_mixPos >= limit || (limit - m_mixPos < NSSIZE && !m_cpuWaiting.load())) {
            // Caught up with the CPU. Hand over what is mixed and wait for it to move on.
            publishProgress();
            if (!flushOutput()) break;
            waitForWork();
            continue;
        }

        uint64_t n = std::min<uint64_t>(NSSIZE, limit - m_mixPos);
        const uint64_t applied = m_eventsApplied.load(std::memory_order_relaxed);
        if (applied != m_eventsPushed.load(std::memory_order_acquire)) {
            // End the chunk where the next queued write comes due.
            const uint64_t next = m_events[applied & (kEventQueueSize - 1)].sample;
            n = next > m_mixPos ? std::min(n, next - m_mixPos) : 0;
        }
        if (n == 0) continue;

        // No more writes come for the sample before.
        stopVoices(MAXCHAN);
        n = untilLateWrite(lookAtKeys(n));
        mixChunk(static_cast<int>(n));
        m_mixPos += n;
        // The CPU looks at what the reverb unit does next (samplesWithoutIrq) once it knows of these samples.
        applyLateWrites();
        publishProgress();

        const size_t buffered = (reinterpret_cast<uint8_t *>(pS) - spuBuffer) / sizeof(SDLAudio::Frame);
        if (buffered >= NSSIZE && !flushOutput()) break;
    }

    threadEnded = 1;
}

// MainThread's loop, run on the caller's thread for a fixed number of samples, with the output
// handed to the caller instead of the audio device.
void PCSX::SPU::impl::mixSynchronous(int16_t *out, size_t frames) {
    const uint64_t target = m_mixPos + frames;
    while (m_mixPos < target) {
        applyDueEvents();
        uint64_t n = std::min<uint64_t>(NSSIZE, target - m_mixPos);
        const uint64_t applied = m_eventsApplied.load(std::memory_order_relaxed);
        if (applied != m_eventsPushed.load(std::memory_order_acquire)) {
            // End the chunk where the next queued write comes due.
            const uint64_t next = m_events[applied & (kEventQueueSize - 1)].sample;
            n = next > m_mixPos ? std::min(n, next - m_mixPos) : 0;
        }
        if (n == 0) continue;

        // No more writes come for the sample before.
        stopVoices(MAXCHAN);
        n = untilLateWrite(lookAtKeys(n));
        mixChunk(static_cast<int>(n));
        m_mixPos += n;

        const size_t values = pS - reinterpret_cast<int16_t *>(spuBuffer);
        memcpy(out, spuBuffer, values * sizeof(int16_t));
        out += values;
        pS = (int16_t *)spuBuffer;
    }
    m_mixedSamples.store(m_mixPos);
    // The CPU side is now at the last sample mixed, so a write the host makes next lands on the
    // next sample, and a host that mixes more than a second between two writes is not mistaken
    // for a forward jump (publishHorizon).
    if (m_mixPos == 0) return;
    const uint64_t cycle = sampleToCycle(m_mixPos - 1);
    if (cycle > m_lastHorizon) {
        m_lastHorizon = cycle;
        m_horizonCycle.store(cycle);
    }
}

bool PCSX::SPU::impl::flushOutput() {
    const size_t frames = (reinterpret_cast<uint8_t *>(pS) - spuBuffer) / sizeof(SDLAudio::Frame);
    if (frames == 0) return true;
    if (m_wavDump) writeWavDump(reinterpret_cast<SDLAudio::Frame *>(spuBuffer), frames);
    // When the host emulates a stretch slower than realtime, the device plays silence until the
    // CPU catches up, and the CPU then runs the same lead ahead of the device as before: what was
    // mixed during the hitch stays queued, and the sound would stay that much later than the
    // picture from then on. Normally the queue holds at most the lead, so drop the oldest frames
    // once it holds more than the lead plus a device period.
    const size_t lead = getLeadFrames();
    const size_t buffered = m_audioOut.getFramesBuffered(0);
    if (buffered + frames > lead + devicePeriodFrames()) {
        m_audioOut.dropVoiceFrames(buffered + frames - lead);
    }
#ifdef __EMSCRIPTEN__
    // In a browser the device callback that drains this ring runs on the main thread, and so
    // does the CPU, which may be in catchUp() waiting for this thread. Waiting here for room
    // would hang the page whenever the device stops draining (an AudioContext that is still
    // suspended) or drains slower than the CPU runs. Make room by dropping the oldest frames.
    const size_t capacity = m_audioOut.getVoiceCapacity();
    const size_t queued = m_audioOut.getFramesBuffered(0);
    if (queued + frames >= capacity) m_audioOut.dropVoiceFrames(queued + frames - capacity + 1);
#endif
    // Blocks while the device ring is full, which is what paces this thread when the CPU is
    // further ahead than the ring holds.
    while (!m_audioOut.feedStreamData(reinterpret_cast<SDLAudio::Frame *>(spuBuffer), frames)) {
        if (endThread) return false;
    }
    pS = (int16_t *)spuBuffer;
    return true;
}

void PCSX::SPU::impl::mixChunk(int n) {
    const int volumeDivisor = 4 - settings.get<Volume>();
    int ns, ch;

    // The capture mirrors, the CD capture area and the decode-buffer IRQ walk all sit at the
    // same position of their 0x200-sample ring, and that position is the emulated sample clock.
    const int32_t ringPos = static_cast<int32_t>(m_mixPos % kCaptureRegionSamples);

    // Clock the shared noise generator once per output sample of the chunk.
    for (ns = 0; ns < n; ns++) {
        m_noise.step();
        noiseLevel[kHeardAfter + ns] = m_noise.getVal();
    }

    // A voice that is silent for part of the chunk records nothing there, so the scope
    // starts the chunk at zero.
    // What the ring held before a gap in the recording, or before a jump of the sample clock,
    // is not history any more.
    const bool recorded = m_scopeChunk;
    m_scopeChunk = m_scopeRecording.load(std::memory_order_relaxed);
    if (m_scopeChunk) {
        if (!recorded || m_scopeHead.load(std::memory_order_relaxed) != m_mixPos) {
            m_scopeStart.store(m_mixPos, std::memory_order_relaxed);
        }
        clearScopeChunk(n);
    }

    // Collect the chunk from every channel into the mix accumulators.
    for (ch = 0; ch < MAXCHAN; ch++) {
        synthesizeChannel(ch, &s_chan[ch], n);
        publishVoicePosition(ch);
    }
    std::copy_n(noiseLevel + n, kHeardAfter, noiseLevel);
    if (m_scopeChunk) m_scopeHead.store(m_mixPos + n, std::memory_order_release);

    // Write from our temporary capture buffer to the actual SPU RAM.
    writeCaptureBufferCD(n);
    mixCdInput(n);

    // Reflect which half of the 0x200-sample capture buffer the write pointer is now in, in
    // SPUSTAT bit 11 (0=first half 0x000-0x0ff, 1=second half 0x100-0x1ff). A CPU read of
    // SPUSTAT reconstructs this bit from its own cycle; this copy is what a savestate keeps.
    {
        std::lock_guard<std::mutex> lock(cbMtx);
        capBufVoiceIndex = static_cast<int32_t>((m_mixPos + n) % kCaptureRegionSamples);
        if (capBufVoiceIndex & kCaptureHalfMarker) {
            spuStat |= StatusFlags::CBIndex;
        } else {
            spuStat &= ~StatusFlags::CBIndex;
        }
    }

    ///////////////////////////////////////////////////////
    // Mix all channels, including reverb, into one buffer.

    // Voices, CD audio and reverb are one sum with one clamp, and main volume scales what the
    // clamp leaves: a loud mix stays distorted under a low main volume. Voices and reverb match
    // the digital output of an SCPH-1001 bit for bit; for CD audio it was the reverb input that
    // was measured.
    const auto output = [volumeDivisor](int sum, int level) {
        const int out = (std::clamp(sum >> 1, -0x8000, 0x7fff) * level) >> 15;
        return static_cast<int16_t>(std::min(out, 0x7fff) / volumeDivisor);
    };
    const bool reverbIrq = irqEnabled(spuCtrl) && irqAddress;
    m_reverb.irqIndex = reverbIrq ? static_cast<int>((irqAddress - spuRamBase) >> 1) : -1;
    // Those of this sample. With any there is only this one in the chunk (untilLateWrite).
    m_reverbDue.clear();
    std::erase_if(m_late, [this](const LateWrite &write) {
        if (write.voices != LateWrite::ToReverb) return false;
        m_reverbDue.push_back({write.phase, write.reg, write.value});
        return true;
    });
    {
        // The reverb writes its work area in sound RAM. triggerIrq() takes no lock.
        std::lock_guard<std::mutex> lock(cbMtx);
        for (ns = 0; ns < n; ns++) {
            SSumL[ns] += m_reverb.mixLeft(ns, m_mixPos + ns, spuMem, m_reverbDue);
            if (m_reverb.irqHit) {
                m_reverb.irqHit = false;
                triggerIrq();
            }
            stepVolume(m_mainVolume, m_mixPos + ns);
            *pS++ = output(SSumL[ns], m_mainLeftWritten ? m_mainVolume.leftLevel() : kVolumeUnity);
            SSumL[ns] = 0;

            SSumR[ns] += m_reverb.mixRight();
            *pS++ = output(SSumR[ns], m_mainRightWritten ? m_mainVolume.rightLevel() : kVolumeUnity);
            SSumR[ns] = 0;
        }
    }

    //////////////////////////////////////////////////////
    // Special IRQ handling in the decode buffers (0x0000-0x1000).
    //
    // The decode buffers are located in SPU memory as follows, with decoded data being 16 bits
    // per sample:
    // 0x0000-0x03ff  CD audio left
    // 0x0400-0x07ff  CD audio right
    // 0x0800-0x0bff  Voice 1
    // 0x0c00-0x0fff  Voice 3
    //
    // Even if voices 1 and 3 are off, or no CD audio is playing, the internal play positions
    // keep moving and wrap after 0x400 bytes. Therefore a single pointer from spuMem+0 to
    // spuMem+0x3ff suffices, increased by 2 bytes on each sample. If that pointer, or one of the
    // 0x400 offsets of it, hits the SPU IRQ address, an IRQ is generated. Note also that the
    // channel 0-3 IRQ debug display is reused for these IRQs, as that is the simplest way to
    // display them in debug mode.

    // mixIrqAddress is armed by resetCaptureBuffer on the emulation thread, so the walk
    // runs under cbMtx. triggerIrq only sets flags (scheduleInterrupt stores an atomic),
    // so nothing in here takes another lock. The hold is n * 4 compares.
    {
        std::lock_guard<std::mutex> irqLock(cbMtx);
        if (mixIrqAddress) {
            mixIrqAddress = spuRamBase + ringPos * 2;
            for (ns = 0; ns < n; ns++) {
                if (irqEnabled(spuCtrl) && irqAddress && irqAddress < spuRamBase + 0x1000) {
                    for (ch = 0; ch < 4; ch++) {
                        if (irqAddress >= mixIrqAddress + (ch * 0x400) &&
                            irqAddress < mixIrqAddress + (ch * 0x400) + 2) {
                            triggerIrq();
                            s_chan[ch].data.get<PCSX::SPU::Chan::IrqDone>().value = 1;
                        }
                    }
                }
                mixIrqAddress += 2;
                if (mixIrqAddress > spuRamBase + 0x3ff) mixIrqAddress = spuRamBase;
            }
        }
    }

    m_reverb.init(n);

    if (!(spuCtrl & ControlFlags::Enable)) m_stopFrom = 0;
}

void PCSX::SPU::impl::writeCaptureBufferCD(int numbSamples) {
    std::lock_guard<std::mutex> lock(cbMtx);
    if (mixIrqAddress) {
        // CD audio arrives once per sector, 1/75 s apart in emulated time. Within a few
        // sectors of the last one the CD is still feeding, and an empty buffer means the next
        // sector has not been decoded yet: leave the slots alone instead of writing silence.
        const uint64_t feeding = PCSX::g_emulator->m_psxClockSpeed * 4 / 75;
        const uint64_t lastFeed = cdFeedCycle;
        const uint64_t now = m_horizonCycle.load();
        const bool cdFeeding = (lastFeed != 0) && (now >= lastFeed) && (now - lastFeed < feeding);
        captureBuffer.currIndex = static_cast<int32_t>(m_mixPos % 0x200);
        for (int n = 0; n < numbSamples; n++) {
            if (captureBuffer.startIndex == captureBuffer.endIndex) {
                if (cdFeeding) break;
                // Nothing is feeding the CD input: the capture records silence.
                spuMem[captureBuffer.currIndex] = 0;
                spuMem[captureBuffer.currIndex + 0x200] = 0;
            } else {
                spuMem[captureBuffer.currIndex] = captureBuffer.CDCapLeft[captureBuffer.startIndex];
                spuMem[captureBuffer.currIndex + 0x200] = captureBuffer.CDCapRight[captureBuffer.startIndex];
                captureBuffer.startIndex = (captureBuffer.startIndex + 1) % CaptureBuffer::CB_SIZE;
            }
            captureBuffer.currIndex = (captureBuffer.currIndex + 1) % 0x200;
        }
    }
}

// Takes this chunk's CD audio off the queue, one frame per sample, and adds it to the voice mix
// through CD volume and SPUCNT bit 0, and to the reverb input as well when SPUCNT bit 2 is set.
// The frames are taken whether or not the input is enabled.
void PCSX::SPU::impl::mixCdInput(int n) {
    int cdLeft[NSSIZE];
    int cdRight[NSSIZE];
    {
        std::lock_guard<std::mutex> lock(cbMtx);
        auto &q = m_cdQueue;
        for (int ns = 0; ns < n; ns++) {
            const size_t i = q.popped & (CdAudioQueue::kSize - 1);
            // Nothing queued, or the next frame is not due yet: the CD input is silent here.
            const bool due = q.popped != q.pushed && q.stamp[i] <= m_mixPos + ns;
            cdLeft[ns] = due ? q.left[i] : 0;
            cdRight[ns] = due ? q.right[i] : 0;
            q.popped += due ? 1 : 0;
        }
    }
    // Bit 0 gates the CD input for the dry mix and the reverb send alike: with bit 0 clear and
    // bit 2 set, silicon plays nothing and leaves no reverb tail (SCPH-9002, XA).
    if (!(spuCtrl & ControlFlags::CDAudioEnable)) return;
    const bool toReverb = (spuCtrl & ControlFlags::CDReverbEnable) != 0;
    for (int ns = 0; ns < n; ns++) {
        const int left = (cdLeft[ns] * m_cdVolumeLeft) >> kVolumeShift;
        const int right = (cdRight[ns] * m_cdVolumeRight) >> kVolumeShift;
        SSumL[ns] += left;
        SSumR[ns] += right;
        if (toReverb) {
            m_reverb.send(ns, left, right);
        }
    }
}

////////////////////////////////////////////////////////////////////////
// XA audio.
////////////////////////////////////////////////////////////////////////

void PCSX::SPU::impl::playADPCMchannel(xa_decode_t *xap) {
    // Nothing to do when XA streaming is disabled.
    if (!settings.get<Streaming>()) return;
    if (!xap) return;
    // Nothing to do without an XA frequency.
    if (!xap->freq) return;

    // Call the main XA feeder.
    FeedXA(xap);
}

////////////////////////////////////////////////////////////////////////
// Init and exit.
////////////////////////////////////////////////////////////////////////

// Called first by the main emulator.
long PCSX::SPU::impl::init(void) {
    spuRamBase = (uint8_t *)spuMem;

    wipeChannels();
    return 0;
}

void PCSX::SPU::impl::wipeChannels() {
    for (unsigned i = 0; i < MAXCHAN; i++) {
        s_chan[i].adsr.reset();
        s_chan[i].adpcm.reset();
        s_chan[i].volume.reset();
        s_chan[i].data.reset();
        m_adsrShadow[i].reset();
        m_pitchShadow[i] = 0;
        m_fmodShadow[i] = 0;
        m_voicePositions[i].store(0, std::memory_order_relaxed);
        m_unheard[i] = {};
    }
    m_reverb.reset();
}

// Initialization of the mixing buffers.
void PCSX::SPU::impl::SetupMixBuffers() {
    memset(SSumR, 0, NSSIZE * sizeof(int));
    memset(SSumL, 0, NSSIZE * sizeof(int));
    memset(fmodInput, 0, NSSIZE * sizeof(int));

    // Set up the sound buffer pointer.
    pS = (int16_t *)spuBuffer;
}

// Initialization of certain buffers and of the mixing thread.
void PCSX::SPU::impl::SetupThread() {
    SetupMixBuffers();

    // Initialize the thread variables.
    endThread = 0;
    threadEnded = 0;
    // Flag that initialization is complete.
    bSpuInit = 1;

    m_mixerRunning = true;
    hMainThread = std::thread([this]() { MainThread(); });
}

// Kill the mixing thread.
void PCSX::SPU::impl::RemoveThread() {
    // Raise the flag to end the thread.
    endThread = 1;
    {
        std::lock_guard<std::mutex> lock(m_syncMutex);
        m_mixerWake.notify_one();
    }

    using namespace std::chrono_literals;
    // Wait until the thread has ended.
    while (!threadEnded) {
        std::this_thread::sleep_for(5ms);
    }
    std::this_thread::sleep_for(5ms);

    hMainThread.join();

    // No more SPU is running.
    threadEnded = 0;
    bSpuInit = 0;
    m_mixerRunning = false;
}

// Initialize most of the SPU buffers.
void PCSX::SPU::impl::SetupStreams() {
    int i;

    // Allocate the mixing buffer.
    spuBuffer = (uint8_t *)malloc(32768);

    // Allocate the reverb mixing buffer: one interleaved stereo pair per sample.
    i = NSSIZE * 2;
    m_reverb.mixStart = (int *)malloc(i * 4);
    memset(m_reverb.mixStart, 0, i * 4);

    setVoiceDefaults();
}

// The voice state a fresh SPU starts from, before any register write. A hard reset sets it again after loading its
// blank state.
void PCSX::SPU::impl::setVoiceDefaults() {
    // Loop over the sound channels.
    for (unsigned i = 0; i < MAXCHAN; i++) {
        // No per-channel mutex synchronization is used here: it is not needed, and would only slow
        // things down.
        // Initialize the sustain level.
        s_chan[i].adsr.ex().get<exSustainLevel>().value = ADSRFlags::SustainLevelMask;
        m_adsrShadow[i].ex().get<exSustainLevel>().value = ADSRFlags::SustainLevelMask;
        // Nothing but a key-on starts a voice, a write to ENVX doesn't.
        s_chan[i].adsr.kill();
        s_chan[i].data.get<PCSX::SPU::Chan::Mute>().value = false;
        s_chan[i].data.get<PCSX::SPU::Chan::Solo>().value = false;
        s_chan[i].data.get<PCSX::SPU::Chan::IrqDone>().value = 0;
        s_chan[i].adpcm.setLoop(spuRamBase);
        s_chan[i].adpcm.setStart(spuRamBase);
        s_chan[i].adpcm.setCurr(spuRamBase);
    }
}

// Free most of the SPU buffers.
void PCSX::SPU::impl::RemoveStreams(void) {
    // Free the mixing buffer.
    free(spuBuffer);
    spuBuffer = NULL;
    // Free the reverb buffer.
    free(m_reverb.mixStart);
    m_reverb.mixStart = 0;
}

// Called by the main emulator after init.
bool PCSX::SPU::impl::open() { return openWith(true); }

// Called by a host that mixes on its own thread, instead of open().
bool PCSX::SPU::impl::openSynchronous() { return openWith(false); }

bool PCSX::SPU::impl::openWith(bool startThread) {
    // Guard against a redundant open.
    if (spuIsOpen) return true;

    spuIrq = 0;
    // Inside sound RAM, so the data port and a DMA used before the guest sets the address start at
    // its beginning.
    spuAddr = 0;
    endThread = 0;
    threadEnded = 0;
    spuRamBase = (uint8_t *)spuMem;
    mixIrqAddress = 0;
    wipeChannels();
    m_mainVolume.reset();
    m_mainLeftWritten = m_mainRightWritten = false;
    m_cdVolumeLeft = m_cdVolumeRight = kCdVolumeUnity;
    m_cdLeftWritten = m_cdRightWritten = false;
    m_cdQueue.clear();
    xaResampler.silence();
    m_cdIsCDDA = false;
    irqAddress = 0;
    spuStat &= ~StatusFlags::IRQFlag;
    forgetTransfer();
    m_ctrlBefore = 0;
    m_ctrlCycle = 0;

    // The mixer clock starts at sample 0; the first horizon the CPU publishes re-bases it if the
    // CPU is already far along.
    m_eventsPushed = 0;
    m_eventsApplied = 0;
    m_horizonCycle = 0;
    m_mixedSamples = 0;
    m_mixPos = 0;
    m_lastHorizon = 0;
    m_ctrlShadow = 0;
    m_offCycle = 0;
    m_keys = {};
    m_keysPending = false;
    m_keySlot = {};
    m_irqAcksPending = 0;
    m_late.clear();
    m_sends = m_mixesLeft = m_mixesRight = false;
    m_noiseTaken = 0;
    m_stopFrom = MAXCHAN;
    m_wasOff = m_wasOffBefore = 0;
    std::fill_n(noiseLevel, kHeardAfter, 0);

    // Prepare streaming.
    SetupStreams();

    if (startThread) {
        // Start the thread that feeds data.
        SetupThread();
    } else {
        SetupMixBuffers();
    }

    spuIsOpen = 1;

    m_lastUpdated = std::chrono::steady_clock::now();

    resetCaptureBuffer();

    return true;
}

// Called before shutdown.
long PCSX::SPU::impl::close(void) {
    // Guard against closing when not open.
    if (!spuIsOpen) return 0;

    spuIsOpen = 0;

    // No more feeding. There is no thread to stop after openSynchronous().
    if (m_mixerRunning.load()) RemoveThread();
    // No more streaming.
    RemoveStreams();

    m_wavDump.reset();

    return 0;
}

void PCSX::SPU::impl::publishVoicePosition(int ch) {
    const auto& voice = s_chan[ch];
    const uint8_t* block = voice.adpcm.block();
    uint32_t position = 0;
    if (voice.data.get<Chan::On>().value && block) {
        position = kVoicePlaying | uint32_t(block - spuRamBase) << 8 | uint32_t(voice.adpcm.position());
    }
    m_voicePositions[ch].store(position, std::memory_order_relaxed);
}

void PCSX::SPU::impl::publishVoiceStart(int ch) {
    const uint8_t* start = s_chan[ch].adpcm.start();
    m_voiceStarts[ch].store(start ? uint32_t(start - spuRamBase) : UINT32_MAX, std::memory_order_relaxed);
}

std::optional<PCSX::SPUInterface::VoicePosition> PCSX::SPU::impl::getVoicePosition(unsigned voice) {
    if (voice >= MAXCHAN) return std::nullopt;
    const uint32_t position = m_voicePositions[voice].load(std::memory_order_relaxed);
    if (!(position & kVoicePlaying)) return std::nullopt;
    return VoicePosition{(position & ~kVoicePlaying) >> 8, position & 0xff};
}

namespace {

class SoundPreview final : public PCSX::SPU::Preview {
  public:
    SoundPreview(std::shared_ptr<PCSX::SPU::SDLAudio::Sound>&& sound) : m_sound(std::move(sound)) {}
    void stop() override { m_sound->stop(); }
    bool isPlaying() override { return m_sound->isPlaying(); }

  private:
    std::shared_ptr<PCSX::SPU::SDLAudio::Sound> m_sound;
};

}  // namespace

std::shared_ptr<PCSX::SPU::Preview> PCSX::SPU::impl::previewSample(const SPUSample::Extent& extent,
                                                                   std::string& error) {
    if (!spuRamBase || extent.truncated || extent.end > c_spuRamSize || extent.start >= extent.end) {
        error = _("the sample has no end");
        return nullptr;
    }
    std::vector<uint8_t> data;
    {
        // The mixer writes to sound RAM too.
        std::lock_guard<std::mutex> lock(cbMtx);
        data.assign(spuRamBase + extent.start, spuRamBase + extent.end);
    }
    SDLAudio::SoundDescriptor descriptor;
    descriptor.format = SDLAudio::SoundDescriptor::Format::SPU;
    descriptor.rate = 44100;
    if (extent.repeats) {
        if (extent.hasLoop && extent.loop >= extent.start && extent.loop < extent.end) {
            descriptor.loopStart = extent.loop - extent.start;
        } else {
            // It repeats from somewhere unknown, so it plays once.
            data[data.size() - SPUSample::c_blockSize + 1] &= ~SPUSample::c_flagRepeat;
        }
    }
    auto sound = m_audioOut.playSound(data.data(), data.size(), descriptor, error);
    if (!sound) return nullptr;
    return std::make_shared<SoundPreview>(std::move(sound));
}

std::shared_ptr<PCSX::SPU::Preview> PCSX::SPU::impl::previewReplacement(uint64_t signature, uint32_t bytes,
                                                                        std::string& error) {
    const auto overlay = getOverlay();
    const auto* entry = overlay ? overlay->find(signature, bytes) : nullptr;
    if (!entry || entry->pcm.empty()) {
        error = _("the sample has no replacement");
        return nullptr;
    }
    std::vector<int16_t> pcm;
    pcm.reserve(entry->pcm.size());
    for (float v : entry->pcm) pcm.push_back(int16_t(std::clamp(v, -32768.0f, 32767.0f)));
    SDLAudio::SoundDescriptor descriptor;
    descriptor.format = SDLAudio::SoundDescriptor::Format::PCM;
    descriptor.rate = unsigned(std::clamp(std::lround(entry->previewRate()), 1l, 384000l));
    if (entry->loops) {
        descriptor.loopStart = size_t(entry->loopStart);
        descriptor.loopEnd = size_t(entry->loopEnd);
    }
    auto sound = m_audioOut.playSound(reinterpret_cast<const uint8_t*>(pcm.data()), pcm.size() * sizeof(int16_t),
                                      descriptor, error);
    if (!sound) return nullptr;
    return std::make_shared<SoundPreview>(std::move(sound));
}

// The mixer runs at 44.1kHz, the rate the pitch computation assumes, and the sink plays it
// at that same rate. The header sizes are rewritten after every block, so the file is a
// valid WAV at any point, however the emulator ends up exiting.
bool PCSX::SPU::impl::setWavDump(const std::filesystem::path &path) {
    static constexpr uint32_t kRate = 44100;
    static constexpr uint16_t kChannels = 2;
    static constexpr uint16_t kBits = 16;
    static constexpr uint16_t kBlockAlign = kChannels * kBits / 8;

    IO<File> file(new PosixFile(path, FileOps::TRUNCATE));
    if (file->failed()) return false;
    file->writeString("RIFF");
    file->write<uint32_t>(36);
    file->writeString("WAVE");
    file->writeString("fmt ");
    file->write<uint32_t>(16);
    file->write<uint16_t>(1);
    file->write<uint16_t>(kChannels);
    file->write<uint32_t>(kRate);
    file->write<uint32_t>(kRate * kBlockAlign);
    file->write<uint16_t>(kBlockAlign);
    file->write<uint16_t>(kBits);
    file->writeString("data");
    file->write<uint32_t>(0);
    m_wavDump = file;
    m_wavDumpBytes = 0;
    return true;
}

void PCSX::SPU::impl::writeWavDump(const SDLAudio::Frame *frames, size_t count) {
    static_assert(sizeof(SDLAudio::Frame) == 4);
    // The RIFF size fields are 32-bit, which caps a capture at about 6h45m.
    constexpr uint64_t kMaxBytes = UINT32_MAX - 36;
    uint64_t room = (kMaxBytes - m_wavDumpBytes) / sizeof(SDLAudio::Frame);
    bool full = count > room;
    if (full) count = room;
    size_t size = count * sizeof(SDLAudio::Frame);
    try {
        ssize_t written;
        if constexpr (std::endian::native == std::endian::little) {
            written = m_wavDump->write(frames, size);
        } else {
            auto swap16 = [](int16_t v) { return int16_t(uint16_t(v) >> 8 | uint16_t(v) << 8); };
            std::vector<int16_t> le(count * 2);
            for (size_t i = 0; i < count; i++) {
                le[i * 2] = swap16(frames[i].L);
                le[i * 2 + 1] = swap16(frames[i].R);
            }
            written = m_wavDump->write(le.data(), size);
        }
        if (written > 0) m_wavDumpBytes += written;
        m_wavDump->writeAt<uint32_t>(36 + m_wavDumpBytes, 4);
        m_wavDump->writeAt<uint32_t>(m_wavDumpBytes, 40);
        if (written != (ssize_t)size) {
            g_system->log(LogClass::SPU, "WAV dump: write failed, capture stopped\n");
            m_wavDump.reset();
            return;
        }
    } catch (const std::exception &e) {
        g_system->log(LogClass::SPU, "WAV dump: %s, capture stopped\n", e.what());
        m_wavDump.reset();
        return;
    }
    if (full) {
        g_system->log(LogClass::SPU, "WAV dump: reached the 4 GB WAV limit, capture stopped\n");
        m_wavDump.reset();
    }
}

// Called by the main emulator on final exit.
long PCSX::SPU::impl::shutdown(void) { return 0; }

////////////////////////////////////////////////////////////////////////
// Callback setup. Called once, and passes a callback that is invoked on an
// SPU IRQ or a CDDA volume change.
////////////////////////////////////////////////////////////////////////

void PCSX::SPU::impl::registerCDDAVolume(void (*CDDAVcallback)(uint16_t, uint16_t)) { cddavCallback = CDDAVcallback; }

////////////////////////////////////////////////////////////////////////

void PCSX::SPU::impl::playCDDAchannel(int16_t *data, int size) {
    m_cdda.freq = 44100;
    m_cdda.nsamples = size / 4;
    m_cdda.stereo = 1;
    m_cdda.nbits = 16;
    memcpy(m_cdda.pcm, data, size);
    FeedXA(&m_cdda);
}

void PCSX::SPU::impl::setLua(Lua L) {
    L.getfieldtable("PCSX", LUA_GLOBALSINDEX);
    L.getfieldtable("settings");
    L.push("spu");
    settings.pushValue(L);
    L.settable();
    L.pop();
    L.pop();
    m_audioOut.setLua(L);
}

int PCSX::SPU::impl::getEffectiveSpeed() {
    return SDLAudio::effectiveSpeed(settings.get<Speed>().value, g_emulator->getTurboFactor());
}
