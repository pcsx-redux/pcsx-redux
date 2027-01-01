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

/*
 * Handles all CD-ROM registers and functions.
 */

#include "core/cdrom.h"

#include <algorithm>
#include <cmath>
#include <magic_enum/magic_enum_all.hpp>
#include <random>
#include <string_view>

#include "cdrom/iso9660-reader.h"
#include "core/cdromlogger.h"
#include "core/debug.h"
#include "core/hwevents.h"
#include "core/psxdma.h"
#include "core/psxemulator.h"
#include "spu/interface.h"
#include "support/strings-helpers.h"
#include "supportpsx/iec-60908b.h"

namespace {

using namespace std::literals;

// The buffer/decoder chip the PSX CPU will talk to is the CXD1199, which
// datasheet can be found at https://archive.org/details/cxd-1199

class CDRomImpl final : public PCSX::CDRom {
    enum Commands {
        CdlSync = 0,
        CdlNop = 1,
        CdlSetLoc = 2,
        CdlPlay = 3,
        CdlForward = 4,
        CdlBackward = 5,
        CdlReadN = 6,
        CdlStandby = 7,
        CdlStop = 8,
        CdlPause = 9,
        CdlInit = 10,
        CdlMute = 11,
        CdlDemute = 12,
        CdlSetFilter = 13,
        CdlSetMode = 14,
        CdlGetParam = 15,
        CdlGetLocL = 16,
        CdlGetLocP = 17,
        CdlReadT = 18,
        CdlGetTN = 19,
        CdlGetTD = 20,
        CdlSeekL = 21,
        CdlSeekP = 22,
        CdlSetClock = 23,
        CdlGetClock = 24,
        CdlTest = 25,
        CdlID = 26,
        CdlReadS = 27,
        CdlReset = 28,
        CdlGetQ = 29,
        CdlReadToc = 30,
    };

    std::string_view commandName(uint8_t command) override {
        if (command >= c_cdCmdEnumCount) {
            return "Unknown";
        } else {
            return magic_enum::enum_names<Commands>()[command];
        }
    }

    static constexpr size_t c_cdCmdEnumCount = magic_enum::enum_count<Commands>();
    static constexpr bool isValidBCD(uint8_t value) { return (value & 0x0f) <= 9 && (value & 0xf0) <= 0x90; }
    static std::optional<PCSX::IEC60908b::MSF> getMSF(const uint8_t *msf) {
        bool validBCD = isValidBCD(msf[0]) && isValidBCD(msf[1]) && isValidBCD(msf[2]);
        if (!validBCD) return {};
        uint8_t m = PCSX::IEC60908b::btoi(msf[0]);
        uint8_t s = PCSX::IEC60908b::btoi(msf[1]);
        uint8_t f = PCSX::IEC60908b::btoi(msf[2]);

        if (s >= 60) return {};
        if (f >= 75) return {};
        return PCSX::IEC60908b::MSF(m, s, f);
    }

    uint32_t rand() {
        m_seed *= 14726776315600504853ull;
        return m_seed >> 9;
    }

    // Real drives never take the same time twice for the same operation, and some games
    // only get out of a retry loop because of that. Draws come from the seeded generator,
    // so a run, a save state and a rewind all replay the same sequence.
    std::chrono::nanoseconds jitter(std::chrono::nanoseconds base, std::chrono::microseconds spread) {
        const int64_t range = spread.count() * 2 + 1;
        const int64_t offset = int64_t(rand() % uint64_t(range)) - spread.count();
        return base + std::chrono::microseconds(offset);
    }
    std::chrono::nanoseconds jitter(std::chrono::nanoseconds base, unsigned percent) {
        return jitter(base, std::chrono::duration_cast<std::chrono::microseconds>(base * percent / 100));
    }

    void reset() override {
        m_seed = c_defaultSeed;
        if (PCSX::g_emulator->settings.get<PCSX::Emulator::SettingCDRomEntropySeed>()) {
            std::random_device rd;
            m_seed = ((uint64_t(rd()) << 32) | rd()) | 1;
        }
        m_powerOnSeed = m_seed;
        m_strictReadCount = 0;
        m_strictStalled = false;
        m_strictReadStartCycle = 0;
        m_strictSpinDownPending = false;
        // With a disc in, the motor is on when a program starts (SCPH-7001 / SCPH-9002: the first
        // GetStat reports bit 1 set).
        m_motorOn = m_iso && !m_iso->failed() && !isLidOpen();
        m_spinUpUntil = 0;
        m_discCheckUntil = 0;
        m_completeLost = false;
        m_raisedAt = 0;
        m_nextResponseAt = 0;
        m_dataFIFOIndex = 0;
        m_dataFIFOSize = 0;
        m_dataFIFOPending = 0;
        m_newestSectorSize = 0;
        m_registerAddress = 0;
        m_currentPosition.reset();
        m_seekPosition.reset();
        m_headPosition = 0;
        m_headCycle = 0;
        m_speed = Speed::Simple;
        m_speedChanged = false;
        m_status = Status::Idle;
        m_skipBackward = false;
        m_skipPlayed = 0;
        m_skipCommands = 1;
        m_skipCommandCycle = 0;
        m_dataRequested = false;
        m_interruptCauseMask = 0x1f;
        m_subheaderFilter = false;
        m_realtime = false;
        m_autoPause = false;
        m_report = false;
        m_setLocPending = false;
        m_sectorReadSinceSeek = false;
        m_pastSector = false;
        m_scexCountersReset = false;
        m_unlock.reset();
        m_lastCommand.clear();
        m_muted = false;
        m_adpcmMuted = false;
        m_mode = 0;
        m_readSpan = ReadSpan::S2048;
        m_filterFile = 0;
        m_filterChannel = 0;
        m_xaEnded = false;
        m_xaFirstSector = true;
        xa_decode_reset(&m_xa);
        m_soundMapEnabled = false;
        m_atv[0] = m_atvPending[0] = 0x80;
        m_atv[1] = m_atvPending[1] = 0;
        m_atv[2] = m_atvPending[2] = 0x80;
        m_atv[3] = m_atvPending[3] = 0;
        m_commandFifo.clear();
        m_commandExecuting.clear();
        m_responseFifo[0].clear();
        m_responseFifo[1].clear();
        m_readingState = ReadingState::None;
        m_readingType = ReadingType::None;
    }

    void fifoScheduledCallback() override {
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingCDROM>();
        if (responseWaiting()) {
            m_responseFifo[0] = m_responseFifo[1];
            m_responseFifo[1].clear();
            m_raisedAt = PCSX::g_emulator->m_cpu->m_regs.cycle;
            sectorAnnounced();
            raiseIRQIfUnmasked();
            // After a data ready sat unacknowledged, the drive keeps reading, but on an SCPH-7001 and an
            // SCPH-9002 the next one never came less than 2.1ms after the queued one was handed over
            // (48 reps). Without this floor a sector can land before a command written right after.
            if (m_responseFifo[0].value == static_cast<uint8_t>(Cause::DataReady)) {
                auto &regs = PCSX::g_emulator->m_cpu->m_regs;
                const unsigned read = static_cast<unsigned>(PCSX::Schedule::CDREAD);
                const uint64_t floor = regs.cycle + PCSX::psxRegisters::durationToCycles(2100us);
                if ((regs.scheduleMask & (1 << read)) && (regs.scheduleTargets[read] < floor)) {
                    scheduleRead(PCSX::psxRegisters::durationToCycles(2100us));
                }
            }
            if (debug) {
                PCSX::g_system->log(PCSX::LogClass::CDROM,
                                    "CD-Rom: response fifo sliding one response, triggering IRQ.\n");
            }
        }
        maybeStartCommand();
    }

    void commandsScheduledCallback() override {
        auto command = m_commandExecuting.value;
        auto handler = c_commandsHandlers[command];
        (this->*handler)(m_commandExecuting, false);
    }

    void readScheduledCallback() override {
        static const std::chrono::nanoseconds c_retryDelay = 50us;
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingCDROM>();
        if (m_strictStalled) [[unlikely]] {
            strictStallTimeout();
            return;
        }
        if (m_readingState == ReadingState::Seeking) {
            std::chrono::nanoseconds delay;
            if (m_readingType == ReadingType::Play) {
                delay = computeSeekDelay(m_currentPosition, m_seekPosition, SeekType::CDDA, true) + computeReadDelay();
            } else if (reachesSector(m_seekPosition)) {
                // The part of it that has gone by since the command.
                const auto &regs = PCSX::g_emulator->m_cpu->m_regs;
                const uint32_t sent = std::min<uint64_t>(regs.cycle - m_strictReadStartCycle,
                                                         PCSX::psxRegisters::durationToCycles(c_seekStart));
                const auto gone = -regs.getFutureTime(uint32_t(regs.cycle - sent));
                delay = std::max<std::chrono::nanoseconds>(jitter(firstSectorDelay(sent) - gone, 200us), 100us);
            } else {
                delay = computeSeekDelay(m_currentPosition, m_seekPosition, SeekType::DATA, true) + computeReadDelay();
                // The seek of a read that interrupts another one shows up sooner, but the error doesn't come sooner.
                if (m_status == Status::ReadingData) delay += c_seekStart - c_seekStartReading;
            }
            m_status = Status::Seeking;
            if (m_speedChanged) {
                m_speedChanged = false;
                delay += 650ms;
            }
            m_currentPosition = m_seekPosition;
            m_sectorReadSinceSeek = false;
            m_pastSector = false;
            headPasses(m_seekPosition.toLBA(), delay);
            scheduleRead(delay);
            m_readingState = ReadingState::Reading;
            return;
        } else if (m_readingState == ReadingState::Reading) {
            m_readingState = ReadingState::None;
            if (m_readingType == ReadingType::Play) {
                startPlaying();
            } else {
                m_status = Status::ReadingData;
                m_playTrack = 0;
                m_playStartCycle = PCSX::g_emulator->m_cpu->m_regs.cycle;
            }
        } else if ((m_status == Status::Idle) || (m_status == Status::Seeking)) {
            m_readingType = ReadingType::None;
            if (debug) {
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: readInterrupt: cancelling read.\n");
            }
            return;
        }

        switch (m_status) {
            case Status::ReadingData: {
                unsigned track = m_iso->getTrack(m_currentPosition);
                if (m_iso->getTrackType(track) == PCSX::CDRIso::TrackType::CDDA) {
                    if (readsAudio()) {
                        playSector();
                        m_sectorReadSinceSeek = true;
                        break;
                    }
                    m_status = Status::Idle;
                    maybeEnqueueError(4, 4);
                } else if (track == 0) {
                    m_status = Status::Idle;
                    maybeEnqueueError(4, 0x10);
                } else {
                    m_invalidLocL = false;
                    m_iso->readTrack(m_currentPosition);
                    PCSX::g_emulator->m_cdromLogger->recordAccess(m_currentPosition.toLBA(),
                                                                  PCSX::CDRomLogger::AccessType::Data,
                                                                  PCSX::g_emulator->m_cpu->m_regs.cycle);
                    if (PCSX::g_emulator->settings.get<PCSX::Emulator::SettingStrictHardware>()) [[unlikely]] {
                        if (maybeInjectReadError()) break;
                    }
                    auto buffer = m_iso->getBuffer();
                    memcpy(m_lastLocL, buffer, sizeof(m_lastLocL));
                    uint32_t size = 0;
                    bool passToData = true;
                    bool notSetUp = false;
                    if ((buffer[3] == 2) && (m_realtime || m_subheaderFilter)) {
                        PCSX::IEC60908b::SubHeaders subHeaders;
                        subHeaders.fromBuffer(buffer + 4);
                        // With RT or SF set, real-time audio sectors never reach the host as data, whatever the
                        // filter says; Form 2 data and audio without the RT submode bit still do (SCPH-9002).
                        if (subHeaders.isAudio() && subHeaders.isRealTime()) {
                            passToData = false;
                            if (m_realtime) playXASector(buffer + 4, subHeaders);
                        }
                    }
                    if (passToData) {
                        switch (m_readSpan) {
                            case ReadSpan::S2048:
                                size = 2048;
                                if (buffer[3] == 1) {
                                    memcpy(m_newestSector, buffer + 4, 2048);
                                } else {
                                    memcpy(m_newestSector, buffer + 12, 2048);
                                }
                                break;
                            case ReadSpan::S2328:
                                // Only Form 2 sectors are set up for transfer with this size. For the others the
                                // data ready comes with bit 3 of the status set, and what was there before stays
                                // (SCPH-9002).
                                if ((buffer[3] == 2) && (buffer[6] & 0x20)) {
                                    size = 2328;
                                    memcpy(m_newestSector, buffer + 12, 2328);
                                } else {
                                    size = m_newestSectorSize;
                                    notSetUp = true;
                                }
                                break;
                            case ReadSpan::S2340:
                                size = 2340;
                                memcpy(m_newestSector, buffer, 2340);
                                break;
                        }
                    }
                    auto &events = *PCSX::g_emulator->m_hwEvents;
                    if (events.armed(PCSX::HWEvents::Source::CDROM)) [[unlikely]] {
                        uint32_t subHeader = 0;
                        if (buffer[3] == 2) {
                            subHeader = buffer[4] | (buffer[5] << 8) | (buffer[6] << 16) | (uint32_t(buffer[7]) << 24);
                        }
                        events.record(PCSX::HWEvents::CDSector, m_currentPosition.toLBA(), size,
                                      buffer[3] | (m_mode << 8), subHeader);
                    }
                    auto readDelay = computeReadDelay();
                    // A sector withheld from the host leaves the previous data sector in the buffer.
                    if (passToData) m_newestSectorSize = size;
                    headPasses(m_currentPosition.toLBA());
                    m_currentPosition++;
                    m_pastSector = true;
                    m_sectorReadSinceSeek = true;
                    if (debug) {
                        std::string msfFormat = fmt::format("{}", m_currentPosition);
                        PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: readInterrupt: advancing to %s.\n",
                                            msfFormat);
                    }
                    if (passToData) {
                        QueueElement ready;
                        ready.pushPayloadData(getStatus() | (notSetUp ? 0x08 : 0));
                        maybeTriggerIRQ(Cause::DataReady, ready);
                    }
                    scheduleRead(readDelay);
                }
            } break;
            case Status::PlayingCDDA:
                playSector();
                break;
            case Status::Skipping:
                skipSector();
                break;
            default:
                PCSX::g_system->log(PCSX::LogClass::CDROM, "unsupported yet\n");
                PCSX::g_system->pause();
                break;
        }
    }

