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

#include "core/sstate.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <optional>

#include "core/alloc-tracker.h"
#include "core/callstacks.h"
#include "core/cdrom.h"
#include "core/gpu.h"
#include "core/mdec.h"
#include "core/pad.h"
#include "core/psxcounters.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sio.h"
#include "core/sio1.h"
#include "pocketstation/pocketstation.h"
#include "spu/interface.h"
#include "support/zfile.h"

namespace {

void serializePad(PCSX::SaveStates::PadTransfer& dst, PCSX::Pads::Port port, unsigned slot = 0) {
    using namespace PCSX::SaveStates;
    PCSX::Pads::TransferState pad;
    PCSX::g_emulator->m_pads->getTransferState(port, slot, pad);
    dst.get<PadPresent>().value = true;
    dst.get<PadCmd>().value = pad.cmd;
    dst.get<PadConfigMode>().value = pad.configMode;
    dst.get<PadAnalogMode>().value = pad.analogMode;
    dst.get<PadBufferLen>().value = pad.bufferLen;
    dst.get<PadCurrentByte>().value = pad.currentByte;
    dst.get<PadBuffer>().copyFrom(pad.buf);
    dst.get<PadMotorMapping>().copyFrom(pad.motorMapping);
    dst.get<PadConfigCommandsUsed>().value = pad.configCommandsUsed;
    dst.get<PadOldMethodLatch>().value = pad.oldMethodLatch;
    dst.get<PadAnalogButtonUsed>().value = pad.analogButtonUsed;
    dst.get<PadSample>().copyFrom(pad.sample);
}

// A state from before the pads were serialised has no pad message at all, and the pads then keep
// whatever they had, as they always did.
void deserializePad(const PCSX::SaveStates::PadTransfer& src, PCSX::Pads::Port port, unsigned slot = 0) {
    using namespace PCSX::SaveStates;
    if (!src.get<PadPresent>().value) return;
    PCSX::Pads::TransferState pad;
    pad.cmd = src.get<PadCmd>().value;
    pad.configMode = src.get<PadConfigMode>().value;
    pad.analogMode = src.get<PadAnalogMode>().value;
    pad.bufferLen = src.get<PadBufferLen>().value;
    pad.currentByte = src.get<PadCurrentByte>().value;
    src.get<PadBuffer>().copyTo(pad.buf);
    src.get<PadMotorMapping>().copyTo(pad.motorMapping);
    pad.configCommandsUsed = src.get<PadConfigCommandsUsed>().value;
    pad.oldMethodLatch = src.get<PadOldMethodLatch>().value;
    pad.analogButtonUsed = src.get<PadAnalogButtonUsed>().value;
    pad.hasSample = src.get<PadSample>().hasData();
    if (pad.hasSample) src.get<PadSample>().copyTo(pad.sample);
    PCSX::g_emulator->m_pads->setTransferState(port, slot, pad);
}

constexpr PCSX::Pads::Port c_padPorts[] = {PCSX::Pads::Port::Port1, PCSX::Pads::Port::Port2};
constexpr unsigned c_tapPads = 3;

void serializeTaps(PCSX::SaveStates::SIO& sio) {
    using namespace PCSX::SaveStates;
    auto& pads = PCSX::g_emulator->m_pads;
    auto& taps = sio.get<SIOTaps>().value;
    auto& tapPads = sio.get<SIOTapPads>().value;
    taps.resize(std::size(c_padPorts));
    tapPads.resize(std::size(c_padPorts) * c_tapPads);
    for (unsigned port = 0; port < std::size(c_padPorts); port++) {
        const auto tap = pads->getTapState(c_padPorts[port]);
        auto& dst = taps[port];
        dst.get<TapRequest>().value = tap.request;
        dst.get<TapStale>().value = tap.stale;
        dst.get<TapPresent>().value = tap.present;
        dst.get<TapLongRead>().value = tap.longRead;
        dst.get<TapGarbage>().value = tap.garbage;
        dst.get<TapSlot>().value = tap.slot;
        dst.get<TapByte>().value = tap.byte;
        dst.get<TapCommand>().value = tap.command;
        uint8_t connected = 0;
        for (unsigned slot = 0; slot < 4; slot++) connected |= tap.connected[slot] << slot;
        dst.get<TapConnected>().value = connected;
        dst.get<TapSlotAnswering>().value = tap.slotAnswering;
        for (unsigned slot = 0; slot < c_tapPads; slot++) {
            serializePad(tapPads[port * c_tapPads + slot], c_padPorts[port], slot + 1);
        }
    }
}

// Older states have neither, and the taps then keep what they had.
void deserializeTaps(const PCSX::SaveStates::SIO& sio) {
    using namespace PCSX::SaveStates;
    const auto& taps = sio.get<SIOTaps>().value;
    const auto& tapPads = sio.get<SIOTapPads>().value;
    for (unsigned port = 0; port < std::min(std::size(c_padPorts), taps.size()); port++) {
        const auto& src = taps[port];
        PCSX::Pads::TapState tap;
        tap.request = src.get<TapRequest>().value;
        tap.stale = src.get<TapStale>().value;
        tap.present = src.get<TapPresent>().value;
        tap.longRead = src.get<TapLongRead>().value;
        tap.garbage = src.get<TapGarbage>().value;
        tap.slot = src.get<TapSlot>().value;
        tap.byte = src.get<TapByte>().value;
        tap.command = src.get<TapCommand>().value;
        for (unsigned slot = 0; slot < 4; slot++) tap.connected[slot] = (src.get<TapConnected>().value >> slot) & 1;
        tap.slotAnswering = src.get<TapSlotAnswering>().value;
        PCSX::g_emulator->m_pads->setTapState(c_padPorts[port], tap);
    }
    for (unsigned i = 0; i < std::min(std::size(c_padPorts) * c_tapPads, tapPads.size()); i++) {
        deserializePad(tapPads[i], c_padPorts[i / c_tapPads], i % c_tapPads + 1);
    }
}

void serializePads(PCSX::SaveStates::SaveState& state) {
    using namespace PCSX::SaveStates;
    auto& sio = state.get<SIOField>();
    serializePad(sio.get<SIOPad1>(), PCSX::Pads::Port::Port1);
    serializePad(sio.get<SIOPad2>(), PCSX::Pads::Port::Port2);
    serializeTaps(sio);
    uint8_t fifo[PCSX::SIO::c_rxFifoSize] = {};
    sio.get<SIORxFifoCount>().value = PCSX::g_emulator->m_sio->getRxFifo(fifo);
    sio.get<SIORxFifo>().copyFrom(fifo);
    uint8_t replies[PCSX::SIO::c_allCardCount];
    PCSX::g_emulator->m_sio->getCardReplies(replies);
    sio.get<SIOMCDReplies>().copyFrom(replies);
}

void deserializePads(const PCSX::SaveStates::SaveState& state) {
    using namespace PCSX::SaveStates;
    const auto& sio = state.get<SIOField>();
    deserializePad(sio.get<SIOPad1>(), PCSX::Pads::Port::Port1);
    deserializePad(sio.get<SIOPad2>(), PCSX::Pads::Port::Port2);
    deserializeTaps(sio);
    uint8_t fifo[PCSX::SIO::c_rxFifoSize] = {};
    sio.get<SIORxFifo>().copyTo(fifo);
    PCSX::g_emulator->m_sio->setRxFifo(fifo, sio.get<SIORxFifoCount>().value);
    uint8_t replies[PCSX::SIO::c_allCardCount];
    memset(replies, 0xff, sizeof(replies));
    if (sio.get<SIOMCDReplies>().hasData()) sio.get<SIOMCDReplies>().copyTo(replies);
    PCSX::g_emulator->m_sio->setCardReplies(replies);
}

}  // namespace

PCSX::SaveStates::SaveState PCSX::SaveStates::constructSaveState() { return Access::constructSaveState(); }

namespace {

// Runs before commit() overwrites the BIOS: only the names are taken here. The state's ROM still wins;
// the user only hears of it, from announceBiosMismatch() once the load is complete, so a listener that
// loads another state isn't undone by the rest of this one.
std::optional<PCSX::Events::ExecutionFlow::SaveStateBiosMismatch> checkBiosMismatch(
    const PCSX::SaveStates::SaveState& state) {
    using namespace PCSX;
    const uint8_t* incoming = state.get<SaveStates::MemoryField>().get<SaveStates::ROM>().pending().value;
    const uint8_t* current = g_emulator->m_mem->m_bios;
    if (!incoming || (memcmp(incoming, current, 0x00080000) == 0)) return std::nullopt;
    return Events::ExecutionFlow::SaveStateBiosMismatch{Memory::describeBios(incoming), Memory::describeBios(current)};
}

void announceBiosMismatch(const std::optional<PCSX::Events::ExecutionFlow::SaveStateBiosMismatch>& mismatch) {
    using namespace PCSX;
    if (!mismatch) return;
    g_system->printf(_("The save state carries a different BIOS: %s replaces %s.\n"), mismatch->stateBios,
                     mismatch->currentBios);
    g_system->m_eventBus->signal(*mismatch);
}

}  // namespace

// A damaged state must not push these out of the buffers they index.
void PCSX::SaveStates::Access::boundIndices() {
    auto& cdrom = *g_emulator->m_cdrom;
    cdrom.m_dataFIFOPending = std::min<uint32_t>(cdrom.m_dataFIFOPending, sizeof(cdrom.m_pendingSector));
    cdrom.m_newestSectorSize = std::min<uint32_t>(cdrom.m_newestSectorSize, sizeof(cdrom.m_newestSector));
    cdrom.m_dataFIFOSize = std::min<uint32_t>(cdrom.m_dataFIFOSize, sizeof(cdrom.m_dataFIFO));
    cdrom.m_dataFIFOIndex = std::min(cdrom.m_dataFIFOIndex, cdrom.m_dataFIFOSize);
    // The request drops with the last byte. Older save states can still have it set there, and would never get
    // another sector.
    if ((cdrom.m_dataFIFOSize != 0) && (cdrom.m_dataFIFOIndex == cdrom.m_dataFIFOSize)) cdrom.m_dataRequested = false;
    auto& sio = *g_emulator->m_sio;
    sio.m_maxBufferIndex = std::min<uint32_t>(sio.m_maxBufferIndex, sizeof(sio.m_buffer) - 1);
    sio.m_bufferIndex = std::min(sio.m_bufferIndex, sio.m_maxBufferIndex);
    auto& cpu = *g_emulator->m_cpu;
    // Nothing else would let it go on.
    if (!cpu.isScheduled(Schedule::SIOTX)) sio.m_txState = 0;
    cpu.m_currentDelayedLoad &= 1;
    for (auto& delayedLoad : cpu.m_delayedLoadInfo) {
        if (delayedLoad.index < 32) continue;
        delayedLoad.index = 0;
        delayedLoad.active = false;
    }
}

