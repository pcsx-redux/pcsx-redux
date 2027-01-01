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

#include "core/sio1.h"

#include <algorithm>
#include <chrono>
#include <thread>

#include "support/uvfile.h"

using namespace std::chrono_literals;

PCSX::SIOPayload PCSX::SIO1::makeFlowControlMessage() {
    return SIOPayload{
        DataTransfer{},
        FlowControl{m_flowControl.dxr, m_flowControl.xts},
        PeerClock{},
    };
}

PCSX::SIOPayload PCSX::SIO1::makeDataMessage(std::string &&data) {
    return SIOPayload{
        DataTransfer{
            DataTransferData{std::move(data)},
        },
        FlowControl{},
        PeerClock{},
    };
}

bool PCSX::SIO1::connecting() {
    // m_fifo is an IO<File> and is only ever a UvFifo once a socket backend has
    // handed one over, so asA can legitimately come back empty.
    auto fifo = m_fifo.asA<UvFifo>();
    return fifo && fifo->isConnecting();
}

void PCSX::SIO1::transmitMessage(std::string &&message) {
    if (fifoError()) return;
    m_waitsLeft = c_waits;
    updateClock();
    m_lastTraffic = m_clock;

    message.insert(message.begin(), char(message.size()));
    m_fifo->write(std::move(message));
}

std::string PCSX::SIO1::encodeMessage(SIOPayload message) {
    Protobuf::OutSlice outslice;
    message.serialize(&outslice);
    return std::string(outslice.finalize());
}

void PCSX::SIO1::sendFlowControlMessage() {
    if (fifoError() || connecting()) return;

    pollFlowControl();
    if (!initialMessage) {
        if (m_flowControl == m_prevFlowControl) return;
    }
    m_prevFlowControl = m_flowControl;

    SIOPayload payload = makeFlowControlMessage();
    if (initialMessage) {
        updateClock();
        payload.get<PeerClockField>().get<PeerClockValue>().value = m_clock;
    }
    std::string message = encodeMessage(payload);
    transmitMessage(std::move(message));

    if (initialMessage) {
        g_system->printf("%s", _("SIO1 client connected\n"));
        initialMessage = false;
    }
}

void PCSX::SIO1::decodeMessage() {
    std::string message = m_fifo->readString(messageSize);

    SIOPayload payload;
    Protobuf::InSlice inslice(reinterpret_cast<const uint8_t *>(message.data()), message.size());
    try {
        payload.deserialize(&inslice, 0);
    } catch (...) {
        g_system->message(
            "%s",
            _("SIO1 TCP session closing due to unreliable connection.\nRestart SIO1 server/client and try again."));
        g_system->log(LogClass::SIO1, "SIO1 TCP session closing due to unreliable connection\n");
        stopSIO1Connection();
        return;
    }
    m_waitedInVain = false;
    processMessage(payload);
}

void PCSX::SIO1::processMessage(SIOPayload payload) {
    const auto &clock = payload.get<PeerClockField>();
    if (clock.get<PeerClockValue>().value != 0) receiveClock(clock);
    if (clock.get<PeerClockOnly>().value) return;
    m_messages++;
    updateClock();
    m_lastTraffic = m_clock;
    if (!payload.get<DataTransferField>().get<DataTransferData>().hasData()) {
        // It comes after the bytes sent before it, however many of those are still on their way.
        m_lineStates.push_back({m_lineCount + m_line.size(), g_emulator->m_cpu->m_regs.cycle,
                                payload.get<FlowControlField>().get<FlowControlDXR>().value,
                                payload.get<FlowControlField>().get<FlowControlXTS>().value});
        applyLineStates(false);
    } else {
        // The peer sent this when its CTS, our RTS, allowed it. What RTS says by the time the
        // message gets here is no reason to lose it.
        if (m_line.empty()) {
            m_lineIdle = true;
            if (!(m_regs.control & CR_RXEN)) m_lastRead = g_emulator->m_cpu->m_regs.cycle;
        }
        m_line += payload.get<DataTransferField>().get<DataTransferData>().value;
        receiveFromLine();
    }
}

