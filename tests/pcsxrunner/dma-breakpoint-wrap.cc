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

#include <stdint.h>

#include "core/debug.h"
#include "core/hwevents.h"
#include "core/psxemulator.h"
#include "gtest/gtest.h"
#include "main/main.h"

namespace {

struct Probe {
    bool ran = false;
    unsigned wrapWrite = 0;
    unsigned wrapRead = 0;
    unsigned noWrapEndsAtRamEnd = 0;
    unsigned stopsAt8MB = 0;
    unsigned mirrorStopsAt8MB = 0;
    unsigned wrapKseg0 = 0;
    unsigned wrapKseg1 = 0;
    unsigned wrapMirror = 0;
    unsigned largerThanRam = 0;
};

Probe s_probe;

// Counts how many times a breakpoint at physical address 0 fires for a DMA range, calling the shared check
// the same way every channel does.
template <typename F>
unsigned hitsAtZero(PCSX::Debug::BreakpointType type, F&& run) {
    auto& debug = PCSX::g_emulator->m_debug;
    unsigned hits = 0;
    auto* bp = debug->addBreakpoint(0, type, 4, "dma-wrap-test",
                                    [&hits](const PCSX::Debug::Breakpoint*, uint32_t, unsigned, const char*) {
                                        hits++;
                                        return true;
                                    });
    run(debug.get());
    debug->removeBreakpoint(bp);
    return hits;
}

// Runs inside the emulator, at the first hardware event, so that g_emulator is live.
void observe(const PCSX::HWEvent&) {
    if (s_probe.ran) return;
    s_probe.ran = true;
    using BPT = PCSX::Debug::BreakpointType;
    auto& eight = PCSX::g_emulator->settings.get<PCSX::Emulator::Setting8MB>();
    const bool wasEight = eight.value;

    eight.value = false;
    // 8 bytes starting 4 bytes below the end of the 2MB window: the second word wraps onto address 0.
    s_probe.wrapWrite = hitsAtZero(BPT::Write, [](PCSX::Debug* d) { d->checkDMA(2, 0x1ffffc, 8, true); });
    s_probe.wrapRead = hitsAtZero(BPT::Read, [](PCSX::Debug* d) { d->checkDMA(4, 0x1ffff8, 16, false); });
    // Ends exactly at the end of RAM: nothing reaches address 0.
    s_probe.noWrapEndsAtRamEnd = hitsAtZero(BPT::Write, [](PCSX::Debug* d) { d->checkDMA(3, 0x1ffff8, 8, true); });
    // Segment bits and the upper 2MB mirrors do not change where the transfer wraps.
    s_probe.wrapKseg0 = hitsAtZero(BPT::Write, [](PCSX::Debug* d) { d->checkDMA(6, 0x801ffffc, 8, true); });
    s_probe.wrapKseg1 = hitsAtZero(BPT::Read, [](PCSX::Debug* d) { d->checkDMA(2, 0xa01ffffc, 8, false); });
    s_probe.wrapMirror = hitsAtZero(BPT::Write, [](PCSX::Debug* d) { d->checkDMA(1, 0x3ffffc, 8, true); });
    // Longer than RAM: the wrapped part is capped at the size of RAM and still covers address 0 once.
    s_probe.largerThanRam = hitsAtZero(BPT::Write, [](PCSX::Debug* d) { d->checkDMA(2, 0x100000, 0x300000, true); });

    // The last mirror ends with the 8MB window, where a transfer stops, with 2MB or 8MB of RAM.
    s_probe.mirrorStopsAt8MB =
        hitsAtZero(BPT::Write, [](PCSX::Debug* d) { d->checkDMA(2, 0x7ffffc, 8, true); });

    eight.value = true;
    s_probe.stopsAt8MB = hitsAtZero(BPT::Write, [](PCSX::Debug* d) { d->checkDMA(2, 0x7ffffc, 8, true); });
    eight.value = wasEight;
}

struct ProbeScope {
    ProbeScope() {
        s_probe = Probe{};
        PCSX::HWEvents::s_recordObserver = observe;
    }
    ~ProbeScope() { PCSX::HWEvents::s_recordObserver = nullptr; }
};

}  // namespace

// A DMA that runs past the end of a 2MB RAM continues in its mirror, at address 0, so a breakpoint on the
// first word of RAM has to see it.
TEST(DMABreakpoint, WrapPastEndOfRamReachesAddressZero) {
    ProbeScope scope;
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-exec", "PCSX.HWEvents.arm('IRQ', 'DMA')", "-loadexe", "src/mips/tests/dma/dma/dma.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
    ASSERT_TRUE(s_probe.ran);
    EXPECT_EQ(s_probe.wrapWrite, 1u);
    EXPECT_EQ(s_probe.wrapRead, 1u);
    EXPECT_EQ(s_probe.noWrapEndsAtRamEnd, 0u);
    EXPECT_EQ(s_probe.stopsAt8MB, 0u);
    EXPECT_EQ(s_probe.mirrorStopsAt8MB, 0u);
    EXPECT_EQ(s_probe.wrapKseg0, 1u);
    EXPECT_EQ(s_probe.wrapKseg1, 1u);
    EXPECT_EQ(s_probe.wrapMirror, 1u);
    EXPECT_EQ(s_probe.largerThanRam, 1u);
}