PCSX::SaveStates::SaveState PCSX::SaveStates::Access::constructSaveState() {
    auto* cd = g_emulator->m_cdrom.get();
    return SaveState{
        SaveStateInfo{
            VersionString{},
            Version{},
        },
        Thumbnail{},
        Memory{
            RAM{g_emulator->m_mem->m_wram},
            ROM{g_emulator->m_mem->m_bios},
            EXP1{g_emulator->m_mem->m_exp1},
            HardwareMemory{g_emulator->m_mem->m_hard},
            SRAM{g_emulator->m_mem->m_sram},
            BIU{},
            HasBIU{},
            BIUWritten{},
            HasBIUWritten{},
        },
        Registers{
            GPR{g_emulator->m_cpu->m_regs.GPR.r},
            CP0{g_emulator->m_cpu->m_regs.CP0.r},
            CP2D{g_emulator->m_cpu->m_regs.CP2D.r},
            CP2C{g_emulator->m_cpu->m_regs.CP2C.r},
            PC{g_emulator->m_cpu->m_regs.pc.raw()},
            Code{g_emulator->m_cpu->m_regs.code},
            Cycle{g_emulator->m_cpu->m_regs.cycle},
            ScheduleMask{g_emulator->m_cpu->m_regs.scheduleMask},
            ICacheAddr{g_emulator->m_cpu->m_regs.iCacheAddr},
            ICacheCode{g_emulator->m_cpu->m_regs.iCacheCode},
            NextIsDelaySlot{g_emulator->m_cpu->m_nextIsDelaySlot},
            DelaySlotInfo1{
                DelaySlotIndex{g_emulator->m_cpu->m_delayedLoadInfo[0].index},
                DelaySlotValue{g_emulator->m_cpu->m_delayedLoadInfo[0].value},
                DelaySlotMask{g_emulator->m_cpu->m_delayedLoadInfo[0].mask},
                DelaySlotPcValue{g_emulator->m_cpu->m_delayedLoadInfo[0].pcValue},
                DelaySlotActive{g_emulator->m_cpu->m_delayedLoadInfo[0].active},
                DelaySlotPcActive{g_emulator->m_cpu->m_delayedLoadInfo[0].pcActive},
                DelaySlotFromLink{g_emulator->m_cpu->m_delayedLoadInfo[0].fromLink},
            },
            DelaySlotInfo2{
                DelaySlotIndex{g_emulator->m_cpu->m_delayedLoadInfo[1].index},
                DelaySlotValue{g_emulator->m_cpu->m_delayedLoadInfo[1].value},
                DelaySlotMask{g_emulator->m_cpu->m_delayedLoadInfo[1].mask},
                DelaySlotPcValue{g_emulator->m_cpu->m_delayedLoadInfo[1].pcValue},
                DelaySlotActive{g_emulator->m_cpu->m_delayedLoadInfo[1].active},
                DelaySlotPcActive{g_emulator->m_cpu->m_delayedLoadInfo[1].pcActive},
                DelaySlotFromLink{g_emulator->m_cpu->m_delayedLoadInfo[1].fromLink},
            },
            CurrentDelayedLoad{g_emulator->m_cpu->m_currentDelayedLoad},
            ScheduleTargetsField{g_emulator->m_cpu->m_regs.scheduleTargets},
            InISR{g_emulator->m_cpu->m_inISR},
            MulDivReady{g_emulator->m_cpu->m_regs.muldivReady},
            GteReady{g_emulator->m_cpu->m_regs.gteReady},
            GtePending1{
                GtePendingReg{g_emulator->m_cpu->m_gtePending[0].reg},
                GtePendingValue{g_emulator->m_cpu->m_gtePending[0].value},
                GtePendingCtrl{g_emulator->m_cpu->m_gtePending[0].ctrl},
                GtePendingCountdown{g_emulator->m_cpu->m_gtePending[0].countdown},
            },
            GtePending2{
                GtePendingReg{g_emulator->m_cpu->m_gtePending[1].reg},
                GtePendingValue{g_emulator->m_cpu->m_gtePending[1].value},
                GtePendingCtrl{g_emulator->m_cpu->m_gtePending[1].ctrl},
                GtePendingCountdown{g_emulator->m_cpu->m_gtePending[1].countdown},
            },
            GtePending3{
                GtePendingReg{g_emulator->m_cpu->m_gtePending[2].reg},
                GtePendingValue{g_emulator->m_cpu->m_gtePending[2].value},
                GtePendingCtrl{g_emulator->m_cpu->m_gtePending[2].ctrl},
                GtePendingCountdown{g_emulator->m_cpu->m_gtePending[2].countdown},
            },
            GtePendingCount{g_emulator->m_cpu->m_gtePendingCount},
            NextIsBranchSlot{g_emulator->m_cpu->m_nextIsBranchSlot},
            NextSlotBranchPC{g_emulator->m_cpu->m_nextSlotBranchPC},
            ICacheLineTags{},
            HasLoadInFlight{},
        },
        GPU{},
        SPU{},
        SIO{
            SIOBuffer{g_emulator->m_sio->m_buffer},
            SIOStatusReg{g_emulator->m_sio->m_regs.status},
            SIOModeReg{g_emulator->m_sio->m_regs.mode},
            SIOCtrlReg{g_emulator->m_sio->m_regs.control},
            SIOBaudReg{g_emulator->m_sio->m_regs.baud},
            SIOBufferMaxIndex{g_emulator->m_sio->m_maxBufferIndex},
            SIOBufferIndex{g_emulator->m_sio->m_bufferIndex},
            SIOPadState{g_emulator->m_sio->m_padState},
            SIOCurrentDevice{g_emulator->m_sio->m_currentDevice},
            SIOPadAddress{g_emulator->m_sio->m_padAddress},
            SIOMCD1TempBuffer{g_emulator->m_sio->m_memoryCard[0].m_tempBuffer},
            SIOMCD1DirectoryFlag{g_emulator->m_sio->m_memoryCard[0].m_directoryFlag},
            SIOMCD1ChecksumIn{g_emulator->m_sio->m_memoryCard[0].m_checksumIn},
            SIOMCD1ChecksumOut{g_emulator->m_sio->m_memoryCard[0].m_checksumOut},
            SIOMCD1CommandTicks{g_emulator->m_sio->m_memoryCard[0].m_commandTicks},
            SIOMCD1CurrentCommand{g_emulator->m_sio->m_memoryCard[0].m_currentCommand},
            SIOMCD1Sector{g_emulator->m_sio->m_memoryCard[0].m_sector},
            SIOMCD1DataOffset{g_emulator->m_sio->m_memoryCard[0].m_dataOffset},
            SIOMCD2TempBuffer{g_emulator->m_sio->m_memoryCard[1].m_tempBuffer},
            SIOMCD2DirectoryFlag{g_emulator->m_sio->m_memoryCard[1].m_directoryFlag},
            SIOMCD2ChecksumIn{g_emulator->m_sio->m_memoryCard[1].m_checksumIn},
            SIOMCD2ChecksumOut{g_emulator->m_sio->m_memoryCard[1].m_checksumOut},
            SIOMCD2CommandTicks{g_emulator->m_sio->m_memoryCard[1].m_commandTicks},
            SIOMCD2CurrentCommand{g_emulator->m_sio->m_memoryCard[1].m_currentCommand},
            SIOMCD2Sector{g_emulator->m_sio->m_memoryCard[1].m_sector},
            SIOMCD2DataOffset{g_emulator->m_sio->m_memoryCard[1].m_dataOffset},
            SIOMCD1BTempBuffer{g_emulator->m_sio->m_tapMemoryCard[0].m_tempBuffer},
            SIOMCD1BDirectoryFlag{g_emulator->m_sio->m_tapMemoryCard[0].m_directoryFlag},
            SIOMCD1BChecksumIn{g_emulator->m_sio->m_tapMemoryCard[0].m_checksumIn},
            SIOMCD1BChecksumOut{g_emulator->m_sio->m_tapMemoryCard[0].m_checksumOut},
            SIOMCD1BCommandTicks{g_emulator->m_sio->m_tapMemoryCard[0].m_commandTicks},
            SIOMCD1BCurrentCommand{g_emulator->m_sio->m_tapMemoryCard[0].m_currentCommand},
            SIOMCD1BSector{g_emulator->m_sio->m_tapMemoryCard[0].m_sector},
            SIOMCD1BDataOffset{g_emulator->m_sio->m_tapMemoryCard[0].m_dataOffset},
            SIOMCD1CTempBuffer{g_emulator->m_sio->m_tapMemoryCard[1].m_tempBuffer},
            SIOMCD1CDirectoryFlag{g_emulator->m_sio->m_tapMemoryCard[1].m_directoryFlag},
            SIOMCD1CChecksumIn{g_emulator->m_sio->m_tapMemoryCard[1].m_checksumIn},
            SIOMCD1CChecksumOut{g_emulator->m_sio->m_tapMemoryCard[1].m_checksumOut},
            SIOMCD1CCommandTicks{g_emulator->m_sio->m_tapMemoryCard[1].m_commandTicks},
            SIOMCD1CCurrentCommand{g_emulator->m_sio->m_tapMemoryCard[1].m_currentCommand},
            SIOMCD1CSector{g_emulator->m_sio->m_tapMemoryCard[1].m_sector},
            SIOMCD1CDataOffset{g_emulator->m_sio->m_tapMemoryCard[1].m_dataOffset},
            SIOMCD1DTempBuffer{g_emulator->m_sio->m_tapMemoryCard[2].m_tempBuffer},
            SIOMCD1DDirectoryFlag{g_emulator->m_sio->m_tapMemoryCard[2].m_directoryFlag},
            SIOMCD1DChecksumIn{g_emulator->m_sio->m_tapMemoryCard[2].m_checksumIn},
            SIOMCD1DChecksumOut{g_emulator->m_sio->m_tapMemoryCard[2].m_checksumOut},
            SIOMCD1DCommandTicks{g_emulator->m_sio->m_tapMemoryCard[2].m_commandTicks},
            SIOMCD1DCurrentCommand{g_emulator->m_sio->m_tapMemoryCard[2].m_currentCommand},
            SIOMCD1DSector{g_emulator->m_sio->m_tapMemoryCard[2].m_sector},
            SIOMCD1DDataOffset{g_emulator->m_sio->m_tapMemoryCard[2].m_dataOffset},
            SIOMCD2BTempBuffer{g_emulator->m_sio->m_tapMemoryCard[3].m_tempBuffer},
            SIOMCD2BDirectoryFlag{g_emulator->m_sio->m_tapMemoryCard[3].m_directoryFlag},
            SIOMCD2BChecksumIn{g_emulator->m_sio->m_tapMemoryCard[3].m_checksumIn},
            SIOMCD2BChecksumOut{g_emulator->m_sio->m_tapMemoryCard[3].m_checksumOut},
            SIOMCD2BCommandTicks{g_emulator->m_sio->m_tapMemoryCard[3].m_commandTicks},
            SIOMCD2BCurrentCommand{g_emulator->m_sio->m_tapMemoryCard[3].m_currentCommand},
            SIOMCD2BSector{g_emulator->m_sio->m_tapMemoryCard[3].m_sector},
            SIOMCD2BDataOffset{g_emulator->m_sio->m_tapMemoryCard[3].m_dataOffset},
            SIOMCD2CTempBuffer{g_emulator->m_sio->m_tapMemoryCard[4].m_tempBuffer},
            SIOMCD2CDirectoryFlag{g_emulator->m_sio->m_tapMemoryCard[4].m_directoryFlag},
            SIOMCD2CChecksumIn{g_emulator->m_sio->m_tapMemoryCard[4].m_checksumIn},
            SIOMCD2CChecksumOut{g_emulator->m_sio->m_tapMemoryCard[4].m_checksumOut},
            SIOMCD2CCommandTicks{g_emulator->m_sio->m_tapMemoryCard[4].m_commandTicks},
            SIOMCD2CCurrentCommand{g_emulator->m_sio->m_tapMemoryCard[4].m_currentCommand},
            SIOMCD2CSector{g_emulator->m_sio->m_tapMemoryCard[4].m_sector},
            SIOMCD2CDataOffset{g_emulator->m_sio->m_tapMemoryCard[4].m_dataOffset},
            SIOMCD2DTempBuffer{g_emulator->m_sio->m_tapMemoryCard[5].m_tempBuffer},
            SIOMCD2DDirectoryFlag{g_emulator->m_sio->m_tapMemoryCard[5].m_directoryFlag},
            SIOMCD2DChecksumIn{g_emulator->m_sio->m_tapMemoryCard[5].m_checksumIn},
            SIOMCD2DChecksumOut{g_emulator->m_sio->m_tapMemoryCard[5].m_checksumOut},
            SIOMCD2DCommandTicks{g_emulator->m_sio->m_tapMemoryCard[5].m_commandTicks},
            SIOMCD2DCurrentCommand{g_emulator->m_sio->m_tapMemoryCard[5].m_currentCommand},
            SIOMCD2DSector{g_emulator->m_sio->m_tapMemoryCard[5].m_sector},
            SIOMCD2DDataOffset{g_emulator->m_sio->m_tapMemoryCard[5].m_dataOffset},
            SIOPad1{},
            SIOPad2{},
            SIOBaudTimerStart{g_emulator->m_sio->m_baudTimer.m_start},
            SIOBaudTimerRemaining{g_emulator->m_sio->m_baudTimer.m_remaining},
            SIOBaudTimerFirstRunning{g_emulator->m_sio->m_baudTimer.m_firstRunning},
            SIORxFifo{},
            SIORxFifoCount{},
            SIODataReg{g_emulator->m_sio->m_regs.data},
            SIOTaps{},
            SIOTapPads{},
            SIOMCDReplies{},
            SIOTransmitterField{
                SIOTxState{g_emulator->m_sio->m_txState},
                SIOTxShifter{g_emulator->m_sio->m_txShifter},
                SIOTxEnabledAtWrite{g_emulator->m_sio->m_txEnabledAtWrite},
                SIOTxDeselected{g_emulator->m_sio->m_txDeselected},
            },
        },
        Hardware{},
        Counters{},
        MDEC{},
        PCdrvFilesField{},
        CallStacks{},
        CDRom{
            CDDataFIFO{cd->m_dataFIFO},
            CDDataFIFOIndex{cd->m_dataFIFOIndex},
            CDDataFIFOSize{cd->m_dataFIFOSize},
            CDDataFIFOPending{cd->m_dataFIFOPending},
            CDRegisterAddress{cd->m_registerAddress},
            CDMotorOn{cd->m_motorOn},
            CDSpeedChanged{cd->m_speedChanged},
            CDInvalidLocL{cd->m_invalidLocL},
            CDDataRequested{cd->m_dataRequested},
            CDSubheaderFilter{cd->m_subheaderFilter},
            CDRealtime{cd->m_realtime},
            CDReadingState{reinterpret_cast<uint8_t&>(cd->m_readingState)},
            CDStartPlaying{cd->m_startPlaying},
            CDReadingType{reinterpret_cast<uint8_t&>(cd->m_readingType)},
            CDAutoPause{cd->m_autoPause},
            CDReport{cd->m_report},
            CDSetLocPending{cd->m_setLocPending},
            CDMuted{cd->m_muted},
            CDPeakFlag{cd->m_peakFlag},
            CDPlayTrack{cd->m_playTrack},
            CDPlayStartCycle{cd->m_playStartCycle},
            CDStatus{reinterpret_cast<uint8_t&>(cd->m_status)},
            CDSpeed{reinterpret_cast<uint8_t&>(cd->m_speed)},
            CDReadSpan{reinterpret_cast<uint8_t&>(cd->m_readSpan)},
            CDInterruptCauseMask{cd->m_interruptCauseMask},
            CDATV{cd->m_atv},
            CDATVPending{cd->m_atvPending},
            CDADPCMMuted{cd->m_adpcmMuted},
            CDMode{cd->m_mode},
            CDFilterFile{cd->m_filterFile},
            CDFilterChannel{cd->m_filterChannel},
            CDXAEnded{cd->m_xaEnded},
            CDXAFirstSector{cd->m_xaFirstSector},
            CDSoundMapEnabled{cd->m_soundMapEnabled},
            CDCurrentPosition{CDMSF{CDMSFMinute{cd->m_currentPosition.m}, CDMSFSecond{cd->m_currentPosition.s},
                                    CDMSFFrame{cd->m_currentPosition.f}}},
            CDSeekPosition{CDMSF{CDMSFMinute{cd->m_seekPosition.m}, CDMSFSecond{cd->m_seekPosition.s},
                                 CDMSFFrame{cd->m_seekPosition.f}}},
            CDLastLocP{cd->m_lastLocP},
            CDLastLocL{cd->m_lastLocL},
            CDSeed{cd->m_seed},
            CDLidOpen{cd->m_lidOpen},
            CDWasLidOpened{cd->m_wasLidOpened},
            CDLidCloseScheduled{cd->m_lidCloseScheduled},
            CDLidCloseAtCycles{cd->m_lidCloseAtCycles},
            CDCommandFifo{CDQueueElement{
                CDQueuePayload{cd->m_commandFifo.payload},
                CDQueueValue{cd->m_commandFifo.value},
                CDQueueValueRead{cd->m_commandFifo.valueRead},
                CDQueueHasValue{cd->m_commandFifo.hasValue},
                CDQueueHitMax{cd->m_commandFifo.hitMax},
                CDQueuePayloadSize{cd->m_commandFifo.payloadSize},
                CDQueuePayloadIndex{cd->m_commandFifo.payloadIndex},
            }},
            CDCommandExecuting{CDQueueElement{
                CDQueuePayload{cd->m_commandExecuting.payload},
                CDQueueValue{cd->m_commandExecuting.value},
                CDQueueValueRead{cd->m_commandExecuting.valueRead},
                CDQueueHasValue{cd->m_commandExecuting.hasValue},
                CDQueueHitMax{cd->m_commandExecuting.hitMax},
                CDQueuePayloadSize{cd->m_commandExecuting.payloadSize},
                CDQueuePayloadIndex{cd->m_commandExecuting.payloadIndex},
            }},
            CDResponseFifo0{CDQueueElement{
                CDQueuePayload{cd->m_responseFifo[0].payload},
                CDQueueValue{cd->m_responseFifo[0].value},
                CDQueueValueRead{cd->m_responseFifo[0].valueRead},
                CDQueueHasValue{cd->m_responseFifo[0].hasValue},
                CDQueueHitMax{cd->m_responseFifo[0].hitMax},
                CDQueuePayloadSize{cd->m_responseFifo[0].payloadSize},
                CDQueuePayloadIndex{cd->m_responseFifo[0].payloadIndex},
            }},
            CDResponseFifo1{CDQueueElement{
                CDQueuePayload{cd->m_responseFifo[1].payload},
                CDQueueValue{cd->m_responseFifo[1].value},
                CDQueueValueRead{cd->m_responseFifo[1].valueRead},
                CDQueueHasValue{cd->m_responseFifo[1].hasValue},
                CDQueueHitMax{cd->m_responseFifo[1].hitMax},
                CDQueuePayloadSize{cd->m_responseFifo[1].payloadSize},
                CDQueuePayloadIndex{cd->m_responseFifo[1].payloadIndex},
            }},
            CDXALeft{CDADPCM{CDADPCMY0{cd->m_xa.left.y0}, CDADPCMY1{cd->m_xa.left.y1},
                             CDADPCMFraction{cd->m_xa.left.fraction}}},
            CDXARight{CDADPCM{CDADPCMY0{cd->m_xa.right.y0}, CDADPCMY1{cd->m_xa.right.y1},
                              CDADPCMFraction{cd->m_xa.right.fraction}}},
            CDSectorReadSinceSeek{cd->m_sectorReadSinceSeek},
            CDScexCountersReset{cd->m_scexCountersReset},
            CDStrictReadCount{cd->m_strictReadCount},
            CDStrictStalled{cd->m_strictStalled},
            CDStrictReadStartCycle{cd->m_strictReadStartCycle},
            CDStrictSpinDownPending{cd->m_strictSpinDownPending},
            CDSkipBackward{cd->m_skipBackward},
            CDSkipPlayed{cd->m_skipPlayed},
            CDFirstSectorPlayed{cd->m_firstSectorPlayed},
            CDHasFirstSectorPlayed{},
            CDSkipCommands{cd->m_skipCommands},
            CDSkipCommandCycle{cd->m_skipCommandCycle},
            CDHasSkipCommands{},
            CDUnlockStep{cd->m_unlock.m_step},
            CDUnlocked{cd->m_unlock.m_unlocked},
            CDXAHeader{cd->m_xa.header},
            CDSpinUpUntil{cd->m_spinUpUntil},
            CDRaisedAt{cd->m_raisedAt},
            CDNextResponseAt{cd->m_nextResponseAt},
            CDPendingSector{cd->m_pendingSector},
            CDNewestSector{cd->m_newestSector},
            CDNewestSectorSize{cd->m_newestSectorSize},
            CDHasPendingSector{},
        },
        PocketStationSlot{},
        PocketStationSlot{},
        SIO1State{},
    };
}