// With all, for a reset: where the lines are in the end, and nothing that follows from it.
void PCSX::SIO1::applyLineStates(bool all) {
    if (all && !m_lineStates.empty()) {
        setDsr(m_lineStates.back().dsr);
        setCts(m_lineStates.back().cts);
        m_lineStates.clear();
        return;
    }
    const uint64_t cycle = g_emulator->m_cpu->m_regs.cycle;
    // The cycle counter can jump back.
    m_lineMoved = std::min(m_lineMoved, cycle);
    if (m_lineChanged > cycle) m_lineChanged = 0;
    while (!m_lineStates.empty()) {
        auto &arrived = m_lineStates.front().arrived;
        arrived = std::min(arrived, cycle);
        const uint64_t limit = characterCycles() + g_emulator->m_psxClockSpeed / 30;
        const bool late = (cycle - std::max(m_lineMoved, arrived)) > limit;
        if (!lineStateDue() && !late) return;
        const auto state = m_lineStates.front();
        const uint32_t lines = (state.dsr ? SR_DSR : 0) | (state.cts ? SR_CTS : 0);
        if ((m_regs.status & (SR_DSR | SR_CTS)) != lines) {
            // Two changes that came at once: a program that polls STAT has to see the first one too.
            if (m_lineChanged && ((cycle - m_lineChanged) < c_statLoopCycles)) return;
            m_lineChanged = cycle;
        }
        m_lineStates.pop_front();
        setDsr(state.dsr);
        setCts(state.cts);
        // No byte starts here: the next message can turn CTS off again. The callers do that when they know them all.
        if (dsrInterruptPending()) raiseInterrupt();
    }
}

// A message brings its bytes all at once, a cable brings one per character time. Bytes past the
// eighth unread one wait on the line instead of overrunning the FIFO: the two emulators don't run
// in lockstep, so the peer can be well ahead without the game being slow to read. A game that has
// left a full FIFO alone for a quarter of a second without clearing RTS isn't reading: then it is
// an overrun, and as on the console the FIFO keeps its first seven bytes and the last one received.
void PCSX::SIO1::receiveFromLine() {
    applyLineStates(false);
    auto fifo = m_sio1fifo.asA<Fifo>();
    if (!fifo || m_line.empty()) return;
    const uint64_t cycle = g_emulator->m_cpu->m_regs.cycle;
    const uint64_t character = characterCycles();
    const uint64_t quarterSecond = g_emulator->m_psxClockSpeed / 4;
    if (m_nextCharacter > cycle + character) m_nextCharacter = cycle + character;
    if (m_lastRead > cycle) m_lastRead = cycle;
    if (!(m_regs.control & CR_RXEN)) {
        // On a cable these would be lost. But a game that clears RXEN between two reads counts on
        // the peer taking its time, and here a peer that is ahead has already sent the next part.
        if ((cycle - m_lastRead) > quarterSecond) clearLine();
        m_lineIdle = true;
        return;
    }
    if (!(m_regs.control & CR_RTS)) m_lastRead = cycle;
    if (fifo->size() < 8) {
        m_lastRead = cycle;
        // After a pause the character times count from here.
        if (m_lineIdle) m_nextCharacter = std::max(m_nextCharacter, cycle);
        m_lineIdle = false;
    } else if ((cycle - m_lastRead) > quarterSecond) {
        uint8_t bytes[8];
        fifo->read(bytes, 8);
        bytes[7] = m_line.back();
        PCSX::Slice kept;
        kept.copy(bytes, 8);
        fifo->pushSlice(std::move(kept));
        clearLine();
        m_regs.status |= SR_RXOVERRUN;
        return;
    }
    while (!m_line.empty() && !lineStateDue() && (m_nextCharacter <= cycle) && (fifo->size() < 8)) {
        PCSX::Slice byte;
        byte.copy(m_line.data(), 1);
        m_line.erase(0, 1);
        m_lineCount++;
        m_lineMoved = cycle;
        fifo->pushSlice(std::move(byte));
        m_waitsLeft = c_waits;
        // Catch up on what one scanline, the polling period, can hide, and on no more than that.
        m_nextCharacter = std::max(m_nextCharacter, cycle - std::min(cycle, c_pollCycles)) + character;
        receiveCallback();
        applyLineStates(false);
    }
    if (fifo->size() >= 8) m_lineIdle = true;
}

