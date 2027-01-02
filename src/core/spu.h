/***************************************************************************
 *   Copyright (C) 2007 Ryan Schultz, PCSX-df Team, PCSX team              *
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

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "core/decode_xa.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "json.hpp"
#include "lua/luawrapper.h"
#include "supportpsx/spusample.h"

namespace PCSX {

namespace SPU {
class Overlay;

// A sample playing outside of the emulated SPU, for listening to it. Destroying it stops it.
class Preview {
  public:
    virtual ~Preview() = default;
    virtual void stop() = 0;
    virtual bool isPlaying() = 0;
};
}  // namespace SPU

namespace SaveStates {
struct SPU;
}

class SPUInterface {
  public:
    using json = nlohmann::json;

    virtual ~SPUInterface() {}

    void interrupt();
    // CPU thread, from Schedule::SPUIRQ: an IRQ whose cycle the SPU knew in advance, or the end of a
    // transfer by hand, is due now.
    virtual void eventDue() = 0;
    virtual bool open() = 0;
    virtual long init(void) = 0;
    virtual long shutdown(void) = 0;
    virtual long close(void) = 0;
    virtual uint16_t readRegister(uint32_t) = 0;
    virtual void writeRegister(uint32_t, uint16_t) = 0;
    virtual void playCDDAchannel(int16_t *, int) = 0;
    virtual void playADPCMchannel(xa_decode_t *) = 0;
    // CD audio volume matrix (ATV0..ATV3) for XA, applied after the interpolator.
    virtual void setXAVolume(const uint8_t atv[4]) = 0;
    virtual void writeDMAMem(uint16_t *, int) = 0;
    virtual void readDMAMem(uint16_t *, int) = 0;
    // Called once the data of a DMA started now has been moved with one of the two above. Returns for how
    // many cycles it keeps CHCR busy.
    virtual uint32_t dmaStarted(uint32_t blocks, uint32_t blockWords, bool toSpu) = 0;
    virtual void lockSPURAM() = 0;
    virtual void unlockSPURAM() = 0;
    // Byte-addressable view of the sound RAM. Mixing happens on the SPU's own
    // thread, so bracket bulk reads with lockSPURAM() / unlockSPURAM().
    virtual uint8_t *getSpuRam() = 0;
    // Replacement samples played in place of matching ones from the next key-on; null clears.
    virtual void setOverlay(std::shared_ptr<const SPU::Overlay>) = 0;
    virtual std::shared_ptr<const SPU::Overlay> getOverlay() = 0;
    static constexpr size_t c_spuRamSize = 512 * 1024;
    // Plays a sample of sound RAM through the audio output, at pitch 1000h, going round its loop
    // until stopped. The emulated voices aren't involved, and the emulation can be paused. Returns
    // nullptr, with the reason in `error`, when nothing can be played.
    virtual std::shared_ptr<SPU::Preview> previewSample(const SPUSample::Extent &, std::string &error) = 0;
    // Same, for what the current overlay replaces that sample with, at the note the original has at
    // pitch 1000h.
    virtual std::shared_ptr<SPU::Preview> previewReplacement(uint64_t signature, uint32_t bytes,
                                                             std::string &error) = 0;
    // Where a voice is reading: the address of its ADPCM block, and how many of the 28 samples of
    // that block it has taken. Nothing when it isn't playing. Follows the mixer, a chunk at a time.
    struct VoicePosition {
        uint32_t block = 0;
        uint32_t sample = 0;
    };
    virtual std::optional<VoicePosition> getVoicePosition(unsigned voice) = 0;
    // Current sound-RAM transfer cursor, as set by 1F801DA6h and advanced by every transfer.
    // Read it before handing a DMA off, since the transfer is what moves it.
    virtual uint32_t getTransferAddr() = 0;
    // SPUCNT as the CPU last wrote it.
    virtual uint16_t getCtrl() = 0;
    // A sync-1 DMA4 holding its remaining blocks in MADR/BCR until SPUCNT's transfer mode asks for them.
    virtual bool getDMAWaiting() = 0;
    virtual void setDMAWaiting(bool) = 0;
    virtual void resetCaptureBuffer() = 0;
    virtual json getCfg() = 0;
    virtual void setCfg(const json &j) = 0;
    virtual void debug() = 0;
    virtual bool configure() = 0;
    virtual void save(SaveStates::SPU &) = 0;
    virtual void load(const SaveStates::SPU &) = 0;
    // A hard reset: sound RAM takes MemoryFillValue, and the registers, voices, reverb unit, capture
    // buffers and queued writes are as on an SPU just opened, except what a state load keeps too: the
    // XA resampler ring and the CD feed cycle. A loaded replacement pack stays. The SPU's clock
    // restarts at the CPU's current cycle, so set that first. Call it from the CPU thread.
    virtual void reset() = 0;
    virtual uint32_t getCurrentFrames() = 0;
    virtual void waitForGoal(uint32_t goal) = 0;
    // How many audio frames the CPU may run ahead of the audio device.
    virtual uint32_t getLeadFrames() = 0;
    // How many times real time the audio device consumes frames: the configured
    // speed times the turbo factor, the same rate the device's played count advances at.
    virtual int getEffectiveSpeed() = 0;
    // The LatencyMargin setting alone, in milliseconds, without touching the other settings.
    virtual int getLatencyMargin() = 0;
    virtual void setLatencyMargin(int ms) = 0;
    // The CPU has reached `cycle`: the SPU may produce audio up to it.
    virtual void advanceTo(uint64_t cycle) = 0;
    // Same, and returns once it has. From then until the next call that moves the SPU forward, its
    // thread does nothing, and raises no interrupt in the cpu's registers.
    virtual void settleAt(uint64_t cycle) = 0;
    virtual uint32_t getFrameCount() = 0;
    virtual void setLua(Lua L) = 0;
    // Writes the SPU mix to a 16-bit stereo WAV file, as it leaves the mixer and before the
    // audio sink converts it. Returns false if the file could not be created.
    virtual bool setWavDump(const std::filesystem::path &path) = 0;

    bool m_showDebug = false;
    bool m_showScope = false;
    bool m_showCfg = false;

  protected:
    void scheduleInterrupt();
};

}  // namespace PCSX