namespace PCSX {
struct SaveStateWrapper {
    SaveStateWrapper(SaveStates::SaveState& state_) : state(state_) {}
    SaveStates::SaveState& state;
};
}  // namespace PCSX

namespace {

// Averages the screen down to a 4:3 picture, whatever the video mode.
void fillThumbnail(PCSX::SaveStates::Thumbnail& thumbnail) {
    using namespace PCSX::SaveStates;
    constexpr unsigned c_width = 160;
    constexpr unsigned c_height = 120;

    auto ss = PCSX::g_emulator->m_gpu->takeScreenShot();
    if ((ss.width == 0) || (ss.height == 0)) return;
    const uint8_t* pixels = ss.data.data<uint8_t>();
    const bool rgb24 = ss.bpp == PCSX::GPU::ScreenShot::BPP_24;

    thumbnail.get<Width>().value = c_width;
    thumbnail.get<Height>().value = c_height;
    std::string* planes[3] = {&thumbnail.get<Red>().value, &thumbnail.get<Green>().value, &thumbnail.get<Blue>().value};
    for (auto plane : planes) plane->resize(c_width * c_height);
    for (unsigned y = 0; y < c_height; y++) {
        const unsigned y0 = y * ss.height / c_height;
        const unsigned y1 = std::max(y0 + 1, (y + 1) * ss.height / c_height);
        for (unsigned x = 0; x < c_width; x++) {
            const unsigned x0 = x * ss.width / c_width;
            const unsigned x1 = std::max(x0 + 1, (x + 1) * ss.width / c_width);
            unsigned sums[3] = {0, 0, 0};
            for (unsigned sy = y0; sy < y1; sy++) {
                for (unsigned sx = x0; sx < x1; sx++) {
                    const unsigned index = sy * ss.width + sx;
                    if (rgb24) {
                        for (unsigned c = 0; c < 3; c++) sums[c] += pixels[index * 3 + c];
                    } else {
                        const uint16_t p = pixels[index * 2] | (pixels[index * 2 + 1] << 8);
                        for (unsigned c = 0; c < 3; c++) {
                            const unsigned v = (p >> (c * 5)) & 0x1f;
                            sums[c] += (v << 3) | (v >> 2);
                        }
                    }
                }
            }
            const unsigned count = (y1 - y0) * (x1 - x0);
            for (unsigned c = 0; c < 3; c++) (*planes[c])[y * c_width + x] = char(sums[c] / count);
        }
    }
}

// The CPU's own fields come back at the end: a state can be taken in the middle of a block, which still reads them.
struct LoadInFlightExport {
    LoadInFlightExport() { PCSX::g_emulator->m_cpu->exportDelayedLoad(); }
    ~LoadInFlightExport() { PCSX::g_emulator->m_cpu->m_delayedLoadInfo = m_saved; }
    LoadInFlightExport(const LoadInFlightExport&) = delete;
    LoadInFlightExport& operator=(const LoadInFlightExport&) = delete;

