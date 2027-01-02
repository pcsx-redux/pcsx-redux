/***************************************************************************
 *   Copyright (C) 2022 PCSX-Redux authors                                 *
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

#include <memory>
#include <string>
#include <string_view>

#include "cdrom/cdriso.h"
#include "core/cdrom-unlock.h"
#include "core/decode_xa.h"
#include "core/psxemulator.h"
#include "core/psxhw.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "supportpsx/iec-60908b.h"

namespace PCSX {

namespace SaveStates {
struct Access;
}

namespace Widgets {
class CDRomViewer;
class IsoBrowser;
}  // namespace Widgets

class CDRom {
  public:
    using MSF = IEC60908b::MSF;
    CDRom() : m_iso(new CDRIso(new FailedFile)) {}
    virtual ~CDRom() {}
    static CDRom* factory();
    // The jitter generator is a multiplicative LCG, so its state is always odd.
    static constexpr uint64_t c_defaultSeed = 9223521712174600777ull;
    // A save state written before the seed was saved restores it as 0.
    void defaultSeedIfMissing() {
        if (m_seed == 0) m_seed = m_powerOnSeed;
    }
    // Save states without firstSectorPlayed: a play under way has played its first sector.
    void defaultFirstSectorPlayed() {
        if (m_status == Status::PlayingCDDA) m_firstSectorPlayed = true;
    }
    // Save states don't have m_pastSector, which only the drive status window reads.
    void headRestored() {
        m_pastSector = m_sectorReadSinceSeek || ((m_status == Status::PlayingCDDA) && m_firstSectorPlayed);
    }
    // Save states without skipCommands: a pending jump is a single command's.
    void defaultSkipCommands() {
        m_skipCommands = 1;
        m_skipCommandCycle = 0;
    }
    // Save states without pendingSector: the port and the next request shared one sector.
    void defaultPendingSector() {
        memcpy(m_pendingSector, m_dataFIFO, sizeof(m_pendingSector));
        m_newestSectorSize = 0;
    }
    // The next XA sector sets the format of its stream, whether or not it starts one.
    void forgetXAFormat() { m_xa.freq = 0; }
    bool isLidOpen();
    // Closing the shell on a disc spins the motor back up. Metal Gear Solid checks a swapped
    // disc with GetStat alone and rejects it while the motor bit stays clear.
    void closeLid() {
        const bool wasOpen = isLidOpen();
        m_lidOpen = false;
        m_lidCloseScheduled = false;
        if (wasOpen) lidClosed();
    }
    void openLid() {
        const bool wasOpen = isLidOpen();
        m_lidOpen = true;
        m_wasLidOpened = true;
        m_lidCloseScheduled = false;
        if (!wasOpen) {
            m_strictSpinDownPending = false;
            lidOpened();
        }
    }
    void scheduleCloseLid() {
        const bool wasOpen = isLidOpen();
        m_lidOpen = true;
        m_wasLidOpened = true;
        m_lidCloseScheduled = true;
        using namespace std::chrono_literals;
        m_lidCloseAtCycles = g_emulator->m_cpu->m_regs.getFutureCycle(1s);
        if (!wasOpen) {
            m_strictSpinDownPending = false;
            lidOpened();
        }
    }
    // The open-to-closed transition: a stall spin-down from before the close no longer applies,
    // and a disc spins up. It never stops a motor that is already running.
    void lidClosed() {
        m_strictSpinDownPending = false;
        if (m_iso && !m_iso->failed()) m_motorOn = true;
    }
    void parseIso();

    std::shared_ptr<CDRIso> getIso() { return m_iso; }
    void clearIso() {
        m_iso.reset();
        g_system->m_eventBus->signal(Events::IsoMounted{});
    }
    void setIso(CDRIso* iso) {
        m_iso.reset(iso);
        g_system->m_eventBus->signal(Events::IsoMounted{});
    }
    void setIso(std::shared_ptr<CDRIso> iso) {
        m_iso = std::move(iso);
        g_system->m_eventBus->signal(Events::IsoMounted{});
    }

    const std::string& getCDRomID() { return m_cdromId; }
    const std::string& getCDRomLabel() { return m_cdromLabel; }

    virtual void reset() = 0;
    // Called once when the lid goes from closed to open.
    virtual void lidOpened() {}

    virtual void fifoScheduledCallback() = 0;
    virtual void commandsScheduledCallback() = 0;
    virtual void readScheduledCallback() = 0;
    virtual void scheduledDmaCallback() = 0;
    virtual uint8_t read0() = 0;
    virtual uint8_t read1() = 0;
    virtual uint8_t read2() = 0;
    virtual uint8_t read3() = 0;
    virtual void write0(uint8_t rt) = 0;
    virtual void write1(uint8_t rt) = 0;
    virtual void write2(uint8_t rt) = 0;
    virtual void write3(uint8_t rt) = 0;

    virtual void dma(uint32_t madr, uint32_t bcr, uint32_t chcr) = 0;
    virtual std::string_view commandName(uint8_t command) = 0;

    std::shared_ptr<CDRIso> getIso() const { return m_iso; }

  protected:
    std::shared_ptr<CDRIso> m_iso;
    friend struct SaveStates::Access;

    bool dataFIFOHasData() { return m_dataFIFOIndex != m_dataFIFOSize; }
    // Reading past the end of an 800h or 924h byte sector repeats the byte at [800h-8] or
    // [924h-4]. Returns false for any other sector size, whose padding is not characterised.
    bool dataFIFOPadding(uint8_t& value) const {
        if (m_dataFIFOSize == 0x800) {
            value = m_dataFIFO[0x800 - 8];
            return true;
        }
        if (m_dataFIFOSize == 0x924) {
            value = m_dataFIFO[0x924 - 4];
            return true;
        }
        return false;
    }

    bool m_lidOpen = false;
    bool m_wasLidOpened = false;
    bool m_lidCloseScheduled = false;
    uint32_t m_lidCloseAtCycles = 0;

    // to save/init
    uint64_t m_seed = c_defaultSeed;
    uint64_t m_powerOnSeed = c_defaultSeed;
    // Strict hardware: data-sector fetches counted since power-on while StrictHardware is on. The
    // read error injector draws from (StrictCDReadErrorSeed, this count), so it replays across a
    // save state; a state saved before the field existed restores it as 0.
    uint64_t m_strictReadCount = 0;
    // Strict hardware: the drive is stuck on an unreadable sector. Its timeout error is the
    // CDREAD event, due m_strictReadStartCycle plus the drawn delay.
    bool m_strictStalled = false;
    // Strict hardware: the cycle of the ReadN/ReadS that started the current read.
    uint64_t m_strictReadStartCycle = 0;
    // Strict hardware: the timeout error has been raised and the spindle has not stopped yet.
    bool m_strictSpinDownPending = false;
    uint8_t m_dataFIFO[2352] = {0};
    uint32_t m_dataFIFOIndex = 0;
    uint32_t m_dataFIFOSize = 0;
    // The sector of the last data ready, which the next data request gives, and the last one read from
    // the disc while its data ready still has to come.
    uint8_t m_pendingSector[2352] = {0};
    uint32_t m_dataFIFOPending = 0;
    uint8_t m_newestSector[2352] = {0};
    uint32_t m_newestSectorSize = 0;
    uint8_t m_registerAddress = 0;
    // Set by the command that starts the motor. Until m_spinUpUntil it isn't at speed, and GetStat reads 00.
    bool m_motorOn = false;
    uint64_t m_spinUpUntil = 0;
    // The controller looks at the disc until then, after a Reset.
    uint64_t m_discCheckUntil = 0;
    // A newer command was sent while m_commandExecuting still owed its second response.
    bool m_completeLost = false;
    // When the response in slot 0 was announced, and the earliest time for the one after it.
    uint64_t m_raisedAt = 0;
    uint64_t m_nextResponseAt = 0;
    bool m_speedChanged = false;
    bool m_invalidLocL = false;
    // Set once a data sector has been read since the last seek; m_currentPosition is then one past it.
    bool m_sectorReadSinceSeek = false;
    // The same for data and audio, and whether or not the drive has stopped since. For the drive status window.
    bool m_pastSector = false;
    // The last sector known to have gone below the head, and when. It gives the angle of the disc at any time after.
    uint32_t m_headPosition = 0;
    uint64_t m_headCycle = 0;
    bool m_scexCountersReset = false;
    CDRomUnlock m_unlock;
    bool m_dataRequested = false;
    bool m_subheaderFilter = false;
    bool m_realtime = false;
    enum class ReadingState : uint8_t {
        None,
        Seeking,
        Reading,
    } m_readingState = ReadingState::None;
    bool m_startPlaying = false;
    enum class ReadingType : uint8_t {
        None,
        Normal,
        Streaming,
        Play,
    } m_readingType = ReadingType::None;
    bool m_autoPause = false;
    bool m_report = false;
    bool m_setLocPending = false;
    bool m_muted = false;
    bool m_peakFlag = false;
    uint8_t m_playTrack = 0;
    uint32_t m_playStartCycle = 0;
    bool m_firstSectorPlayed = false;
    // Forward or Backward: the direction, and how many sectors have played since the last jump
    // (one more than a jump's worth right after the command).
    bool m_skipBackward = false;
    uint8_t m_skipPlayed = 0;
    // How many jumps the next jump is worth, and the cycle of the last command taken.
    uint16_t m_skipCommands = 1;
    uint64_t m_skipCommandCycle = 0;
    enum class Status : uint8_t {
        Idle,
        ReadingData,
        Seeking,
        PlayingCDDA,
        Skipping,
    } m_status = Status::Idle;
    enum class Speed : uint8_t { Simple, Double } m_speed;
    enum class ReadSpan : uint8_t { S2048, S2328, S2340 } m_readSpan;
    uint8_t m_interruptCauseMask = 0x1f;
    uint8_t m_atv[4] = {0x80, 0, 0x80, 0};
    uint8_t m_atvPending[4] = {0x80, 0, 0x80, 0};
    bool m_adpcmMuted = false;
    uint8_t m_mode = 0;
    uint8_t m_filterFile = 0;
    uint8_t m_filterChannel = 0;
    bool m_xaEnded = false;
    bool m_xaFirstSector = true;
    xa_decode_t m_xa;
    xa_decode_t m_xaOut;
    bool m_soundMapEnabled = false;

    enum class Cause : uint8_t {
        None = 0,
        DataReady = 1,
        Complete = 2,
        Acknowledge = 3,
        End = 4,
        Error = 5,
    };

    MSF m_currentPosition;
    MSF m_seekPosition;
    uint8_t m_lastLocP[8] = {0};
    uint8_t m_lastLocL[8] = {0};

    // The parameter and result FIFOs hold 16 bytes, but count to 32: past the end they wrap around, and their
    // full and empty flags follow the count.
    struct QueueElement {
        static constexpr uint8_t c_payloadWrap = 32;
        uint8_t payload[16];
        uint8_t value;
        bool valueRead = false;
        bool hasValue = false;
        bool hitMax = false;
        uint8_t payloadSize = 0;
        uint8_t payloadIndex = 0;
        bool isPayloadAtEnd() const { return payloadIndex == payloadSize; }
        bool isPayloadEmpty() const { return (payloadSize == 0) || hitMax; }
        bool isPayloadFull() const { return payloadSize == sizeof(payload); }
        bool empty() const { return valueEmpty() && isPayloadEmpty(); }
        bool valueEmpty() const { return !hasValue || valueRead; }
        void clear() {
            hasValue = false;
            valueRead = false;
            payloadSize = 0;
            payloadIndex = 0;
        }
        void setValue(uint8_t newValue) {
            value = newValue;
            hasValue = true;
        }
        void setValue(Cause cause) { setValue(static_cast<uint8_t>(cause)); }
        void pushPayloadData(uint8_t value) {
            payload[payloadSize % sizeof(payload)] = value;
            payloadSize = (payloadSize + 1) % c_payloadWrap;
        }
        void pushPayloadData(std::string_view values) {
            for (auto value : values) {
                pushPayloadData(value);
            }
        }
        uint8_t getValue() const { return valueRead ? 0 : value; }
        uint8_t readPayloadByte() {
            const uint8_t index = payloadIndex % sizeof(payload);
            uint8_t r = 0;
            if (index < payloadSize) {
                r = payload[index];
            }
            payloadIndex = (payloadIndex + 1) % c_payloadWrap;
            if (payloadIndex == payloadSize) hitMax = true;
            return r;
        }
    };

    QueueElement m_commandFifo;
    QueueElement m_commandExecuting;
    QueueElement m_responseFifo[2];
    // For the drive status panel only: the last command started, refused ones included. Not saved.
    QueueElement m_lastCommand;
    bool responseFifoFull() { return !m_responseFifo[0].valueEmpty() && !m_responseFifo[1].empty(); }

  private:
    friend class Widgets::CDRomViewer;
    friend class Widgets::IsoBrowser;
    std::string m_cdromId;
    std::string m_cdromLabel;
};

}  // namespace PCSX
