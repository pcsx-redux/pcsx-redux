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

#include "support/protobuf.h"
#include "support/typestring-wrapper.h"  // for the TYPESTRING() macro used below

namespace PCSX {

namespace SPU {

// One free-running counter paces every envelope and every volume sweep, main volume's too. A rate
// with a period of P samples, a power of two, steps on the samples where the low bits of it read
// P/2. Neither a key-on nor a volume write resets it, so whatever has the same rate steps on the
// same samples. On silicon the counter's phase against the capture position (SPUSTAT bit 11)
// changes from one power-on to the next; this value puts a 256-sample period's steps 49 samples
// after a bit 11 edge, as on one SCPH-1001 run.
struct StepCounter {
    static constexpr uint64_t kPhase = 79;
    static constexpr bool lands(uint64_t period, uint64_t sample) {
        return ((sample + kPhase) & (period - 1)) == (period >> 1);
    }
    // The first sample after `sample` that a step lands on.
    static constexpr uint64_t next(uint64_t period, uint64_t sample) {
        return sample + 1 + (((period >> 1) - (sample + 1 + kPhase)) & (period - 1));
    }
};

// ADSR information per channel.
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("attack_mode_exp"), 1> AttackModeExp;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("attack_time"), 2> AttackTime;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("decay_time"), 3> DecayTime;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("sustain_level"), 4> SustainLevel;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("sustain_mode_exp"), 5> SustainModeExp;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("sustain_mode_dec"), 6> SustainModeDec;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("sustain_time"), 7> SustainTime;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("release_mode_exp"), 8> ReleaseModeExp;
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("release_val"), 9> ReleaseVal;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("release_time"), 10> ReleaseTime;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("release_start_time"), 11> ReleaseStartTime;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("release_vol"), 12> ReleaseVol;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("time"), 13> lTime;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("volume"), 14> lVolume;
typedef Protobuf::Message<TYPESTRING("ADSRInfo"), AttackModeExp, AttackTime, DecayTime, SustainLevel, SustainModeExp,
                          SustainModeDec, SustainTime, ReleaseModeExp, ReleaseVal, ReleaseTime, ReleaseStartTime,
                          ReleaseVol, lTime, lVolume>
    ADSRInfo;

typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("state"), 1> exState;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("attack_mode_exp"), 2> exAttackModeExp;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("attack_rate"), 3> exAttackRate;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("decay_rate"), 4> exDecayRate;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("sustain_level"), 5> exSustainLevel;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("sustain_mode_exp"), 6> exSustainModeExp;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("sustain_increase"), 7> exSustainIncrease;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("sustain_rate"), 8> exSustainRate;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("release_mode_exp"), 9> exReleaseModeExp;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("release_rate"), 10> exReleaseRate;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("envelope_vol"), 11> exEnvelopeVol;
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("volume"), 12> exVolume;
// Unused: steps follow the SPU-wide sample count. Kept so older savestates still load.
typedef Protobuf::Field<Protobuf::Int32, TYPESTRING("envelope_vol_fraction"), 13> exEnvelopeVolF;

typedef Protobuf::Message<TYPESTRING("ADSRInfoEx"), exState, exAttackModeExp, exAttackRate, exDecayRate, exSustainLevel,
                          exSustainModeExp, exSustainIncrease, exSustainRate, exReleaseModeExp, exReleaseRate,
                          exEnvelopeVol, exVolume, exEnvelopeVolF>
    ADSRInfoEx;

// Self-contained per-voice ADSR envelope. Owns the envelope state (the active
// ADSRInfo plus the live ADSRInfoEx) and the four-phase attack/decay/sustain/
// release state machine. Extracted out of the SPUCHAN per-voice struct and the
// MainThread synthesis loop; the math and timing are unchanged.
class AdsrEnvelope {
  public:
    // Key-on: reset the live envelope to the start of the Attack phase.
    void keyOn();

    // Advance the envelope by one sample and return the full 16-bit (up to 0x7fff)
    // envelope volume, which the mixer applies as `sample * envelope >> 15`
    // (hardware-accurate). stopRequested mirrors the voice's key-off/Stop flag and
    // forces the Release phase; channelOn is cleared once Release runs the envelope
    // down to zero (i.e. the voice has finished playing). sample is the SPU-wide index of
    // the sample being produced, which decides whether a step lands on it.
    int step(bool stopRequested, bool &channelOn, uint64_t sample);

    // Key-off: the envelope goes over to its release, unless it was killed.
    void keyOff() {
        if (!killed()) m_adsrx.get<exState>().value = ADSRState::Release;
    }

    // Level 0 at once and for good, until the next key-on, whatever is written to ENVX: what
    // SPUCNT bit 15 = 0 does, and an end block without repeat.
    void kill();
    bool killed() const { return m_adsrx.get<exState>().value == ADSRState::Killed; }

    // A CPU write to ENVX: the envelope goes on from this level in the phase it is in. One whose
    // release has reached 0 is still in it. A killed one stays at 0.
    void setLevel(int16_t level);

    // Goes back to a state and level it had, to take a step again.
    int32_t state() const { return m_adsrx.get<exState>().value; }
    int32_t level() const { return m_adsrx.get<exEnvelopeVol>().value; }
    void restore(int32_t state, int32_t level) {
        m_adsrx.get<exState>().value = state;
        commit(level);
    }

    // Current volume factor (envelope_vol >> 5) mirror, -0x400 to 0x3ff, as last produced
    // by step(). Reported by the voice register / debugger, not used by the mixer.
    int currentLevel() const { return m_adsrx.get<exVolume>().value; }

    // Clear all envelope state (voice wipe).
    void reset() {
        m_adsr.reset();
        m_adsrx.reset();
    }

    // Access to the protobuf-backed envelope state for register decode, the
    // debugger UI, and savestate serialization.
    ADSRInfo &legacy() { return m_adsr; }
    const ADSRInfo &legacy() const { return m_adsr; }
    ADSRInfoEx &ex() { return m_adsrx; }
    const ADSRInfoEx &ex() const { return m_adsrx; }

  private:
    struct ADSRState {
        enum : int32_t {
            Attack = 0,
            Decay = 1,
            Sustain = 2,
            Release = 3,
            Stopped = 4,  // the release has reached 0
            Killed = 5,
        };
    };

    int Attack(uint64_t sample);
    int Decay(uint64_t sample);
    int Sustain(uint64_t sample);
    int Release(bool &channelOn, uint64_t sample);

    // Store the freshly computed envelope state and return the factor currentLevel() gives.
    int commit(int32_t envelopeVol);

    ADSRInfo m_adsr;     // active ADSR settings (legacy/debug; still serialized)
    ADSRInfoEx m_adsrx;  // next/live ADSR envelope state
};

}  // namespace SPU

}  // namespace PCSX