uint64_t PCSX::SIO1::characterCycles() {
    const unsigned factor = std::max(1, m_reloadFactor[m_regs.mode & 0x3]);
    const unsigned halfBits = 2 * (1 + 5 + ((m_regs.mode >> 2) & 0x3) + ((m_regs.mode >> 4) & 0x1)) +
                              std::max(2, ((m_regs.mode >> 6) & 0x3) + 1);
    return std::max<uint64_t>(1, uint64_t(m_regs.baud) * factor * halfBits / 2);
}

void PCSX::SIO1::sio1StateMachine() {
    // Not fifoError(): what a peer sent before it closed the connection still counts.
    if (!m_fifo || m_fifo->failed()) return;

    switch (m_decodeState) {
        case READ_SIZE:
            while (m_fifo->size() >= 1) {
                messageSize = m_fifo->byte();
                m_decodeState = READ_MESSAGE;
                case READ_MESSAGE:
                    if (m_fifo->size() < messageSize) return;
                    decodeMessage();
                    m_decodeState = READ_SIZE;
                    if (!m_fifo) return;
            }
    }
}

void PCSX::SIO1::scheduledCallback() { updateTransmitter(); }

void PCSX::SIO1::startConnection() {
    m_decodeState = READ_SIZE;
    messageSize = 0;
    initialMessage = true;
    m_waitedInVain = true;
    m_clock = 1;
    m_lastTraffic = 0;
    // A client starts before there is a CPU.
    m_clockUpdated = 0;
    m_peerHasClock = false;
    m_peerSilent = false;
    m_alignClocks = false;
    m_probe = 0;
    m_roundTripCount = 0;
    m_line.clear();
    m_lineIdle = true;
    m_lineStates.clear();
    // With nothing on the other end the console reads both of these as on. The byte that waited
    // for CTS goes out, to nobody.
    m_regs.status |= SR_DSR | SR_CTS;
    if (m_heldByte) m_regs.status |= SR_TXRDY;
    m_heldByte.reset();
}

void PCSX::SIO1::poll() {
    if (m_sio1Mode == SIO1Mode::Raw) {
        if (!fifoError() && (m_sio1fifo->size() >= 1)) receiveCallback();
        return;
    }
    const bool gone = m_fifo && fifoError();
    receiveMessages();
    if (gone) {
        // What the peer sent before it left still has to reach the program.
        std::string line = std::move(m_line);
        startConnection();
        m_line = std::move(line);
        m_fifo.reset();
    }
    // A new peer, a reset or a save state can leave the other side with old values.
    sendFlowControlMessage();
    updateClock();
    // One in a frame for a peer that may not read them.
    if (++m_linesSinceClock >= (m_peerSilent ? 300 : inTraffic() ? 2 : 8)) sendClock();
    waitForClock(Pace::Line);
    waitForHeldByte();
    receiveFromLine();
    updateTransmitter();
    if (receiveInterruptPending() || dsrInterruptPending()) raiseInterrupt();
}

