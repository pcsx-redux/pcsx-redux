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

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "core/psxemulator.h"
#include "core/system.h"
#include "fmt/format.h"
#include "support/list.h"
#include "support/tree.h"

namespace PCSX {

// Debug::Replay. Not nested: some standard libraries then reject std::optional<Replay>::emplace().
struct DebugReplay {
    uint64_t stopAt = 0;
    // The boundary the replay paused at.
    std::optional<uint64_t> reached;
    // The last boundary before stopAt, and the last one of those with a breakpoint hit.
    uint64_t lastBoundary = 0;
    std::optional<uint64_t> lastHit;
    bool hitPending = false;
};

class Debug {
  public:
    Debug();
    ~Debug() { releaseGPUChains(); }
    static uint32_t normalizeAddress(uint32_t address);
    static bool isInKernel(uint32_t address, bool biosIsKernel = true);
    static inline std::function<const char*()> s_breakpoint_type_names[] = {
        lC_("Breakpoint type", "Exec"),          lC_("Breakpoint type", "Read"),
        lC_("Breakpoint type", "Write"),         lC_("Breakpoint type", "COP0 Read"),
        lC_("Breakpoint type", "COP0 Write"),    lC_("Breakpoint type", "Register Read"),
        lC_("Breakpoint type", "Register Write")};
    // Cop0Read and Cop0Write break on mfc0 and mtc0, GprRead and GprWrite on the instructions using
    // or setting a CPU register, lo (32) and hi (33) included. The address of all four is the
    // register number, and their width the count of consecutive registers they watch.
    enum class BreakpointType { Exec, Read, Write, Cop0Read, Cop0Write, GprRead, GprWrite };
    static constexpr bool isCop0(BreakpointType type) {
        return (type == BreakpointType::Cop0Read) || (type == BreakpointType::Cop0Write);
    }
    static constexpr bool isGpr(BreakpointType type) {
        return (type == BreakpointType::GprRead) || (type == BreakpointType::GprWrite);
    }
    static constexpr bool isRegister(BreakpointType type) { return isCop0(type) || isGpr(type); }
    static const char* cop0RegisterName(unsigned reg);
    static const char* gprName(unsigned reg);
    // The CPU registers an instruction reads and writes, one bit per register, r0 left out.
    static uint64_t gprsReadBy(uint32_t code);
    static uint64_t gprsWrittenBy(uint32_t code);
    // The values a register breakpoint sees. A load still in its delay slot counts as written.
    static uint32_t gprWritten(unsigned reg);
    // The part of a stored value that a breakpoint of size bytes at address watches. storeSize is that of the
    // instruction, the store is aligned to it, and the two overlap. All of the value if the breakpoint is not inside
    // of the store, or if this is the length of a DMA.
    static constexpr uint32_t watchedPart(uint32_t value, unsigned storeSize, uint32_t address, unsigned size) {
        const unsigned offset = address & (storeSize - 1);
        if ((storeSize > 4) || (size == 0) || (offset + size > storeSize) || (size >= 4)) return value;
        return (value >> (offset * 8)) & ((1u << (size * 8)) - 1);
    }
    // What size bytes at address, now old, hold after a store of fewer bytes at storeAddress inside of them.
    // Just the value for a range of more than a word, which has no value to compare with.
    static constexpr uint32_t afterStore(uint32_t old, uint32_t value, unsigned storeSize, uint32_t storeAddress,
                                         uint32_t address, unsigned size) {
        if ((storeSize >= size) || (size > 4) || (address & (size - 1))) return value;
        const unsigned shift = (storeAddress & (size - 1)) * 8;
        const uint32_t mask = ((1u << (storeSize * 8)) - 1) << shift;
        return (old & ~mask) | ((value << shift) & mask);
    }
    static uint32_t gprAboutToBeRead(unsigned reg);
    enum class BreakpointCondition { Always, Change, Greater, Less, Equal };

    // Checks breakpoints for, and logs, a DMA transfer of len bytes on channel c starting at address.
    void checkDMA(unsigned c, uint32_t address, uint64_t len, bool isWrite);

    // The GPU linked lists sent since the last display flip, with the ProtectGPUChains setting. Here a list is read
    // whole when its DMA starts. On a console the GPU reads it while it draws, so a write to it after that is a race.
    bool protectsGPUChains() const;
    // One node of a list: its header, and the words after it.
    void protectChainNode(uint32_t address, uint32_t words);
    // The program flipped the display, or reset the GPU.
    void releaseGPUChains() { m_chainNodes.destroyAll(); }

  private:
    struct ChainNodeInfo {
        uint32_t header = 0;
        // The instruction which sent the list.
        uint32_t sender = 0;
    };
    struct ChainNode : public Intrusive::Tree<uint32_t, ChainNode>::Node, public ChainNodeInfo {};
    Intrusive::Tree<uint32_t, ChainNode> m_chainNodes;
    // What the nodes are indexed by: the address without its segment and RAM mirror, or an MSAN address as it is.
    static std::optional<uint32_t> chainKey(uint32_t address);
    void checkChainNodes(uint32_t address, uint32_t width, const char* cause);
    // Takes out the nodes these bytes are in, and returns the first.
    std::optional<ChainNodeInfo> removeChainNodes(uint32_t address, uint32_t width);
    void checkBP(uint32_t address, BreakpointType type, uint32_t width, const char* cause = "");
    void logDMAAccess(uint32_t address, uint32_t len, bool isWrite);
    void checkDMARange(unsigned c, uint32_t address, uint32_t len, bool isWrite);