    // Strict hardware: one draw per data-sector fetch, from a data track only (CDDA tracks are
    // rejected, or played with the CDDA bit of the mode). The draw is splitmix64 of the fetch index, keyed on the seed
    // setting, so the same seed and the same read sequence pick the same sectors.
    static uint64_t strictDraw(uint32_t seed, uint64_t index) {
        uint64_t z = (uint64_t(seed) << 32 | seed) + (index + 1) * 0x9e3779b97f4a7c15ull;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }

    // Returns whether the sector was picked, in which case it is not delivered.
    bool maybeInjectReadError() {
        auto &settings = PCSX::g_emulator->settings;
        const uint64_t index = m_strictReadCount++;
        const uint32_t rate = settings.get<PCSX::Emulator::SettingStrictCDReadErrorRate>();
        if (rate == 0) return false;
        const uint32_t seed = settings.get<PCSX::Emulator::SettingStrictCDReadErrorSeed>();
        if ((strictDraw(seed, index) % rate) != 0) return false;
        // The position counts from 00:00:00, as in the CDSector event; the LBA in the log from 00:02:00.
        const uint32_t position = m_currentPosition.toLBA();
        std::string msfFormat = fmt::format("{}", m_currentPosition);
        PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: strict hardware: unreadable sector at %s (LBA %i).\n",
                            msfFormat, int32_t(position) - 150);
        auto &events = *PCSX::g_emulator->m_hwEvents;
        if (events.armed(PCSX::HWEvents::Source::CDROM)) [[unlikely]] {
            events.record(PCSX::HWEvents::CDReadError, position);
        }
        respondToUnreadableSector(seed, index);
        return true;
    }

    // A data sector the controller cannot read, measured on an SCPH-9002, two runs (Setmode 80h,
    // 00h and A0h alike). The sector is not delivered and the drive goes silent: no more INT1. A
    // Pause meanwhile is refused with 43h 80h and the stall goes on. Left alone, the drive gives
    // up 30 to 51 s after the ReadN/ReadS that started the read, the measured spread, with INT5
    // 06h 04h; GetlocL then has a header near the bad one (measured 13 before to 2 after; 6
    // before is used here), and the spindle stops. The
    // delay is drawn per pick from the injector's seed, so it replays too.
    void respondToUnreadableSector(uint32_t seed, uint64_t index) {
        const uint64_t lo = PCSX::psxRegisters::durationToCycles(30s);
        const uint64_t hi = PCSX::psxRegisters::durationToCycles(51s);
        const uint64_t deadline = m_strictReadStartCycle + lo + strictDraw(~seed, index) % (hi - lo + 1);
        const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
        m_strictStalled = true;
        m_status = Status::Seeking;
        m_readingState = ReadingState::None;
        PCSX::g_emulator->m_cpu->schedule(PCSX::Schedule::CDREAD, deadline > now ? uint32_t(deadline - now) : 0);
    }

    void strictStallTimeout() {
        m_strictStalled = false;
        m_status = Status::Idle;
        m_readingState = ReadingState::None;
        m_readingType = ReadingType::None;
        // Positions count from 00:00:00 and the image starts at 00:02:00 (150).
        if ((m_currentPosition.toLBA() >= 156) && m_iso->readTrack(m_currentPosition - MSF{6u})) {
            memcpy(m_lastLocL, m_iso->getBuffer(), sizeof(m_lastLocL));
            m_invalidLocL = false;
        } else {
            m_invalidLocL = true;
        }
        maybeEnqueueError(4, 4);
        m_strictSpinDownPending = true;
    }

    // A command that takes the drive somewhere else ends a stall without its timeout error.
    // Not measured: this keeps those commands as they are without strict hardware.
    void abandonStall() {
        if (!m_strictStalled) return;
        m_strictStalled = false;
        m_status = Status::Idle;
        PCSX::g_emulator->m_cpu->unschedule(PCSX::Schedule::CDREAD);
    }

    // After the timeout error, a Nop still reports the motor on, and the next command sees it
    // stopped (SCPH-9002: GetlocL, Nop 02h, then Pause 00h 00h). When between the two the spindle
    // stops is not measured, so it is tied to that sequence.
    void spinDownAfterStall() {
        m_strictSpinDownPending = false;
        m_motorOn = false;
    }

    void scheduledDmaCallback() override {
        auto &mem = PCSX::g_emulator->m_mem;
        if (mem->isDMABusy<3>()) {
            mem->clearDMABusy<3>();
            mem->dmaInterrupt<3>();
        }
    }

    void scheduleFifo(uint32_t cycles) { PCSX::g_emulator->m_cpu->schedule(PCSX::Schedule::CDRFIFO, cycles); }
    void scheduleFifo(std::chrono::nanoseconds delay) { scheduleFifo(PCSX::psxRegisters::durationToCycles(delay)); }

    void schedule(uint32_t cycles) { PCSX::g_emulator->m_cpu->schedule(PCSX::Schedule::CDRCOMMANDS, cycles); }
    void schedule(std::chrono::nanoseconds delay) { schedule(PCSX::psxRegisters::durationToCycles(delay)); }

    void scheduleRead(uint32_t cycles) { PCSX::g_emulator->m_cpu->schedule(PCSX::Schedule::CDREAD, cycles); }
    void scheduleRead(std::chrono::nanoseconds delay) { scheduleRead(PCSX::psxRegisters::durationToCycles(delay)); }

    void scheduleDMA(uint32_t cycles) { PCSX::g_emulator->m_cpu->schedule(PCSX::Schedule::CDRDMA, cycles); }
    void scheduleDMA(std::chrono::nanoseconds delay) { scheduleDMA(PCSX::psxRegisters::durationToCycles(delay)); }

    // The drive looks for the acknowledge of a response now and then, not all the time, and the
    // next response follows from there. SCPH-7001, a sector behind the answer of a GetStat, times
    // from that answer: acknowledged within 62us, the sector comes at 460 or 476us, never before.
    // Acknowledged later, it comes 383 to 1491us after the acknowledge. An answer that follows a
    // sector acknowledged at once comes 881us after it or later. After a sector acknowledged late, the
    // next one comes 392 to 2043us after the acknowledge. Other pairs of responses only wait when the
    // second one is there already at the acknowledge.
    bool responseWaiting() { return m_responseFifo[0].valueEmpty() && !m_responseFifo[1].empty(); }

    // The host gets a sector from its data ready on. One that is read while the previous data ready isn't
    // acknowledged has to wait, and the next one replaces it: 14ms after an unacknowledged data ready at
    // double speed, an SCPH-7001 still gives that sector, and then the second one after it.
    void sectorAnnounced() {
        if ((m_responseFifo[0].value != static_cast<uint8_t>(Cause::DataReady)) || (m_newestSectorSize == 0)) return;
        memcpy(m_pendingSector, m_newestSector, m_newestSectorSize);
        m_dataFIFOPending = m_newestSectorSize;
        m_newestSectorSize = 0;
        // A request that found no sector at all gets this one.
        if (m_dataRequested && (m_dataFIFOSize == 0)) loadDataFIFO();
    }

    void loadDataFIFO() {
        memcpy(m_dataFIFO, m_pendingSector, m_dataFIFOPending);
        m_dataFIFOIndex = 0;
        m_dataFIFOSize = m_dataFIFOPending;
    }

    // Called with the acknowledged response still in slot 0.
    void acknowledged() {
        const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
        const auto cycles = [](std::chrono::nanoseconds t) -> uint64_t {
            return PCSX::psxRegisters::durationToCycles(t);
        };
        const bool early = (now - m_raisedAt) < cycles(62us);
        const bool second = rand() & 1;
        std::chrono::nanoseconds wait = jitter(900us, 500us);
        switch (static_cast<Cause>(m_responseFifo[0].value)) {
            case Cause::Acknowledge:
                m_nextResponseAt = early ? m_raisedAt + cycles(second ? 476us : 460us) : now + cycles(400us);
                break;
            case Cause::DataReady:
                m_nextResponseAt = early ? m_raisedAt + cycles(second ? 936us : 881us) : now + cycles(400us);
                if (!m_responseFifo[1].empty() && (m_responseFifo[1].value == static_cast<uint8_t>(Cause::DataReady))) {
                    wait = jitter(1000us, 600us);
                } else {
                    wait = pickupDelay();
                }
                break;
            default:
                m_nextResponseAt = now;
                wait = pickupDelay();
                break;
        }
        if (!responseWaiting()) return;
        if (early && (static_cast<Cause>(m_responseFifo[0].value) == Cause::Acknowledge)) {
            scheduleFifo(static_cast<uint32_t>(m_nextResponseAt - now));
        } else {
            scheduleFifo(static_cast<uint32_t>(std::max(cycles(wait), m_nextResponseAt - now)));
        }
    }

    // Whether a response has to wait although slot 0 is free: a sector after an answer, and an
    // answer or a sector after a sector.
    bool tooEarly(Cause cause) {
        if (PCSX::g_emulator->m_cpu->m_regs.cycle >= m_nextResponseAt) return false;
        const Cause previous = static_cast<Cause>(m_responseFifo[0].value);
        return ((previous == Cause::Acknowledge) && (cause == Cause::DataReady)) ||
               ((previous == Cause::DataReady) && ((cause == Cause::Acknowledge) || (cause == Cause::DataReady)));
    }

    bool fifoScheduled() {
        return PCSX::g_emulator->m_cpu->m_regs.scheduleMask & (1 << static_cast<unsigned>(PCSX::Schedule::CDRFIFO));
    }

    // An acknowledged response no longer holds its slot: its unread bytes stay readable
    // until the next response replaces them.
    // Returns whether slot 0 changed. `landed` says where the response itself went.
    enum class Landed { Host, Queued, Dropped };
    bool maybeEnqueueResponse(QueueElement &response, Landed &landed) {
        const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
        if (responseWaiting()) {
            // A newer data ready replaces a stale one rather than queueing behind it.
            const uint8_t dataReady = static_cast<uint8_t>(Cause::DataReady);
            if ((m_responseFifo[1].value == dataReady) && (response.value == dataReady) && fifoScheduled() &&
                (now < m_nextResponseAt)) {
                m_responseFifo[1] = response;
                landed = Landed::Queued;
                return false;
            }
            // There is no third slot, so the one that waited goes up at once.
            m_raisedAt = now;
            if ((m_responseFifo[1].value == dataReady) && (response.value == dataReady)) {
                m_responseFifo[0] = response;
                m_responseFifo[1].clear();
                landed = Landed::Host;
                return true;
            }
            m_responseFifo[0] = m_responseFifo[1];
            m_responseFifo[1] = response;
            landed = Landed::Queued;
            return true;
        }
        if (m_responseFifo[0].valueEmpty() && tooEarly(static_cast<Cause>(response.value))) {
            m_responseFifo[1] = response;
            landed = Landed::Queued;
            scheduleFifo(static_cast<uint32_t>(m_nextResponseAt - now));
            return false;
        }
        if (m_responseFifo[0].valueEmpty()) {
            m_raisedAt = now;
            m_responseFifo[0] = response;
            landed = Landed::Host;
            return true;
        } else if (m_responseFifo[1].empty()) {
            m_responseFifo[1] = response;
            landed = Landed::Queued;
        } else {
            landed = Landed::Dropped;
        }
        return false;
    }

    // HINTMSK gates the interrupt line, not the cause: a masked cause still lands in HINTSTS,
    // and the interrupt fires when the mask lets it through. The mask applies to the bits of
    // the cause value: on a SCPH-9002, cause 3 is held back by 1Ch and goes through 1Bh.
    void raiseIRQIfUnmasked() {
        if (!m_responseFifo[0].valueEmpty() && (m_responseFifo[0].value & m_interruptCauseMask)) {
            PCSX::g_emulator->m_mem->setIRQ(4);
        }
    }

    void maybeTriggerIRQ(Cause cause, QueueElement &element) {
        uint8_t causeValue = static_cast<uint8_t>(cause);
        {
            element.setValue(cause);
            bool actuallyTriggering = false;
            Landed landed = Landed::Dropped;
            const bool lost = (cause == Cause::Complete) && m_completeLost;
            if (!lost && maybeEnqueueResponse(element, landed)) {
                sectorAnnounced();
                raiseIRQIfUnmasked();
                actuallyTriggering = (causeValue & m_interruptCauseMask) != 0;
            }
            auto &events = *PCSX::g_emulator->m_hwEvents;
            if (events.armed(PCSX::HWEvents::Source::CDROM)) [[unlikely]] {
                uint32_t bytes[3];
                PCSX::HWEvents::packBytes(element.payload, element.payloadSize, bytes);
                // The IRQ raised above can belong to an older response promoted to slot 0, so
                // this response only claims it when it is the one the host now sees.
                const bool posted = landed == Landed::Host;
                const bool irq = posted && (causeValue & m_interruptCauseMask);
                events.record(PCSX::HWEvents::CDResponse,
                              causeValue | (element.payloadSize << 8) | (posted ? 1u << 16 : 0) | (irq ? 1u << 17 : 0) |
                                  (landed == Landed::Dropped ? 1u << 18 : 0),
                              bytes[0], bytes[1], bytes[2]);
            }
            const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                                   .get<PCSX::Emulator::DebugSettings::LoggingCDROM>();
            if (debug) {
                auto &regs = PCSX::g_emulator->m_cpu->m_regs;
                if (actuallyTriggering) {
                    PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] triggering IRQ with cause %d\n",
                                        regs.pc, regs.cycle, causeValue);
                } else if (lost) {
                    PCSX::g_system->log(PCSX::LogClass::CDROM,
                                        "CD-Rom: %08x.%08x] cause %d isn't sent, a newer command came before it\n",
                                        regs.pc, regs.cycle, causeValue);
                } else {
                    PCSX::g_system->log(PCSX::LogClass::CDROM,
                                        "CD-Rom: %08x.%08x] cause %d queued or masked, no IRQ yet\n", regs.pc,
                                        regs.cycle, causeValue);
                }
            }
        }
    }

    // The read bit replaces the seek bit 2.4 to 4.7ms before the first sector comes (SCPH-7001 and SCPH-9002).
    bool findsSector() {
        const auto &regs = PCSX::g_emulator->m_cpu->m_regs;
        const unsigned read = static_cast<unsigned>(PCSX::Schedule::CDREAD);
        return (m_readingState == ReadingState::Reading) && (m_readingType != ReadingType::Play) &&
               reachesSector(m_seekPosition) && (regs.scheduleMask & (1 << read)) &&
               (regs.scheduleTargets[read] < (regs.cycle + PCSX::psxRegisters::durationToCycles(3ms)));
    }

    uint8_t getStatus(bool resetLid = false) {
        bool lidOpen = isLidOpen();
        const bool spinning = isSpinning();
        uint8_t v1 = spinning && !lidOpen ? 0x02 : 0;
        // The shell-open bit is reported by the GetStat that clears it (SCPH-9002).
        uint8_t v4 = m_wasLidOpened ? 0x10 : 0;
        if (resetLid && !lidOpen) m_wasLidOpened = false;
        uint8_t v567 = 0;
        if (m_motorOn && !spinning) return v4;
        switch (m_status) {
            case Status::ReadingData:
                v567 = 0x20;
                break;
            case Status::Seeking:
                v567 = findsSector() ? 0x20 : 0x40;
                break;
            case Status::PlayingCDDA:
                v567 = 0x80;
                break;
            case Status::Skipping:
                // Forward and Backward drop the play bit while they skip (SCPH-9002).
                break;
        }
        return v1 | v4 | v567;
    }

    uint8_t read0() override {
        // HSTS (host status) register
        /*
          bit 7: BUSYSTS (busy status)
                 This is high when the host writes a command into the command register and low when the sub
                 CPU sets the CLRBUSY bit (bit 6) of the CLRCTL register.
         */
        uint8_t v7 = m_commandFifo.hasValue ? 0x80 : 0;
        /*
          bit 6: DRQSTS (data request status)
                 Indicates to the host that the buffer memory data transfer request status is established. When
                 transferring data in the I/O mode, the host should confirm that this bit is high before accessing the
                 WRDATA or RDDATA register.
         */
        uint8_t v6 = m_dataFIFOSize != m_dataFIFOIndex ? 0x40 : 0;
        /*
          bit 5: RSLRRDY (result read ready)
                 The result register is not empty when this bit is high. At this time, the host can read the result
                 register.
         */
        uint8_t v5 = !m_responseFifo[0].isPayloadAtEnd() ? 0x20 : 0;
        /*
          bit 4: PRMWRDY (parameter write ready)
                 The PARAMETER register is not full when this bit is high. At this time, the host writes data into the
                 PARAMETER register.
         */
        uint8_t v4 = !m_commandFifo.isPayloadFull() ? 0x10 : 0;
        /*
          bit 3: PRMEMPT (parameter empty)
                 The PARAMETER register is empty when this bit is high.
         */
        uint8_t v3 = m_commandFifo.isPayloadEmpty() ? 0x08 : 0;
        /*
          bit 2: ADPBUSY (ADPCM busy)
                 This bit is set high for ADPCM decoding.
         */
        uint8_t v2 = adpcmBusy() ? 0x04 : 0;
        /*
          bits 1, 0: RA1, 0
                 The values of the RA1 and 0 bits for the ADDRESS register can be read from these bits.
         */
        uint8_t v01 = m_registerAddress & 3;

        uint8_t ret = v01 | v2 | v3 | v4 | v5 | v6 | v7;
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingHWCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] r0: %02x\n", regs.pc, regs.cycle, ret);
        }

        return ret;
    }

    uint8_t read1() override {
        // RESULT
        uint8_t ret = m_responseFifo[0].readPayloadByte();
        maybeScheduleNextCommand();

        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingHWCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] r1: %02x\n", regs.pc, regs.cycle, ret);
        }
        return ret;
    }

    uint8_t read2() override {
        // RD DATA
        uint8_t ret = 0;
        if (!dataFIFOHasData()) {
            if (!dataFIFOPadding(ret)) ret = 0;
        } else {
            ret = m_dataFIFO[m_dataFIFOIndex++];
            // Draining the whole sector drops the data request: with BFRD left set, the next
            // sector is not loaded into the fifo until the host writes BFRD again.
            if (m_dataFIFOIndex == m_dataFIFOSize) m_dataRequested = false;
        }

        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingHWCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] r2: %02x\n", regs.pc, regs.cycle, ret);
        }
        return ret;
    }

    uint8_t read3() override {
        /*
         * bit 4: BFWRDY (buffer write ready)
         *        The BFWRDY status is established if there is area where writing is possible in the buffer of 1 sector
         *        or more for sound map playback. It is established in any of the following cases:
         *        (1) When the host has set the SMEN bit (bit 5) of the HCHPCTL register high
         *        (2) When there is sound map data area of 1 sector or more in the buffer memory (when the buffer
         *            is not full) after the sound map data equivalent to 1 sector from the host has been written into
         *            the buffer memory
         *        (3) When an area for writing the sound map data has been created in the buffer memory by the
         *            completion of the sound map ADPCM decoding of one sector
         * bit 3: BFEMPT (buffer empty)
         *        The BFEMPT status is established when there is no more sector data in the buffer memory upon
         *        completion of the sound map ADPCM decoding of one sector for sound map playback.
         * bits 2 to 0: INTSTS#2 to 0
         *        The values of these bits are those of the corresponding bits for the sub CPU HIFCTL register.
         */

        uint8_t ret = 0;
        switch (m_registerAddress & 1) {
            case 0: {
                // HINT MSK (host interrupt mask)
                ret = m_interruptCauseMask;
            } break;
            case 1: {
                // HINT STS (host interrupt status)
                ret = m_responseFifo[0].getValue();
            } break;
        }
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingHWCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] r3.%i: %02x\n", regs.pc, regs.cycle,
                                m_registerAddress & 1, ret);
        }
        return ret | 0xe0;
    }

    void write0(uint8_t value) override {
        // ADDRESS
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingHWCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] w0: %02x\n", regs.pc, regs.cycle, value);
        }
        m_registerAddress = value & 3;
    }

    void write1(uint8_t value) override {
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingHWCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] w1.%i: %02x\n", regs.pc, regs.cycle,
                                m_registerAddress, value);
        }
        switch (m_registerAddress) {
            case 0:
                // COMMAND
                if (commandTaken()) break;
                m_commandFifo.value = value;
                if (!m_commandFifo.hasValue) {
                    if (PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                            .get<PCSX::Emulator::DebugSettings::LoggingCDROM>()) {
                        logCDROM(m_commandFifo);
                    }
                    if (!responseWaiting() || !fifoScheduled()) scheduleFifo(pickupDelay());
                }
                m_commandFifo.hasValue = true;
                break;
            case 1: {
                // WR DATA: sound map data. Without the sound map enabled it goes nowhere.
                if (!m_soundMapEnabled) break;
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: w1:1 not available yet\n");
                PCSX::g_system->pause();
            } break;
            case 2: {
                /*
                CI (coding information)
                This sets the coding information for sound map playback. The bit allocation is the same as that for the
                coding information bytes of the sub header.
                  bits 7, 5, 3, 1: Reserved
                  bit 6: EMPHASIS
                      High: Emphasis ON
                      Low : Emphasis OFF
                  bit 4: BITLNGTH
                      High: 8 bits
                      Low : 4 bits
                  bit 2: FS
                      High: 18.9 kHz
                      Low : 37.8 kHz
                  bit 0: S/M (stereo/mono)
                      High: Stereo
                      Low : Mono
                */
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: w1:2 not available yet\n");
                PCSX::g_system->pause();
            } break;
            case 3: {
                // ATV2 Right-to-Right
                m_atvPending[2] = value;
            } break;
        }
    }

    void write2(uint8_t value) override {
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingHWCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] w2.%i: %02x\n", regs.pc, regs.cycle,
                                m_registerAddress, value);
        }
        switch (m_registerAddress) {
            case 0: {
                // PARAMETER
                // What comes after the controller has read the command doesn't belong to it.
                if (!commandTaken()) m_commandFifo.pushPayloadData(value);
            } break;
            case 1: {
                // HINT MSK (host interrupt mask)
                m_interruptCauseMask = value;
                raiseIRQIfUnmasked();
            } break;
            case 2: {
                // ATV0 Left-to-Left
                m_atvPending[0] = value;
            } break;
            case 3: {
                // ATV3 Right-to-Left
                m_atvPending[3] = value;
            } break;
        }
    }

    void write3(uint8_t value) override {
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingHWCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] w3.%i: %02x\n", regs.pc, regs.cycle,
                                m_registerAddress, value);
        }
        switch (m_registerAddress) {
            case 0: {
                // clang-format off
                /*
                HCHPCTL (host chip control) register
                  bit 7: BFRD (buffer read)
                         The transfer of (drive) data from the buffer memory to the host is started by setting this bit high.
                         The bit is automatically set low upon completion of the transfer.
                  bit 6: BFWR (buffer write)
                         The transfer of data from the host to the buffer memory is started by setting this bit high. The bit is
                         automatically set low upon completion of the transfer.
                  bit 5: SMEN (sound map En)
                         This is set high to perform sound map ADPCM playback.
                */
                // clang-format on
                bool bfrd = value & 0x80;
                bool bfwr = value & 0x40;
                bool smen = value & 0x20;
                if (bfrd) {
                    // The request drops by itself at the end of the sector, so a write of the bit after that
                    // is a new request, and the host gets the same sector again from its start (SCPH-9002).
                    // While the request is still set, writing the bit again changes nothing, even when the
                    // next sector is there: the host goes on with the one it is taking (SCPH-7001).
                    if (!m_dataRequested) loadDataFIFO();
                    m_dataRequested = true;
                } else {
                    m_dataRequested = false;
                    m_dataFIFOSize = 0;
                    m_dataFIFOIndex = 0;
                }
                m_soundMapEnabled = smen;
            } break;
            case 1: {
                // clang-format off
                /*
                HCLRCTL (host clear control)
                When each bit of this register is set high, the chip, status, register, interrupt status and interrupt request to
                the host generated by the status are cleared.
                  bit 7: CHPRST (chip reset)
                         The inside of the IC is initialized by setting this bit high. The bit is automatically set low upon
                         completion of the initialization of the IC. There is therefore no need for the host to reset low. When
                         the inside of the IC is initialized by setting bit high, the XHRS pin is set low.
                  bit 6: CLRPRM (clear parameter)
                         The parameter register is cleared by setting this bit high. The bit is automatically set low upon
                         completion of the clearing for the parameter register. There is therefore no need for the host to
                         reset low.
                  bit 5: SMADPCLR (sound map ADPCM clear)
                         This bit is set high to terminate sound map ADPCM decoding forcibly.
                         (1) When this bit has been set high for sound map ADPCM playback (when both SMEN and
                             ADPBSY (HSTS register bit 2) are high):
                             • ADPCM decoding during playback is suspended. (Noise may be generated).
                             • The sound map and buffer management circuits in the IC are cleared, making the buffer
                               empty. The BFEMPT interrupt status is established.
                             (Note) Set the SMEN bit low at the same time as this bit is set high.
                         (2) Setting this bit high when the sound map ADPCM playback is not being performed has no
                             effect whatsoever
                  bit 4: CLRBFWRDY (clear buffer write ready interrupt)
                  bit 3: CLRBFEMPT (clear buffer write empty interrupt)
                  bits 2 to 0: CLRINT#2 to 0 (clear interrupt #2 to 0)
                      bit 4 clears the corresponding interrupt status.
                */
                // clang-format on
                bool ack = false;
                const uint8_t causes = value & ~0x40;
                // cause ack
                if (causes == 0x07) {
                    // partial ack?
                    ack = true;
                }
                if (causes == 0x1f) {
                    // all ack?
                    ack = true;
                }
                if ((value & 0x40) && !commandTaken()) m_commandFifo.payloadSize = 0;
                if (ack) {
                    if (debug) {
                        PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: acked %02x (was %i)\n", value,
                                            m_responseFifo[0].value);
                    }
                    const bool fresh = !m_responseFifo[0].valueEmpty();
                    m_responseFifo[0].valueRead = true;
                    if (fresh) acknowledged();
                    maybeScheduleNextCommand();
                    return;
                }
                if (value & 0x40) return;
                // CLRBFWRDY and CLRBFEMPT clear interrupt statuses that are not emulated, so on their own
                // they have nothing to clear. psyqo's CDRomDevice writes 18h for them before using the drive.
                if ((value & ~0x18) == 0) return;
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: w3:1(%02x) not available yet\n", value);
                PCSX::g_system->pause();
            } break;
            case 2: {
                // ATV1 Left-to-Right
                m_atvPending[1] = value;
            } break;
            case 3: {
                // clang-format off
                /*
                ADPCTL (ADPCM control) register
                  bit 5: CHNGATV (change ATV register)
                         The host sets this bit high after the changes of the ATV 3 to 0 registers have been completed. The
                         attenuator value in the IC is switched for the first time. There is no need for the host to set this bit
                         low. The bit used to set the ATV3 to 0 registers of the host and to synchronize the IC audio
                         playback.
                  bit 0: ADPMUTE (ADPCM mute)
                         Set high to mute the ADPCM sound for ADPCM decoding.
                  bits 7, 6, 4 to 1: Reserved
                */
                // clang-format on
                if (value & 0x20) memcpy(m_atv, m_atvPending, sizeof(m_atv));
                m_adpcmMuted = value & 0x01;
            } break;
        }
    }

    void dma(uint32_t madr, uint32_t bcr, uint32_t chcr) override {
        uint32_t size = bcr & 0xffff;
        size *= 4;
        if (size == 0) size = 0xffffffff;
        const uint32_t available = m_dataFIFOSize - m_dataFIFOIndex;
        const uint32_t fromFIFO = std::min(available, size);
        uint8_t padding = 0;
        // A transfer running past the end of the sector gets the padding byte, see dataFIFOPadding.
        uint32_t padded = (size != 0xffffffff) && (size > available) && dataFIFOPadding(padding) ? size - available : 0;
        // The padding never runs past the end of RAM: Clear below invalidates one block per word.
        const uint32_t ramSize = PCSX::g_emulator->m_mem->ramSize();
        const uint32_t ramLeft = ramSize - (madr & (ramSize - 1));
        if (fromFIFO >= ramLeft) {
            padded = 0;
        } else if (padded > ramLeft - fromFIFO) {
            padded = ramLeft - fromFIFO;
        }
        PCSX::IO<PCSX::File> memFile = PCSX::g_emulator->m_mem->getMemoryAsFile();
        memFile->wSeek(madr);
        memFile->write(m_dataFIFO + m_dataFIFOIndex, fromFIFO);
        for (uint32_t i = 0; i < padded; i++) memFile->write<uint8_t>(padding);
        m_dataFIFOIndex += fromFIFO;
        if ((fromFIFO != 0) && (m_dataFIFOIndex == m_dataFIFOSize)) m_dataRequested = false;
        size = fromFIFO + padded;
        PCSX::g_emulator->m_cpu->Clear(madr, size / 4);
        PCSX::g_emulator->m_mem->msanDmaWrite(madr, size);
        if (PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                .get<PCSX::Emulator::DebugSettings::Debug>()) {
            PCSX::g_emulator->m_debug->checkDMA(3, madr, size, true);
        }
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingCDROM>();
        if (debug) {
            auto &regs = PCSX::g_emulator->m_cpu->m_regs;
            PCSX::g_system->log(PCSX::LogClass::CDROM,
                                "CD-Rom: %08x.%08x] DMA transfer requested to address %08x, size %08x\n", regs.pc,
                                regs.cycle, madr, size);
        }
        // A transfer takes its time without data too.
        const uint32_t words = bcr & 0xffff;
        scheduleDMA(dmaCycles(words ? words : size / 4, chcr));
    }

    // How long the bus takes for a transfer, from the settings of the CD-ROM's bus at 1F801018h and 1F801020h.
    // SCPH-7001, cycles per word: 68 at 20943h with 132Ch, 32 with 1323h, 24 at 20843h with 31125h. 12 at 21020843h,
    // and 21 more with CHCR = 11400100h, which gives the CPU 16 cycles after each word.
    uint32_t dmaCycles(uint32_t words, uint32_t chcr) {
        auto &mem = *PCSX::g_emulator->m_mem;
        const uint32_t delay = mem.readHardwareRegister<0x1018>();
        const uint32_t common = mem.readHardwareRegister<0x1020>();
        uint32_t access = ((delay & 0x20000000) ? (delay >> 24) & 15 : (delay >> 4) & 15) + 2;
        if ((delay & 0x100) && (common & 15)) access += (common & 15) - 1;
        if (delay & 0x400) access += (common >> 8) & 15;
        if (delay & 0x800) access = std::max(access, ((common >> 12) & 15) + 2);
        uint32_t cycles = words * access * ((delay & 0x1000) ? 2 : 4);
        if (chcr & 0x100) {
            const uint32_t window = (chcr >> 16) & 7;
            cycles += ((words + (1 << window) - 1) >> window) * ((1 << ((chcr >> 20) & 7)) + 5);
        }
        return cycles;
    }

    // Opening the shell under a spinning disc stops the drive with an unsolicited error. On
    // hardware, after a completed SeekP: stat 16h (shell open, spindle, error), code 08h.
    // An active read, play or seek counts as a spinning disc too.
    bool discActive() const {
        return (m_status != Status::Idle) || (m_readingType != ReadingType::None) ||
               (m_readingState != ReadingState::None);
    }

    void lidOpened() override {
        m_discCheckUntil = 0;
        if (!m_motorOn && !discActive()) return;
        abandonStall();
        // A seek or other timed command in flight does not complete.
        if (!m_commandExecuting.empty()) {
            PCSX::g_emulator->m_cpu->unschedule(PCSX::Schedule::CDRCOMMANDS);
            m_commandExecuting.clear();
        }
        m_status = Status::Idle;
        m_readingState = ReadingState::None;
        m_readingType = ReadingType::None;
        QueueElement error;
        error.pushPayloadData(getStatus() | 0x06);
        error.pushPayloadData(0x08);
        m_motorOn = false;
        maybeTriggerIRQ(Cause::Error, error);
    }

    bool hasDisc() { return m_iso && !m_iso->failed() && !isLidOpen(); }

    // With the shell open or no disc in the drive, only these commands do anything: GetStat, Init,
    // SetMode, GetParam, Test, GetID, Reset and ReadTOC. The others fail with 80h, once the
    // number of parameters is right and whatever their values (SCPH-1000, 1001 and 5501, nugget
    // tests/cdrom/no-disc). GetID fails that way with the shell open only.
    static bool needsDisc(uint8_t command) {
        switch (command) {
            case CdlSync:
            case CdlNop:
            case CdlInit:
            case CdlSetMode:
            case CdlGetParam:
            case 0x17:
            case 0x18:
            case CdlTest:
            case CdlID:
            case CdlReset:
            case CdlReadToc:
                return false;
            default:
                return true;
        }
    }

    // The error code a command is refused with before its handler runs, or 0 to run it: 40h for
    // an opcode out of range, 20h for a wrong parameter count, 80h for a disc command without a
    // disc.
    uint8_t commandRejection(uint8_t command) {
        static constexpr unsigned c_commandMax = sizeof(c_commandsArgumentsCount) / sizeof(c_commandsArgumentsCount[0]);
        if (command >= c_commandMax) return 0x40;
        auto expectedCount = c_commandsArgumentsCount[command];
        if ((expectedCount >= 0) && (expectedCount != m_commandFifo.payloadSize)) return 0x20;
        // With or without the CDDA bit of the mode, and with an empty drive too (SCPH-5501, 7001 and 9002).
        const bool isRead = (command == CdlReadN) || (command == CdlReadS);
        if (isRead && !isLidOpen() && (discCheckLeft() != 0ns)) return 0x40;
        if (needsDisc(command) && !hasDisc()) return 0x80;
        if ((command == CdlID) && isLidOpen()) return 0x80;
        return 0;
    }

    void maybeEnqueueError(uint8_t mask1, uint8_t mask2) {
        QueueElement error;
        error.pushPayloadData(getStatus() | mask1);
        error.pushPayloadData(mask2);
        maybeTriggerIRQ(Cause::Error, error);
    }

    // The busy flag stays set a little longer than the controller needs to read a command. Another command written
    // before it has done so takes the first one's place, and one written after that is lost. SCPH-5501, GetParam
    // after a GetStat: never lost up to 200us, in about half of the tries at 400us. That parameters written then are
    // lost too is assumed.
    bool commandTaken() {
        if (!m_commandFifo.hasValue || !m_responseFifo[0].valueEmpty() || !m_responseFifo[1].empty()) return false;
        if (!fifoScheduled()) return false;
        const auto &regs = PCSX::g_emulator->m_cpu->m_regs;
        const uint64_t pickup = regs.scheduleTargets[static_cast<unsigned>(PCSX::Schedule::CDRFIFO)];
        return pickup < regs.cycle + PCSX::psxRegisters::durationToCycles(300us);
    }

    // After a Reset, the controller looks at the disc before it reads from it or ends an Init. SCPH-9002 with a
    // disc: 6.3 and 6.8s. SCPH-5501 and 7001 without one: 4s.
    std::chrono::nanoseconds discCheckLeft() const {
        const auto &regs = PCSX::g_emulator->m_cpu->m_regs;
        return m_discCheckUntil > regs.cycle ? regs.getFutureTime(uint32_t(m_discCheckUntil)) : 0ns;
    }

    static bool isSeek(uint8_t command) { return (command == CdlSeekL) || (command == CdlSeekP); }

    // A read or a Play sent while a SeekL or a SeekP is still running takes over: the seek never completes, and they
    // go to where it was going. Returns whether there was one. SCPH-9002 for the reads.
    bool takeOverSeek() {
        if (m_commandExecuting.empty() || !isSeek(m_commandExecuting.value) ||
            !PCSX::g_emulator->m_cpu->isScheduled(PCSX::Schedule::CDRCOMMANDS)) {
            return false;
        }
        PCSX::g_emulator->m_cpu->unschedule(PCSX::Schedule::CDRCOMMANDS);
        m_commandExecuting.clear();
        return true;
    }

    void maybeStartCommand() {
        // Parameters alone start nothing: the pickup scheduled by the previous command can land
        // between a parameter write and the command write that follows it.
        if (m_commandFifo.valueEmpty()) return;
        auto command = m_commandFifo.value;
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingCDROM>();
        if (!m_responseFifo[0].valueEmpty() || !m_responseFifo[1].empty()) {
            if (debug) {
                PCSX::g_system->log(PCSX::LogClass::CDROM,
                                    "CD-Rom: command %s (%i) pending, but response fifo full; won't start.\n",
                                    commandName(command), command);
            }
            return;
        }
        if (debug) {
            PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: Starting command %s (%i)\n", commandName(command),
                                command);
        }
        const auto &regs = PCSX::g_emulator->m_cpu->m_regs;
        const bool owesResponse =
            !m_commandExecuting.empty() && PCSX::g_emulator->m_cpu->isScheduled(PCSX::Schedule::CDRCOMMANDS);
        if (owesResponse && !m_completeLost) {
            // A second response that is due at once, like GetID's or Init's without a disc, still goes out first. At
            // the start of a seek this only makes the new command wait that long.
            const uint64_t due = regs.scheduleTargets[static_cast<unsigned>(PCSX::Schedule::CDRCOMMANDS)];
            if (due < regs.cycle + PCSX::psxRegisters::durationToCycles(1200us)) {
                const uint64_t left = due > regs.cycle ? due - regs.cycle : 0;
                scheduleFifo(static_cast<uint32_t>(left) + PCSX::psxRegisters::durationToCycles(300us));
                return;
            }
        }
        auto &events = *PCSX::g_emulator->m_hwEvents;
        if (events.armed(PCSX::HWEvents::Source::CDROM)) [[unlikely]] {
            uint32_t params[3];
            PCSX::HWEvents::packBytes(m_commandFifo.payload, m_commandFifo.payloadSize, params);
            events.record(PCSX::HWEvents::CDCommand, command | (m_commandFifo.payloadSize << 8), params[0], params[1],
                          params[2]);
        }
        m_lastCommand = m_commandFifo;
        // The controller remembers one command that still owes its second response, and any new one takes that
        // place. What the older one started goes on (SCPH-9002, nugget tests/cdrom/race).
        if (owesResponse) m_completeLost = true;
        if (PCSX::CDRomUnlock::handles(command)) {
            m_unlock.command(command,
                             {reinterpret_cast<const char *>(m_commandFifo.payload), m_commandFifo.payloadSize},
                             isPAL() ? "(Europe)"sv : "of America"sv);
        }
        // A scheduled lid close that is due takes effect before the command looks at the motor.
        isLidOpen();
        // The image can be closed without the lid. An empty drive has its motor off.
        if (!hasDisc()) m_motorOn = false;
        if (auto code = commandRejection(command)) {
            maybeEnqueueError(1, code);
            maybeScheduleNextCommand();
            m_commandFifo.clear();
            return;
        }
        if (m_strictSpinDownPending && (command != CdlNop) && (command != CdlGetLocL)) spinDownAfterStall();
        auto handler = c_commandsHandlers[command];
        if (handler) {
            // These use the same schedule entry as the seek, so it is over at once.
            if (owesResponse && isSeek(m_commandExecuting.value) &&
                ((command == CdlID) || (command == CdlReadToc) ||
                 ((command == CdlReadT) && (m_commandFifo.payload[0] == 1)))) {
                const bool seekL = m_commandExecuting.value == CdlSeekL;
                if (m_status != Status::Seeking) m_setLocPending = false;
                takeOverSeek();
                endSeek();
                headPasses(m_currentPosition.toLBA());
                if (seekL) readHeader();
            }
            if ((this->*handler)(m_commandFifo, true)) {
                m_commandExecuting = m_commandFifo;
                m_completeLost = false;
            }
            if (m_strictSpinDownPending && (command == CdlNop)) spinDownAfterStall();
        } else {
            // 17h and 18h are unused opcodes and error out like 00h. Anything else without a
            // handler is a real command that is not emulated yet.
            if ((command != 0x17) && (command != 0x18)) {
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: Unsupported command %i (%s).\n", command,
                                    commandName(command));
                PCSX::g_system->pause();
            }
            maybeEnqueueError(1, 0x40);
            maybeScheduleNextCommand();
        }
        m_commandFifo.clear();
    }

    // Time from a command write to its first response. The drive answers slower while the
    // spindle runs: GetStat with the motor off takes 481-1199 us on SCPH-1000 through SCPH-9002;
    // spinning, SCPH-7001 / SCPH-9002 acknowledge GetID and ReadN in 1.0-1.4 ms at the median,
    // with a tail to 5 ms not modelled here.
    std::chrono::nanoseconds pickupDelay() {
        isLidOpen();
        return m_motorOn ? jitter(1150us, 350us) : jitter(797us, 250us);
    }

    void maybeScheduleNextCommand() {
        // The response comes first, and its time is set already. Not in some save states of older
        // versions.
        if (responseWaiting() && fifoScheduled()) return;
        const bool debug = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                               .get<PCSX::Emulator::DebugSettings::LoggingCDROM>();
        if (!responseFifoFull()) {
            if (debug) {
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: Scheduling queued next command to run.\n");
            }
            scheduleFifo(pickupDelay());
        } else if (debug) {
            PCSX::g_system->log(PCSX::LogClass::CDROM,
                                "CD-Rom: Won't schedule next command to run as response fifo is full.\n");
        }
    }

    // Bit 0 (CDDA) of the mode: SeekL finds its target in an audio track, and the reads play the track, with the
    // read bit in the status. Mode 01h, SCPH-9002: no data ready. With the report bit too, they report like a Play,
    // which nobody has measured.
    bool readsAudio() const { return m_mode & 0x01; }

    enum class SeekType { DATA, CDDA };
    // From a command to its seek bit. SCPH-7001 and SCPH-9002: 20 ms for a Play, for a disc that had to spin up, and
    // for a read at the other end of the disc. 1 to 11 ms for any other read, even after 3 seconds of rest.
    static constexpr std::chrono::nanoseconds c_seekStart = 20ms;
    static constexpr std::chrono::nanoseconds c_seekStartReading = 5ms;
    // The same for SeekL and SeekP.
    static constexpr std::chrono::nanoseconds c_longSeekStart = 15ms;
    static constexpr std::chrono::nanoseconds c_shortSeekStart = 3ms;
    static constexpr std::chrono::nanoseconds c_seekLEarliest = 11ms;

    // The off-disc and data-into-audio cases are error timeouts and stay fixed; only a seek that
    // reaches its target gets jitter.
    std::chrono::nanoseconds computeSeekDelay(MSF from, MSF to, SeekType seekType, bool forReading = false) {
        unsigned destTrack = m_iso->getTrack(to);
        if (destTrack == 0) return 650ms;
        if ((seekType == SeekType::DATA) && !readsAudio() &&
            (m_iso->getTrackType(destTrack) == PCSX::CDRIso::TrackType::CDDA)) {
            return 4s;
        }
        uint32_t distance = 0;
        if (from > to) {
            distance = (from - to).toLBA();
        } else {
            distance = (to - from).toLBA();
        }
        // TODO: ought to be a decent approximation for now,
        // but may require some tuning later on.
        return jitter(std::chrono::microseconds(distance * 3) + (forReading ? 1ms : 167ms), 10);
    }

    // A read into a data track of the disc, the only one that isn't going to fail.
    bool reachesSector(MSF to) {
        const unsigned track = m_iso->getTrack(to);
        return (track != 0) && (m_iso->getTrackType(track) != PCSX::CDRIso::TrackType::CDDA);
    }

    // The sectors in one turn of the disc, 9.5 at the start and 21 at 60 minutes: a CD turns slower the further out
    // the head is. Within 1% of a pressed disc at 00:12:00 and 35:33:25; a CD-R had 9.85 and 16.9 there.
    static constexpr double c_turnBase = 89.5;
    static constexpr double c_turnSlope = 0.00121;
    static double sectorsPerTurn(uint32_t lba) { return std::sqrt(c_turnBase + c_turnSlope * lba); }
    // The turns of the spiral from the start of the disc to a sector.
    static double turnsBefore(uint32_t lba) {
        return 2.0 / c_turnSlope * (sectorsPerTurn(lba) - std::sqrt(c_turnBase));
    }

    std::chrono::nanoseconds sectorPeriod() const { return m_speed == Speed::Simple ? 13333us : 6666us; }

    // The head goes over this sector, now, at the end of a seek, or a little while ago (negative). From there on, the
    // disc turns on below it.
    void headPasses(uint32_t lba, std::chrono::nanoseconds in = 0ns) {
        m_headPosition = lba;
        m_headCycle = PCSX::g_emulator->m_cpu->m_regs.cycle + int32_t(PCSX::psxRegisters::durationToCycles(in));
    }
    // Older save states don't have it.
    uint32_t headPosition() const { return m_headCycle ? m_headPosition : m_currentPosition.toLBA(); }

    // SeekL and SeekP complete this many sectors before their target, and a read from there gives the target that much
    // later, and whole turns of the disc after that, for over a second. SCPH-7001 and SCPH-9002.
    static constexpr uint32_t c_sectorsBeforeSeekL = 2;
    static constexpr uint32_t c_sectorsBeforeSeekP = 4;

    // What has gone by below the head since it went over headPosition(), up to that many cycles ago. Negative for the
    // rest of a seek that is still going on.
    double sinceHeadPassed(uint32_t sent) const {
        const auto &regs = PCSX::g_emulator->m_cpu->m_regs;
        return double(int64_t(regs.cycle - sent - m_headCycle)) * 1e9 / PCSX::Emulator::m_psxClockSpeed;
    }

    // Close enough that a seek only waits for the disc. Measured up to 183 sectors.
    bool isShortSeek(SeekType type) {
        const int64_t distance = int64_t(m_seekPosition.toLBA()) - int64_t(headPosition());
        return (std::abs(distance) <= 200) && (m_seekPosition.toLBA() >= c_sectorsBeforeSeekP) &&
               ((type == SeekType::DATA) ? reachesSector(m_seekPosition) : (m_iso->getTrack(m_seekPosition) != 0));
    }

    // From a SeekL or SeekP sent that many cycles ago until the head goes over the sector where it completes. Within
    // 10ms of a SCPH-7001 and a SCPH-9002 for most distances, in the middle of a read and after a Pause. SeekL can't
    // complete in the first 11ms, but takes a target that comes by just after that, so the result can be less.
    std::chrono::nanoseconds shortSeekDelay(SeekType type, uint32_t sent) {
        const bool seekL = type == SeekType::DATA;
        const double period = sectorPeriod().count();
        const uint32_t to = m_seekPosition.toLBA();
        const uint32_t from = headPosition();
        const int64_t distance = int64_t(to) - int64_t(from);
        const double turn = sectorsPerTurn(to) * period;
        const double passed = sinceHeadPassed(sent);
        const double since = std::max(passed, 0.0);
        const double busy = std::max(-passed, 0.0);
        const double before = (seekL ? c_sectorsBeforeSeekL : c_sectorsBeforeSeekP) * period;
        double earliest = seekL ? c_seekLEarliest.count() - before : 4e6;
        if (distance > sectorsPerTurn(from)) {
            earliest = turn * (seekL ? 0.8 : 1.6);
        } else if (distance < -8) {
            earliest = turn * 0.45;
        }
        const double turns = turnsBefore(to) - turnsBefore(from) - since / (sectorsPerTurn(from) * period);
        double ahead = (turns - std::floor(turns)) * turn - before;
        while (ahead < earliest) ahead += turn;
        return std::chrono::nanoseconds(int64_t(busy + ahead));
    }

    // From a ReadN sent that many cycles ago to its first sector. Measured on a SCPH-7001 and a SCPH-9002 by nugget's
    // tests/cdrom/cd-seek-time, TURN rows, to 1/20 of a sector: a read of a sector that is about to come, less than
    // a turn ahead, just goes on. Any other waits for the disc to bring the sector round. One that comes by too early
    // is taken a turn later, and one that comes by while the head is settling two turns later. For the longer jumps,
    // the time the head needs is a rough number: 3 us a sector.
    std::chrono::nanoseconds firstSectorDelay(uint32_t sent = 0) {
        const bool simple = m_speed == Speed::Simple;
        const double period = sectorPeriod().count();
        const uint32_t to = m_seekPosition.toLBA();
        const double turn = sectorsPerTurn(to) * period;
        const uint32_t from = headPosition();
        const double passed = sinceHeadPassed(sent);
        const double since = std::max(passed, 0.0);
        const double busy = std::max(-passed, 0.0);
        const bool afterSeekL = to == from + c_sectorsBeforeSeekL;
        const bool reading = !afterSeekL && (since < period * 2);
        if (reading && (to > from) && ((to - from) < sectorsPerTurn(to))) {
            const double ahead = (to - from) * period - since;
            return std::chrono::nanoseconds(int64_t(busy + (ahead < 4.5e6 ? ahead + turn : ahead)));
        }
        const double travel = 3000.0 * (to > from ? to - from : from - to);
        double turns = turnsBefore(to) - turnsBefore(from) - (since + travel) / (sectorsPerTurn(from) * period);
        double ahead = (turns - std::floor(turns)) * turn;
        if (afterSeekL) {
            // The head stays there after a SeekL, and has nothing to settle from.
            if (ahead < (simple ? 9.5e6 : 6e6)) ahead += turn;
        } else if (passed >= period * 2) {
            // At rest after a Pause or a SeekP. The same for a sector behind the head, and the further ahead a sector
            // is, the longer the head takes to get there.
            const double distance = to > from ? to - from : ((from - to) > 8 ? 8 : 0);
            if (ahead < period * (1 + 0.65 * std::min(distance, 8.0))) ahead += turn;
        } else if (ahead < (simple ? 27e6 : 20e6)) {
            ahead += turn;
        } else if (ahead < (simple ? 64.5e6 : 41.5e6)) {
            ahead += turn * 2;
        }
        return std::chrono::nanoseconds(int64_t(busy + travel + ahead));
    }

    std::chrono::nanoseconds computeReadDelay() {
        return m_speed == Speed::Simple ? jitter(13333us, 400us) : jitter(6666us, 300us);
    }

    // "Command" 0, which doesn't actually exist.
    bool cdlSync(const QueueElement &command, bool start) {
        maybeEnqueueError(1, 0x40);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 1.
    bool cdlNop(const QueueElement &command, bool start) {
        QueueElement response;
        response.pushPayloadData(getStatus(true));
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 2.
    bool cdlSetLoc(const QueueElement &command, bool start) {
        // What happens when issued during Read / Play?
        auto maybeMSF = getMSF(command.payload);
        QueueElement response;
        Cause cause;
        if (maybeMSF.has_value()) {
            response.pushPayloadData(getStatus());
            cause = Cause::Acknowledge;
            maybeTriggerIRQ(cause, response);
            m_seekPosition = maybeMSF.value();
            m_setLocPending = true;
            PCSX::g_emulator->m_cdromLogger->recordAccess(m_seekPosition.toLBA(), PCSX::CDRomLogger::AccessType::Seek,
                                                          PCSX::g_emulator->m_cpu->m_regs.cycle);
        } else {
            maybeEnqueueError(1, 0x10);
        }
        maybeScheduleNextCommand();
        return false;
    }

    // Command 3. The optional parameter is a track number: 1..N starts that track, N+1..99 the last one
    // (SCPH-9002), and none or 0 plays from a pending Setloc, or from the current position.
    bool cdlPlay(const QueueElement &command, bool start) {
        unsigned track = 0;
        if (command.payloadSize > 0) {
            track = isValidBCD(command.payload[0]) ? PCSX::IEC60908b::btoi(command.payload[0]) : 100;
        }
        // Play with no parameter ends Forward or Backward where the head is, and its acknowledge
        // already has the play bit (SCPH-9002).
        if ((m_status == Status::Skipping) && (track == 0) && !m_setLocPending) m_status = Status::PlayingCDDA;
        QueueElement response;
        response.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        if (takeOverSeek()) m_setLocPending = true;

        if (track != 0) {
            track = std::min<unsigned>(track, m_iso->getTN());
            if (track != 0) {
                m_seekPosition = m_iso->getTD(track);
                m_setLocPending = true;
            }
        }
        // A Play sent again on the way to the same place leaves the seek in flight: SCPH-9002, Setmode, Setloc, Play
        // and two Nops over and over, as K-1 Grand Prix (Europe) sends them, play after 65 ms.
        if (m_setLocPending && (m_readingType == ReadingType::Play) &&
            ((m_readingState == ReadingState::Seeking) ||
             ((m_readingState == ReadingState::Reading) && (m_seekPosition.toLBA() == m_currentPosition.toLBA())))) {
            m_setLocPending = false;
            return false;
        }
        abandonStall();
        m_readingType = ReadingType::Play;
        if (!m_setLocPending && !isSpinning()) {
            // From where the head was, or from the target of the command that started the motor. The drive
            // reports a seek once the motor is up.
            if (!m_motorOn) m_seekPosition = m_currentPosition;
            m_setLocPending = true;
        }
        if (m_setLocPending) {
            m_setLocPending = false;
            m_status = Status::Idle;
            m_readingState = ReadingState::Seeking;
            scheduleRead(20ms + spinUp());
        } else {
            m_readingState = ReadingState::None;
            startPlaying();
            scheduleRead(computeReadDelay());
        }
        return false;
    }

    void resetXA() {
        xa_decode_reset(&m_xa);
        m_xaFirstSector = true;
        m_xaEnded = false;
    }

    bool adpcmBusy() const { return m_realtime && (m_status == Status::ReadingData) && !m_xaEnded; }

    void playXASector(uint8_t *subHeader, const PCSX::IEC60908b::SubHeaders &subHeaders) {
        if (m_xaEnded) return;
        if (m_subheaderFilter && ((subHeader[0] != m_filterFile) || (subHeader[1] != m_filterChannel))) return;
        if (subHeader[1] == 0xff) return;
        if (xa_decode_sector(&m_xa, subHeader, m_xaFirstSector) == 0) {
            m_xaFirstSector = false;
            if (!m_muted && !m_adpcmMuted) {
                // Mono feeds the same sample to both matrix inputs (SCPH-9002: L gets ATV0+ATV3,
                // R gets ATV1+ATV2).
                m_xaOut.freq = m_xa.freq;
                m_xaOut.nbits = m_xa.nbits;
                m_xaOut.emphasis = m_xa.emphasis;
                m_xaOut.stereo = 1;
                m_xaOut.nsamples = m_xa.nsamples;
                if (m_xa.stereo) {
                    memcpy(m_xaOut.pcm, m_xa.pcm, m_xa.nsamples * 2 * sizeof(m_xa.pcm[0]));
                } else {
                    for (int i = 0; i < m_xa.nsamples; i++) m_xaOut.pcm[i * 2] = m_xaOut.pcm[i * 2 + 1] = m_xa.pcm[i];
                }
                PCSX::g_emulator->m_spu->setXAVolume(m_atv);
                PCSX::g_emulator->m_spu->playADPCMchannel(&m_xaOut);
            }
        }
        // A sector with both EOF and EOR stops ADPCM playback, with no interrupt; reading carries on.
        // EOF alone or EOR alone does not (#6, SCPH-9002).
        if (subHeaders.isEOF() && subHeaders.isEndOfRecord()) m_xaEnded = true;
    }

    void startPlaying() {
        m_status = Status::PlayingCDDA;
        m_invalidLocL = true;
        m_playTrack = 0;
        // A sector whose data ready never came doesn't come with a position report either.
        m_newestSectorSize = 0;
        m_playStartCycle = PCSX::g_emulator->m_cpu->m_regs.cycle;
        m_firstSectorPlayed = false;
    }

    void stopPlaying() {
        m_status = Status::Idle;
        m_readingType = ReadingType::None;
        QueueElement end;
        end.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::End, end);
    }

    // One sector of CD-DA playback: audio to the SPU, then the optional report. While Forward or
    // Backward skip, the audio and the reported peak are a quarter of their level, and every
    // sector sends a report: absolute time on an even absolute frame, relative time on an odd
    // one (SCPH-9002). Autopause is not looked at then; that was not measured.
    void playSector(bool skipping = false) {
        if (m_currentPosition >= m_iso->getTD(0)) {
            // End of disc: an end cause, and the motor stops.
            stopPlaying();
            m_motorOn = false;
            return;
        }
        uint8_t locP[8];
        bool haveQ = m_iso->getLocP(m_currentPosition, locP);
        if (haveQ && !skipping) {
            if (m_playTrack == 0) m_playTrack = locP[0];
            if (m_autoPause && (locP[0] != m_playTrack)) {
                // Autopause: an end cause on the SubQ track transition, staying where we are.
                stopPlaying();
                return;
            }
        }

        int16_t samples[PCSX::IEC60908b::FRAMESIZE_RAW / 2];
        m_iso->readCDDA(m_currentPosition, reinterpret_cast<uint8_t *>(samples));
        if (skipping) {
            for (auto &s : samples) s /= 4;
        } else {
            m_firstSectorPlayed = true;
        }
        PCSX::g_emulator->m_cdromLogger->recordAccess(m_currentPosition.toLBA(), PCSX::CDRomLogger::AccessType::Data,
                                                      PCSX::g_emulator->m_cpu->m_regs.cycle);
        if (!m_muted) {
            PCSX::g_emulator->m_spu->setXAVolume(m_atv);
            PCSX::g_emulator->m_spu->playCDDAchannel(samples, sizeof(samples));
        }

        // The peak's L/R flag toggles on every SubQ read, i.e. every sector.
        m_peakFlag = !m_peakFlag;
        const uint32_t elapsed = PCSX::g_emulator->m_cpu->m_regs.cycle - m_playStartCycle;
        const bool settled = elapsed >= PCSX::psxRegisters::durationToCycles(750ms);
        if (m_report && haveQ && (settled || skipping)) {
            uint8_t frame = PCSX::IEC60908b::btoi(locP[7]);
            if (skipping || ((frame % 10) == 0)) {
                unsigned peak = 0;
                for (unsigned i = m_peakFlag ? 1 : 0; i < std::size(samples); i += 2) {
                    int s = samples[i];
                    unsigned a = s < 0 ? -s : s;
                    if (a > peak) peak = a;
                }
                if (peak > 0x7fff) peak = 0x7fff;
                if (m_peakFlag) peak |= 0x8000;
                QueueElement report;
                report.pushPayloadData(getStatus());
                report.pushPayloadData(locP[0]);
                report.pushPayloadData(locP[1]);
                const bool absolute = skipping ? ((frame & 1) == 0) : (((frame / 10) & 1) == 0);
                if (absolute) {
                    report.pushPayloadData(locP[5]);
                    report.pushPayloadData(locP[6]);
                    report.pushPayloadData(locP[7]);
                } else {
                    report.pushPayloadData(locP[2]);
                    report.pushPayloadData(locP[3] | 0x80);
                    report.pushPayloadData(locP[4]);
                }
                report.pushPayloadData(peak & 0xff);
                report.pushPayloadData(peak >> 8);
                maybeTriggerIRQ(Cause::DataReady, report);
            }
        }
        headPasses(m_currentPosition.toLBA());
        m_currentPosition++;
        m_pastSector = true;
        if (!skipping) scheduleRead(computeReadDelay());
    }

    // Forward and Backward, SCPH-9002 at single speed on the audio of the test disc around 70:00:
    // the head jumps, plays five sectors a sector period apart, rests about one and a half periods
    // and jumps again. GetlocP 100 ms apart moves about 2190 sectors a second forward and 2500
    // backward. The real jump is likely a count of turns of the spiral, so fewer sectors nearer
    // the centre of the disc; only this radius was measured.
    static constexpr int32_t c_skipForwardJump = 185;
    static constexpr int32_t c_skipBackwardJump = 225;
    static constexpr uint8_t c_skipSectorsPerJump = 5;
    // A Forward or Backward that comes this soon after the last one taken is acknowledged and
    // lost: SCPH-9002 drops one sent ~1.5 ms after the first acknowledge, and takes one ~7 ms on.
    static constexpr std::chrono::nanoseconds c_skipCommandBusy = 4ms;

    void skipSector() {
        if (m_skipPlayed > c_skipSectorsPerJump) {
            // Right after the command: the sector under the head, already at the skip level, then
            // the jump. The level drops within a few ms of the command on a SCPH-9002, well before
            // the jump, so the audio does not stop for a sector period here.
            playSector(true);
            if (m_status != Status::Skipping) return;
            m_skipPlayed = c_skipSectorsPerJump;
        }
        if (m_skipPlayed >= c_skipSectorsPerJump) {
            m_skipPlayed = 0;
            // One jump for every command taken before it, all at once (SCPH-9002).
            const int32_t jumps = std::max<int32_t>(m_skipCommands, 1);
            m_skipCommands = 1;
            int32_t lba = int32_t(m_currentPosition.toLBA());
            if (m_skipBackward) {
                lba -= c_skipBackwardJump * jumps;
                // Backward turns back into Play at the start of track 1 (psx-spx, not measured).
                const int32_t first = int32_t(m_iso->getTD(1).toLBA());
                if (lba <= first) {
                    m_currentPosition = PCSX::IEC60908b::MSF(uint32_t(first));
                    m_pastSector = false;
                    startPlaying();
                    scheduleRead(computeReadDelay());
                    return;
                }
            } else {
                // Past the end, the next sector stops the drive with an end cause.
                lba = std::min(lba + c_skipForwardJump * jumps, int32_t(m_iso->getTD(0).toLBA()));
            }
            m_currentPosition = PCSX::IEC60908b::MSF(uint32_t(lba));
            m_pastSector = false;
            scheduleRead(computeReadDelay());
            return;
        }
        playSector(true);
        if (m_status != Status::Skipping) return;
        m_skipPlayed++;
        auto delay = computeReadDelay();
        if (m_skipPlayed >= c_skipSectorsPerJump) delay = delay * 3 / 2;
        scheduleRead(delay);
    }

    // Commands 4 and 5. Only taken while audio plays or skips; otherwise the drive errors out,
    // also right after Play's acknowledge, before audio has started. The acknowledge carries the
    // stat from before the command, and the first jump comes a sector period later, so sending
    // the command again and again skips faster (SCPH-9002). One sent again before that jump adds
    // a jump's worth to it and puts it off to a sector period after itself: ten of them ~7.5 ms
    // apart hold the head where it is, then make one jump ten times as long.
    bool cdlForward(const QueueElement &command, bool start) { return fastSkip(command, false); }
    bool cdlBackward(const QueueElement &command, bool start) { return fastSkip(command, true); }
    bool fastSkip(const QueueElement &command, bool backward) {
        // Until Play's first sector has played, the drive refuses, with no play bit in the error's
        // stat.
        const bool audioStarted =
            (m_status == Status::Skipping) || ((m_status == Status::PlayingCDDA) && m_firstSectorPlayed);
        if (!audioStarted) {
            QueueElement error;
            error.pushPayloadData((getStatus() & ~0x80) | 1);
            error.pushPayloadData(0x80);
            maybeTriggerIRQ(Cause::Error, error);
        } else {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            const bool wasSkipping = m_status == Status::Skipping;
            const uint64_t now = PCSX::g_emulator->m_cpu->m_regs.cycle;
            const bool lost =
                wasSkipping && ((now - m_skipCommandCycle) < PCSX::psxRegisters::durationToCycles(c_skipCommandBusy));
            if (!lost) {
                const bool jumpPending =
                    wasSkipping && (m_skipPlayed > c_skipSectorsPerJump) && (m_skipBackward == backward);
                // 65535 jumps either way runs past both ends of any disc, so the cap never shows.
                m_skipCommands = jumpPending ? uint16_t(std::min(m_skipCommands + 1, 65535)) : 1;
                m_skipCommandCycle = now;
                m_status = Status::Skipping;
                m_skipBackward = backward;
                m_skipPlayed = c_skipSectorsPerJump + 1;
                // Between two jumps, the next sector comes when it was due.
                if (!wasSkipping || jumpPending || !PCSX::g_emulator->m_cpu->isScheduled(PCSX::Schedule::CDREAD)) {
                    scheduleRead(computeReadDelay());
                }
            }
        }
        maybeScheduleNextCommand();
        return false;
    }

    // Command 6.
    bool cdlReadN(const QueueElement &command, bool start) {
        bool setLocPending = m_setLocPending;
        if (takeOverSeek()) setLocPending = true;
        m_setLocPending = false;
        // A ReadN resent before the seek has started, or during a seek to the same target, leaves
        // the read in flight. SCPH-9002: Setloc, ReadN and Nop resent every ~1.6 ms still reach
        // INT1, in about the time a single ReadN takes.
        // A read sent while sectors are already flowing, with no new Setloc since, keeps reading
        // from where the head is: the old Setloc target was consumed by the read in progress.
        bool reading = (m_readingType == ReadingType::Normal) || (m_readingType == ReadingType::Streaming);
        bool flowing = !setLocPending && (m_readingState == ReadingState::None) && (m_status == Status::ReadingData);
        if (reading &&
            ((m_readingState == ReadingState::Seeking) ||
             ((m_readingState == ReadingState::Reading) && (m_seekPosition.toLBA() == m_currentPosition.toLBA())) ||
             flowing)) {
            m_readingType = ReadingType::Normal;
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            maybeScheduleNextCommand();
            return false;
        }
        // With no new Setloc, a read after Pause resumes one sector before the last one the head went over (see
        // cdlPause), but never before the sector the previous read started from (SCPH-7001 and SCPH-9002).
        if (!setLocPending && m_sectorReadSinceSeek) {
            auto resume = m_currentPosition;
            --resume;
            --resume;
            if (resume >= m_seekPosition) m_seekPosition = resume;
        }
        resetXA();
        abandonStall();
        m_invalidLocL = true;
        m_strictReadStartCycle = PCSX::g_emulator->m_cpu->m_regs.cycle;
        // In the middle of a read, the acknowledge still has the read bit, and so does GetStat until the seek
        // starts, with no more sectors. Otherwise both are 02 until then.
        const bool wasReading = (m_status == Status::ReadingData) && (m_readingState == ReadingState::None);
        if (!wasReading) m_status = Status::Idle;
        m_readingType = ReadingType::Normal;
        QueueElement response;
        response.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::Acknowledge, response);
        auto seekStart = wasReading ? c_seekStartReading : c_seekStart;
        if (isSpinning() && !m_speedChanged && reachesSector(m_seekPosition)) {
            if (isShortSeek(SeekType::DATA)) seekStart = c_seekStartReading;
            // A sector that is about to come leaves no time for that.
            seekStart = std::clamp<std::chrono::nanoseconds>(firstSectorDelay() - sectorPeriod(), 100us, seekStart);
        }
        scheduleRead(seekStart + spinUp());
        maybeScheduleNextCommand();
        m_readingState = ReadingState::Seeking;
        return false;
    }

    // SeekL, SeekP, Play, the reads, Init, SetSession and ReadTOC on a stopped drive spin the motor up
    // first. GetStat reads 00 for 1.37 to 1.47 s after the command, then 02, then the seek bit 20 ms
    // later, on a SCPH-7001 and a SCPH-9002 alike. The SCPH-9002 then takes half a second longer to find
    // its place on a CD-R than the SCPH-7001 on a pressed disc.
    std::chrono::nanoseconds spinUp() {
        const auto &regs = PCSX::g_emulator->m_cpu->m_regs;
        const uint64_t now = regs.cycle;
        if (!m_motorOn) {
            m_motorOn = true;
            m_spinUpUntil = now + PCSX::psxRegisters::durationToCycles(jitter(1430ms, 3));
        }
        if (m_spinUpUntil <= now) return 0ns;
        return regs.getFutureTime(uint32_t(m_spinUpUntil));
    }

    // The motor has reached its speed.
    bool isSpinning() const { return m_motorOn && (PCSX::g_emulator->m_cpu->m_regs.cycle >= m_spinUpUntil); }

    // Command 7. Spins the motor up from stopped; on a spinning drive it is an error.
    // SCPH-9002: completes about 2 s after the acknowledge.
    bool cdlStandby(const QueueElement &command, bool start) {
        if (start) {
            if (m_motorOn) {
                maybeEnqueueError(1, 0x20);
                maybeScheduleNextCommand();
                return false;
            }
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            if (!m_setLocPending) m_seekPosition = m_currentPosition;  // As in cdlSetSession.
            spinUp();
            schedule(2000ms);
            return true;
        } else {
            m_motorOn = true;  // Save states of older versions don't have it yet.
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Complete, response);
            maybeScheduleNextCommand();
            return false;
        }
    }

    // Command 8. Stops reading or playing and the motor. SCPH-9002: completes about
    // 400 ms after the acknowledge when spinning, under 2 ms when already stopped.
    bool cdlStop(const QueueElement &command, bool start) {
        if (start) {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            schedule(m_motorOn ? 400ms : 1700us);
            abandonStall();
            m_status = Status::Idle;
            m_readingState = ReadingState::None;
            m_readingType = ReadingType::None;
            m_motorOn = false;
            return true;
        } else {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Complete, response);
            maybeScheduleNextCommand();
            return false;
        }
    }

    // Command 18. Only single-session images are emulated. SCPH-9002 with a single-session
    // disc: session 0 errors with 10h, session 1 completes about 2.6 s after the acknowledge,
    // and session 2 acknowledges and sends nothing else for at least 8 s.
    bool cdlSetSession(const QueueElement &command, bool start) {
        if (start) {
            auto session = command.payload[0];
            if (session == 0) {
                maybeEnqueueError(1, 0x10);
                maybeScheduleNextCommand();
                return false;
            }
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            if (session != 1) {
                maybeScheduleNextCommand();
                return false;
            }
            if (!m_motorOn && !m_setLocPending)
                m_seekPosition = m_currentPosition;  // For a Play before the motor is up.
            spinUp();
            schedule(2600ms);
            return true;
        } else {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Complete, response);
            maybeScheduleNextCommand();
            return false;
        }
    }

    // Command 29. SCPH-9002 with the test disc: acknowledges, and no second response comes
    // within 8 s for track 1, track 2 or the lead-out, so only the acknowledge is emulated.
    bool cdlGetQ(const QueueElement &command, bool start) {
        QueueElement response;
        response.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 28. SCPH-9002: acknowledges with no second response, then reports mode 0x20
    // and the shell-open status bit, which stays set until a GetStat. The controller starts again: what it was
    // doing ends, Mute is off, and it looks at the disc.
    bool cdlReset(const QueueElement &command, bool start) {
        QueueElement response;
        response.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::Acknowledge, response);
        applyMode(0x20);
        m_wasLidOpened = true;
        m_unlock.reset();
        abandonStall();
        PCSX::g_emulator->m_cpu->unschedule(PCSX::Schedule::CDRCOMMANDS);
        m_commandExecuting.clear();
        m_status = Status::Idle;
        m_readingState = ReadingState::None;
        m_readingType = ReadingType::None;
        m_setLocPending = false;
        m_muted = false;
        m_motorOn = false;
        m_spinUpUntil = 0;
        m_seekPosition = m_currentPosition;
        if (!isLidOpen()) {
            if (hasDisc()) spinUp();
            m_discCheckUntil =
                PCSX::g_emulator->m_cpu->m_regs.cycle + PCSX::psxRegisters::durationToCycles(hasDisc() ? 6500ms : 4s);
        }
        maybeScheduleNextCommand();
        return false;
    }

    // Command 30. Re-reads the table of contents. SCPH-9002: completes about 760 ms
    // after the acknowledge, with the motor still on. From a stopped drive 2.1 to 4.2 s. Without
    // a disc, within a millisecond.
    bool cdlReadTOC(const QueueElement &command, bool start) {
        if (start) {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            if (hasDisc()) {
                if (!m_motorOn && !m_setLocPending) m_seekPosition = m_currentPosition;  // As in cdlSetSession.
                schedule(760ms + spinUp());
            } else {
                schedule(600us);
            }
            abandonStall();
            m_status = Status::Idle;
            m_readingState = ReadingState::None;
            m_readingType = ReadingType::None;
            m_invalidLocL = true;
            return true;
        } else {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Complete, response);
            maybeScheduleNextCommand();
            return false;
        }
    }

    // Command 9.
    bool cdlPause(const QueueElement &command, bool start) {
        // Stuck on an unreadable sector, the drive refuses it: 43h 80h (SCPH-9002).
        if (start && m_strictStalled) {
            maybeEnqueueError(1, 0x80);
            maybeScheduleNextCommand();
            return false;
        }
        if (start) {
            if (m_status == Status::Idle) {
                schedule(200us);
            } else {
                // Pause completes a turn of the disc less 1 1/2 sectors after the last sector, or less 4 when it was
                // the only one since the read began. From about 2/5 of a period after a sector, the next one counts as
                // the last: Pause takes that much longer, and a read with no new Setloc resumes one sector later.
                // SCPH-7001 and SCPH-9002, at both speeds.
                const std::chrono::nanoseconds period = sectorPeriod();
                std::chrono::nanoseconds sinceLast = 0ns;
                const auto &regs = PCSX::g_emulator->m_cpu->m_regs;
                const unsigned read = static_cast<unsigned>(PCSX::Schedule::CDREAD);
                if ((m_status == Status::ReadingData) && (m_readingState == ReadingState::None) &&
                    (regs.scheduleMask & (1 << read))) {
                    const uint64_t next = regs.scheduleTargets[read];
                    const std::chrono::nanoseconds left =
                        next > regs.cycle ? regs.getFutureTime(uint32_t(next)) : std::chrono::nanoseconds(0ns);
                    sinceLast = period - left;
                    if (sinceLast > period * 5 / 12) {
                        sinceLast = -left;
                        m_currentPosition++;
                    }
                }
                int32_t delivered = int32_t(m_currentPosition.toLBA()) - int32_t(m_seekPosition.toLBA());
                const double sectors = sectorsPerTurn(m_currentPosition.toLBA()) - (delivered == 1 ? 4.0 : 1.5);
                schedule(jitter(std::chrono::nanoseconds(int64_t(period.count() * sectors)), 3) - sinceLast);
            }
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            m_status = Status::Idle;
            m_readingState = ReadingState::None;
            return true;
        } else {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Complete, response);
            maybeScheduleNextCommand();
            return false;
        }
    }

    // Init spins the drive up if stopped, drops back to single speed and returns the head to
    // the start of the disc; INT2 waits for all of it. SCPH-7001 (pressed disc), INT2 after the
    // write: idle at the start 7-23 ms, after a short 1x read 54-68 ms, after a 1x read at
    // 10:02:00 456-583 ms, at double speed 355-551 ms, stopped 1.5-1.8 s. SCPH-9002 with a CD-R
    // is slower.
    // Without a disc the motor stays off and INT2 comes within a millisecond (SCPH-1000, 1001, 5501).
    std::chrono::nanoseconds initDelay() {
        const auto check = discCheckLeft();
        if (!hasDisc()) return std::max<std::chrono::nanoseconds>(600us, check);
        int32_t distance = int32_t(m_currentPosition.toLBA()) - 150;
        if (distance < 0) distance = -distance;
        std::chrono::nanoseconds delay = distance == 0 ? jitter(15ms, 50)
                                                       : jitter(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                    60ms + 1900us * std::sqrt(double(distance))),
                                                                15);
        if (m_speed == Speed::Double) delay += jitter(470ms, 15);
        return std::max(delay + spinUp(), check);
    }

    // Command 10.
    bool cdlInit(const QueueElement &command, bool start) {
        if (start) {
            QueueElement response;
            auto delay = initDelay();
            m_speedChanged = false;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            schedule(delay);
            abandonStall();
            // TODO: figure out exactly the various states of the CD-Rom controller
            // that are being reset, and their value.
            m_currentPosition.reset();
            m_currentPosition.s = 2;
            m_seekPosition.reset();
            m_seekPosition.s = 2;
            m_invalidLocL = false;
            m_sectorReadSinceSeek = false;
            m_pastSector = false;
            m_speed = Speed::Simple;
            m_status = Status::Idle;
            m_readingState = ReadingState::None;
            m_readingType = ReadingType::None;
            m_setLocPending = false;
            // SCPH-1000, 7001 and 9002: GetParam gives this mode after an Init. SCPH-9002: a read then gives
            // 2340 bytes a sector, and the filter stays (nugget tests/cdrom/commands cdlinitmode.c).
            applyMode(0x20);
            memset(m_lastLocP, 0, sizeof(m_lastLocP));
            // Probably need to cancel other scheduled tasks here.
            return true;
        } else {
            headPasses(m_currentPosition.toLBA());
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Complete, response);
            maybeScheduleNextCommand();
            return false;
        }
    }

    // Command 11
    bool cdlMute(const QueueElement &command, bool start) {
        m_muted = true;
        QueueElement response;
        response.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 12
    bool cdlDemute(const QueueElement &command, bool start) {
        m_muted = false;
        QueueElement response;
        response.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 13
    bool cdlSetFilter(const QueueElement &command, bool start) {
        m_filterFile = command.payload[0];
        m_filterChannel = command.payload[1];
        QueueElement response;
        response.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 14
    bool cdlSetMode(const QueueElement &command, bool start) {
        applyMode(command.payload[0]);
        QueueElement response;
        response.pushPayloadData(getStatus());
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    void applyMode(uint8_t mode) {
        // TODO: add the rest of the mode bits.
        if (mode & 0x80) {
            if (m_speed == Speed::Simple) {
                m_speed = Speed::Double;
                m_speedChanged = true;
            }
        } else {
            if (m_speed == Speed::Double) {
                m_speed = Speed::Simple;
                m_speedChanged = true;
            }
        }
        // Bit 4 overrides bit 5 (SCPH-9002).
        if (mode & 0x10) {
            m_readSpan = ReadSpan::S2328;
        } else {
            m_readSpan = (mode & 0x20) ? ReadSpan::S2340 : ReadSpan::S2048;
        }
        m_subheaderFilter = (mode & 0x08) != 0;
        bool realtime = (mode & 0x40) != 0;
        if (realtime && !m_realtime) resetXA();
        m_realtime = realtime;
        m_report = (mode & 0x04) != 0;
        m_autoPause = (mode & 0x02) != 0;
        m_mode = mode;
    }

    // Command 15.
    bool cdlGetParam(const QueueElement &command, bool start) {
        QueueElement response;
        response.pushPayloadData(getStatus());
        response.pushPayloadData(m_mode);
        response.pushPayloadData(0);
        response.pushPayloadData(m_filterFile);
        response.pushPayloadData(m_filterChannel);
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 16. After a Pause or a Stop it still has the header of a sector near the last one (SCPH-7001 and
    // SCPH-9002), which Star Ixiom and Ballerburg wait for.
    bool cdlGetLocL(const QueueElement &command, bool start) {
        if (m_invalidLocL) {
            maybeEnqueueError(1, 0x80);
        } else {
            QueueElement response;
            response.pushPayloadData(std::string_view((char *)m_lastLocL, sizeof(m_lastLocL)));
            maybeTriggerIRQ(Cause::Acknowledge, response);
        }
        maybeScheduleNextCommand();
        return false;
    }

    // Command 17.
    bool cdlGetLocP(const QueueElement &command, bool start) {
        m_iso->getLocP(m_currentPosition, m_lastLocP);
        QueueElement response;
        response.pushPayloadData(std::string_view((char *)m_lastLocP, sizeof(m_lastLocP)));
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 19.
    bool cdlGetTN(const QueueElement &command, bool start) {
        QueueElement response;
        response.pushPayloadData(getStatus());
        response.pushPayloadData(1);
        response.pushPayloadData(PCSX::IEC60908b::itob(m_iso->getTN()));
        maybeTriggerIRQ(Cause::Acknowledge, response);
        maybeScheduleNextCommand();
        return false;
    }

    // Command 20.
    bool cdlGetTD(const QueueElement &command, bool start) {
        auto track = PCSX::IEC60908b::btoi(command.payload[0]);
        if (!isValidBCD(command.payload[0]) || (track > m_iso->getTN())) {
            maybeEnqueueError(1, 0x10);
        } else {
            auto td = m_iso->getTD(track);
            QueueElement response;
            response.pushPayloadData(getStatus());
            response.pushPayloadData(PCSX::IEC60908b::itob(td.m));
            response.pushPayloadData(PCSX::IEC60908b::itob(td.s));
            maybeTriggerIRQ(Cause::Acknowledge, response);
        }
        maybeScheduleNextCommand();
        return false;
    }

    // What SeekL and SeekP have in common: everything up to the end of the seek. Returns whether it isn't
    // there yet.
    bool stillSeeking(bool start, SeekType type) {
        m_readingState = ReadingState::None;
        if (start) {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            // No more sectors from a read in progress (SCPH-7001 and SCPH-9002).
            // And a seek in progress doesn't count for this one.
            if ((m_status == Status::ReadingData) || (m_status == Status::Seeking)) m_status = Status::Idle;
            m_invalidLocL = true;
            schedule((isShortSeek(type) ? c_shortSeekStart : c_longSeekStart) + spinUp());
            abandonStall();
            return true;
        }
        if (m_status == Status::Seeking) return false;
        const uint32_t target = m_seekPosition.toLBA();
        const uint32_t before = type == SeekType::DATA ? c_sectorsBeforeSeekL : c_sectorsBeforeSeekP;
        std::chrono::nanoseconds seekDelay;
        std::chrono::nanoseconds headDelay;
        if (isShortSeek(type)) {
            const auto sent = PCSX::psxRegisters::durationToCycles(c_shortSeekStart);
            headDelay = shortSeekDelay(type, sent) - c_shortSeekStart;
            const auto earliest = type == SeekType::DATA ? c_seekLEarliest - c_shortSeekStart : 1ms;
            seekDelay = jitter(std::max<std::chrono::nanoseconds>(headDelay, earliest), 200us);
        } else {
            seekDelay = computeSeekDelay(m_currentPosition, m_seekPosition, type);
            headDelay = seekDelay;
        }
        if (m_speedChanged) {
            m_speedChanged = false;
            seekDelay += 650ms;
            headDelay += 650ms;
        }
        m_status = Status::Seeking;
        // From here on a Setloc is for what comes after this seek.
        m_setLocPending = false;
        m_currentPosition = m_seekPosition;
        m_sectorReadSinceSeek = false;
        m_pastSector = false;
        headPasses(std::max(target, before) - before, headDelay);
        schedule(seekDelay);
        return true;
    }

    // The head is where SeekL or SeekP sent it.
    void endSeek() {
        m_status = Status::Idle;
        // The position is set already, except in save states of older versions.
        if (!m_setLocPending) m_currentPosition = m_seekPosition;
        m_sectorReadSinceSeek = false;
        m_pastSector = false;
    }

    // After a SeekL, the drive goes on decoding sectors there, so GetlocL works. It doesn't after a SeekP.
    void readHeader() {
        const unsigned track = m_iso->getTrack(m_currentPosition);
        if ((track == 0) || (m_iso->getTrackType(track) == PCSX::CDRIso::TrackType::CDDA)) return;
        if (!m_iso->readTrack(m_currentPosition)) return;
        memcpy(m_lastLocL, m_iso->getBuffer(), sizeof(m_lastLocL));
        m_invalidLocL = false;
    }

    // Command 21.
    bool cdlSeekL(const QueueElement &command, bool start) {
        if (stillSeeking(start, SeekType::DATA)) return true;
        endSeek();
        unsigned track = m_iso->getTrack(m_currentPosition);
        const bool audio = m_iso->getTrackType(track) == PCSX::CDRIso::TrackType::CDDA;
        if (audio && !readsAudio()) {
            maybeEnqueueError(4, 4);
        } else if (track == 0) {
            maybeEnqueueError(4, 0x10);
        } else {
            readHeader();
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Complete, response);
        }
        maybeScheduleNextCommand();
        return false;
    }

    // Command 22.
    bool cdlSeekP(const QueueElement &command, bool start) {
        if (stillSeeking(start, SeekType::CDDA)) return true;
        endSeek();
        const MSF target = m_currentPosition;
        m_currentPosition = target - MSF{target.toLBA() / 32768};
        if (m_iso->getTrack(target) == 0) {
            maybeEnqueueError(4, 0x10);
        } else {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Complete, response);
        }
        maybeScheduleNextCommand();
        return false;
    }

    // Command 25.
    static bool isPAL() {
        return PCSX::g_emulator->settings.get<PCSX::Emulator::SettingVideo>() == PCSX::Emulator::PSX_TYPE_PAL;
    }
    bool cdlTest(const QueueElement &command, bool start) {
        // Controller date and version, from the SCPH-9002 the rest of this file is measured on
        // (1 Feb 1999, vC3).
        static constexpr uint8_t c_test20[] = {0x99, 0x02, 0x01, 0xc3};
        if (command.isPayloadEmpty()) {
            maybeEnqueueError(1, 0x20);
            maybeScheduleNextCommand();
            return false;
        }

        switch (command.payload[0]) {
            case 0x04: {
                // Restart the SCEx counters; answers INT3(stat) with no second response.
                m_scexCountersReset = true;
                QueueElement response;
                response.pushPayloadData(getStatus());
                maybeTriggerIRQ(Cause::Acknowledge, response);
                break;
            }
            case 0x05: {
                // SCEx counters (total, success). A stock SCPH-7001 answers 01 01 with a disc and
                // drives with no readable disc 00 00. GetID reports every disc as licensed, so
                // this does too. After Test 04h a stock SCPH-7001 keeps the success count at 0 and
                // the total grows with dwell time (01 after 100 ms, 03 after 1.5 s); the total is
                // not modelled, so answer the shortest-dwell value. Copy-protection checks such as
                // Yu-Gi-Oh! Forbidden Memories' read a nonzero success count here as a modchip.
                // A modchip sends the license string all the time, so with one the success count
                // comes back: an SCPH-9002 with a chip counted 1 to 3 during play.
                const bool modchip = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>()
                                         .get<PCSX::Emulator::DebugSettings::Modchip>();
                const uint8_t count = isLidOpen() || !m_iso || m_iso->failed() ? 0 : 1;
                QueueElement response;
                response.pushPayloadData(count);
                response.pushPayloadData(m_scexCountersReset && !modchip ? 0 : count);
                maybeTriggerIRQ(Cause::Acknowledge, response);
                break;
            }
            case 0x20:
                if (command.payloadSize == 1) {
                    QueueElement response;
                    response.pushPayloadData(std::string_view((const char *)c_test20, sizeof(c_test20)));
                    maybeTriggerIRQ(Cause::Acknowledge, response);
                } else {
                    maybeEnqueueError(1, 0x20);
                }
                break;
            case 0x22: {
                // Region string, plain text with no status byte. A SCPH-9002 answers "for Europe";
                // follow the emulated video standard for the rest.
                QueueElement response;
                response.pushPayloadData(isPAL() ? std::string_view("for Europe") : std::string_view("for U/C"));
                maybeTriggerIRQ(Cause::Acknowledge, response);
                break;
            }
            case 0x21: {
                // Switches: bit 0 is the sled at its inner limit (POS0), bit 1 the lid open. A
                // SCPH-9002 spinning a disc answers 00h, a SCPH-1001 with the lid open 02h, and
                // idle drives 01h. The sled is parked at POS0 whenever the motor is stopped (set
                // within about 200ms of Stop completing on a SCPH-9002, reported here at once),
                // and away from it while the disc spins, plays, seeks or is paused. A SCPH-1001
                // with the lid open answered 02h, so bit 0 stays clear then.
                QueueElement response;
                const bool lidOpen = isLidOpen();
                const bool parked = !lidOpen && !m_motorOn && !discActive();
                response.pushPayloadData((lidOpen ? 0x02 : 0x00) | (parked ? 0x01 : 0x00));
                maybeTriggerIRQ(Cause::Acknowledge, response);
                break;
            }
            case 0x23:
            case 0x24:
            case 0x25: {
                // Servo amplifier, signal processor and decoder chip names; all "CXD2940Q" on a
                // SCPH-9002.
                QueueElement response;
                response.pushPayloadData(std::string_view("CXD2940Q"));
                maybeTriggerIRQ(Cause::Acknowledge, response);
                break;
            }
            default:
                maybeEnqueueError(1, 0x10);
                break;
        }
        maybeScheduleNextCommand();
        return false;
    }

    bool isMusicDisc() {
        for (unsigned track = 1; track <= m_iso->getTN(); track++) {
            if (m_iso->getTrackType(track) != PCSX::CDRIso::TrackType::CDDA) return false;
        }
        return true;
    }

    // Command 26.
    bool cdlID(const QueueElement &command, bool start) {
        if (start) {
            QueueElement response;
            response.pushPayloadData(getStatus());
            maybeTriggerIRQ(Cause::Acknowledge, response);
            // SCPH-7001 / SCPH-9002: INT2 0.58-0.59 ms after INT3.
            schedule(jitter(590us, 10us));
            return true;
        } else {
            // Every data disc is reported as licensed. An empty drive and a disc with only audio
            // tracks end in an error: the status with bit 3 set, then 40 (SCPH-5501 and SCPH-9002)
            // or 90 (a stock SCPH-5501).
            const bool noDisc = !m_iso || m_iso->failed();
            if (noDisc || isMusicDisc()) {
                QueueElement error;
                error.pushPayloadData(getStatus() | 0x08);
                error.pushPayloadData(noDisc ? 0x40 : 0x90);
                for (unsigned i = 0; i < 6; i++) error.pushPayloadData(0x00);
                maybeTriggerIRQ(Cause::Error, error);
                maybeScheduleNextCommand();
                return false;
            }
            QueueElement response;
            response.pushPayloadData(getStatus());
            response.pushPayloadData(0x00);
            response.pushPayloadData(0x20);
            response.pushPayloadData(0x00);
            response.pushPayloadData("PCSX"sv);
            maybeTriggerIRQ(Cause::Complete, response);
            maybeScheduleNextCommand();
            return false;
        }
    }

    // Command 27.
    bool cdlReadS(const QueueElement &command, bool start) {
        bool ret = cdlReadN(command, start);
        m_readingType = ReadingType::Streaming;
        return ret;
    }

    typedef bool (CDRomImpl::*CommandType)(const QueueElement &, bool);

    const CommandType c_commandsHandlers[31]{
#if 0
        &CDRomImpl::cdlSync, &CDRomImpl::cdlNop, &CDRomImpl::cdlSetLoc, &CDRomImpl::cdlPlay, // 0
        &CDRomImpl::cdlForward, &CDRomImpl::cdlBackward, &CDRomImpl::cdlReadN, &CDRomImpl::cdlStandby, // 4
        &CDRomImpl::cdlStop, &CDRomImpl::cdlPause, &CDRomImpl::cdlInit, &CDRomImpl::cdlMute, // 8
        &CDRomImpl::cdlDemute, &CDRomImpl::cdlSetFilter, &CDRomImpl::cdlSetMode, &CDRomImpl::cdlGetParam, // 12
        &CDRomImpl::cdlGetLocL, &CDRomImpl::cdlGetLocP, &CDRomImpl::cdlReadT, &CDRomImpl::cdlGetTN, // 16
        &CDRomImpl::cdlGetTD, &CDRomImpl::cdlSeekL, &CDRomImpl::cdlSeekP, &CDRomImpl::cdlSetClock,  // 20
        &CDRomImpl::cdlGetClock, &CDRomImpl::cdlTest, &CDRomImpl::cdlID, &CDRomImpl::cdlReadS, // 24
        &CDRomImpl::cdlReset, &CDRomImpl::cdlGetQ, &CDRomImpl::cdlReadTOC,                    // 28
#else
        &CDRomImpl::cdlSync,
        &CDRomImpl::cdlNop,
        &CDRomImpl::cdlSetLoc,
        &CDRomImpl::cdlPlay,  // 0
        &CDRomImpl::cdlForward,
        &CDRomImpl::cdlBackward,
        &CDRomImpl::cdlReadN,
        &CDRomImpl::cdlStandby,  // 4
        &CDRomImpl::cdlStop,
        &CDRomImpl::cdlPause,
        &CDRomImpl::cdlInit,
        &CDRomImpl::cdlMute,  // 8
        &CDRomImpl::cdlDemute,
        &CDRomImpl::cdlSetFilter,
        &CDRomImpl::cdlSetMode,
        &CDRomImpl::cdlGetParam,  // 12
        &CDRomImpl::cdlGetLocL,
        &CDRomImpl::cdlGetLocP,
        &CDRomImpl::cdlSetSession,
        &CDRomImpl::cdlGetTN,  // 16
        &CDRomImpl::cdlGetTD,
        &CDRomImpl::cdlSeekL,
        &CDRomImpl::cdlSeekP,
        nullptr,  // 20
        nullptr,
        &CDRomImpl::cdlTest,
        &CDRomImpl::cdlID,
        &CDRomImpl::cdlReadS,  // 24
        &CDRomImpl::cdlReset,
        &CDRomImpl::cdlGetQ,
        &CDRomImpl::cdlReadTOC,  // 28
#endif
    };

    static constexpr int c_commandsArgumentsCount[31] = {
        0, 0,  3, -1,  // 0
        0, 0,  0, 0,   // 4
        0, 0,  0, 0,   // 8
        0, 2,  1, 0,   // 12
        0, 0,  1, 0,   // 16
        1, 0,  0, 0,   // 20
        0, -1, 0, 0,   // 24
        0, 2,  0,      // 28
    };

    void logCDROM(const QueueElement &command) {
        auto &regs = PCSX::g_emulator->m_cpu->m_regs;

        switch (command.value) {
            case CdlTest:
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] Command: CdlTest %02x\n", regs.pc,
                                    regs.cycle, command.payload[0]);
                break;
            case CdlSetLoc:
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] Command: CdlSetloc %02x:%02x:%02x\n",
                                    regs.pc, regs.cycle, command.payload[0], command.payload[1], command.payload[2]);
                break;
            case CdlPlay:
                if (command.payloadSize == 0) {
                    PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] Command: CdlPlay\n", regs.pc,
                                        regs.cycle);
                } else {
                    PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] Command: CdlPlay %i\n", regs.pc,
                                        regs.cycle, command.payload[0]);
                }
                break;
            case CdlSetFilter:
                PCSX::g_system->log(PCSX::LogClass::CDROM,
                                    "CD-Rom: %08x.%08x] Command: CdlSetfilter file: %i, channel: %i\n", regs.pc,
                                    regs.cycle, command.payload[0], command.payload[1]);
                break;
            case CdlSetMode: {
                auto mode = command.payload[0];
                std::string modeDecode = mode & 1 ? "CDDA" : "DATA";
                if (mode & 2) modeDecode += " Autopause";
                if (mode & 4) modeDecode += " Report";
                if (mode & 8) modeDecode += " SubheaderFilter";
                switch ((mode & 0x30) >> 4) {
                    case 0:
                        modeDecode += " 2048bytes";
                        break;
                    case 1:
                        modeDecode += " 2328bytes";
                        break;
                    case 2:
                        modeDecode += " 2340bytes";
                        break;
                    case 3:
                        modeDecode += " *wrong read mode*";
                        break;
                }
                if (mode & 0x40) modeDecode += " RealTimePlay";
                modeDecode += mode & 0x80 ? " @2x" : " @1x";
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] Command: CdlSetmode %02x (%s)\n",
                                    regs.pc, regs.cycle, command.payload[0], modeDecode);
            } break;
            case CdlGetTN:
                PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] Command: CdlGetTN (returns %i)\n",
                                    regs.pc, regs.cycle, m_iso->getTN());
                break;
            case CdlGetTD: {
                auto ret = m_iso->getTD(command.payload[0]);
                PCSX::g_system->log(PCSX::LogClass::CDROM,
                                    "CD-Rom: %08x.%08x] Command: CdlGetTD %i (returns %02i:%02i:%02i)\n", regs.pc,
                                    regs.cycle, command.payload[0], ret.m, ret.s, ret.f);
            } break;
            default:
                if (command.value >= c_cdCmdEnumCount) {
                    PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] Command: CdlUnknown(0x%02X)\n",
                                        regs.pc, regs.cycle, command.value);
                } else {
                    PCSX::g_system->log(PCSX::LogClass::CDROM, "CD-Rom: %08x.%08x] Command: %s\n", regs.pc, regs.cycle,
                                        commandName(command.value));
                }
                break;
        }
    }
};

}  // namespace