  private:
    decltype(PCSX::R3000Acpu::m_delayedLoadInfo) m_saved = PCSX::g_emulator->m_cpu->m_delayedLoadInfo;
};

}  // namespace

void PCSX::SaveStates::dumpSchema(std::ostream& stream) { ProtoFile::dumpSchema(stream); }

std::string PCSX::SaveStates::save() {
    LoadInFlightExport loadInFlight;
    SaveState state = constructSaveState();
    SaveStateWrapper wrapper(state);

    state.get<SaveStateInfoField>().get<VersionString>().value = "PCSX-Redux SaveState v5";
    state.get<SaveStateInfoField>().get<Version>().value = 5;

    state.get<MemoryField>().get<BIU>().value = g_emulator->m_mem->getBIU();
    state.get<MemoryField>().get<HasBIU>().value = true;
    state.get<MemoryField>().get<BIUWritten>().value = g_emulator->m_mem->getBIUWritten();
    state.get<MemoryField>().get<HasBIUWritten>().value = true;
    state.get<RegistersField>().get<ICacheLineTags>().value = true;
    state.get<RegistersField>().get<HasLoadInFlight>().value = true;
    state.get<CDRomField>().get<CDHasFirstSectorPlayed>().value = true;
    state.get<CDRomField>().get<CDHasSkipCommands>().value = true;
    state.get<CDRomField>().get<CDHasPendingSector>().value = true;
    fillThumbnail(state.get<ThumbnailField>());
    g_emulator->m_gpu->serialize(&wrapper);
    g_emulator->m_spu->save(state.get<SPUField>());

    g_emulator->m_counters->serialize(&wrapper);
    g_emulator->m_mdec->serialize(&wrapper);

    g_emulator->m_cpu->listAllPCdrvFiles(
        [&state](uint16_t fd, std::filesystem::path filename, bool create, size_t readPosition, size_t writePosition) {
            state.get<PCdrvFilesField>().value.emplace_back(fd, filename.string(), create, readPosition, writePosition,
                                                            true);
        });

    g_emulator->m_callStacks->serialize(&wrapper);
    serializePads(state);

    g_emulator->m_sio->getMemoryCard(0)->savePocketstationState(&wrapper);
    g_emulator->m_sio->getMemoryCard(1)->savePocketstationState(&wrapper);
    g_emulator->m_sio1->serialize(&wrapper);

    Protobuf::OutSlice slice;
    state.serialize(&slice);
    return slice.finalize();
}

struct PCSX::SaveStates::Snapshot::Contents {
    SaveState state = constructSaveState();
};

PCSX::SaveStates::Snapshot::Snapshot() : m_contents(std::make_unique<Contents>()) {}
PCSX::SaveStates::Snapshot::~Snapshot() = default;

void PCSX::SaveStates::Snapshot::capture() { SaveStates::capture(m_contents->state); }
void PCSX::SaveStates::Snapshot::restore() { SaveStates::restore(m_contents->state); }

void PCSX::SaveStates::capture(SaveState& state) {
    LoadInFlightExport loadInFlight;
    SaveStateWrapper wrapper(state);

    state.get<SaveStateInfoField>().get<VersionString>().value = "PCSX-Redux SaveState v4";
    state.get<SaveStateInfoField>().get<Version>().value = 4;

    /* The manual-hook camp - GPU, SPU, counters, MDEC, call stacks - already pulls live state
       into owned Field storage; that half was always snapshot-shaped and the byte encode was a
       separate layer on top. */
    state.get<MemoryField>().get<BIU>().value = g_emulator->m_mem->getBIU();
    state.get<MemoryField>().get<HasBIU>().value = true;
    state.get<MemoryField>().get<BIUWritten>().value = g_emulator->m_mem->getBIUWritten();
    state.get<MemoryField>().get<HasBIUWritten>().value = true;
    state.get<RegistersField>().get<ICacheLineTags>().value = true;
    state.get<RegistersField>().get<HasLoadInFlight>().value = true;
    g_emulator->m_gpu->serialize(&wrapper);
    g_emulator->m_spu->save(state.get<SPUField>());

    g_emulator->m_counters->serialize(&wrapper);
    g_emulator->m_mdec->serialize(&wrapper);

    state.get<PCdrvFilesField>().value.clear();
    g_emulator->m_cpu->listAllPCdrvFiles(
        [&state](uint16_t fd, std::filesystem::path filename, bool create, size_t readPosition, size_t writePosition) {
            state.get<PCdrvFilesField>().value.emplace_back(fd, filename.string(), create, readPosition, writePosition,
                                                            true);
        });

    g_emulator->m_callStacks->serialize(&wrapper);

    serializePads(state);
    /* The snapshot is reused, so a slot whose device went away must not keep the old blob. */
    state.get<PocketStation1Field>().get<PocketStationDevice>().value.clear();
    state.get<PocketStation2Field>().get<PocketStationDevice>().value.clear();
    g_emulator->m_sio->getMemoryCard(0)->savePocketstationState(&wrapper);
    g_emulator->m_sio->getMemoryCard(1)->savePocketstationState(&wrapper);
    g_emulator->m_sio1->serialize(&wrapper);

    /* And this is the half that never existed: the flat live -> copy for the ref/ptr fields. */
    state.capture();
}

// What load() and restore() both do once commit() has written the plain fields back.
static void restoreDevices(PCSX::SaveStates::SaveState& state, PCSX::SaveStateWrapper& wrapper) {
    using namespace PCSX;
    using namespace PCSX::SaveStates;
    // The state does not say what format an XA stream has: its next sector does.
    g_emulator->m_cdrom->forgetXAFormat();
    if (state.get<MemoryField>().get<HasBIU>().value)
        g_emulator->m_mem->setBIU(state.get<MemoryField>().get<BIU>().value);
    if (state.get<MemoryField>().get<HasBIUWritten>().value)
        g_emulator->m_mem->setBIUWritten(state.get<MemoryField>().get<BIUWritten>().value);
    if (!state.get<RegistersField>().get<ICacheLineTags>().value) g_emulator->m_cpu->convertLegacyICache();
    g_emulator->m_gpu->deserialize(&wrapper);
    g_emulator->m_spu->load(state.get<SPUField>());
#if 0
    g_emulator->m_cdrom->load();
#endif

    g_emulator->m_counters->deserialize(&wrapper);
    g_emulator->m_mdec->deserialize(&wrapper);
    g_emulator->m_cdrom->headRestored();
    deserializePads(state);
    g_emulator->m_sio->getMemoryCard(0)->loadPocketstationState(&wrapper);
    g_emulator->m_sio->getMemoryCard(1)->loadPocketstationState(&wrapper);

    auto& xa = state.get<SPUField>().get<SaveStates::XAField>();

#if 0
    g_emulator->m_cdrom->m_xa.freq = xa.get<SaveStates::XAFrequency>().value;
    g_emulator->m_cdrom->m_xa.nbits = xa.get<SaveStates::XANBits>().value;
    g_emulator->m_cdrom->m_xa.nsamples = xa.get<SaveStates::XANSamples>().value;
    g_emulator->m_cdrom->m_xa.stereo = xa.get<SaveStates::XAStereo>().value;
    auto& left = xa.get<SaveStates::XAADPCMLeft>();
    g_emulator->m_cdrom->m_xa.left.y0 = left.get<SaveStates::ADPCMDecodeY0>().value;
    g_emulator->m_cdrom->m_xa.left.y1 = left.get<SaveStates::ADPCMDecodeY1>().value;
    auto& right = xa.get<SaveStates::XAADPCMRight>();
    g_emulator->m_cdrom->m_xa.right.y0 = right.get<SaveStates::ADPCMDecodeY0>().value;
    g_emulator->m_cdrom->m_xa.right.y1 = right.get<SaveStates::ADPCMDecodeY1>().value;
    xa.get<SaveStates::XAPCM>().copyTo(reinterpret_cast<uint8_t*>(g_emulator->m_cdrom->m_xa.pcm));
    g_emulator->m_spu->playADPCMchannel(&g_emulator->m_cdrom->m_xa);
#endif

    g_emulator->m_cpu->closeAllPCdrvFiles();
    for (auto& file : state.get<PCdrvFilesField>().value) {
        uint16_t fd = file.get<PCdrvFD>().value;
        std::string filename = file.get<PCdrvFilename>().value;
        bool create = file.get<PCdrvCreate>().value;
        ssize_t readPosition = 0;
        ssize_t writePosition = -1;
        if (file.get<PCdrvHasPositions>().value) {
            readPosition = file.get<PCdrvReadPosition>().value;
            writePosition = file.get<PCdrvWritePosition>().value;
        }
        g_emulator->m_cpu->restorePCdrvFile(filename, fd, create, readPosition, writePosition);
    }
    g_emulator->m_callStacks->deserialize(&wrapper);
    // Stack bounds are not saved: a guest that uses them sets them again on
    // its next context switch, and until then nothing is checked.
    g_emulator->m_cpu->clearStackBounds();

    g_emulator->m_sio1->deserialize(&wrapper);
}

