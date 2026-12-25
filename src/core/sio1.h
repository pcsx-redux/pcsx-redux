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

#include <stdint.h>

#include <array>
#include <chrono>
#include <compare>
#include <deque>
#include <optional>
#include <string>

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/siobaudtimer.h"
#include "support/file.h"
#include "support/protobuf.h"

#define SIO1_PB_VERSION (1)

namespace PCSX {

struct SaveStateWrapper;

struct SIO1Registers {
    uint32_t data;
    uint32_t status;
    uint16_t mode;
    uint16_t control;
    uint16_t baud;
    uint16_t guizmo;
};

typedef Protobuf::Field<Protobuf::Bool, TYPESTRING("dxr"), 1> FlowControlDXR;
typedef Protobuf::Field<Protobuf::Bool, TYPESTRING("xts"), 2> FlowControlXTS;
typedef Protobuf::Message<TYPESTRING("FlowControl"), FlowControlDXR, FlowControlXTS> FlowControl;
typedef Protobuf::MessageField<FlowControl, TYPESTRING("flow_control"), 2> FlowControlField;
typedef Protobuf::Field<Protobuf::Bytes, TYPESTRING("data"), 1> DataTransferData;
typedef Protobuf::Message<TYPESTRING("DataTransfer"), DataTransferData> DataTransfer;
typedef Protobuf::MessageField<DataTransfer, TYPESTRING("data_transfer"), 1> DataTransferField;
// Where the sender is, in its own CPU cycles, and the last value it got from the other side. A message with "only"
// set is nothing but that. Older versions take one for a change of the lines, so they get none: the first message
// of a connection has a clock beside the lines, and whoever sees one there may send them.
typedef Protobuf::Field<Protobuf::UInt64, TYPESTRING("value"), 1> PeerClockValue;
typedef Protobuf::Field<Protobuf::UInt64, TYPESTRING("echo"), 2> PeerClockEcho;
typedef Protobuf::Field<Protobuf::Bool, TYPESTRING("only"), 3> PeerClockOnly;
typedef Protobuf::Message<TYPESTRING("PeerClock"), PeerClockValue, PeerClockEcho, PeerClockOnly> PeerClock;
typedef Protobuf::MessageField<PeerClock, TYPESTRING("peer_clock"), 3> PeerClockField;
typedef Protobuf::Message<TYPESTRING("SIOPayload"), DataTransferField, FlowControlField, PeerClockField> SIOPayload;

// SIO1Info Message for future use
typedef Protobuf::Field<Protobuf::UInt32, TYPESTRING("version_number"), 1> SIO1Version;
typedef Protobuf::MessageField<SIO1Version, TYPESTRING("sio1_version"), 1> SIO1VersionField;
typedef Protobuf::Message<TYPESTRING("SIO1Version"), SIO1VersionField> SIO1Info;

class SIO1 {
    /*
     * TODO:
     * Add/verify cases for all R/W functions exist in psxhw.cpp
     */

  public:
    enum class SIO1Mode { Raw, Protobuf };
    SIO1Mode m_sio1Mode = SIO1Mode::Protobuf;
    SIO1Mode getSIO1Mode() { return m_sio1Mode; }
    void scheduledCallback();

    void poll();

    void reset() {
        if (m_sio1fifo.isA<Fifo>()) m_sio1fifo.asA<Fifo>()->reset();
        applyLineStates(true);
        m_regs.data = 0;
        m_regs.status = SR_TXRDY | SR_TXRDY2 | peerLines();
        m_regs.mode = 0;
        m_regs.control = 0;
        m_regs.baud = 0;
        m_baudTimer.load(g_emulator->m_cpu->m_regs.cycle);
        clearLine();
        m_lineIdle = true;
        m_heldByte.reset();
        initialMessage = true;
        g_emulator->m_cpu->unschedule(Schedule::SIO1);
    }

    void stopSIO1Connection() {
        startConnection();
        if (m_sio1fifo.isA<Fifo>()) {
            m_sio1fifo.asA<Fifo>()->reset();
        } else if (m_sio1fifo) {
            m_sio1fifo.reset();
        }
        if (m_fifo) m_fifo.reset();
    }

    void setFifo(IO<File> newFifo) {
        if (m_sio1Mode == SIO1Mode::Raw) {
            m_sio1fifo = newFifo;
        } else {
            startConnection();
            m_fifo = newFifo;
            m_sio1fifo.setFile(new Fifo());
            // The last peer may have left in the middle of a message.
            m_decodeState = READ_SIZE;
            messageSize = 0;
        }
    }

    // Out-of-lined: the asA<UvFifo>() downcast was the only thing in this header
    // needing uvfile.h, and through it <uv.h> and libcurl, for all 8 includers.
    bool connecting();