uint32_t PCSX::SIO1::readData(bool wholeWord) {
    updateStat();
    if (m_sio1fifo && !m_sio1fifo->eof() && (m_regs.status & SR_RXRDY)) {
        const size_t count = wholeWord ? 4 : 1;
        uint8_t bytes[4] = {};
        size_t known = 0;
        if (auto fifo = m_sio1fifo.asA<Fifo>()) {
            const std::string waiting = fifo->contents();
            known = std::min<size_t>(waiting.size(), 4);
            memcpy(bytes, waiting.data(), known);
            fifo->read(bytes, std::min(count, known));
        } else {
            // Nobody can look ahead in a raw connection.
            known = std::max<ssize_t>(m_sio1fifo->read(bytes, count), 0);
        }
        // The free entries all hold the last byte.
        for (size_t i = std::max<size_t>(known, 1); i < 4; i++) bytes[i] = bytes[i - 1];
        m_regs.data = bytes[0] | bytes[1] << 8 | bytes[2] << 16 | uint32_t(bytes[3]) << 24;
        g_emulator->m_mem->writeHardwareRegister<0x1050>(m_regs.data);
    }
    updateStat();
    return m_regs.data;
}

// A program that reads STAT over and over is waiting for the peer, and gives up after a time that
// is ample for a cable and is not for an answer that has to come out of another process. So let the
// emulated time stand still until something comes in. The peer may be drawing or sleeping until its
// next frame, so that can take a few frames. If nothing came, don't wait again before it speaks up,
// and wait a few times at most for every byte that comes in and everything sent out: a peer that
// only plays with its lines is no reason to stop.
void PCSX::SIO1::waitForPeer() {
    const uint64_t cycle = g_emulator->m_cpu->m_regs.cycle;
    const bool loop = (cycle - m_lastStatRead) < c_statLoopCycles;
    m_lastStatRead = cycle;
    if ((m_sio1Mode != SIO1Mode::Protobuf) || fifoError()) return;
    if (m_peerHasClock && !m_peerSilent) {
        receiveMessages();
        updateClock();
        waitForClock(Pace::Stat);
        waitForHeldByte();
        return;
    }
    if (m_fifo->size() == 0) {
        m_statReads = loop ? m_statReads + 1 : 0;
        if (!m_line.empty() || !m_lineStates.empty()) return;
        if ((m_statReads < c_statLoopReads) || !(m_regs.status & SR_TXRDY2)) return;
        if (m_waitedInVain || (m_waitsLeft == 0) || (m_sio1fifo->size() > 0)) return;
        m_waitsLeft--;
        const auto end = std::chrono::steady_clock::now() + 100ms;
        while ((m_fifo->size() == 0) && !fifoError() && (std::chrono::steady_clock::now() < end)) {
            std::this_thread::sleep_for(20us);
        }
        if (m_fifo->size() == 0) {
            m_waitedInVain = true;
            return;
        }
    }
    m_statReads = 0;
    sio1StateMachine();
}

void PCSX::SIO1::updateClock() {
    const uint64_t cycle = g_emulator->m_cpu->m_regs.cycle;
    // A save state moves the cycle counter either way.
    if ((cycle > m_clockUpdated) && ((cycle - m_clockUpdated) < (g_emulator->m_psxClockSpeed / 10))) {
        m_clock += cycle - m_clockUpdated;
    }
    m_clockUpdated = cycle;
}

void PCSX::SIO1::sendClock() {
    m_linesSinceClock = 0;
    if (!m_peerHasClock || fifoError()) return;
    if (m_probe == 0) {
        m_probe = m_clock;
        m_probeSent = std::chrono::steady_clock::now();
    }
    SIOPayload payload;
    auto &clock = payload.get<PeerClockField>();
    clock.get<PeerClockValue>().value = m_clock;
    clock.get<PeerClockEcho>().value = m_peerClock;
    clock.get<PeerClockOnly>().value = true;
    std::string message = encodeMessage(payload);
    message.insert(message.begin(), char(message.size()));
    m_fifo->write(std::move(message));
}