void PCSX::SaveStates::restore(SaveState& state) {
    SaveStateWrapper wrapper(state);
    g_emulator->m_allocTracker->reset();

    /* load() gets code-cache correctness for free by resetting the whole cpu first. We don't
       reset, so we owe it explicitly: without this a recompiler happily runs blocks it
       translated from memory we just rewound out from under it. It also wipes the emulated
       instruction cache, which is part of the snapshot, so it has to run before commit()
       writes the saved one back. */
    g_emulator->m_cpu->invalidateCache();
    auto biosMismatch = checkBiosMismatch(state);
    state.commit();
    g_emulator->m_cpu->importDelayedLoad(state.get<RegistersField>().get<HasLoadInFlight>().value);
    g_emulator->m_cpu->m_regs.lowestTarget = g_emulator->m_cpu->m_regs.cycle;
    g_emulator->m_cpu->m_regs.previousCycles = g_emulator->m_cpu->m_regs.cycle;
    g_emulator->m_cpu->m_regs.pc.raw() &= ~3;
    restoreDevices(state, wrapper);

    g_system->m_eventBus->signal(Events::ExecutionFlow::SaveStateLoaded{});
    announceBiosMismatch(biosMismatch);
}

void PCSX::CallStacks::serialize(SaveStateWrapper* w) {
    using namespace SaveStates;
    auto& callstacks = w->state.get<SaveStates::CallStacksField>().get<CallStacksMessageField>().value;
    // capture() reuses messages, so whatever an earlier capture left here must go.
    callstacks.clear();
    for (auto& callstack : getCallstacks()) {
        SaveStates::CallStack sscallstack{};
        sscallstack.get<LowSP>().value = callstack.getLow();
        sscallstack.get<HighSP>().value = callstack.getHigh();
        sscallstack.get<PresumedRA>().value = callstack.ra;
        sscallstack.get<PresumedFP>().value = callstack.fp;
        sscallstack.get<CallstackIsCurrent>().value = &callstack == m_current;
        for (auto& call : callstack.calls) {
            sscallstack.get<Calls>().value.emplace_back(call.ra, call.sp, call.fp, call.shadow);
        }
        callstacks.emplace_back(sscallstack);
    }
    w->state.get<SaveStates::CallStacksField>().get<CallStacksCurrentSP>().value = m_currentSP;
    // The native recompilers follow no calls, and don't say so.
    const bool complete = m_complete && !g_emulator->m_cpu->isDynarec();
    w->state.get<SaveStates::CallStacksField>().get<CallStacksComplete>().value = complete;
    w->state.get<SaveStates::CallStacksField>().get<HasCallStacksComplete>().value = true;
}

static void setU32(uint8_t* ptr, uint32_t value) {
    ptr[0] = value & 0xff;
    ptr[1] = (value >> 8) & 0xff;
    ptr[2] = (value >> 16) & 0xff;
    ptr[3] = (value >> 24) & 0xff;
}

void PCSX::GPU::serialize(SaveStateWrapper* w) {
    using namespace SaveStates;
    auto& gpu = w->state.get<GPUField>();
    gpu.get<GPUStatus>() = readStatus();
    gpu.get<GPUVRam>().copyFrom(getVRAM().data<uint8_t>());
    gpu.get<GPUControl>().allocate();
    const auto control = gpu.get<GPUControl>().value;

    for (unsigned i = 0; i < 256; i++) {
        setU32(control + i * 4, m_statusControl[i]);
    }

    gpu.get<GPUEnvironment>().allocate();
    const auto env = gpu.get<GPUEnvironment>().value;
    for (unsigned i = 0; i < 6; i++) {
        setU32(env + i * 4, m_envRaw[i + 1]);
    }
    gpu.get<GPUFieldFlags>() = (m_fieldFlag ? 0 : 1) | (m_dma2Waiting ? 4 : 0) | 8;
    const uint64_t cycle = g_emulator->m_cpu->m_regs.cycle;
    gpu.get<GPUCopyBusyCycles>() = int64_t(m_copyBusyUntil - cycle) > 0 ? uint32_t(m_copyBusyUntil - cycle) : 0;
    const auto left = [cycle](uint64_t until) {
        return until > cycle ? uint32_t(std::min<uint64_t>(until - cycle, UINT32_MAX)) : uint32_t(0);
    };
    gpu.get<GPUDrawBusyCycles>() = left(m_drawBusyUntil);
    // Only the part of the copies' share still ahead matters to a later GP1(01h).
    const uint32_t copyDrawEnd = left(m_copyDrawUntil);
    gpu.get<GPUCopyDrawEndCycles>() = copyDrawEnd;
    gpu.get<GPUCopyDrawCycles>() = uint32_t(std::min<uint64_t>(m_copyDrawCycles, copyDrawEnd));
    const bool held = m_resetHoldUntil && (int64_t(m_resetHoldUntil - cycle) > 0);
    gpu.get<GPUResetHoldCycles>() = held ? uint32_t(m_resetHoldUntil - cycle) : 0;
    gpu.get<GPUResetHoldStatus>() = held ? m_resetHoldStatus : 0;
    gpu.get<GPUReadValue>() = m_dataRet;
    gpu.get<GPUQueryKeep>() = m_queryKeep;
}

void PCSX::MDEC::serialize(SaveStateWrapper* w) {
    using namespace SaveStates;
    auto& mdecSave = w->state.get<MDECField>();

    static_assert(sizeof(m_state) == 2560);
    uint8_t chip[sizeof(m_state)];
    memcpy(chip, &m_state, sizeof(chip));
    mdecSave.get<MDECChipVersion>().value = 1;
    mdecSave.get<MDECChip>().copyFrom(chip);
    for (unsigned i = 0; i < 64; i++) {
        mdecSave.get<MDECQTY>().value[i].value = m_tables.qtY[i];
        mdecSave.get<MDECQTUV>().value[i].value = m_tables.qtUV[i];
        mdecSave.get<MDECScaleTable>().value[i].value = m_tables.scale[i];
    }
    // Only deserialisation counts elements, and deserialize() reads a zero count as a state from
    // before these fields existed. Say they are full, or an in-memory capture restores as one.
    mdecSave.get<MDECIQY>().count = 0;
    mdecSave.get<MDECIQUV>().count = 0;
    mdecSave.get<MDECQTY>().count = 64;
    mdecSave.get<MDECQTUV>().count = 64;
    mdecSave.get<MDECScaleTable>().count = 64;
}

void PCSX::Counters::serialize(SaveStateWrapper* w) {
    using namespace SaveStates;
    auto& counters = w->state.get<CountersField>();
    for (unsigned i = 0; i < CounterQuantity; i++) {
        counters.get<Rcnts>().value[i].get<RcntMode>().value = m_rcnts[i].mode;
        counters.get<Rcnts>().value[i].get<RcntTarget>().value = m_rcnts[i].target;
        counters.get<Rcnts>().value[i].get<RcntRate>().value = m_rcnts[i].rate;
        counters.get<Rcnts>().value[i].get<RcntIRQ>().value = m_rcnts[i].irq;
        counters.get<Rcnts>().value[i].get<RcntCounterState>().value = m_rcnts[i].counterState;
        counters.get<Rcnts>().value[i].get<RcntIRQState>().value = m_rcnts[i].irqState;
        counters.get<Rcnts>().value[i].get<RcntCycle>().value = m_rcnts[i].cycle;
        counters.get<Rcnts>().value[i].get<RcntCycleStart>().value = m_rcnts[i].cycleStart;
        counters.get<Rcnts>().value[i].get<RcntGateStarted>().value = m_rcnts[i].gateStarted;
        counters.get<Rcnts>().value[i].get<RcntRateDen>().value = m_rcnts[i].rateDen;
        counters.get<Rcnts>().value[i].get<RcntStartFrac>().value = m_rcnts[i].startFrac;
        counters.get<Rcnts>().value[i].get<RcntBlankEnd>().value = m_rcnts[i].blankEnd;
        counters.get<Rcnts>().value[i].get<RcntHoldFrom>().value = m_rcnts[i].holdFrom;
    }
    counters.get<HSyncCount>().value = m_hSyncCount;
    counters.get<PSXNextCounter>().value = m_psxNextCounter;
    counters.get<CountersBeam>().value = 1 | (m_lastLine ? 2 : 0) | (m_inVBlank ? 4 : 0) |
                                         (m_framePresented ? 8 : 0) | (static_cast<uint32_t>(m_frameEnd) << 4);
    counters.get<LineRemainder>().value = m_lineRemainder;
}

static PCSX::SaveStates::PocketStationSlot& pocketstationSlot(PCSX::SaveStates::SaveState& state, size_t index) {
    using namespace PCSX::SaveStates;
    if (index == 0) return state.get<PocketStation1Field>();
    return state.get<PocketStation2Field>();
}