    bool fifoError() {
        if (m_sio1Mode == SIO1Mode::Raw) {
            // A peer that only shut down its sending side still closes the fifo, but the bytes
            // it sent before that stay readable until eof().
            return (!m_sio1fifo || m_sio1fifo->failed() || m_sio1fifo->eof());
        } else {
            return (!m_fifo || m_fifo->failed() || m_fifo->eof() || m_fifo->isClosed());
        }
    }

    uint8_t readBaud8() { return m_regs.baud; }
    uint16_t readBaud16() { return m_regs.baud; }

    uint8_t readCtrl8() { return m_regs.control; }
    uint16_t readCtrl16() { return m_regs.control; }

    uint8_t readData8();
    uint16_t readData16();
    uint32_t readData32();

    uint8_t readMode8() { return m_regs.mode; }
    uint16_t readMode16() { return m_regs.mode; }

    uint8_t readStat8();
    uint16_t readStat16();
    uint32_t readStat32();

    uint8_t readGuizmo8() { return m_regs.guizmo; }
    uint16_t readGuizmo16() { return m_regs.guizmo; }
    uint32_t readGuizmo32() { return ((uint32_t)m_regs.guizmo) | ((uint32_t)m_regs.baud << 16); }

    void writeBaud8(uint8_t v) { writeBaud16(v); }
    void writeBaud16(uint16_t v);

    void writeCtrl8(uint8_t v) { writeCtrl16(v); }
    void writeCtrl16(uint16_t v);

    void writeData8(uint8_t v);

    void writeMode8(uint8_t v) { writeMode16(v); };
    void writeMode16(uint16_t v);

    void writeStat8(uint8_t v) { writeStat32(v); }
    void writeStat16(uint16_t v) { writeStat32(v); }
    void writeStat32(uint32_t v);

    void writeGuizmo(uint16_t v);

    void receiveCallback();
    void receiveFromLine();
    void sio1StateMachine();

    // The registers and the interrupt delay. Not the connection, nor what is on its way over it:
    // the receive buffer, and a byte the transmitter still holds.
    void serialize(SaveStateWrapper *);
    void deserialize(const SaveStateWrapper *);

    SIO1Registers m_regs;

  private:
    SIOBaudTimer m_baudTimer;
    uint32_t baudTimerField();

    static constexpr uint64_t c_defaultCycleCount = 2352;  // Cycles for 115200 baud
    static constexpr uint64_t c_defaultBaudRate = 115200;

    uint8_t messageSize = 0;
    uint64_t m_cycleCount = c_defaultCycleCount;
    uint64_t m_baudRate = c_defaultBaudRate;
    bool initialMessage = true;
    // Bytes the peer has sent that have not reached the receive FIFO yet, and the cycle the next
    // one is complete. Part of the connection, so not in save states.
    std::string m_line;
    uint64_t m_nextCharacter = 0;
    // How many bytes have left m_line, one way or the other.
    uint64_t m_lineCount = 0;
    void clearLine() {
        m_lineCount += m_line.size();
        m_line.clear();
    }
    // Changes of the peer's DTR and RTS. Each one is due when m_lineCount has reached what it was sent after, or
    // when no byte has moved for a while, for a game that waits for the change before it reads those bytes.
    struct LineState {
        uint64_t after;
        uint64_t arrived;
        bool dsr;
        bool cts;
    };
    std::deque<LineState> m_lineStates;
    bool lineStateDue() { return !m_lineStates.empty() && (m_lineStates.front().after <= m_lineCount); }
    void applyLineStates(bool all);
    // The last cycle at which a byte left m_line, and the one of the last change of DSR or CTS.
    uint64_t m_lineMoved = 0;
    uint64_t m_lineChanged = 0;
    // The program has read STAT since then.
    bool m_lineSeen = false;
    // Nothing has been on the line, or nothing could be received, since the last byte.
    bool m_lineIdle = true;
    // The last cycle at which the FIFO had room, or RTS was clear; with RXEN clear, when bytes began to wait.
    uint64_t m_lastRead = 0;
    static constexpr uint64_t c_pollCycles = 2200;
    // For waitForPeer(): the last read of STAT, how many made a loop, and whether the peer has said
    // nothing since a wait. Before its first word there is nothing to wait for either.
    static constexpr uint64_t c_statLoopCycles = 500;
    static constexpr unsigned c_statLoopReads = 8;
    uint64_t m_lastStatRead = 0;
    unsigned m_statReads = 0;
    bool m_waitedInVain = true;
    static constexpr unsigned c_waits = 4;
    unsigned m_waitsLeft = 0;
    // Two consoles on a cable run side by side, and games count on it. So both sides tell each other how far they
    // are, and the one that is ahead waits. All of these are in cycles.
    uint64_t m_clock = 0;
    uint64_t m_clockUpdated = 0;
    uint64_t m_peerClock = 0;
    // The peer sends its clock; it has stopped doing so, being paused for instance, and isn't waited for.
    bool m_peerHasClock = false;
    bool m_peerSilent = false;
    // It has spoken again: once everything it sent is read, both go on from the clock of the one behind.
    bool m_alignClocks = false;
    unsigned m_linesSinceClock = 0;
    // Where the last byte or change of a line went either way. For a while after that both stay closer together.
    uint64_t m_lastTraffic = 0;
    bool inTraffic();
    // A clock on its way to the peer and back, and how long the last ones took.
    uint64_t m_probe = 0;
    std::chrono::steady_clock::time_point m_probeSent;
    std::array<std::chrono::nanoseconds, 16> m_roundTrips = {};
    unsigned m_roundTripCount = 0;
    // Counts the messages that were more than a clock.
    uint64_t m_messages = 0;
    void updateClock();
    void sendClock();
    void receiveClock(const PeerClock &clock);
    void receiveMessages();
    // What the program does: nothing on the line, a read of STAT, or a write to DATA.
    enum class Pace { Line, Stat, Data };
    uint64_t allowedLead(Pace pace);
    void waitForClock(Pace pace);
    // The cycles at which STAT.0 and STAT.2 rise for the byte being sent.
    uint64_t m_transmitReady = 0;
    uint64_t m_transmitEnd = 0;
    // A written byte that can't start yet: TXEN or CTS is clear, or the byte before it is going out.
    std::optional<uint8_t> m_heldByte;
    bool m_heldWithTxEnabled = false;
    SIOPayload makeDataMessage(std::string &&data);
    SIOPayload makeFlowControlMessage();
    std::string encodeMessage(SIOPayload message);
    void transmitByte(uint8_t byte);
    void updateTransmitter();
    void waitForPeer();
    // Forget whatever the last connection left behind.
    void startConnection();
    // DSR and CTS are the peer's to set, so a reset or a save state doesn't touch them. They read
    // as on when there is no peer.
    uint32_t peerLines() { return m_fifo ? (m_regs.status & (SR_DSR | SR_CTS)) : (SR_DSR | SR_CTS); }
    uint64_t characterCycles();
    void sendFlowControlMessage();
    void transmitMessage(std::string &&message);
    void decodeMessage();
    void processMessage(SIOPayload payload);
    void calcCycleCount();