void PCSX::SIO1::receiveClock(const PeerClock &clock) {
    m_peerClock = clock.get<PeerClockValue>().value;
    if (!m_peerHasClock) {
        // Both sides do this, and so start from the lower one of the two.
        m_clock = std::min(m_clock, m_peerClock);
        m_peerHasClock = true;
        m_peerSilent = false;
    } else if (m_peerSilent) {
        m_peerSilent = false;
        m_alignClocks = true;
    }
    // An echo from before the clocks were aligned can be ahead of ours.
    const uint64_t echo = clock.get<PeerClockEcho>().value;
    if ((m_probe != 0) && (echo >= m_probe) && (echo <= m_clock)) {
        m_roundTrips[m_roundTripCount++ % m_roundTrips.size()] = std::chrono::steady_clock::now() - m_probeSent;
        m_probe = 0;
    }
}

void PCSX::SIO1::receiveMessages() {
    sio1StateMachine();
    if (!m_alignClocks) return;
    m_alignClocks = false;
    m_clock = std::min(m_clock, m_peerClock);
    m_probe = 0;
}

// Raging Skies answers a packet at once, and sends its own again after half a millisecond without an answer.
bool PCSX::SIO1::inTraffic() {
    m_lastTraffic = std::min(m_lastTraffic, m_clock);
    return (m_clock - m_lastTraffic) < (g_emulator->m_psxClockSpeed / 200);
}

// A millisecond, a fifth of it while there is traffic, or what the emulator runs through while a clock goes to the
// peer and back: with less than that a slow connection would slow both sides down. This is also how late an answer
// can seem to come, so a round trip of less than half a millisecond doesn't count. The shortest of the last ones,
// since a peer can be slow to answer. A read of STAT is what a program answers to, so that gets less, and before a
// byte is written every change of the lines up to then has to be known, on a local network at least.
uint64_t PCSX::SIO1::allowedLead(Pace pace) {
    std::chrono::nanoseconds trip = 0ns;
    const size_t count = std::min<size_t>(m_roundTripCount, m_roundTrips.size());
    if (count != 0) trip = *std::min_element(m_roundTrips.begin(), m_roundTrips.begin() + count);
    if ((pace == Pace::Data) && (trip < 5ms)) return 0;
    trip = std::max<std::chrono::nanoseconds>(trip - 500us, 0ns) * 3 / 2;
    std::chrono::nanoseconds least = inTraffic() ? 200us : 1000us;
    if (pace != Pace::Line) {
        trip /= 2;
        least = pace == Pace::Stat ? least / 4 : 0ns;
    }
    trip = std::clamp<std::chrono::nanoseconds>(trip, least, 120ms);
    return g_emulator->m_psxClockSpeed / 1000 * std::chrono::duration_cast<std::chrono::microseconds>(trip).count() /
           1000;
}

// Let the emulated time stand still until the peer is close enough. For a program that looks at STAT, a byte or a
// change of the lines ends it too.
void PCSX::SIO1::waitForClock(Pace pace) {
    if (!m_peerHasClock || m_peerSilent || (m_clock <= m_peerClock)) return;
    const uint64_t lead = allowedLead(pace);
    if (m_clock <= (m_peerClock + lead)) return;
    sendClock();
    const uint64_t messages = m_messages;
    uint64_t last = m_peerClock;
    const auto begin = std::chrono::steady_clock::now();
    auto now = begin;
    auto lastNews = begin;
    while (!fifoError() && m_peerHasClock && (m_clock > (m_peerClock + lead))) {
        if ((pace == Pace::Stat) && (m_messages != messages)) return;
        if (m_fifo->size() == 0) {
            // Most waits are over sooner than Windows comes back from its shortest sleep.
            if ((now - begin) < 1ms) {
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(20us);
            }
        }
        receiveMessages();
        now = std::chrono::steady_clock::now();
        if (m_peerClock != last) {
            last = m_peerClock;
            lastNews = now;
        }
        if ((now - lastNews) > 200ms) {
            m_peerSilent = true;
            return;
        }
        // Too far apart, after a pause on both sides for instance. This also stops the user interface.
        if ((now - begin) > 500ms) m_clock = m_peerClock;
    }
}

