/***************************************************************************
 *   Copyright (C) 2019 PCSX-Redux authors                                 *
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
#include <array>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "core/decode_xa.h"
#include "core/spu.h"
#include "core/sstate.h"
#include "json.hpp"
#include "spu/adsr.h"
#include "spu/noise.h"
#include "spu/reverb.h"
#include "spu/sdlaudio.h"
#include "spu/transfer.h"
#include "spu/types.h"
#include "spu/xa-resampler.h"
#include "support/file.h"
#include "support/settings.h"

namespace PCSX {

namespace SPU {

// Compile-time mode axis for the per-voice synthesis loop: a per-voice mode set
// by register writes. It is resolved into a template argument ONCE, at the top of
// each mixed chunk. The mixer splits its chunks at every queued register write, so
// a write to it still takes effect at the sample it was stamped with.
//
// FModRole - this voice's part in frequency modulation. The values match the
//   Chan::FMod encoding, a bit set: setting the pitch-mod bit for voice N makes
//   N a Target and N-1 a Source. A voice in a chain is both (TargetAndSource):
//   its pitch follows N-1 and its own output drives N+1. A source is still
//   heard through its own volume. Hoisting this hoists the ROLE only; the
//   modulation data itself (fmodInput[ns]) stays per-sample.
enum class FModRole { None = 0, Target = 1, Source = 2, TargetAndSource = 3 };

class impl final : public SPUInterface {
  public:
    using json = nlohmann::json;
    bool open() final;
    // SPU functions.
    long init(void) final;
    long shutdown(void) final;
    long close(void) final;
    void wipeChannels();
    void writeRegister(uint32_t, uint16_t) final;
    uint16_t readRegister(uint32_t) final;
    void lockSPURAM() final;
    void unlockSPURAM() final;
    uint8_t *getSpuRam() final { return spuRamBase; }
    void setOverlay(std::shared_ptr<const Overlay> overlay) final {
        std::lock_guard<std::mutex> lock(m_overlayMutex);
        m_overlay = std::move(overlay);
    }
    std::shared_ptr<const Overlay> getOverlay() final {
        std::lock_guard<std::mutex> lock(m_overlayMutex);
        return m_overlay;
    }
    std::shared_ptr<Preview> previewSample(const SPUSample::Extent& extent, std::string& error) final;
    std::shared_ptr<Preview> previewReplacement(uint64_t signature, uint32_t bytes, std::string& error) final;
    std::optional<VoicePosition> getVoicePosition(unsigned voice) final;
    // Where in sound RAM the sample a voice plays, or played last, starts. UINT32_MAX if there is none.
    uint32_t voiceStart(unsigned voice) const { return m_voiceStarts[voice].load(std::memory_order_relaxed); }
    uint32_t getTransferAddr() final { return spuAddr; }
    uint16_t getCtrl() final { return readCtrl(); }
    bool getDMAWaiting() final { return m_dmaWaiting; }
    void setDMAWaiting(bool waiting) final { m_dmaWaiting = waiting; }
    void resetCaptureBuffer() final;
    void eventDue() final;
    // How many samples from the next one to mix on are sure to come without an IRQ9 from a voice or the
    // reverb, as long as no register is written and nothing goes to sound RAM, or UINT64_MAX for no end.
    // Exact, except where a pitch or the header of a block to come is not known yet. With the mixer
    // caught up, or stopped.
    uint64_t samplesWithoutIrq() const;
    void writeDMAMem(uint16_t *, int) final;
    void readDMAMem(uint16_t *, int) final;
    uint32_t dmaStarted(uint32_t blocks, uint32_t blockWords, bool toSpu) final;
    virtual void playADPCMchannel(xa_decode_t *) final;
    void setXAVolume(const uint8_t atv[4]) final {
        for (unsigned i = 0; i < 4; i++) xaAtv[i] = atv[i];
    }

    void save(SaveStates::SPU &) final;
    void load(const SaveStates::SPU &) final;
    void reset() final;

    virtual void setLua(Lua L) override;
    bool setWavDump(const std::filesystem::path &path) final;

    void playCDDAchannel(int16_t *, int) final;
    void registerCDDAVolume(void (*CDDAVcallback)(uint16_t, uint16_t));

    // Number of channels.
    static const size_t MAXCHAN = 24;

    // The per-voice capture mirrors are 0x200 samples each and the write pointer
    // wraps every 0x200; SPUSTAT bit 11 says which half it is in. Both the SPU
    // thread's own advance and the SPUSTAT read-time reconstruction key off these.
    static constexpr int kCaptureRegionSamples = 0x200;
    static constexpr int kCaptureHalfMarker = kCaptureRegionSamples / 2;  // 0x100
    // Number of characters for a channel tag.
    static constexpr unsigned CHANNEL_TAG = 32;
    // Number of samples for the debugger wave plot.
    static const unsigned DEBUG_SAMPLES = 1024;

    uint32_t getFrameCount() override { return m_audioOut.getFrameCount(); }

    void debug() final;
    bool configure() final;
    json getCfg() final { return settings.serialize(); }
    void setCfg(const json &j) final {
        if (j.count("SPU") && j["SPU"].is_object()) {
            settings.deserialize(j["SPU"]);
        } else {
            settings.reset();
        }
    }
    uint32_t getCurrentFrames() override { return m_audioOut.getCurrentFrames(); }
    void waitForGoal(uint32_t goal) override {
#ifdef __EMSCRIPTEN__
        // This is the emulator's real-time throttle: run ahead of the audio
        // device, then block until it has drained enough frames. It is called
        // from psxcounters, i.e. from inside Execute(), and blocking there is
        // exactly what a browser's main thread may not do - it is a futex wait,
        // and it is the reason this build used to need PROXY_TO_PTHREAD.
        //
        // In a browser the pacing belongs to the frame callback instead:
        // Execute() unwinds after one emulated frame, and main.cc only calls it
        // while the CPU is less than the lead ahead of what the device has
        // played, whatever the display refresh. The caller advances
        // m_audioFrames either way.
        (void)goal;
#else
        m_audioOut.waitForGoal(goal);
#endif
    }
    // The mixer cannot run past the CPU, so the CPU has to run ahead of the audio device by at
    // least one device period, or the device finds the ring short. On top of that: two NSSIZE
    // batches, because the mixer waits for whole batches before mixing, and the user's latency
    // margin for host jitter. Before the device has opened, assume a 1024-frame period.
    uint32_t getLeadFrames() override {
        const int marginMs = std::max(0, settings.get<LatencyMargin>().value);
        return devicePeriodFrames() + 2 * NSSIZE + marginMs * 441 / 10;
    }
    int getEffectiveSpeed() override;
    int getLatencyMargin() override { return settings.get<LatencyMargin>().value; }
    void setLatencyMargin(int ms) override { settings.get<LatencyMargin>().value = ms; }
    uint32_t devicePeriodFrames() {
        const uint32_t period = m_audioOut.getPeriodFrames();
        return period ? period : 1024;
    }
    void advanceTo(uint64_t cycle) override { publishHorizon(cycle); }
    void settleAt(uint64_t cycle) override { catchUp(cycle); }

    // Embedding. A host that mixes on its own thread opens the SPU with openSynchronous()
    // instead of open(): the same state, but no mixer thread, and nothing goes to the audio
    // device. The host pulls the output with mixSynchronous() and closes with close() as usual.
    // Register writes are still stamped with the CPU cycle and applied at the matching sample,
    // so the host keeps PCSX::g_emulator's cycle on the same clock as the samples it mixes: a
    // write at cycle (n - 1) * 768 takes effect at sample n. CPU reads do not wait for the mixer in
    // this mode (catchUp is a no-op); the host is the mixer.
    bool openSynchronous();
    // Applies the queued writes as they come due and mixes the next `frames` samples into
    // `out`, as interleaved stereo (2 * frames values). The CPU side is then considered to be
    // at the last sample mixed. Only after openSynchronous(). In this mode the host is both
    // the CPU side and the mixer: register writes, advanceTo() and mixSynchronous() must all
    // come from one thread, since m_lastHorizon and the write queue are not locked against it.
    void mixSynchronous(int16_t *out, size_t frames);

  private:
    struct ADSRFlags {
        enum : uint16_t {
            AttackMode = 1 << 15,      // 15 0=Linear, 1=Exponential
            AttackShiftMask = 0x7c00,  // 14-10 0..1Fh = Fast..Slow
            AttackStepMask = 0x300,    // 9-8 0..3 = "+7,+6,+5,+4"
            DecayShiftMask = 0xf0,     // 7-4 0..0Fh = Fast..Slow
            SustainLevelMask = 0xf,    // 3-0 0..0Fh  ;Level=(N+1)*800h
            // Flags for the upper 16 bits of the register, shifted right by 16 bits.
            SustainMode = 1 << 15,       // 31 0=Linear, 1=Exponential
            SustainDirection = 1 << 14,  // 30  0=Increase, 1=Decrease (until Key OFF flag)
            SustainShiftMask = 0x1f00,   // 28-24 0..1Fh = Fast..Slow
            SustainStepMask = 0xc0,      // 23-22 0..3 = "+7,+6,+5,+4" or "-8,-7,-6,-5") (inc/dec)
            ReleaseMode = 1 << 5,        // 21 0=Linear, 1=Exponential
            ReleaseShiftMask = 0x1f      // 20-16 0..1Fh = Fast..Slow
        };
    };

    struct ControlFlags {
        enum : uint16_t {
            CDAudioEnable = 1 << 0,         // 0 0=Off, 1=On (for CD-DA and XA-ADPCM)
            ExternalAudioEnable = 1 << 1,   // 1 0=Off, 1=On
            CDReverbEnable = 1 << 2,        // 20=Off, 1=On (for CD-DA and XA-ADPCM)
            ExternalReverbEnable = 1 << 3,  // 3 0=Off, 1=On
            RAMTransferModeMask = 0x0030,   // 5-4 0=Stop, 1=ManualWrite, 2=DMAwrite, 3=DMAread
            TransferManual = 0x0010,
            TransferDMAWrite = 0x0020,
            TransferDMARead = 0x0030,
            IRQEnable = 1 << 6,           // 6 0=Disabled/Acknowledge, 1=Enabled; only when Bit15=1
            ReverbMasterEnable = 1 << 7,  // 7 0=Disabled, 1=Enabled
            NoiseStepMask = 0x0300,       // 9-8 0..03h = Step "4,5,6,7"
            NoiseShiftMask = 0x3c00,      // 13-10 0..0Fh = Low .. High Frequency
            Mute = 1 << 14,               // 14 0=Mute, 1=Unmute
            Enable = 1 << 15              // 15 0=Off, 1=On
        };
    };
    // IRQ9 needs both bits: clearing either one drops the flag, and no match raises it.
    static constexpr bool irqEnabled(uint16_t ctrl) {
        return (ctrl & (ControlFlags::Enable | ControlFlags::IRQEnable)) ==
               (ControlFlags::Enable | ControlFlags::IRQEnable);
    }

    struct StatusFlags {
        enum : uint16_t {
            SPUModeMask = 0x3f,        // 5-0 Current SPU Mode(same as SPUCNT.Bit5 - 0, but, applied a bit delayed)
            IRQFlag = 1 << 6,          // 6 IRQ9 Flag (0=No, 1=Interrupt Request)
            DMARWRequest = 1 << 7,     // 7 Data Transfer DMA Read/Write Request (0=No, 1=Yes), bit 8 or bit 9
            DMAReadRequest = 1 << 8,   // 8 Data Transfer DMA Read Request (0=No, 1=Yes)
            DMAWriteRequest = 1 << 9,  // 9 Data Transfer DMA Write Request (0=No, 1=Yes)
            DMABusy = 1 << 10,         // 10 A transfer by hand is running (0=Ready, 1=Busy)
            CBIndex = 1 << 11,         // 11 Writing to First/Second half of Capture Buffers (0=First, 1=Second)
            // 15-12 Unknown/Unused (seems to be usually zero)
        };
    };

    // Sound buffer sizes.
    // 400 ms complete sound buffer.
    static const size_t SOUNDSIZE = 70560;

    // Roughly 1 ms of data.
    static constexpr size_t NSSIZE = 45;

    // SPU.
    void MainThread();
    // Mixes n (1..NSSIZE) samples starting at m_mixPos and appends them to the output buffer.
    void mixChunk(int n);
    // Reads the voice's part in pitch modulation once, calls the matching
    // synthesizeVoice instantiation, and mixVoice().
    void synthesizeChannel(int ch, SPUCHAN *voice, int n);
    template <FModRole Role>
    bool synthesizeVoice(int ch, SPUCHAN *voice, int n);
    void readVoice(int ch, SPUCHAN *voice);
    // The simpler interpolations hold one sample where the SPU's window has four.
    int readAhead() const { return settings.get<Interpolation>() >= 2 ? 0 : 3; }
    void checkVoiceIrq(SPUCHAN *voice);
    void watchVoiceIrq(SPUCHAN *voice);
    void triggerIrq();
    int takeOwed(SPUCHAN *voice);
    void walkSilentVoice(int ch, SPUCHAN *voice, int n, const int *modulator);
    void mixVoice(int ch, SPUCHAN *voice, int n, bool silent);
    void captureVoice(int ch, const int16_t *samples, int n);
    void writeCaptureBufferCD(int numbSamples);
    // Hands the mixed frames to the audio device. Blocks while the device ring is full; returns
    // false if the thread was asked to end while blocked.
    bool flushOutput();
    void SetupStreams();
    void setVoiceDefaults();
    void RemoveStreams();
    void SetupMixBuffers();
    void SetupThread();
    void RemoveThread();
    bool openWith(bool startThread);
    void StartSound(SPUCHAN *voice);
    // Read-time reconstruction. A CPU read of ENVX or of SPUSTAT bit 11 asks what
    // the SPU is doing at the reader's own cycle, which the mixer thread, running
    // behind the CPU, may not have reached. Guests poll both, so waiting for the
    // mixer on each read (catchUp) would cost a thread round trip per sample of
    // polling. Both quantities are pure functions of elapsed samples, so evaluate
    // them against the reader's cycle on the CPU side instead. The mixer keeps
    // using its own live envelope.
    uint16_t reconstructEnvelope(int ch, uint64_t cycle);
    void walkReadoutTo(int ch, uint64_t last);
    // Before something the voice reads changes: with all that the mixer has read by then.
    void walkToMixer(int ch, uint64_t cycle) {
        const auto &cp = m_envelopeCheckpoint[ch];
        if (cp.keyedOn && cycle >= cp.keyOnCycle) walkReadoutTo(ch, cycleToSample(cycle));
    }
    // Samples elapsed at a CPU cycle, on the hardware 768 cycles/sample ratio.
    uint64_t cycleToSample(uint64_t cycle) const;
    // How many voices the SPU has come to at a cycle, in the sample it is in. It goes through them one after the
    // other, 24 cycles each, from voice 0 on. The first one comes about 16 cycles after SPUSTAT changes, and the
    // mute bit after the last (SCPH-1001 and 7001).
    unsigned turnsTaken(uint64_t cycle) const { return turnsTakenAt(phaseOf(cycle)); }
    static unsigned turnsTakenAt(unsigned phase) { return std::min<unsigned>((phase + 8) / 24, kAllTurns); }
    // Within a turn these three come one after the other (SCPH-1001). The voice's bit in EON and the next voice's in
    // PMON are taken with the rates, and so is ENVX here, whose place is only known to 8 cycles.
    enum Taken : int { kRatesTaken = 13, kPitchTaken = 21, kVolumeTaken = 29 };
    static unsigned turnsTakenAt(int phase, Taken what) { return turnsTakenAt(std::max(phase + 16 - what, 0)); }
    // The cycle for something that goes by turnsTaken(), if it is about one of these.
    static uint64_t cycleFor(uint64_t cycle, Taken what) { return cycle + 16 - std::min<uint64_t>(what, cycle + 16); }
    // A voice takes its start and repeat address shortly before its turn. For voices 0 and 1 that is at cycles 568
    // and 592 of the sample before, and a later write waits for the next sample (SCPH-1001, 5501 and 7001).
    static bool isAddressLate(uint32_t voice, unsigned phase) { return voice < 2 && phase >= 568 + voice * 24; }
    // For the others a write before this place counts for the sample it is made in.
    static bool isAddressEarly(uint32_t voice, unsigned phase) { return voice >= 2 && phase < voice * 24 - 27; }
    // How many times it has taken them by a cycle.
    uint64_t addressesTaken(uint32_t voice, uint64_t cycle) const {
        const unsigned phase = phaseOf(cycle);
        return cycleToSample(cycle) + (isAddressLate(voice, phase) ? 1 : 0) + (isAddressEarly(voice, phase) ? 0 : 1);
    }
    unsigned phaseOf(uint64_t cycle) const { return cycle - sampleToCycle(cycleToSample(cycle)); }
    // The last sample of which ENVX and VOLX show the voice's step. A step of the envelope or of a sweep
    // shows from its turn on (SCPH-1001, 5501 and 7001).
    uint64_t shownSample(uint32_t voice, uint64_t cycle) const {
        const uint64_t sample = cycleToSample(cycle);
        return sample && voice >= turnsTaken(cycle) ? sample - 1 : sample;
    }
    // The CPU cycle a sample is produced at; cycleToSample's inverse.
    uint64_t sampleToCycle(uint64_t sample) const;
    // Installs a new 16.16 pitch step and notifies the interpolator.
    void setPitchStep(SPUCHAN *voice, int32_t step);
    void VoiceChangeFrequency(SPUCHAN *voice);
    void FModChangeFrequency(SPUCHAN *voice, int factor);

    // Emulated time.
    //
    // The mixer thread advances in emulated time, not in wall-clock time. The CPU thread
    // publishes how far it has run (m_horizonCycle) and the mixer never mixes a sample the CPU
    // has not reached. Every register write is stamped with the CPU cycle it happened at and
    // queued; the mixer applies it at that sample, splitting its batch there. So the mixer
    // always runs BEHIND the CPU, and a CPU read of anything the mixer owns (ENDX, SPU RAM,
    // the latched repeat address) first waits for the mixer to reach the reader's cycle
    // (catchUp). ENVX and SPUSTAT bit 11 are still reconstructed on the CPU side without
    // waiting, because guests poll them.
    //
    // Sample index s is the s-th output sample since the clock started, produced at cycle
    // s * 768. sampleAfter(c) is the first sample produced strictly after cycle c, which is
    // both where a write at c takes effect and how far the mixer may run once the CPU is at c.
    struct RegisterEvent {
        uint64_t sample;
        uint32_t reg;
        uint16_t value;
        // The cycle of the write in the sample before.
        int16_t phase;
    };
    static constexpr size_t kEventQueueSize = 16384;
    static_assert((kEventQueueSize & (kEventQueueSize - 1)) == 0);
    uint64_t sampleAfter(uint64_t cycle) const { return cycleToSample(cycle) + 1; }
    // CPU thread. Lets the mixer run up to `cycle`. A jump backwards (reset) or far forwards
    // re-bases the mixer clock instead.
    void publishHorizon(uint64_t cycle);
    // CPU thread. Returns once every sample up to `cycle` is mixed and every queued write
    // applied. A no-op while the mixer thread is not running.
    void catchUp(uint64_t cycle);
    // CPU thread. Schedules Schedule::SPUIRQ for whatever comes first: the sample at which the
    // capture/decode-buffer walk reaches the IRQ address, the one at which a transfer does, or the end
    // of a transfer by hand.
    void armEvents();
    void scheduleEvents();
    // The flag is up, and no write to SPUCNT that takes it down is on its way. The mixer takes the flag down
    // before it counts such a write as done, so the count has to be read first.
    bool irqFlagStays() const { return !m_irqAcksPending.load() && (spuStat & StatusFlags::IRQFlag); }
    // CPU thread. The mixer runs behind the CPU, and an IRQ9 of a voice or of the reverb would come late by
    // that much. So the CPU works out how long none can come, brings the mixer up to there and looks again.
    // This makes it look at the next sample, for a write that may have changed the answer.
    void lookForIrq(uint64_t cycle);
    void findTransferIrq(uint64_t now);
    void raiseTransferIrq(uint64_t cycle);
    void forgetTransfer();
    bool takeBack(uint32_t n, uint16_t *to, uint64_t cycle);
    void settleTransfer(uint64_t cycle);
    void setTransferMode(uint16_t ctrl, uint64_t cycle);
    void setTransferAddress(uint32_t address, uint64_t cycle);
    void pushFifo(uint16_t val, uint64_t cycle);
    uint16_t transferStatus(uint64_t cycle) const;
    // CPU thread. Stops the mixer, applies whatever is queued, and restarts it at `cycle`.
    void resync(uint64_t cycle);
    void pushEvent(uint64_t cycle, uint32_t reg, uint16_t value);
    // Applies every queued write regardless of its stamp. Only with the mixer stopped.
    void drainEventsNow();
    // Mixer thread.
    void applyDueEvents();
    void waitForWork();
    void publishProgress();
    // The mixer-side half of a register write: everything the voices and the mix see.
    // writeRegister is the CPU-side half, which stamps and queues it.
    void applyRegister(uint32_t reg, uint16_t val, int phase = kTooLate);
    bool applyMixVolume(uint32_t r, uint16_t val);
    // CPU-side shadows of state the mixer owns, rebuilt from the mixer's state after a load.
    void rebuildShadows();
    void saveEnvelopeCheckpoints(SaveStates::EnvelopeCheckpoints &);
    void loadEnvelopeCheckpoints(const SaveStates::EnvelopeCheckpoints &);
    uint16_t readCtrl();
    void decodeAdsrLow(AdsrEnvelope &adsr, uint16_t val);
    void decodeAdsrHigh(AdsrEnvelope &adsr, uint16_t val);

    // What a voice reads and its envelope are heard this many samples later, and so is the noise. What is
    // done with them then goes by the registers of that time: NON, EON, the volumes, the mute bit. A write
    // to one of these counts from the voice's turn on, in the sample of the write or in the next, and the
    // volumes take one more (SCPH-1001, 5501 and 7001; in the reverb input and the capture buffers alike).
    static constexpr int kHeardAfter = 2;
    // Main volume counts for the next sample, or for the one after it if the SPU has taken it already
    // (SCPH-1001, on the digital output).
    static constexpr int kMainHeardAfter = 1;
    // The mix comes after the voices, first the right side and then the left. It takes main volume and the mute
    // bit there, and MVOLX changes (SCPH-1001, 5501 and 7001).
    static constexpr int kMixLeftCycle = 736;
    static constexpr int kMixRightCycle = 704;
    // The cycle the SPU takes an output volume of the reverb unit or CD input volume at.
    static int takenCycle(uint32_t r);
    // The last sample whose mix has been made at a cycle.
    uint64_t mixedSample(uint64_t cycle, unsigned turn) const {
        const uint64_t sample = cycleToSample(cycle);
        return sample && phaseOf(cycle) < turn ? sample - 1 : sample;
    }
    struct Unheard {
        static constexpr int32_t kNoOverlay = INT32_MIN;
        // The oldest first.
        int32_t sample[kHeardAfter] = {};
        int32_t envelope[kHeardAfter] = {};
        int32_t overlay[kHeardAfter] = {kNoOverlay, kNoOverlay};
        // How many of these the envelope has stepped for, and the state it had before the last step.
        int steps = 0;
        int32_t state = 0;
    };
    Unheard m_unheard[MAXCHAN];
    // What the voice above is modulated with (VxOUTX, 16 bits).
    static int32_t output(int32_t sample, int32_t envelope);
    int32_t unheardOutput(int ch, int i) const;
    void redoSteps(int ch, bool before);
    void rewriteEnvelope(int ch, uint16_t val, bool before);
    void stopVoice(int ch);
    // SPUCNT bit 15 is 0 in the sample before m_mixPos from the turn of this voice on. stopVoices() stops
    // them up to `end`, which is where the bit came back.
    unsigned m_stopFrom = MAXCHAN;
    void stopVoices(unsigned end);
    // Of a voice that is starting: whether bit 15 was 0 at its turn in that sample, and in the one before.
    uint32_t m_wasOff = 0;
    uint32_t m_wasOffBefore = 0;
    void stopStart(SPUCHAN *voice, int fetch, bool offBefore, bool advanced);
    void moveInRing(SPUCHAN *voice, int64_t placeBefore, int32_t step);
    void switchVoices(uint16_t val, unsigned turns);
    // NON as the voices above hear it, which is before anyone else does.
    uint32_t m_noiseTaken = 0;
    template <typename Decode>
    void rewriteRates(int ch, bool before, Decode decode);
    // Slots of the per-voice sample buffer in a save state, after those of the interpolator. 0 in the first
    // for a state that has none of it.
    static constexpr int kUnheardSlot = 51;
    void saveUnheard(int ch, Protobuf::Int32 *sb) const;
    void loadUnheard(int ch, const Protobuf::Int32 *sb);

    // Mixer thread: writes that are not due yet.
    struct LateWrite {
        uint64_t sample;
        uint32_t reg;
        uint16_t value;
        // Of an EON or NON write, the voices it is for. Of one to SPUCNT, what of it.
        uint32_t voices;
        enum : uint32_t { Send = 1, MixLeft = 2, MixRight = 4 };
        // For the reverb unit. mixChunk() hands it over with the sample before, and the unit takes it there, at this
        // place.
        static constexpr uint32_t ToReverb = 1u << 31;
        int phase = 0;
    };
    std::vector<LateWrite> m_late;
    std::vector<ReverbUnit::Write> m_reverbDue;
    void applyLate(const LateWrite &write);
    void applyAddress(int ch, uint32_t r, uint16_t val);
    void applyAddressBefore(int ch, uint32_t r, uint16_t val);
    void applyLateWrites();
    void flushLateWrites();
    // For a save state: what the mixer goes by until the write counts, and the writes that wait in a loaded one.
    uint16_t valueBefore(const LateWrite &write) const;
    void saveLateWrites(SaveStates::SPULateWrites &field) const;
    void loadLateWrites(const SaveStates::SPULateWrites &field);
    // The volume for what is heard at a sample.
    static void stepVolume(VoiceVolume &volume, uint64_t sample) {
        sample > kHeardAfter ? volume.step(sample - kHeardAfter) : volume.take();
    }
    uint64_t untilLateWrite(uint64_t n) const;
    // SPUCNT bit 14, as the voices are heard: in the reverb input and in the mix.
    bool m_sends = false;
    bool m_mixesLeft = false;
    bool m_mixesRight = false;

    static constexpr unsigned kAllTurns = MAXCHAN + 1;
    // For the phase of a write that is too late to look back: it comes after the turns of all voices, and counts
    // in this sample for what is still to be made.
    static constexpr int kTooLate = -1;

    RegisterEvent m_events[kEventQueueSize];
    std::atomic<uint64_t> m_eventsPushed = 0;   // written by the CPU thread only
    std::atomic<uint64_t> m_eventsApplied = 0;  // written by the mixer thread only
    std::atomic<uint64_t> m_horizonCycle = 0;   // written by the CPU thread only
    std::atomic<uint64_t> m_mixedSamples = 0;   // written by the mixer thread only
    uint64_t m_mixPos = 0;                      // mixer thread: samples [0, m_mixPos) are mixed
    uint64_t m_lastHorizon = 0;                 // CPU thread
    std::atomic<bool> m_mixerRunning = false;
    std::atomic<bool> m_mixerWaiting = false;
    std::atomic<bool> m_cpuWaiting = false;
    std::mutex m_syncMutex;
    // What getVoicePosition returns, written by the mixer thread after each chunk: the block address
    // times 256, plus the samples taken, plus kVoicePlaying.
    static constexpr uint32_t kVoicePlaying = 1u << 31;
    std::atomic<uint32_t> m_voicePositions[MAXCHAN] = {};
    void publishVoicePosition(int ch);
    // Where each voice's sound started, as an offset into sound RAM, or UINT32_MAX. The start register
    // may already hold the next one's.
    std::atomic<uint32_t> m_voiceStarts[MAXCHAN] = {};
    void publishVoiceStart(int ch);
    // Set from the UI thread, read by the mixer at key-on.
    std::mutex m_overlayMutex;
    std::shared_ptr<const Overlay> m_overlay;
    void startOverlay(SPUCHAN *voice);
    std::condition_variable m_mixerWake;
    std::condition_variable m_cpuWake;
    // SPUCNT as last written by the CPU, which is what a CPU read returns. The mixer's spuCtrl
    // may not have applied the write yet.
    uint16_t m_ctrlShadow = 0;
    // When SPUCNT bit 15 went to 0, while m_ctrlShadow has it at 0.
    uint64_t m_offCycle = 0;
    // The first sample of a voice that this reaches.
    uint64_t offSample(uint32_t ch) const {
        return std::max(shownSample(ch, m_offCycle) + 1, m_envelopeCheckpoint[ch].serviceSample);
    }
    void setEnabled(bool enabled, uint64_t cycle);
    void SetEnvelope(int ch, uint16_t val, uint64_t cycle);
    // CTRL writes that take the IRQ9 flag down, queued and not yet applied by the mixer. While any is, the
    // mixer's SPUSTAT bit 6 predates an acknowledge the CPU has already written.
    std::atomic<uint32_t> m_irqAcksPending = 0;
    // The ENVX walk runs on the CPU thread and needs the voice configuration as of the
    // reader's cycle, which the mixer's copy may not have reached yet.
    AdsrEnvelope m_adsrShadow[MAXCHAN];
    uint16_t m_pitchShadow[MAXCHAN] = {};
    uint8_t m_fmodShadow[MAXCHAN] = {};

    // Registers. Each has a CPU-side half (bookkeeping for reads, the ENVX walk) and a
    // mixer-side half (Apply), run when the queued write comes due.
    void writeKeys(uint32_t reg, uint16_t val, uint64_t cycle);
    void settleKeys(uint64_t cycle);
    void settleWalks(uint64_t cycle);
    void logKeys(uint32_t reg, uint16_t val, uint64_t cycle);
    void SoundOn(int start, int end, uint16_t val, uint64_t cycle);
    void SoundOnApply(int start, int end, uint16_t val);
    void SoundOff(int start, int end, uint16_t val, uint64_t cycle);
    void latchKeys();
    uint64_t lookAtKeys(uint64_t n);
    bool keysIgnored(int ch, uint64_t cycle) const;
    void SoundOffApply(int start, int end, uint16_t val);
    void FModOn(int start, int end, uint16_t val, uint64_t cycle);
    void FModOnApply(int start, int end, uint16_t val, unsigned turns);
    void SetPitch(int ch, uint16_t val, uint64_t cycle);
    void SetPitchApply(int ch, uint16_t val, bool beforeVoice);

    // XA.
    void FeedXA(xa_decode_t *xap);

    int spuIsOpen;

    // PSX buffer and addresses.
    uint16_t regArea[10000];
    // Note that SPU ram is a uint16_t, so total size is 512KB.
    uint16_t spuMem[256 * 1024];
    // Byte-addressable view of spuMem; the base for every sound-RAM pointer and
    // for the offset math that stores/restores those pointers (e.g. savestates).
    uint8_t *spuRamBase = nullptr;
    uint8_t *irqAddress = 0;
    uint8_t *spuBuffer;
    uint8_t *mixIrqAddress = 0;

    struct CaptureBuffer {
        static const int CB_SIZE = 1024 * 16;
        // These buffers have to be large enough to allow the CD-XA to stream in enough data.
        uint16_t CDCapLeft[CB_SIZE] = {0};
        uint16_t CDCapRight[CB_SIZE] = {0};

        int32_t startIndex = 0;
        int32_t endIndex = 0;
        int32_t currIndex = 0;
    };
    std::mutex cbMtx;

    // The temporary capture buffer for CD audio left/right.
    CaptureBuffer captureBuffer;
    // Emulated cycle of the last CD audio fed to the capture buffer. While the CD is
    // feeding, an empty buffer means the emulation is behind the mixer, not silence.
    // 0 means the CD has not fed anything yet.
    std::atomic<uint64_t> cdFeedCycle = 0;
    // The capture buffer index for voice 1 and voice 3.
    int32_t capBufVoiceIndex = 0;

    // CD audio input (CD-DA, and XA-ADPCM after the decoder's 44.1 kHz resampler), queued on
    // the emulated sample clock. FeedXA stamps each frame with the sample it plays at; mixChunk
    // takes one frame per output sample and adds it to the mix through CD volume and SPUCNT
    // bit 0, ahead of main volume. Shared under cbMtx.
    struct CdAudioQueue {
        static constexpr size_t kSize = 16384;
        static_assert((kSize & (kSize - 1)) == 0);
        // A stream plays this many samples (about 46ms) after the sector that starts it
        // arrives, so the drive's sector-to-sector timing jitter and the small per-sector
        // difference between the fed sample count and real time do not gap the audio.
        static constexpr uint64_t kCushion = 2048;
        // A sector landing within this of where the stream expects it continues that stream,
        // jittered; anything further off (a stop, a seek, a new stream) starts fresh with a
        // cushion. Wide enough for the jitter, narrow enough to keep a real silence a silence.
        static constexpr uint64_t kResumeWindow = 2048;
        int16_t left[kSize] = {};
        int16_t right[kSize] = {};
        uint64_t stamp[kSize] = {};
        uint64_t pushed = 0;
        uint64_t popped = 0;
        // The sample right after the last queued frame: where the stream continues.
        uint64_t next = 0;
        // Whether the last start() came after an earlier stream had run out. False for the
        // first stream since clear(): a loaded save state may be in the middle of it.
        bool startedAfterGap = false;
        void clear() {
            popped = pushed;
            next = 0;
        }
        // The stamp for the first frame of audio the CD delivers at sample `arrival`. A sector
        // close to where the stream left off continues it; anything else starts a fresh stream.
        uint64_t start(uint64_t arrival) {
            startedAfterGap = false;
            const bool sameStream =
                next != 0 && arrival <= next + kResumeWindow && next <= arrival + kCushion + kResumeWindow;
            if (sameStream) return next;
            startedAfterGap = next != 0 && arrival > next + kResumeWindow;
            popped = pushed;
            return arrival + kCushion;
        }
        void push(int16_t l, int16_t r, uint64_t s) {
            // Full: the oldest frame goes.
            if (pushed - popped == kSize) popped++;
            const size_t i = pushed & (kSize - 1);
            left[i] = l;
            right[i] = r;
            stamp[i] = s;
            pushed++;
            next = s + 1;
        }
    };
    CdAudioQueue m_cdQueue;
    void mixCdInput(int n);
    // CD audio input volume (1F801DB0h/1DB2h), mixer side: the signed register value, which
    // scales by value/0x8000. Like main volume, each side stays at unity (0x8000) until software
    // first writes it.
    static constexpr int32_t kCdVolumeUnity = 0x8000;
    int32_t m_cdVolumeLeft = kCdVolumeUnity;
    int32_t m_cdVolumeRight = kCdVolumeUnity;
    bool m_cdLeftWritten = false;
    bool m_cdRightWritten = false;
    // Savestate load: replays the written sides of main and CD volume from regArea.
    void replayMixVolumes(uint32_t writtenMask);
    uint32_t mixVolumeWrittenMask() const;

    // User settings.
    SettingsType settings;

    // Main info struct for each channel.

    SPUCHAN s_chan[MAXCHAN + 1];  // channel + 1 infos (1 is security for fmod handling)
    ReverbUnit m_reverb;          // global reverb unit: work state + Pete/Neill reverb DSP

    NoiseGenerator m_noise;  // global noise generator: LFSR + shift/step clock

    // Main volume (1F801D80h/1D82h), decoded like a voice volume and applied to the whole
    // mix. Each side stays at unity until software first writes it, so a program that never
    // programs main volume (or a BIOS that leaves it to the game) sounds as it always did.
    VoiceVolume m_mainVolume;
    bool m_mainLeftWritten = false;
    bool m_mainRightWritten = false;

    // ENDX (1F801D9C/1D9E): one bit per voice, set when the voice consumes an
    // ADPCM block carrying the end flag, cleared on key-on and by a write.
    std::atomic<uint32_t> spuEndx = 0;

    // Storage for the PSX register values.
    // The mixer thread writes these; the CPU thread reads SPUSTAT, so they stay atomic.
    std::atomic<uint16_t> spuCtrl = 0;
    std::atomic<uint16_t> spuStat = 0;
    // The last sound RAM transfer, and what the CPU wrote to the data port that is not in sound RAM
    // yet. In the DMA read mode it is what the FIFO read before the transfer address was written again.
    // CPU thread only.
    Transfer m_transfer;
    uint16_t m_fifo[Transfer::kFifoSize] = {};
    uint32_t m_fifoCount = 0;
    // How many of these belong to the transfer by hand that is running. The others wait for SPUCNT.
    uint32_t m_fifoMoving = 0;
    // What the last halfwords of a DMA write replaced, by address, for a stop before they have landed.
    uint16_t m_replaced[Transfer::kFifoSize] = {};
    uint32_t m_replacedCount = 0;
    // The cycle SPUSTAT shows an IRQ9 from the transfer address at, 0 for none, and the one at which the
    // address gets there.
    uint64_t m_transferIrqCycle = 0;
    uint64_t m_transferMatchCycle = 0;
    // When to look for an IRQ9 of the mixer's next, or 0 for not at all.
    uint64_t m_irqLookCycle = 0;
    // SPUSTAT is put together once per sample: SPUCNT before its last write, and when that was.
    uint16_t m_ctrlBefore = 0;
    uint64_t m_ctrlCycle = 0;
    // See SPUInterface::getDMAWaiting. CPU thread only.
    bool m_dmaWaiting = false;
    uint16_t spuIrq = 0;
    // Sound RAM transfer address, in bytes: where the next halfword of the CPU's side goes or comes from.
    uint32_t spuAddr = 0;
    // Thread handling.
    std::atomic<int> endThread = 0;
    std::atomic<int> threadEnded = 0;
    int bSpuInit = 0;

    std::thread hMainThread;
    // Flags for faster testing of whether a new channel starts.
    uint32_t newChannelMask = 0;

    // Per-voice envelope reconstruction state, owned by the CPU thread. Save states
    // carry it. Older ones do not have all of it, and it is rebuilt from the mixer's voice.
    //
    // The walk starts from the KEY ON write's cycle, stamped by SoundOn on the CPU
    // side. The mixer applies the same key-on at sampleAfter() of that cycle.
    struct EnvelopeCheckpoint {
        uint64_t keyOnCycle = 0;     // CPU cycle of the KEY ON write
        uint64_t serviceSample = 0;  // sample the mixer services that key-on on
        uint64_t keyOffCycle = 0;    // CPU cycle of the KEY OFF write, 0 while none
        bool keyedOn = false;
        // Walk cache. Reads arrive in increasing cycle order (the guest polls), so
        // stepping forward from the last answer makes each read O(1) amortised
        // instead of O(samples since key-on).
        uint64_t cachedSample = 0;
        int32_t cachedState = 0;
        int32_t cachedVol = 0;
        int32_t volBefore = 0;  // a step earlier
        bool cachedOn = true;
        // The readout, walked alongside the envelope so the walk knows the sample where an end block
        // without repeat stops the voice (AdpcmDecoder). Offsets into SPU RAM.
        static constexpr uint32_t kNoLoop = UINT32_MAX;
        uint32_t block = 0;           // the block being read
        uint32_t loop = 0;            // repeat address
        bool ignoreLoop = false;      // the repeat address was written by the CPU
        int group = 0;                // halfwords of it already read
        int queued = 0;               // samples read and not taken
        int lead = 0;                 // output samples still to walk before the first step
        int32_t pos = 0;              // 16.16 pitch counter, same as Interpolator
        int32_t pitchStep = 0x10000;  // 16.16 pitch step
        bool endsNext = false;        // AdpcmDecoder::endsNext()
        // Its last sample again: whether it went to the repeat address, and AdpcmDecoder::loopBeforeFetch().
        bool jumped = false;
        uint32_t loopBefore = 0;
        uint64_t readoutSteps = 0;    // samples walked from the envelope's first step on
        bool ended = false;           // an end block without repeat stopped the voice
        uint64_t endStep = 0;         // the first step that is 0 because of it
        bool untracked = false;       // pitch-modulated since key-on, so the cursor is unknown
        // An address the voice does not take before this sample (isAddressLate).
        struct Late {
            uint64_t sample = UINT64_MAX;
            uint32_t address = 0;
        };
        Late lateStart, lateLoop;
        // Where the cursor and the repeat address were at KEY ON, for a walk rebuilt from it.
        uint32_t keyOnBlock = 0;
        uint32_t keyOnLoop = kNoLoop;
        // The sample of the envelope's first step.
        uint64_t firstStep() const { return serviceSample + AdpcmDecoder::kKeyOnSilentSamples; }
        // The next one to walk.
        uint64_t next() const { return firstStep() + readoutSteps - lead; }
    };
    EnvelopeCheckpoint m_envelopeCheckpoint[MAXCHAN];

    // KON and KOFF are plain registers that the SPU looks at once every two samples, and then
    // forgets. A second write to the same half before that replaces the first, so a voice that was
    // only in the first one is not keyed (SCPH-1001, 5501, 7001).
    struct Keys {
        std::array<uint16_t, 2> on = {}, off = {};  // voices 0 to 15, 16 to 23
        uint16_t &half(uint32_t reg);
    };
    // Mixer side: what the next look finds.
    Keys m_keys;
    bool m_keysPending = false;
    // CPU side: the same, kept from the ENVX walks until one of them, or a write, gets past the look
    // (settleKeys). The repeat addresses are the ones the look will find.
    struct KeySlot {
        bool pending = false;
        uint64_t cycle = 0;  // CPU cycle of the last write
        Keys keys;
        uint32_t loggedOn = 0, loggedOff = 0;
        std::array<uint32_t, MAXCHAN> loop = {};
    };
    KeySlot m_keySlot;
    // Written by the mixer when a voice starts, for settleKeys(): the sample, and the repeat address after
    // what the old note read there.
    struct Started {
        uint64_t sample = 0;
        uint32_t loop = 0;
    };
    std::array<Started, MAXCHAN> m_started = {};
    bool keysLookedAt(uint64_t cycle) const;
    void readRepeatAddresses();
    // The cycle after the last write to each repeat address.
    std::array<uint64_t, MAXCHAN> m_loopWritten = {};
    // Whether the voice has yet to come to it, and so to what it reads there.
    bool isLoopWaiting(int ch, uint64_t cycle) const {
        return m_loopWritten[ch] && addressesTaken(ch, m_loopWritten[ch] - 1) == addressesTaken(ch, cycle);
    }
    // The repeat address of the voice's next sample, or kNoLoop.
    uint32_t repeatAddress(int ch) const;
    // The sample from which on a voice goes by an address written at `cycle`.
    uint64_t addressTaken(int ch, uint64_t cycle) const {
        const uint64_t after = sampleAfter(cycle);
        if (isAddressEarly(ch, phaseOf(cycle))) return std::max<uint64_t>(after - 1, 1);
        return after + (isAddressLate(ch, phaseOf(cycle)) ? 1 : 0);
    }
    void moveKeyOn(int ch, uint64_t cycle);
    void moveLoop(int ch, uint64_t cycle, uint32_t address);
    static void takeLateAddresses(EnvelopeCheckpoint &cp, uint64_t sample);
    bool readsStartAddress(int ch) const;
    // The start address register, in bytes.
    uint32_t startAddress(int ch) const { return uint32_t(regArea[(ch * 0x10 + 6) >> 1]) << 3; }
    void resetReadoutWalk(int ch);
    bool walkReadout(EnvelopeCheckpoint &cp);
    void latchHeader(EnvelopeCheckpoint &cp);

    void (*cddavCallback)(uint16_t, uint16_t) = 0;

    // These were local variables before, but the timer procedure requires them to be global.

    int SSumR[NSSIZE];
    int SSumL[NSSIZE];
    int fmodInput[NSSIZE];
    // The shared noise level for each sample of the batch. The LFSR is one per SPU and
    // steps once per output sample, but voices are mixed channel-major, so MainThread
    // steps it NSSIZE times up front and noise voices read their sample's level here. The
    // first ones are of the batch before, and not heard yet.
    int noiseLevel[kHeardAfter + NSSIZE] = {};
    // The same for the voice being mixed: its sample, its envelope, and its replacement's sample.
    int32_t m_voiceSample[kHeardAfter + NSSIZE];
    int32_t m_voiceEnvelope[kHeardAfter + NSSIZE];
    int32_t m_voiceOverlay[kHeardAfter + NSSIZE];
    int16_t *pS;

    // XA
    xa_decode_t *xapGlobal = 0;

    int iLeftXAVol = 32767;
    int iRightXAVol = 32767;

    XAResampler xaResampler;
    // Whether the last sector it took was CD-DA.
    bool m_cdIsCDDA = false;
    uint8_t xaAtv[4] = {0x80, 0, 0x80, 0};

    SDLAudio m_audioOut = {settings};

    // Optional capture of the mix, see setWavDump. Only the mixer thread writes to it
    // once it is running.
    void writeWavDump(const SDLAudio::Frame *frames, size_t count);
    IO<File> m_wavDump;
    uint32_t m_wavDumpBytes = 0;
    xa_decode_t m_cdda;

    // Debug window.
    unsigned m_selectedChannel = 0;
    std::chrono::time_point<std::chrono::steady_clock> m_lastUpdated;
    enum { EMPTY = 0, DATA, NOISE, FMOD1, FMOD2, IRQ, MUTED } m_channelDebugTypes[MAXCHAN][DEBUG_SAMPLES];
    float m_channelDebugData[MAXCHAN][DEBUG_SAMPLES];
    char m_channelTag[MAXCHAN][CHANNEL_TAG] = {};
    unsigned m_currentDebugSample = 0;

    // Voice scopes. While the scope window is open the mixer records every voice's sample at
    // each tap below into a ring indexed by the emulated sample clock, and the window reads it
    // back from the UI thread.
    static constexpr unsigned kScopeSamples = 8192;  // a power of two, about 186 ms
    enum ScopeTap { ScopeRaw, ScopeEnveloped, ScopeLeft, ScopeRight, ScopeTaps };
    void drawScopes();
    void clearScopeChunk(int n);
    void recordScope(ScopeTap tap, int ch, int ns, int32_t sample) {
        if (!m_scopeChunk) return;
        const unsigned index = (m_mixPos + ns) & (kScopeSamples - 1);
        m_scope[tap][ch][index].store(std::clamp(sample, -32768, 32767), std::memory_order_relaxed);
    }
    std::atomic<bool> m_scopeRecording = false;  // written by the UI thread only
    std::atomic<uint64_t> m_scopeHead = 0;       // written by the mixer thread only
    std::atomic<uint64_t> m_scopeStart = 0;      // mixer thread: first sample of this recording
    bool m_scopeChunk = false;                   // mixer thread: recording this chunk
    // Relaxed atomics: the UI reads while the mixer writes, and a sample from the next pass
    // only shows as a glitch in one frame of the trace.
    // No initializer: std::atomic's default constructor already zeroes each element, and MSVC
    // runs out of heap expanding a brace initializer over the whole array.
    std::atomic<int16_t> m_scope[ScopeTaps][MAXCHAN][kScopeSamples];
    int m_scopeTap = ScopeEnveloped;
    bool m_scopeSplit = false;
    bool m_scopeTrigger = true;
    bool m_scopeAutoWindow = true;
    int m_scopeWindow = 512;
    bool m_scopeAutoColumns = true;
    int m_scopeColumns = 4;
    float m_scopeGain = 1.0f;
    std::optional<double> scopeRoot(unsigned ch);
    // Each voice's sample as last looked up, looked up again after a while or on another address.
    struct ScopeRoot {
        uint32_t start = UINT32_MAX;
        std::chrono::steady_clock::time_point expires;
        std::optional<double> note;
    };
    ScopeRoot m_scopeRoots[MAXCHAN];
    std::vector<uint8_t> m_scopeRam;  // a copy of sound RAM to look samples up in
    // Fundamentals, by signature and loop offset, or ~0u when there is no loop.
    std::map<std::pair<uint64_t, uint32_t>, std::optional<double>> m_scopeFundamentals;
};

}  // namespace SPU

}  // namespace PCSX