  public:
    // Called by the cpu cores before an mfc0 or mtc0 runs, while any COP0 breakpoint exists.
    // value is what an mtc0 writes.
    static bool cop0BreakpointsExist() { return s_cop0Breakpoints != 0; }
    void checkCop0(uint32_t code, uint32_t pc, uint32_t value);
    // Whether a COP0 breakpoint of this direction covers reg, enabled or not. The dynarec asks at
    // compile time, and only emits a check for the moves that do.
    bool hasCop0Breakpoint(unsigned reg, bool write);

    // call this if PC is being set, like when the emulation is being reset, or when doing fastboot
    void updatedPC(uint32_t newPC);
    // call this as soon as possible after any instruction is run, with the oldPC, the newPC,
    // the opcode that was just executed, the next opcode to run, and a boolean to tell if we just
    // jumped around because of a previous "and link" opcode.
    void process(uint32_t oldPC, uint32_t newPC, uint32_t oldCode, uint32_t newCode, bool linked);
    std::string generateFlowIDC();
    std::string generateMarkIDC();

    class Breakpoint;
    typedef Intrusive::Tree<uint32_t, Breakpoint> BreakpointTreeType;
    typedef Intrusive::List<Breakpoint> BreakpointUserListType;
    struct InternalTemporaryList {};
    typedef Intrusive::List<Breakpoint, InternalTemporaryList> BreakpointTemporaryListType;

    typedef std::function<bool(Breakpoint*, uint32_t address, unsigned width, const char* cause)> BreakpointInvoker;

    class Breakpoint : public BreakpointTreeType::Node,
                       public BreakpointUserListType::Node,
                       public BreakpointTemporaryListType::Node {
      public:
        Breakpoint(BreakpointType type, const std::string& source, BreakpointInvoker invoker, uint32_t base,
                   std::string label = "")
            : m_type(type), m_source(source), m_invoker(invoker), m_base(base), m_label(label) {
            if (isCop0(type)) s_cop0Breakpoints++;
            if (isGpr(type)) s_gprBreakpoints++;
        }
        ~Breakpoint() {
            if (isCop0(m_type)) s_cop0Breakpoints--;
            if (isGpr(m_type)) s_gprBreakpoints--;
        }
        std::string name() const;
        BreakpointType type() const { return m_type; }
        BreakpointCondition condition() const { return m_condition; }
        void setCondition(BreakpointCondition condition) { m_condition = condition; }
        uint32_t conditionData() const { return m_conditionData; }
        void setConditionData(uint32_t data) { m_conditionData = data; }
        unsigned width() const { return getHigh() - getLow() + 1; }
        uint32_t address() const { return getLow(); }
        bool enabled() const { return m_enabled; }
        void enable() const { m_enabled = true; }
        void disable() const { m_enabled = false; }
        const std::string& source() const { return m_source; }
        const std::string& label() const { return m_label; }
        void label(const std::string& label) const { m_label = label; }
        uint32_t base() const { return m_base; }
        // Register breakpoints only: ignore the instructions run from the kernel, ie the BIOS ROM and
        // the first 64kB of RAM, where the exception handler lives.
        bool skipKernel() const { return m_skipKernel; }
        void skipKernel(bool skip) const { m_skipKernel = skip; }
        // Whether the cause given to the invoker is that of a DMA. An access of the CPU has the source for one.
        bool isDMA(const char* cause) const { return m_source != cause; }

      private:
        bool trigger(uint32_t address, unsigned width, const char* cause) {
            if (m_enabled) return m_invoker(this, address, width, strlen(cause) > 0 ? cause : m_source.c_str());
            return true;
        }

        const BreakpointType m_type;
        BreakpointCondition m_condition = BreakpointCondition::Always;
        uint32_t m_conditionData = 0;
        const std::string m_source;
        const BreakpointInvoker m_invoker;
        mutable std::string m_label;
        uint32_t m_base;
        mutable bool m_enabled = true;
        mutable bool m_skipKernel = false;
        // How many checkBP() calls are triggering it right now: more than one when its invoker causes another check.
        unsigned m_running = 0;
        // Removed while running: the outermost checkBP() deletes it.
        bool m_dead = false;

        friend class Debug;
    };

    void stepIn() {
        m_step = STEP_IN;
        startStepping();
    }
    void stepOver() {
        m_step = STEP_OVER;
        startStepping();
    }
    void stepOut();