void PCSX::MemoryCard::savePocketstationState(SaveStateWrapper* w) {
    using namespace SaveStates;
    if (!m_pocketstation) return;
    auto& slot = pocketstationSlot(w->state, this - m_sio->m_memoryCard);
    const auto blob = m_pocketstation->saveState();
    slot.get<PocketStationDevice>().value.assign(reinterpret_cast<const char*>(blob.data()), blob.size());
    slot.get<PocketStationDocked>().value = m_pocketstationDocked;
    slot.get<PocketStationManualDock>().value = m_pocketstationManualDock;
    slot.get<PocketStationSelected>().value = m_pocketstationSelected;
    slot.get<PocketStationLeadPending>().value = m_pocketstationLeadPending;
    slot.get<PocketStationPrepaid>().value = m_pocketstationPrepaid;
    slot.get<PocketStationArmAccum>().value = m_sio->m_psxArmAccum[this - m_sio->m_memoryCard];
}

void PCSX::MemoryCard::loadPocketstationState(const SaveStateWrapper* w) {
    using namespace SaveStates;
    auto& slot = pocketstationSlot(w->state, this - m_sio->m_memoryCard);
    const auto& blob = slot.get<PocketStationDevice>().value;
    if (blob.empty()) return;  // the state has no device for this slot; leave ours running as it is.
    if (!m_pocketstation) {
        PCSX::g_system->printf(_("PocketStation: the savestate has a device in slot %i, but that slot has none.\n"),
                               int(this - m_sio->m_memoryCard) + 1);
        return;
    }
    syncPocketstationFlash();
    if (!m_pocketstation->loadState(reinterpret_cast<const uint8_t*>(blob.data()), blob.size())) {
        PCSX::g_system->printf(_("PocketStation: the device state in this savestate is not one this build reads.\n"));
        return;
    }
    // A savestate does not roll back the card file, as with an ordinary card: the next sync pushes
    // m_mcdData over the flash the state carried.
    m_pocketstationFlashShadow.assign(m_pocketstation->flashData(),
                                      m_pocketstation->flashData() + m_pocketstation->flashSize());
    m_pocketstationDocked = slot.get<PocketStationDocked>().value;
    m_pocketstationManualDock = slot.get<PocketStationManualDock>().value;
    m_pocketstationSelected = slot.get<PocketStationSelected>().value;
    m_pocketstationLeadPending = slot.get<PocketStationLeadPending>().value;
    m_pocketstationPrepaid = slot.get<PocketStationPrepaid>().value;
    m_sio->m_psxArmAccum[this - m_sio->m_memoryCard] = slot.get<PocketStationArmAccum>().value;
}

void PCSX::SIO1::serialize(SaveStateWrapper* w) {
    using namespace SaveStates;
    auto& sio1 = w->state.get<SIO1StateField>();
    auto status = m_regs.status & ~SR_RXRDY;
    // A byte that waits or is going out isn't saved, so the transmitter is saved as idle.
    status |= SR_TXRDY | SR_TXRDY2;
    sio1.get<SIO1StateVersion>().value = 1;
    sio1.get<SIO1StateData>().value = m_regs.data;
    sio1.get<SIO1StateStatus>().value = status;
    sio1.get<SIO1StateMode>().value = m_regs.mode;
    sio1.get<SIO1StateControl>().value = m_regs.control;
    sio1.get<SIO1StateBaud>().value = m_regs.baud;
    sio1.get<SIO1StateMisc>().value = m_regs.guizmo;
    sio1.get<SIO1StateCycleCount>().value = m_cycleCount;
    sio1.get<SIO1StateBaudRate>().value = m_baudRate;
    sio1.get<SIO1StateBaudTimerStart>().value = m_baudTimer.m_start;
    sio1.get<SIO1StateBaudTimerRemaining>().value = m_baudTimer.m_remaining;
    sio1.get<SIO1StateBaudTimerFirstRunning>().value = m_baudTimer.m_firstRunning;
}

void PCSX::SIO1::deserialize(const SaveStateWrapper* w) {
    using namespace SaveStates;
    const auto& sio1 = w->state.get<SIO1StateField>();
    if (sio1.get<SIO1StateVersion>().value != 1) {
        loadResetValues();
        return;
    }
    m_heldByte.reset();
    // The cycle counter jumps with the state.
    m_nextCharacter = m_lastRead = m_lineMoved = UINT64_MAX;
    m_regs.data = sio1.get<SIO1StateData>().value;
    applyLineStates(true);
    const uint32_t lines = peerLines();
    m_regs.status = (sio1.get<SIO1StateStatus>().value & ~(SR_RXRDY | SR_DSR | SR_CTS)) | lines;
    m_regs.mode = sio1.get<SIO1StateMode>().value;
    m_regs.control = sio1.get<SIO1StateControl>().value;
    m_regs.baud = sio1.get<SIO1StateBaud>().value;
    m_regs.guizmo = sio1.get<SIO1StateMisc>().value;
    m_cycleCount = sio1.get<SIO1StateCycleCount>().value;
    m_baudRate = sio1.get<SIO1StateBaudRate>().value;
    m_baudTimer.m_start = sio1.get<SIO1StateBaudTimerStart>().value;
    m_baudTimer.m_remaining = sio1.get<SIO1StateBaudTimerRemaining>().value;
    m_baudTimer.m_firstRunning = sio1.get<SIO1StateBaudTimerFirstRunning>().value;
}

static bool parseSaveState(std::string_view data, PCSX::SaveStates::SaveState& state) {
    using namespace PCSX::SaveStates;
    PCSX::Protobuf::InSlice slice(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    try {
        state.deserialize(&slice, 0);
    } catch (...) {
        return false;
    }
    // Every field is optional for the parser, so a file cut between two of them reads fine.
    if (!state.get<MemoryField>().get<RAM>().pending().value) return false;
    // v4 is v5 with 1MB of VRAM; GPU::deserialize restores it into the first 512 rows.
    const auto version = state.get<SaveStateInfoField>().get<Version>().value;
    if ((version != 4) && (version != 5)) {
        PCSX::g_system->printf("Unsupported save state version %u\n", version);
        return false;
    }
    return true;
}

bool PCSX::SaveStates::load(std::string_view data) {
    SaveState state = constructSaveState();
    if (!parseSaveState(data, state)) return false;

    SaveStateWrapper wrapper(state);
    PCSX::g_emulator->m_cpu->Reset();
    g_emulator->m_allocTracker->reset();
    auto biosMismatch = checkBiosMismatch(state);
    state.commit();
    Access::boundIndices();
    g_emulator->m_cpu->importDelayedLoad(state.get<RegistersField>().get<HasLoadInFlight>().value);
    g_emulator->m_cdrom->defaultSeedIfMissing();
    if (!state.get<CDRomField>().get<CDHasFirstSectorPlayed>().value) g_emulator->m_cdrom->defaultFirstSectorPlayed();
    if (!state.get<CDRomField>().get<CDHasSkipCommands>().value) g_emulator->m_cdrom->defaultSkipCommands();
    if (!state.get<CDRomField>().get<CDHasPendingSector>().value) g_emulator->m_cdrom->defaultPendingSector();
    g_emulator->m_cpu->m_regs.lowestTarget = g_emulator->m_cpu->m_regs.cycle;
    g_emulator->m_cpu->m_regs.previousCycles = g_emulator->m_cpu->m_regs.cycle;
    // x86-64 recompiler might make save states with an unaligned PC, since it ignores the bottom 2 bits
    // So we just force-align it here, since it's never meant to be misaligned
    g_emulator->m_cpu->m_regs.pc.raw() &= ~3;
    if (g_emulator->m_cpu->m_gtePendingCount > 3) g_emulator->m_cpu->m_gtePendingCount = 0;
    restoreDevices(state, wrapper);

    g_system->m_eventBus->signal(Events::ExecutionFlow::SaveStateLoaded{});
    announceBiosMismatch(biosMismatch);

    return true;
}

namespace {

// What reads the message of a save state file. The message only holds submessages, so it can't start with the
// bytes of a gzip or zlib header. The file has to be seekable.
PCSX::IO<PCSX::File> openMessage(PCSX::IO<PCSX::File> file) {
    uint8_t magic[2];
    if (file->readAt(magic, sizeof(magic), 0) != ssize_t(sizeof(magic))) return file;
    file->rSeek(0, SEEK_SET);
    const bool gzip = (magic[0] == 0x1f) && (magic[1] == 0x8b);
    const bool zlib = ((magic[0] & 0x8f) == 0x08) && ((((magic[0] << 8) | magic[1]) % 31) == 0);
    if (!gzip && !zlib) return file;
    // Through IO so that releasing it ends the inflate stream; the input file stays open.
    return new PCSX::ZReader(file);
}

}  // namespace

bool PCSX::SaveStates::looksLikeSaveState(IO<File> file) {
    constexpr unsigned c_maxFields = 64;
    constexpr uint64_t c_maxSize = 64 * 1024 * 1024;

    if (file->failed()) return false;
    auto in = openMessage(file);
    if (in->failed()) return false;
    // The version string is in field 1. That comes first in what we write, but tools editing a state can put
    // the fields in any order. This only goes forward, since going back means inflating from the start again.
    auto getVarInt = [&]() -> std::optional<uint64_t> {
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            uint8_t byte;
            if (in->read(&byte, 1) != 1) return std::nullopt;
            value |= uint64_t(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) return value;
        }
        return std::nullopt;
    };
    uint64_t total = 0;
    for (unsigned i = 0; i < c_maxFields; i++) {
        const auto tag = getVarInt();
        const auto size = getVarInt();
        if (!tag || !size || ((*tag & 7) != 2) || ((*tag >> 3) == 0)) return false;
        if (*tag == ((1 << 3) | 2)) {
            char head[64];
            const ssize_t n = in->read(head, std::min<uint64_t>(sizeof(head), *size));
            return (n > 0) && std::string_view(head, n).find("PCSX-Redux SaveState v") != std::string_view::npos;
        }
        if (*size > c_maxSize) return false;
        total += *size;
        if (total > c_maxSize) return false;
        in->rSeek(*size, SEEK_CUR);
    }
    return false;
}

std::optional<std::string> PCSX::SaveStates::readFile(IO<File> file) {
    if (file->failed()) return std::nullopt;
    auto in = openMessage(file);
    if (in->failed()) return std::nullopt;
    const bool compressed = in.isA<ZReader>();
    std::string data;
    constexpr size_t c_chunkSize = 1 << 16;
    while (!in->eof()) {
        const size_t got = data.size();
        data.resize(got + c_chunkSize);
        const ssize_t n = in->read(data.data() + got, c_chunkSize);
        data.resize(got + std::max<ssize_t>(n, 0));
        if (n == 0) {
            if (compressed && !in->eof()) return std::nullopt;
            break;
        }
        // Reading right at the end of an uncompressed file is an error too.
        if ((n < 0) && !in->eof()) return std::nullopt;
    }
    return data;
}