// A byte that waited for the one before it is about to start: get to know every change of the lines up to now.
void PCSX::SIO1::waitForHeldByte() {
    updateClock();
    if ((m_sio1Mode != SIO1Mode::Protobuf) || !m_heldByte || (m_transmitEnd > m_clockUpdated) || fifoError()) return;
    receiveMessages();
    waitForClock(Pace::Data);
    applyLineStates(false);
}

uint8_t PCSX::SIO1::readStat8() {
    waitForPeer();
    receiveFromLine();
    updateTransmitter();
    updateStat();
    return m_regs.status;
}

uint32_t PCSX::SIO1::baudTimerField() {
    return m_baudTimer.value(g_emulator->m_cpu->m_regs.cycle, m_regs.baud, true) << 11;
}

uint16_t PCSX::SIO1::readStat16() {
    waitForPeer();
    receiveFromLine();
    updateTransmitter();
    updateStat();
    return (m_regs.status & 0x7ff) | baudTimerField();
}

uint32_t PCSX::SIO1::readStat32() {
    waitForPeer();
    receiveFromLine();
    updateTransmitter();
    updateStat();
    return (m_regs.status & 0x7ff) | baudTimerField();
}

void PCSX::SIO1::receiveCallback() {
    updateStat();
    if (receiveInterruptPending()) raiseInterrupt();
}

void PCSX::SIO1::transmitByte(uint8_t byte) {
    switch (m_sio1Mode) {
        case SIO1Mode::Protobuf:
            if (!fifoError()) transmitMessage(encodeMessage(makeDataMessage(std::string(1, byte))));
            break;
        case SIO1Mode::Raw:
            // Running out of incoming data does not stop the peer from reading what we send.
            if (m_sio1fifo && !m_sio1fifo->failed()) m_sio1fifo->write<uint8_t>(byte);
            break;
    }
}

// STAT.0 drops with a write to DATA and rises once that byte has started; STAT.2 is
// clear while a byte is being sent. The peer gets a byte when its start bit goes out.
void PCSX::SIO1::updateTransmitter() {
    const uint64_t cycle = g_emulator->m_cpu->m_regs.cycle;
    const uint64_t character = characterCycles();
    uint64_t start = cycle;
    // The cycle counter can jump back, and the rate can change under a byte.
    if (m_transmitEnd > cycle + character) m_transmitEnd = cycle + character;
    waitForHeldByte();
    while (true) {
        if (!(m_regs.status & SR_TXRDY2) && (m_transmitEnd <= cycle)) {
            m_regs.status |= SR_TXRDY2;
            // The next byte follows this one, not the moment somebody looks.
            start = std::max(m_transmitEnd, cycle - std::min(cycle, c_pollCycles));
        }
        const bool idle = m_regs.status & SR_TXRDY2;
        // TXEN counts as set if it was when the byte was written: WipEout 2097 clears it right after.
        const bool enabled = m_heldWithTxEnabled || (m_regs.control & CR_TXEN);
        // Red Alert answers a word with DTR and drops RTS right after, while it is busy. A program sees one change
        // at a time, but the next word must not go out in between.
        const bool clear = (m_regs.status & SR_CTS) && (m_lineStates.empty() || m_lineStates.back().cts);
        if (!m_heldByte || !idle || !enabled || !clear) break;
        transmitByte(*m_heldByte);
        m_heldByte.reset();
        m_regs.status &= ~SR_TXRDY2;
        m_transmitReady = start + m_cycleCount;
        m_transmitEnd = start + character;
    }
    if (m_transmitReady > cycle + character) m_transmitReady = cycle + character;
    if (!m_heldByte && (m_transmitReady <= cycle)) m_regs.status |= SR_TXRDY;
    if (transmitInterruptPending()) {
        raiseInterrupt();
    } else if ((m_regs.control & CR_TXIRQEN) && !g_emulator->m_cpu->isScheduled(Schedule::SIO1)) {
        const uint64_t next = (m_regs.status & SR_TXRDY2) ? 0 : m_heldByte ? m_transmitEnd : m_transmitReady;
        if (next > cycle) scheduleInterrupt(next - cycle);
    }
}