    // Replay from a rewind snapshot, for reverse execution in the gdb server. Instruction
    // boundaries are named by m_regs.cycle as process() sees them. While a replay runs,
    // process() keeps what changes the guest, the COP0 hardware breakpoints, and records the
    // user breakpoints it would have triggered instead of running them, then pauses at the
    // first boundary at or past stopAt. startReplay() is called right after restoring the
    // snapshot, and checks the boundary the snapshot sits on, which process() saw before the
    // capture. It returns false when that boundary is already at or past stopAt, in which
    // case there is nothing to run.
    using Replay = DebugReplay;
    bool startReplay(uint64_t stopAt);
    std::optional<Replay> stopReplay() { return std::exchange(m_replay, std::nullopt); }
    bool replaying() const { return m_replay.has_value(); }

    bool m_mapping_e = false;
    bool m_mapping_r8 = false, m_mapping_r16 = false, m_mapping_r32 = false;
    bool m_mapping_w8 = false, m_mapping_w16 = false, m_mapping_w32 = false;
    bool m_breakmp_e = false;
    bool m_breakmp_r8 = false, m_breakmp_r16 = false, m_breakmp_r32 = false;
    bool m_breakmp_w8 = false, m_breakmp_w16 = false, m_breakmp_w32 = false;
    bool m_checkKernel = false;

    void clearMaps() {
        memset(m_mainMemoryMap, 0, sizeof(m_mainMemoryMap));
        memset(m_biosMemoryMap, 0, sizeof(m_biosMemoryMap));
        memset(m_scratchPadMap, 0, sizeof(m_scratchPadMap));
    }

  private:
    void startStepping();

  public:
    inline Breakpoint* addBreakpoint(
        uint32_t address, BreakpointType type, unsigned width, const std::string& source,
        BreakpointInvoker invoker = [](const Breakpoint* self, uint32_t address, unsigned width, const char* cause) {
            g_system->pause();
            return true;
        }) {
        uint32_t base = address & 0xe0000000;
        address &= ~0xe0000000;
        auto bp = &*m_breakpoints.insert(address, address + std::max(width, 1u) - 1,
                                         new Breakpoint(type, source, invoker, base));
        if (isCop0(type)) cop0BreakpointAdded();
        return bp;
    }
    inline Breakpoint* addBreakpoint(
        uint32_t address, BreakpointType type, unsigned width, const std::string& source, std::string label,
        BreakpointInvoker invoker = [](const Breakpoint* self, uint32_t address, unsigned width, const char* cause) {
            g_system->pause();
            return true;
        }) {
        uint32_t base = address & 0xe0000000;
        address &= ~0xe0000000;
        auto bp = &*m_breakpoints.insert(address, address + std::max(width, 1u) - 1,
                                         new Breakpoint(type, source, invoker, base, label));
        if (isCop0(type)) cop0BreakpointAdded();
        return bp;
    }
    const BreakpointTreeType& getTree() { return m_breakpoints; }
    const Breakpoint* lastBP() { return m_lastBP; }
    // Can be called from the invoker of the breakpoint itself.
    void removeBreakpoint(const Breakpoint* bp);
    void removeBreakpoints(BreakpointUserListType& list) {
        while (!list.empty()) removeBreakpoint(&*list.begin());
    }
    void removeAllBreakpoints() {
        while (!m_breakpoints.empty()) removeBreakpoint(&*m_breakpoints.begin());
        m_stepperHasBreakpoint = false;
    }

  private:
    void cop0BreakpointAdded();
    static inline unsigned s_cop0Breakpoints = 0;
    static inline unsigned s_gprBreakpoints = 0;
    void checkGprWrites(uint32_t oldPC, uint32_t newPC, uint32_t oldCode);
    void checkGprMask(uint64_t mask, BreakpointType type, uint32_t pc);
    void runRegisterBPs(unsigned reg, BreakpointType type, uint32_t pc, const std::function<std::string()>& cause);
    bool triggerBP(Breakpoint* bp, uint32_t address, unsigned width, const char* reason = "");
    // Takes every breakpoint out of the list, triggers it, and deletes those that are done.
    void triggerBPs(BreakpointTemporaryListType& torun, uint32_t address, unsigned width, const char* cause);
    void replayBoundary(uint32_t oldPC, uint32_t pc, uint32_t oldCode, uint32_t code);
    void replayCheckAccess(uint32_t code);
    void noteReplayHit(uint32_t normalizedAddress, BreakpointType type, uint32_t width);
    std::optional<Replay> m_replay;
    BreakpointTreeType m_breakpoints;

    uint8_t m_mainMemoryMap[0x00800000] = {0};
    uint8_t m_biosMemoryMap[0x00080000] = {0};
    uint8_t m_scratchPadMap[0x00000400] = {0};

    void markMap(uint32_t address, int mask);
    bool isMapMarked(uint32_t address, int mask);

    enum {
        STEP_NONE,
        STEP_IN,
        STEP_OVER,
        STEP_OUT,
    } m_step;

    bool m_stepperHasBreakpoint = false;

    bool m_wasInISR = false;
    Breakpoint* m_lastBP = nullptr;
    std::optional<std::tuple<uint32_t, bool>> m_scheduledCop0;
    EventBus::Listener m_listener;
};

}  // namespace PCSX