std::optional<PCSX::SaveStates::Picture> PCSX::SaveStates::readThumbnail(IO<File> file) {
    constexpr size_t c_headSize = 64;
    constexpr uint64_t c_maxSize = 1024 * 1024;
    constexpr uint32_t c_maxDimension = 1024;

    if (file->failed()) return std::nullopt;
    auto in = openMessage(file);
    if (in->failed()) return std::nullopt;

    std::string data;
    auto readUpTo = [&](size_t size) {
        size_t got = data.size();
        data.resize(size);
        while (got < size) {
            ssize_t n = in->read(data.data() + got, size - got);
            if (n <= 0) break;
            got += n;
        }
        data.resize(got);
    };

    try {
        // The info message and the thumbnail are fields 1 and 2, and get written in that order.
        readUpTo(c_headSize);
        Protobuf::InSlice head(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        if (head.getVarInt() != ((1 << 3) | 2)) return std::nullopt;
        if (head.getBytes(head.getVarInt()).find("PCSX-Redux SaveState v") == std::string::npos) return std::nullopt;
        if (head.getVarInt() != ((2 << 3) | 2)) return std::nullopt;
        const uint64_t size = head.getVarInt();
        if (size > c_maxSize) return std::nullopt;
        const size_t start = data.size() - head.bytesLeft();
        if (data.size() < start + size) readUpTo(start + size);

        Protobuf::InSlice slice(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        slice.skipBytes(start);
        auto body = slice.getSubSlice(size);
        Thumbnail thumbnail;
        thumbnail.deserialize(&body, 0);

        Picture ret;
        ret.width = thumbnail.get<Width>().value;
        ret.height = thumbnail.get<Height>().value;
        if ((ret.width == 0) || (ret.width > c_maxDimension)) return std::nullopt;
        if ((ret.height == 0) || (ret.height > c_maxDimension)) return std::nullopt;
        const size_t count = ret.width * ret.height;
        const auto& red = thumbnail.get<Red>().value;
        const auto& green = thumbnail.get<Green>().value;
        const auto& blue = thumbnail.get<Blue>().value;
        if ((red.size() != count) || (green.size() != count) || (blue.size() != count)) return std::nullopt;
        ret.rgb.reserve(count * 3);
        for (size_t i = 0; i < count; i++) {
            ret.rgb += red[i];
            ret.rgb += green[i];
            ret.rgb += blue[i];
        }
        return ret;
    } catch (const Protobuf::OutOfBoundError&) {
        return std::nullopt;
    } catch (const Protobuf::CorruptedWireFormat&) {
        return std::nullopt;
    }
}

bool PCSX::SaveStates::loadSafe(std::string&& data) {
    // Inside Execute(), we're being called from something the CPU reached: a
    // Lua event listener (including a Pause listener fired by a breakpoint), an
    // ImGui menu drawn during vsync, the web server polled on hsync.
    // Counters::update() and branchTest() both cached
    // values before that call and go on using them afterwards, so swapping the
    // state here corrupts whatever those frames touch next. Let the main loop
    // do it once they're gone.
    if (g_system->inExecute()) {
        // Parse it now so a corrupt or foreign state is refused here, where the
        // caller can still report it, and not later from the main loop.
        SaveState state = constructSaveState();
        if (!parseSaveState(data, state)) return false;
        g_system->scheduleSaveStateLoad(std::move(data));
        return true;
    }
    return load(data);
}

void PCSX::CallStacks::deserialize(const SaveStateWrapper* w) {
    using namespace SaveStates;
    m_callstacks.destroyAll();

    auto& callstacks = w->state.get<CallStacksField>().get<CallStacksMessageField>().value;
    m_current = nullptr;

    for (auto& sscallstack : callstacks) {
        auto& calls = sscallstack.get<Calls>().value;
        uint32_t lowSP = sscallstack.get<LowSP>().value;
        uint32_t highSP = sscallstack.get<HighSP>().value;
        uint32_t ra = sscallstack.get<PresumedRA>().value;
        uint32_t fp = sscallstack.get<PresumedFP>().value;
        bool isCurrent = sscallstack.get<CallstackIsCurrent>().value;
        CallStack* callstack = new CallStack();
        callstack->ra = ra;
        callstack->fp = fp;
        for (auto& call : calls) {
            uint32_t ra = call.get<CallRA>().value;
            uint32_t sp = call.get<CallSP>().value;
            uint32_t fp = call.get<CallFP>().value;
            bool shadow = call.get<Shadow>().value;
            callstack->calls.push_back(new CallStack::Call(sp, fp, ra, shadow));
        }
        if (isCurrent) m_current = callstack;
        m_callstacks.insert(lowSP, highSP, callstack);
    }

    m_currentSP = w->state.get<SaveStates::CallStacksField>().get<CallStacksCurrentSP>().value;
    const bool hasComplete = w->state.get<CallStacksField>().get<HasCallStacksComplete>().value;
    m_complete = hasComplete ? w->state.get<CallStacksField>().get<CallStacksComplete>().value : !callstacks.empty();
    // A state from compiled code has neither call stacks nor their $sp.
    if (!m_complete && callstacks.empty()) m_currentSP = g_emulator->m_cpu->m_regs.GPR.n.sp;
    if (!m_tracking) {
        m_callstacks.destroyAll();
        m_current = nullptr;
        m_complete = false;
    }
    if (m_pathTracking) rechainAll();
}

static uint32_t getU32(const uint8_t* ptr) { return ptr[0] | (ptr[1] << 8) | (ptr[2] << 16) | (ptr[3] << 24); }

// The replayed GP1(00h) resets the drawing environment; replay GP0(E1h)..GP0(E6h).
// A state saved without them still carries the E1h and E6h bits in GPUSTAT.
void PCSX::GPU::restoreEnvironment(const uint8_t* env, uint32_t status) {
    if (env) {
        for (unsigned i = 0; i < 6; i++) writeData(getU32(env + i * 4));
        return;
    }
    // Savestates from older builds can hold GPUSTAT.10 = 0 after a textured polygon even with
    // GP0(E1h).10 set, so it does not say whether drawing to the display area was allowed; restore it
    // as allowed.
    writeData(0xe1000400 | (status & 0x3ff) | ((status >> 4) & 0x800));
    writeData(0xe6000000 | ((status >> 11) & 3));
}

void PCSX::GPU::deserialize(const SaveStateWrapper* w) {
    using namespace SaveStates;
    reset();
    auto& gpu = w->state.get<GPUField>();
    const auto control = gpu.get<GPUControl>().value;

    for (unsigned i = 0; i < 256; i++) {
        m_statusControl[i] = getU32(control + i * 4);
    }

    // Older builds kept GPUSTAT apart from these, and GP1(00h) and power-on did not write them: the display
    // was off and the DMA direction 0 in GPUSTAT only. Their OpenGL renderer had a constant GPUSTAT that says
    // nothing about either; it is the one with bit 13 clear.
    const uint32_t status = gpu.get<GPUStatus>().value;
    if (status & 0x2000) {
        m_statusControl[3] = 0x03000000 | ((status >> 23) & 1);
        m_statusControl[4] = 0x04000000 | ((status >> 29) & 3);
    }

    // A v4 state only carries 1MB of VRAM. Restore it into the lower bank and leave
    // the upper one as clearVRAM() sets it on a fresh console of this fitment.
    const bool vram1MB = w->state.get<SaveStateInfoField>().get<Version>().value == 4;
    restoreState(status, reinterpret_cast<const uint16_t*>(gpu.get<GPUVRam>().value), vram1MB ? 512 : 1024,
                 gpu.get<GPUEnvironment>().value);
    // A state saved before the default range was stored holds a GP1(07h) never written as zero, which
    // those builds read as the default range.
    const bool legacyBeam = !(w->state.get<CountersField>().get<CountersBeam>().value & 1);
    if (legacyBeam && (m_statusControl[7] == 0x07000000)) m_statusControl[7] = kDefaultVerticalRange;
    // After restoreState(), whose GP1 replay goes through the interlace switch logic.
    const uint32_t fieldFlags = gpu.get<GPUFieldFlags>().value;
    m_fieldFlag = !(fieldFlags & 1);
    m_dma2Waiting = fieldFlags & 4;
    // A GP1(06h) never written is zero in states from before its default was stored.
    if (!(fieldFlags & 8) && (m_statusControl[6] == 0x06000000)) m_statusControl[6] = kDefaultHorizontalRange;
    m_copyBusyUntil = g_emulator->m_cpu->m_regs.cycle + gpu.get<GPUCopyBusyCycles>().value;
    // Also after the GP1 replay, whose GP1(00h) clears them. Older states carry 0: not drawing.
    const uint64_t cycle = g_emulator->m_cpu->m_regs.cycle;
    const uint32_t drawBusy = gpu.get<GPUDrawBusyCycles>().value;
    const uint32_t copyDrawEnd = gpu.get<GPUCopyDrawEndCycles>().value;
    m_drawBusyUntil = drawBusy ? cycle + drawBusy : 0;
    m_copyDrawUntil = copyDrawEnd ? cycle + copyDrawEnd : 0;
    m_copyDrawCycles = copyDrawEnd ? gpu.get<GPUCopyDrawCycles>().value : 0;
    const uint32_t hold = gpu.get<GPUResetHoldCycles>().value;
    m_resetHoldUntil = hold ? cycle + hold : 0;
    m_resetHoldStatus = gpu.get<GPUResetHoldStatus>().value;
    // After the GP1 replay too: its GP1(00h) clears the kept bits.
    m_dataRet = gpu.get<GPUReadValue>().value;
    m_queryKeep = gpu.get<GPUQueryKeep>().value;
}

void PCSX::GPU::snapshot(Snapshot& s) {
    s.status = readStatus();
    for (unsigned i = 0; i < 256; i++) s.control[i] = m_statusControl[i];
    for (unsigned i = 0; i < 6; i++) setU32(s.env + i * 4, m_envRaw[i + 1]);
    Slice vram = getVRAM();
    const uint16_t* src = vram.data<uint16_t>();
    s.vram.assign(src, src + 1024 * 1024);
    s.dataRet = m_dataRet;
    s.queryKeep = m_queryKeep;
}

void PCSX::GPU::restore(const Snapshot& s) {
    reset();
    for (unsigned i = 0; i < 256; i++) m_statusControl[i] = s.control[i];
    restoreState(s.status, s.vram.data(), 1024, s.env);
    m_dataRet = s.dataRet;
    m_queryKeep = s.queryKeep;
}

void PCSX::GPU::restoreState(uint32_t status, const uint16_t* vram, unsigned vramRows, const uint8_t* env) {
    // GP1(09h) is not replayed through writeStatus below: an unwritten slot
    // reads 0, which would decode as GP1(00h). Restore the bank gate directly.
    drainRenderer();
    m_vram2MBGateOpen = m_statusControl[9] & 1;
    m_dmaDirection = (status >> 29) & 3;
    vramConfigChanged();

    if (vram) {
        if (vramRows < 1024) clearVRAM();
        partialUpdateVRAM(0, 0, 1024, vramRows, vram);
    } else {
        clearVRAM();
    }

    // Replay from a copy: GP1(00h) rewrites the GP1(08h) slot with the reset display mode.
    uint32_t saved[256];
    std::copy(std::begin(m_statusControl), std::end(m_statusControl), saved);
    m_replayingGP1 = true;
    writeStatus(saved[0]);
    writeStatus(saved[1]);
    writeStatus(saved[2]);
    writeStatus(saved[3]);
    writeStatus(saved[8]);  // try to repair things
    writeStatus(saved[6]);
    writeStatus(saved[7]);
    writeStatus(saved[5]);
    writeStatus(saved[4]);
    m_replayingGP1 = false;

    restoreEnvironment(env, status);
    // The replayed GP1(00h)/GP1(02h) above clear the IRQ1 flag; put back the saved one.
    m_irq1Flag = status & 0x01000000;
}

void PCSX::MDEC::deserialize(const SaveStateWrapper* w) {
    using namespace SaveStates;
    auto& mdecSave = w->state.get<MDECField>();

    if (mdecSave.get<MDECChipVersion>().value == 1) {
        uint8_t chip[sizeof(m_state)];
        mdecSave.get<MDECChip>().copyTo(chip);
        memcpy(&m_state, chip, sizeof(chip));
        sanitizeState();
    } else {
        alignas(4) uint8_t macroblock[768];
        mdecSave.get<MDECBlockBuffer>().copyTo(macroblock);
        const uint32_t taken = mdecSave.get<MDECBlockBufferPos>().value;
        restoreOldState(mdecSave.get<MDECReg0>().value, mdecSave.get<MDECReg1>().value,
                        (mdecSave.get<MDECRl>().value + 0x100000) & ~1,
                        (mdecSave.get<MDECRlEnd>().value + 0x100000) & ~1, taken < sizeof(macroblock) ? taken : 0,
                        macroblock, mdecSave.get<MDECDMAADR>().value, mdecSave.get<MDECDMABCR>().value);
    }
    // Fields 12-15 were added without a version bump. A state from before them
    // deserialises zero elements into the repeated fields, which would otherwise
    // leave all-zero quant tables and a zero scale matrix. Those emulators always
    // decoded with the standard matrix; the raw quant tables are recovered from
    // the cached ones, which do carry whatever the game uploaded. The standard
    // tables go in first, since they include quant tables the cached ones replace.
    const bool oldState = mdecSave.get<MDECQTY>().count == 0 || mdecSave.get<MDECQTUV>().count == 0 ||
                          mdecSave.get<MDECScaleTable>().count == 0;
    if (oldState) standardTables_init();
    if (oldState) {
        int iqY[64], iqUV[64];
        for (unsigned i = 0; i < 64; i++) {
            iqY[i] = mdecSave.get<MDECIQY>().value[i].value;
            iqUV[i] = mdecSave.get<MDECIQUV>().value[i].value;
        }
        qtab_fromIqtab(m_tables.qtY, iqY);
        qtab_fromIqtab(m_tables.qtUV, iqUV);
        return;
    }
    for (unsigned i = 0; i < 64; i++) {
        m_tables.qtY[i] = static_cast<uint8_t>(mdecSave.get<MDECQTY>().value[i].value);
        m_tables.qtUV[i] = static_cast<uint8_t>(mdecSave.get<MDECQTUV>().value[i].value);
        m_tables.scale[i] = static_cast<int16_t>(mdecSave.get<MDECScaleTable>().value[i].value);
    }
    // Not serialised: an all-zero matrix is what a console holds before MDEC(3).
    scaleTableUploaded =
        std::any_of(std::begin(m_tables.scale), std::end(m_tables.scale), [](int16_t v) { return v != 0; });
    warnedNoScaleTable = false;
}

// The hblank count at which states without CountersBeam raised the vblank IRQ and presented the
// frame, NTSC and PAL.
static constexpr uint32_t kOldVBlankStart[] = {243, 256};

void PCSX::Counters::deserialize(const SaveStateWrapper* w) {
    using namespace SaveStates;
    auto& counters = w->state.get<CountersField>();
    for (unsigned i = 0; i < CounterQuantity; i++) {
        m_rcnts[i].mode = counters.get<Rcnts>().value[i].get<RcntMode>().value;
        m_rcnts[i].target = counters.get<Rcnts>().value[i].get<RcntTarget>().value;
        m_rcnts[i].rate = std::max<uint32_t>(counters.get<Rcnts>().value[i].get<RcntRate>().value, 1);
        m_rcnts[i].irq = counters.get<Rcnts>().value[i].get<RcntIRQ>().value;
        m_rcnts[i].counterState = counters.get<Rcnts>().value[i].get<RcntCounterState>().value;
        m_rcnts[i].irqState = counters.get<Rcnts>().value[i].get<RcntIRQState>().value;
        m_rcnts[i].cycle = counters.get<Rcnts>().value[i].get<RcntCycle>().value;
        m_rcnts[i].cycleStart = counters.get<Rcnts>().value[i].get<RcntCycleStart>().value;
        m_rcnts[i].gateStarted = counters.get<Rcnts>().value[i].get<RcntGateStarted>().value;
        // Older states carry no denominator: their rates are whole cycles.
        m_rcnts[i].rateDen = std::max<uint32_t>(counters.get<Rcnts>().value[i].get<RcntRateDen>().value, 1);
        m_rcnts[i].startFrac = counters.get<Rcnts>().value[i].get<RcntStartFrac>().value;
        m_rcnts[i].blankEnd = counters.get<Rcnts>().value[i].get<RcntBlankEnd>().value;
        m_rcnts[i].holdFrom = counters.get<Rcnts>().value[i].get<RcntHoldFrom>().value;
    }
    m_hSyncCount = counters.get<HSyncCount>().value;
    m_psxNextCounter = counters.get<PSXNextCounter>().value;
    const uint32_t beam = counters.get<CountersBeam>().value;
    m_frameEnd = static_cast<FrameEnd>(std::min((beam >> 4) & 3, static_cast<uint32_t>(FrameEnd::Missed)));
    if (beam & 1) {
        m_lastLine = beam & 2;
        m_inVBlank = beam & 4;
        m_framePresented = beam & 8;
    } else {
        // A pre-CountersBeam state stored the hblank count of the old fixed-length model and no beam
        // flags. Derive the flags from that count against the current range; they re-converge within
        // a frame once the counters start running. The field flag is worked out below.
        auto& gpu = PCSX::g_emulator->m_gpu;
        const auto [y1, y2] = gpu->verticalRange();
        const uint32_t mode = gpu->getStatusControl(8);
        const bool pal = mode & 0x08;
        const uint32_t frame = (mode & 0x20) ? (pal ? 313 : 263) : (pal ? 314 : 263);
        m_inVBlank = (m_hSyncCount < y1) || (m_hSyncCount >= y2);
        m_lastLine = m_hSyncCount + 1 >= frame;
        // Those builds presented each frame on the hblank count's fixed vblank line. Once past it,
        // the frame is presented, so neither this frame's Y2 nor its wrap presents it again; before
        // it, the next Y2 or wrap does.
        m_framePresented =
            m_hSyncCount >= kOldVBlankStart[PCSX::g_emulator->settings.get<PCSX::Emulator::SettingVideo>()];
    }
    calculateHsync();
    if (!(beam & 1)) {
        // In 480i a pre-CountersBeam state reported the parity of the vblanks it counted, flipped by
        // field_flags bit 1 and turned over on the frame's last line before Y2, with its hblank count
        // taken from a fixed vblank line. Keep the field it reported at the saved position.
        auto& gpu = PCSX::g_emulator->m_gpu;
        const uint32_t mode = gpu->getStatusControl(8);
        if (mode & 0x20) {
            const auto video = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingVideo>();
            const uint32_t total = m_HSyncTotal[video];
            const uint32_t sinceVBlank = (m_hSyncCount % total + total - kOldVBlankStart[video]) % total;
            const bool flipped = w->state.get<GPUField>().get<GPUFieldFlags>().value & 2;
            const bool field = ((counters.get<FieldCount>().value & 1) == 0) != flipped;
            const uint32_t frame = ((mode & 0x08) ? 312 : 262) + (field ? 1 : 0);
            const uint32_t lastLine = frame - 1 - std::min(gpu->verticalRange().second, frame - 1);
            gpu->m_fieldFlag = (sinceVBlank >= lastLine) ? !field : field;
        }
    }
    // The line in flight keeps its saved length, and the remainder carries on from where it was,
    // so a restored state replays the same hblank times. A state saved before the remainder was
    // stored loads it as 0.
    m_lineRemainder = counters.get<LineRemainder>().value % m_lineDen;
    const uint64_t lineStart = m_rcnts[3].cycleStart;
    const uint64_t blankEnd = hblankEnd(lineStart);
    m_noHblankFrom = ((blankEnd == lineStart) || (blankEnd == kEndlessBlank)) ? lineStart : 0;
    // Older states stopped a counter waiting for its gate with an infinite rate instead of a hold.
    for (unsigned i = 0; i < 2; i++) {
        if ((m_rcnts[i].rate != 0xffffffff) || m_rcnts[i].holdFrom) continue;
        m_rcnts[i].holdFrom = std::max<uint64_t>(m_rcnts[i].cycleStart, 1);
        m_rcnts[i].rate = 1;
    }
    // Recalculate rates from mode registers (handles overclock changes and dotclock). A state saved
    // without a rate denominator keeps its whole-cycle timer 0 rate, which its saved timing uses.
    const bool legacyTimer0 = counters.get<Rcnts>().value[0].get<RcntRateDen>().value == 0;
    for (unsigned i = 0; i < 3; i++) {
        if (i == 0 && legacyTimer0) continue;
        recalculateRate(i);
    }

    m_audioFrames = g_emulator->m_spu->getCurrentFrames();
}