// All three interrupt sources are levels: each one keeps STAT.9 raised for as long as its condition
// holds, an ack included, and enabling one whose condition already holds raises it at once. I_STAT
// only sees STAT.9 rise. Measured on two consoles.

// Neither a written byte nor a connection is needed for this one, only an idle transmitter.
bool PCSX::SIO1::transmitInterruptPending() {
    return (m_regs.control & CR_TXIRQEN) && (m_regs.status & (SR_TXRDY | SR_TXRDY2));
}

bool PCSX::SIO1::receiveInterruptPending() {
    if (!(m_regs.control & CR_RXIRQEN) || !m_sio1fifo || m_sio1fifo->eof()) return false;
    return m_sio1fifo->size() >= (size_t(1) << ((m_regs.control >> 8) & 3));
}

bool PCSX::SIO1::dsrInterruptPending() { return (m_regs.control & CR_DSRIRQEN) && (m_regs.status & SR_DSR); }

void PCSX::SIO1::raiseInterrupt() {
    if (m_regs.status & SR_IRQ) return;
    m_regs.status |= SR_IRQ;
    g_emulator->m_mem->setIRQ(IRQ8_SIO);
    g_emulator->m_mem->writeHardwareRegister<0x1054>(m_regs.status);
}

uint32_t PCSX::SIO1::currentStatus() {
    const uint32_t status = m_regs.status & ~SR_RXRDY;
    return (m_sio1fifo && (m_sio1fifo->size() > 0)) ? (status | SR_RXRDY) : status;
}

void PCSX::SIO1::updateStat() {
    m_regs.status = currentStatus();
    g_emulator->m_mem->writeHardwareRegister<0x1054>(m_regs.status);
}

void PCSX::SIO1::loadResetValues() {
    applyLineStates(true);
    m_regs.data = 0;
    m_regs.status = SR_TXRDY | SR_TXRDY2 | peerLines();
    m_regs.mode = 0;
    m_regs.control = 0;
    m_regs.baud = 0;
    m_regs.guizmo = 0;
    m_baudTimer.load(g_emulator->m_cpu->m_regs.cycle);
    m_cycleCount = c_defaultCycleCount;
    m_baudRate = c_defaultBaudRate;
    clearLine();
    m_lineIdle = true;
    m_heldByte.reset();
    if (m_sio1fifo.isA<Fifo>()) m_sio1fifo.asA<Fifo>()->reset();
    g_emulator->m_cpu->unschedule(Schedule::SIO1);
    g_emulator->m_mem->writeHardwareRegister<0x1054>(m_regs.status);
}

void PCSX::SIO1::writeBaud16(uint16_t v) {
    m_regs.baud = v;
    m_baudTimer.load(g_emulator->m_cpu->m_regs.cycle);
    g_emulator->m_mem->writeHardwareRegister<0x105e, uint16_t>(m_regs.baud);
    calcCycleCount();
}