    struct flowControl {
        bool dxr;
        bool xts;
        auto operator<=>(const flowControl &) const = default;
    };

    flowControl m_flowControl = {};
    flowControl m_prevFlowControl = {};

    inline void pollFlowControl() {
        m_flowControl.dxr = (m_regs.control & CR_DTR);
        m_flowControl.xts = (m_regs.control & CR_RTS);
    }

    inline void setDsr(bool value) {
        if (value) {
            m_regs.status |= SR_DSR;
        } else {
            m_regs.status &= ~SR_DSR;
        }
    }
    inline void setCts(bool value) {
        if (value) {
            m_regs.status |= SR_CTS;
        } else {
            m_regs.status &= ~SR_CTS;
        }
    }

    enum {
        // Status Flags
        SR_TXRDY = 0x0001,
        SR_RXRDY = 0x0002,   // RX_NOTEMPTY
        SR_TXRDY2 = 0x0004,  // TX_RDY2
        SR_PARITYERR = 0x0008,
        SR_RXOVERRUN = 0x0010,
        SR_FRAMINGERR = 0x0020,
        SR_SYNCDETECT = 0x0040,
        SR_DSR = 0x0080,
        SR_CTS = 0x0100,
        SR_IRQ = 0x0200,
    };

    enum {
        // Control Flags
        CR_TXEN = 0x0001,
        CR_DTR = 0x0002,
        CR_RXEN = 0x0004,
        CR_TXOUTLVL = 0x0008,
        CR_ACK = 0x0010,
        CR_RTS = 0x0020,
        CR_RESET = 0x0040,  // RESET INT?
        CR_UNKNOWN = 0x0080,
        CR_RXIRQMODE = 0x0100,  // FIFO byte count, need to implement
        CR_TXIRQEN = 0x0400,
        CR_RXIRQEN = 0x0800,
        CR_DSRIRQEN = 0x1000,
    };

    enum {
        // I_STAT
        IRQ8_SIO = 0x100
    };

    int m_reloadFactor[4] = {0, 1, 16, 64};

    enum { READ_SIZE, READ_MESSAGE } m_decodeState = READ_SIZE;

    inline void scheduleInterrupt(uint32_t eCycle) { g_emulator->m_cpu->schedule(Schedule::SIO1, eCycle); }

    void updateStat();
    // What STAT reads right now: the stored value, with RXRDY following the receive buffer.
    uint32_t currentStatus();
    void loadResetValues();
    bool transmitInterruptPending();
    bool receiveInterruptPending();
    bool dsrInterruptPending();
    void raiseInterrupt();

    IO<File> m_fifo;
    IO<File> m_sio1fifo;
};
}  // namespace PCSX