PCSX::CDRom *PCSX::CDRom::factory() { return new CDRomImpl; }

void PCSX::CDRom::parseIso() {
    m_cdromId.clear();
    m_cdromLabel.clear();
    if (m_iso) g_emulator->m_cdromLogger->setDiscSectors(m_iso->getTD(0).toLBA());
    ISO9660Reader reader(m_iso);
    if (reader.failed()) return;
    IO<File> systemcnf(reader.open("SYSTEM.CNF;1"));
    std::string exename;
    m_cdromLabel = StringsHelpers::trim(reader.getLabel());

    if (!systemcnf->failed()) {
        while (!systemcnf->eof()) {
            const auto before = systemcnf->rTell();
            std::string lineStorage = systemcnf->gets();
            // It can't be read: the image is damaged, or too short.
            if (systemcnf->rTell() == before) break;
            auto line = StringsHelpers::trim(lineStorage);
            if (!StringsHelpers::startsWith(line, "BOOT")) continue;
            auto pathLoc = line.find("cdrom:");
            if (pathLoc == std::string::npos) break;
            auto paths = StringsHelpers::split(line.substr(pathLoc + 6), "/\\");
            if (paths.empty()) break;

            for (auto &path : paths) {
                exename += path;
                exename += '/';
            }
            exename.resize(exename.size() - 1);

            auto filename = paths[paths.size() - 1];
            // pattern is XXXX_YYY.ZZ;1
            if ((filename.size() == 13) && (filename[4] == '_') && (filename[8] == '.') && (filename[11] == ';') &&
                (filename[12] == '1')) {
                m_cdromId = filename.substr(0, 4);
                m_cdromId += filename.substr(5, 3);
                m_cdromId += filename.substr(9, 2);
            }

            break;
        }
    } else {
        IO<File> psxexe(reader.open("PSX.EXE;1"));
        if (!psxexe->failed()) {
            m_cdromId = "SLUS99999";
            exename = "PSX.EXE;1";
        }
    }

    g_system->printf(_("CD-ROM Label: %.32s\n"), m_cdromLabel);
    g_system->printf(_("CD-ROM ID: %.9s\n"), m_cdromId);
    g_system->printf(_("CD-ROM EXE Name: %.255s\n"), exename);
    if (m_iso && !m_iso->hasSBI() && CDRIso::isLibCryptDisc(m_cdromId)) {
        g_system->printf(
            _("%.9s is LibCrypt protected and no SBI file was loaded. Put its redump.org .sbi file next to the "
              "image, with the same base name, or the game will fail its protection check.\n"),
            m_cdromId);
    }
}

bool PCSX::CDRom::isLidOpen() {
    if (m_lidCloseScheduled) {
        const uint32_t cycle = g_emulator->m_cpu->m_regs.cycle;
        if (((int32_t)(m_lidCloseAtCycles - cycle)) <= 0) {
            m_lidCloseScheduled = false;
            m_lidOpen = false;
            lidClosed();
        }
    }
    return m_lidOpen;
}