void PCSX::SIO1::writeCtrl16(uint16_t v) {
    const bool wasReceiving = m_regs.control & CR_RXEN;
    m_regs.control = v;

    if (m_regs.control & CR_ACK) {
        m_regs.control &= ~CR_ACK;
        m_regs.status &= ~(SR_PARITYERR | SR_RXOVERRUN | SR_FRAMINGERR | SR_IRQ);
    }

    if (m_regs.control & CR_RESET) {
        applyLineStates(true);
        m_regs.status = (m_regs.status & (SR_DSR | SR_CTS)) | SR_TXRDY | SR_TXRDY2;
        m_regs.mode = 0;
        m_regs.control = 0;
        // The count goes on through a reset.
        m_baudTimer.carryOn(g_emulator->m_cpu->m_regs.cycle, m_regs.baud, true);
        m_regs.baud = 0;
        m_regs.data = 0;
        clearLine();
        m_heldByte.reset();
        if (m_sio1fifo.isA<Fifo>()) {
            m_sio1fifo.asA<Fifo>()->reset();
        }

        g_emulator->m_cpu->unschedule(Schedule::SIO1);
    }

    if (!(m_regs.control & CR_RXEN)) {
        if (wasReceiving) m_lastRead = g_emulator->m_cpu->m_regs.cycle;
        if (m_sio1fifo.isA<Fifo>()) {
            m_sio1fifo.asA<Fifo>()->reset();
        }
    }

    if (receiveInterruptPending() || dsrInterruptPending()) raiseInterrupt();

    if (m_sio1Mode == SIO1Mode::Protobuf) sendFlowControlMessage();
    updateTransmitter();
    g_emulator->m_mem->writeHardwareRegister<0x105a, uint16_t>(m_regs.control);
    g_emulator->m_mem->writeHardwareRegister<0x1054>(m_regs.status);
}

void PCSX::SIO1::writeData8(uint8_t v) {
    m_regs.data = v;
    if ((m_sio1Mode == SIO1Mode::Protobuf) && !fifoError()) {
        receiveMessages();
        updateClock();
        waitForClock(Pace::Data);
        receiveFromLine();
    }
    updateTransmitter();
    if (m_sio1Mode == SIO1Mode::Raw) {
        // A file or a plain socket, not a line: it takes bytes as fast as they come.
        if ((m_regs.control & CR_TXEN) && (m_regs.status & SR_CTS)) {
            transmitByte(v);
            if (m_regs.control & CR_TXIRQEN) {
                // One that waits for interrupts has to see the transmitter get busy, or it never gets the next one.
                m_regs.status &= ~(SR_TXRDY | SR_TXRDY2);
                m_transmitReady = m_transmitEnd = g_emulator->m_cpu->m_regs.cycle + m_cycleCount;
                updateTransmitter();
            }
        }
    } else {
        // It waits here until TXEN and CTS let it start and the byte before it is out.
        m_heldByte = v;
        m_heldWithTxEnabled = m_regs.control & CR_TXEN;
        m_regs.status &= ~SR_TXRDY;
        updateTransmitter();
    }
    g_emulator->m_mem->writeHardwareRegister<0x1050, uint8_t>(m_regs.data);
}

void PCSX::SIO1::writeMode16(uint16_t v) {
    m_regs.mode = v;
    calcCycleCount();
}

void PCSX::SIO1::writeGuizmo(uint16_t v) {
    unsigned charWidth = ((m_regs.mode >> 2) & 0x3) + 5;
    uint8_t highByte = (v >> 8) & 0xff;
    uint8_t lowByte = v & 0xff;
    auto mangle = [charWidth](uint8_t byte) -> uint8_t {
        if (charWidth == 5) {
            return (byte & 0x1f) | 0xc0;
        } else if (charWidth == 6) {
            return (byte & 0x3f) | 0x80;
        } else if (charWidth == 7) {
            return (byte & 0x7f);
        } else {
            return byte;
        }
    };
    m_regs.guizmo = (mangle(lowByte) << 8) | mangle(highByte);
    g_emulator->m_mem->writeHardwareRegister<0x105c, uint16_t>(m_regs.guizmo);
}

void PCSX::SIO1::calcCycleCount() {
    int reload = m_reloadFactor[m_regs.mode & 0x3];
    if (m_regs.baud * reload <= 0) return;
    m_baudRate = g_emulator->m_psxClockSpeed / (m_regs.baud * reload);
    // STAT.0 comes back between 72 and 90 cycles into a bit of 144.
    m_cycleCount = uint64_t(m_regs.baud) * reload * 5 / 8;
    // What is scheduled was for the old rate.
    g_emulator->m_cpu->unschedule(Schedule::SIO1);
    updateTransmitter();
}
