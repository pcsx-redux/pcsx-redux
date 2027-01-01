/***************************************************************************
 *   Copyright (C) 2023 PCSX-Redux authors                                 *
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
 * R3000A CPU functions.
 */

#include "core/r3000a.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstring>
#include <iterator>
#include <magic_enum/magic_enum_all.hpp>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <utility>

#include "core/cdrom.h"
#include "core/debug.h"
#include "core/gpu.h"
#include "core/gte.h"
#include "core/mdec.h"
#include "core/pgxp_mem.h"
#include "core/psxmem.h"
#include "core/sio.h"
#include "core/sio1.h"
#include "core/spu.h"
#include "fmt/format.h"
#include "support/strings-helpers.h"
#include "support/uvfile.h"
#include "support/zfile.h"
#include "support/zip.h"
#include "supportpsx/memory.h"

int PCSX::R3000Acpu::psxInit() {
    g_system->printf(_("PCSX-Redux booting\n"));
    g_system->printf(_("Copyright (C) 2019-%i PCSX-Redux authors\n"), 2027);
    const auto& args = g_system->getArgs();

    if (g_emulator->settings.get<Emulator::SettingDynarec>()) {
        g_emulator->m_cpu = Cpus::DynaRec();
    }

    if (!g_emulator->m_cpu) g_emulator->m_cpu = Cpus::Interpreted();

    PGXP_Init();
    g_system->printf(_("CPU type: %s\n"), g_emulator->m_cpu->getName().c_str());

    return g_emulator->m_cpu->Init();
}

void PCSX::R3000Acpu::stackBoundsViolation(uint32_t pc, uint32_t sp) {
    const auto& bounds = m_stackBounds;
    g_system->printf(_("Stack %s: instruction at 0x%08x moved $sp to 0x%08x, outside [0x%08x, 0x%08x]\n"),
                     sp < bounds.low ? _("overflow") : _("underflow"), pc, sp, bounds.low, bounds.high);
    if (g_system->getArgs().isTestModeEnabled()) {
        // Nobody is there to look at a paused emulator. Stop checking so the
        // instructions that run before the quit is seen do not print again.
        clearStackBounds();
        g_system->quit(c_stackBoundsExitCode);
        return;
    }
    g_system->pause();
    g_system->m_eventBus->signal(Events::GUI::JumpToPC{pc});
}

// The metadata layout is the one in nugget's common/libc/alloc.c, also read by
// the heap viewer: head, bottom, top, then the end-of-list marker at +16. Free
// blocks are { next, size }, 8-byte aligned, inside [bottom, top), and the list
// is sorted by address. Memory between bottom and top that no free block covers
// has been handed out. A list that does not look like that is left to the heap
// viewer to report.
bool PCSX::R3000Acpu::checkHeapAgainstStack(uint32_t pc) {
    const uint32_t meta = g_emulator->m_mem->m_psyqoHeapMetadata;
    // Only aligned words are read, so a word never straddles two memory pages.
    auto read = [](uint32_t address) -> std::optional<uint32_t> {
        if (address & 3) return std::nullopt;
        auto* ptr = g_emulator->m_mem->getPointer<uint32_t>(address);
        if (!ptr) return std::nullopt;
        return *ptr;
    };
    auto head = read(meta);
    auto bottom = read(meta + 4);
    auto top = read(meta + 8);
    if (!head || !bottom || !top || (*top <= *bottom)) return false;
    // Same limit as the heap viewer: no heap is bigger than RAM.
    if (*top - *bottom > 8 * 1024 * 1024) return false;
    // The part of the bounds the heap covers, inclusive.
    const uint32_t low = std::max(m_stackBounds.low, *bottom);
    const uint32_t high = std::min(m_stackBounds.high, *top - 1);
    if (low > high) return false;

    const uint32_t marker = meta + 16;
    // Everything below this address inside [low, high] is known to be free.
    uint32_t freeUpTo = low;
    uint32_t curr = *head;
    uint32_t prev = 0;
    // Each block is at least 8 bytes past the previous one and inside the heap,
    // so the walk ends within (top - bottom) / 8 steps.
    while (curr != marker) {
        if ((curr & 7) || (curr <= prev) || (curr < *bottom) || (curr >= *top)) return false;
        auto next = read(curr);
        auto size = read(curr + 4);
        if (!next || !size || (*size < 8) || (*size & 7)) return false;
        const uint32_t end = curr + *size;
        if ((end < curr) || (end > *top)) return false;
        if (curr > freeUpTo) break;
        freeUpTo = std::max(freeUpTo, end);
        if (freeUpTo > high) return false;
        prev = curr;
        curr = *next;
    }
    const uint32_t usedEnd = (curr != marker) ? std::min(curr - 1, high) : high;

    g_system->printf(
        _("Heap over stack: memory at [0x%08x, 0x%08x] is allocated, inside stack bounds [0x%08x, 0x%08x], "
          "seen when the instruction at 0x%08x moved $sp\n"),
        freeUpTo, usedEnd, m_stackBounds.low, m_stackBounds.high, pc);
    if (g_system->getArgs().isTestModeEnabled()) {
        clearStackBounds();
        g_system->quit(c_stackBoundsExitCode);
        return true;
    }
    g_system->pause();
    g_system->m_eventBus->signal(Events::GUI::JumpToPC{pc});
    return true;
}

void PCSX::R3000Acpu::psxReset() {
    Reset();

    memset(&m_regs, 0, sizeof(m_regs));
    m_shellStarted = false;
    m_inISR = false;
    clearStackBounds();
    m_delayedLoadInfo[0].active = false;
    m_delayedLoadInfo[1].active = false;
    m_currentDelayedLoad = false;
    closeAllPCdrvFiles();

    setPC(0xbfc00000);  // Start in bootstrap

    g_emulator->m_debug->updatedPC(0xbfc00000);

    m_regs.CP0.r[12] = 0x10900000;  // COP0 enabled | BEV = 1 | TS = 1
    m_regs.CP0.r[15] = 0x00000002;  // PRevID = Revision ID, same as R3000A

    PCSX::g_emulator->m_hw->reset();
}

namespace {

bool startsWith(std::string_view str, std::string_view prefix) { return str.substr(0, prefix.size()) == prefix; }

bool isSchemeChar(char c) {
    return isalnum(static_cast<unsigned char>(c)) || (std::string_view("+-.").find(c) != std::string_view::npos);
}

// "xxx://" at the start of the name, with xxx made of URI scheme characters.
bool hasScheme(std::string_view name) {
    auto pos = name.find("://");
    if ((pos == std::string_view::npos) || (pos == 0)) return false;
    auto scheme = name.substr(0, pos);
    return std::all_of(scheme.begin(), scheme.end(), isSchemeChar);
}

// Names that PCdrv never turns into file paths.
bool isPCdrvNetName(std::string_view name) { return startsWith(name, "probe:") || hasScheme(name); }

// The contents of args:// and about://, or nullopt when the name is neither, or is
// args:// with no -guestarg given. See PCDRV.md in ps1dev/standards.
std::optional<std::string> pcdrvBufferContents(std::string_view name) {
    if (name == "args://") {
        auto& guestArgs = PCSX::g_system->getArgs().getGuestArgs();
        if (guestArgs.empty()) return std::nullopt;
        std::string ret;
        for (auto& arg : guestArgs) {
            ret += arg;
            ret += '\0';
        }
        return ret;
    }
    if (name == "about://") {
        auto& debugSettings = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>();
        auto& version = PCSX::g_system->getVersion().version;
        bool net = false;
#ifndef __EMSCRIPTEN__
        net = debugSettings.get<PCSX::Emulator::DebugSettings::PCdrvNet>();
#endif
        std::string schemes = "about";
        if (!PCSX::g_system->getArgs().getGuestArgs().empty()) schemes += " args";
        if (net) schemes += " tcp";
        return fmt::format("host=pcsx-redux\nversion={}\nfiles=1\nschemes={}\nprobe={}\n",
                           version.empty() ? "unknown" : version, schemes, net ? "net" : "");
    }
    return std::nullopt;
}

}  // namespace

PCSX::R3000Acpu::PCdrvFile* PCSX::R3000Acpu::openPCdrvMember(const std::string& filename, bool writable) {
    auto& debugSettings = g_emulator->settings.get<Emulator::SettingDebugSettings>();
    std::filesystem::path base = debugSettings.get<Emulator::DebugSettings::PCdrvBase>();
    if (!m_pcdrvArchive || (m_pcdrvArchive->base != base)) m_pcdrvArchive.emplace(base, ArchiveDirectory::open(base));
    auto& archive = m_pcdrvArchive->directory;
    if (!archive) return nullptr;
    IO<File> file(writable ? new FailedFile() : archive->openFile(filename));
    if (file.isA<ZReader>()) file = IO<File>(new ZCache(file.asA<ZReader>()));
    return new PCdrvFile(std::move(file), PCdrvFile::Kind::Member);
}

void PCSX::R3000Acpu::psxShutdown() { Shutdown(); }

// CE holds bits 27-26 of the opcode that raised the exception, or that an interrupt was taken on. A data bus
// error leaves those of the next opcode. When the fetch itself faults there is none, and they are from the last one
// that ran.
uint32_t PCSX::R3000Acpu::exceptionCE(Exception e) const {
    const uint32_t old = m_regs.CP0.n.Cause & 0x30000000;
    const uint32_t pc = m_regs.pc;
    if ((e == Exception::InstructionBusError) ||
        ((e == Exception::LoadAddressError) && (m_regs.CP0.n.BadVAddr == pc))) {
        return (m_regs.code << 2) & 0x30000000;
    }
    const auto* opcode =
        g_emulator->m_mem->getPointer<uint32_t>((e == Exception::DataBusError ? pc + 4 : pc) & 0xfffffffc);
    return opcode ? (*opcode << 2) & 0x30000000 : old;
}

// An exception in recompiled code, on the instruction at PC, in the slot of a branch that goes on at next.
void PCSX::R3000Acpu::slotException(uint32_t code, uint32_t branch, uint32_t next) {
    // PC is the instruction after the slot for a data bus error
    const bool dbe = code == (static_cast<uint32_t>(Exception::DataBusError) << 2);
    const bool taken = (next != m_regs.pc + (dbe ? 0 : 4)) || targetsNextInstruction(branch);
    if (!exception(code, true)) {
        m_regs.pc.raw() = next;  // PCdrv handled a BREAK
        return;
    }
    m_regs.CP0.n.EPC = branch;
    if (taken) m_regs.CP0.n.Cause |= c_causeBT;
}

// For a branch that goes on with the instruction after its slot: is it taken, with a target there? The registers
// are the ones after the slot, which only matters when the slot, or a link, changed what such a branch compares.
bool PCSX::R3000Acpu::targetsNextInstruction(uint32_t branch) const {
    const auto* pointer = g_emulator->m_mem->getPointer<uint32_t>(branch);
    if (!pointer) return false;
    const uint32_t code = *pointer;
    const uint32_t op = code >> 26;
    if ((op == 0) || (op == 2) || (op == 3)) return true;  // JR, JALR, J and JAL
    if ((code & 0xffff) != 1) return false;
    const int32_t rs = m_regs.GPR.r[(code >> 21) & 0x1f];
    const int32_t rt = m_regs.GPR.r[(code >> 16) & 0x1f];
    switch (op) {
        case 0x01:
            return ((code >> 16) & 1) ? rs >= 0 : rs < 0;
        case 0x04:
            return rs == rt;
        case 0x05:
            return rs != rt;
        case 0x06:
            return rs < 0 || rs == rt;
        case 0x07:
            return rs >= 0 && rs != rt;
        default:  // BCzF always branches, BCzT never
            return ((code >> 16) & 1) == 0;
    }
}

bool PCSX::R3000Acpu::exception(uint32_t code, bool bd, bool cop0) {
    auto& emuSettings = g_emulator->settings;
    auto& debugSettings = emuSettings.get<Emulator::SettingDebugSettings>();
    unsigned ec = (code >> 2) & 0x1f;
    auto e = magic_enum::enum_cast<Exception>(ec);
    if (e.has_value()) {
        // Not under runSlice's sandbox: PCdrv reaches host files, and guest memory past the sandbox's checks.
        if (!cop0 && debugSettings.get<Emulator::DebugSettings::PCdrv>() && (e.value() == Exception::Break) &&
            !g_emulator->m_mem->m_sandbox) {
            IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
            uint32_t code = (memFile->readAt<uint32_t>(m_regs.pc) >> 6) & 0xfffff;
            auto& regs = m_regs.GPR.n;
            uint16_t fd = 0;
            landDelayedLoads();
            switch (code) {
                case 0x101: {  // PCinit
                    closeAllPCdrvFiles();
                    regs.v0 = 0;
                    regs.v1 = 0;
                    m_regs.pc.increment();
                    return false;
                }
                case 0x102: {  // PCcreat
                    if (m_availableFDs.empty()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    memFile->rSeek(m_regs.GPR.n.a0);
                    auto filename = memFile->gets<false>();
                    if (isPCdrvNetName(filename)) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    std::filesystem::path basepath = debugSettings.get<Emulator::DebugSettings::PCdrvBase>();
                    fd = m_availableFDs.front();
                    auto member = openPCdrvMember(filename, true);
                    auto file = m_pcdrvFiles.insert(
                        fd, member ? member : new PCdrvFile(basepath / pathFromBytes(filename), FileOps::TRUNCATE));
                    file->m_relativeFilename = filename;
                    if ((*file)->failed()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        delete &*file;
                    } else {
                        m_availableFDs.pop_front();
                        regs.v0 = 0;
                        regs.v1 = fd;
                    }
                    m_regs.pc.increment();
                    return false;
                }
                case 0x103: {  // PCopen
                    if (m_availableFDs.empty()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    memFile->rSeek(m_regs.GPR.n.a0);
                    auto filename = memFile->gets<false>();
                    if (auto contents = pcdrvBufferContents(filename)) {
                        Slice slice;
                        slice.acquire(std::move(*contents));
                        fd = m_availableFDs.front();
                        m_availableFDs.pop_front();
                        auto file = m_pcdrvFiles.insert(
                            fd, new PCdrvFile(IO<File>(new BufferFile(std::move(slice))), PCdrvFile::Kind::Buffer));
                        file->m_relativeFilename = filename;
                        regs.v0 = 0;
                        regs.v1 = fd;
                        m_regs.pc.increment();
                        return false;
                    }
                    if (isPCdrvNetName(filename)) {
                        // Network names never become file paths.
                        pcdrvOpenNet(filename);
                        m_regs.pc.increment();
                        return false;
                    }
                    std::filesystem::path basepath = debugSettings.get<Emulator::DebugSettings::PCdrvBase>();
                    PCdrvFiles::iterator file;
                    auto path = basepath / pathFromBytes(filename);
                    fd = m_availableFDs.front();
                    if (auto member = openPCdrvMember(filename, regs.a2 != 0)) {
                        file = m_pcdrvFiles.insert(fd, member);
                    } else if (regs.a2 == 0) {
                        file = m_pcdrvFiles.insert(fd, new PCdrvFile(path));
                    } else {
                        file = m_pcdrvFiles.insert(fd, new PCdrvFile(path, FileOps::READWRITE));
                    }
                    file->m_relativeFilename = filename;
                    if ((*file)->failed()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        delete &*file;
                    } else {
                        m_availableFDs.pop_front();
                        regs.v0 = 0;
                        regs.v1 = fd;
                    }
                    m_regs.pc.increment();
                    return false;
                }
                case 0x104: {  // PCclose
                    fd = m_regs.GPR.n.a0;
                    auto file = m_pcdrvFiles.find(fd);
                    if (file == m_pcdrvFiles.end()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                    } else {
                        (*file)->close();
                        regs.v0 = 0;
                        regs.v1 = 0;
                        delete &*file;
                        m_availableFDs.push_back(fd);
                    }
                    m_regs.pc.increment();
                    return false;
                }
                case 0x105: {  // PCread
                    auto filei = m_pcdrvFiles.find(m_regs.GPR.n.a1);
                    if (filei == m_pcdrvFiles.end()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    if (filei->isBuffer()) {
                        // Unlike a file, the end of the buffer reads as 0 bytes, not as an error.
                        IO<File> file = *filei;
                        // Clamped first: read() allocates the size it is given.
                        size_t left = file->size() - file->rTell();
                        const size_t want = std::min(static_cast<size_t>(regs.a2), left);
                        auto slice = file->read(want);
                        // Nothing read with bytes left means the read itself failed.
                        if (want && !slice.size()) {
                            regs.v0 = -1;
                            regs.v1 = -1;
                            m_regs.pc.increment();
                            return false;
                        }
                        regs.v0 = 0;
                        regs.v1 = slice.size();
                        if (slice.size()) memFile->writeAt(std::move(slice), regs.a3);
                        m_regs.pc.increment();
                        return false;
                    }
                    if (filei->m_kind != PCdrvFile::Kind::File) {
                        pcdrvReadNet(*filei, memFile);
                        m_regs.pc.increment();
                        return false;
                    }
                    IO<File> file = *filei;
                    if (file->failed() || file->eof()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    auto slice = file->read(regs.a2);
                    regs.v0 = 0;
                    regs.v1 = slice.size();
                    memFile->writeAt(std::move(slice), regs.a3);
                    m_regs.pc.increment();
                    return false;
                }
                case 0x106: {  // PCwrite
                    auto filei = m_pcdrvFiles.find(m_regs.GPR.n.a1);
                    if (filei == m_pcdrvFiles.end()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    IO<File> file = *filei;
                    if (filei->refusesWrite()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    auto slice = memFile->readAt(regs.a2, regs.a3);
                    if ((regs.v1 = file->write(slice.data(), slice.size())) < 0) {
                        regs.v0 = -1;
                    } else {
                        regs.v0 = 0;
                    }
                    m_regs.pc.increment();
                    return false;
                }
                case 0x107: {  // PClseek
                    auto filei = m_pcdrvFiles.find(m_regs.GPR.n.a0);
                    if (filei == m_pcdrvFiles.end()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    if ((filei->m_kind != PCdrvFile::Kind::File) && !filei->isBuffer()) {
                        regs.v0 = -1;
                        regs.v1 = -1;
                        m_regs.pc.increment();
                        return false;
                    }
                    IO<File> file = *filei;
                    int wheel;
                    switch (regs.a3) {
                        case 0:
                            wheel = SEEK_SET;
                            break;
                        case 1:
                            wheel = SEEK_CUR;
                            break;
                        case 2:
                            wheel = SEEK_END;
                            break;
                        default:
                            regs.v0 = -1;
                            regs.v1 = -1;
                            m_regs.pc.increment();
                            return false;
                    }
                    // The guest passes a signed int offset.
                    const int32_t offset = int32_t(regs.a2);
                    ssize_t ret;
                    try {
                        ret = file->rSeek(offset, wheel);
                        if (ret >= 0 && file->writable()) file->wSeek(offset, wheel);
                    } catch (...) {
                        // Some backends throw on a position before the start of the file.
                        ret = -1;
                    }
                    if (ret < 0) {
                        regs.v0 = -1;
                        regs.v1 = ret;
                        m_regs.pc.increment();
                        return false;
                    }

                    if (ret >= 0) {
                        regs.v0 = 0;
                        regs.v1 = file->rTell();
                    } else {
                        regs.v0 = -1;
                        regs.v1 = ret;
                    }
                    m_regs.pc.increment();
                    return false;
                }
                default:
                    break;
            }
        }
        ec = 1 << ec;
        if (!g_system->getArgs().isTestModeEnabled() &&
            ((debugSettings.get<Emulator::DebugSettings::FirstChanceException>() & ec) != 0)) {
            auto name = magic_enum::enum_name(e.value());
            g_system->printf(fmt::format("First chance exception: {} from 0x{:08x}\n", name, m_regs.pc).c_str());
            g_system->pause(true);
        }
    }

    m_inISR = true;

    // Only BD, BT, CE and ExcCode change. The software interrupt bits stay (nugget tests/cpu/exception-state).
    const uint32_t oldCause = m_regs.CP0.n.Cause;
    uint32_t cause = (code & 0x47c) | (oldCause & 0x300) | exceptionCE(static_cast<Exception>((code >> 2) & 0x1f));

    // Set the EPC & PC. BT is up to the caller, which knows the branch.
    if (bd) {
        cause |= c_causeBD;
        m_regs.CP0.n.EPC = m_regs.pc - 4;
    } else {
        m_regs.CP0.n.EPC = m_regs.pc;
    }

    if (m_regs.CP0.n.Status & 0x400000) {
        m_regs.pc.raw() = 0xbfc00180;
    } else {
        m_regs.pc.raw() = 0x80000080;
    }

    if (cop0) m_regs.pc.raw() -= 0x40;

    m_regs.CP0.n.Cause = cause;
    // Set the Status
    m_regs.CP0.n.Status = (m_regs.CP0.n.Status & ~0x3f) | ((m_regs.CP0.n.Status & 0xf) << 2);
    return true;
}

void PCSX::R3000Acpu::restorePCdrvFile(const std::string& filename, uint16_t fd, bool writable, ssize_t readPosition,
                                       ssize_t writePosition) {
    auto& emuSettings = g_emulator->settings;
    auto& debugSettings = emuSettings.get<Emulator::SettingDebugSettings>();
    std::filesystem::path basepath = debugSettings.get<Emulator::DebugSettings::PCdrvBase>();
    auto path = basepath / pathFromBytes(filename);
    PCdrvFile* file;
    if (auto member = openPCdrvMember(filename, writable)) {
        file = member;
    } else if (writable) {
        // Neither truncate nor append: the guest's writes go where its write position says.
        file = new PCdrvFile(path, FileOps::READWRITE);
        if ((*file)->failed()) {
            delete file;
            // Only recreate a file that is gone: one that merely failed to open keeps its contents.
            std::error_code ec;
            if (std::filesystem::exists(path, ec) || ec) return;
            file = new PCdrvFile(path, FileOps::TRUNCATE);
        }
    } else {
        file = new PCdrvFile(path);
    }
    if ((*file)->failed()) {
        delete file;
        return;
    }
    file->m_relativeFilename = filename;
    if (readPosition < 0) {
        (*file)->rSeek(0, SEEK_END);
    } else {
        (*file)->rSeek(readPosition, SEEK_SET);
    }
    if (writable) {
        if (writePosition < 0) {
            (*file)->wSeek(0, SEEK_END);
        } else {
            (*file)->wSeek(writePosition, SEEK_SET);
        }
    }
    m_pcdrvFiles.insert(fd, file);
    for (auto f = m_availableFDs.begin(); f != m_availableFDs.end(); f++) {
        if (*f == fd) {
            m_availableFDs.erase(f);
            break;
        }
    }
}

void PCSX::R3000Acpu::branchTest() {
    BetweenBlocks betweenBlocks(*this);
    branchTestEvents();
    // Last, so that a snapshot taken at a vsync doesn't leave the scheduled callbacks and the
    // interrupt check of this branchTest() for whoever restores it: Execute() starts by
    // running an instruction, and they'd wait until the next branch.
    g_emulator->flushRewindCapture();
}

bool PCSX::R3000Acpu::failedFetch() {
    const uint32_t pc = m_regs.pc;
    if (pc & 3) {
        m_regs.code = 0;  // as below
        misalignedFetch(false);
        return true;
    }
    const uint32_t opcode = g_emulator->m_mem->read32(pc, Memory::ReadType::Instr);
    const bool faulted = m_faultedFetch == pc;
    m_faultedFetch = c_noFetch;
    // An open bus reads as a reserved opcode
    if (!faulted && (opcode != 0xffffffff)) return false;
    m_regs.code = 0;  // for Cause.CE: what ran last isn't known here, take a nop
    landDelayedLoads();
    if (faulted) {
        g_system->log(LogClass::CPU, _("Instruction bus error from 0x%08x\n"), pc);
        exception(Exception::InstructionBusError, false);
    } else {
        g_system->log(LogClass::CPU, _("Encountered reserved opcode from 0x%08x, firing an exception\n"), pc);
        exception(Exception::ReservedInstruction, false);
    }
    // It took an instruction's time, as in the interpreter: an MTC2 in the delay slot before it is that much closer.
    if (m_gtePendingCount) gteTickWrites();
    return true;
}

void PCSX::R3000Acpu::branchTestEvents() {
    const uint64_t cycle = m_regs.cycle;

    // Advance any docked PocketStation by the elapsed R3000A cycles. This inter-burst boundary is
    // where the ARM7 catch-up lives (see SIO::stepPocketstation / sio.h): it keeps the device
    // within a few cycles of current so its COM/FIQ handler services each SIO byte in time. Cheap
    // early-return when nothing is docked.
    g_emulator->m_sio->stepPocketstation();

    if (cycle >= g_emulator->m_counters->m_psxNextCounter) g_emulator->m_counters->update();
    g_emulator->dispatchVSync();

    // This runs on every branch, so only pay for the locked exchange when the flag is up.
    if (m_regs.spuInterrupt.load(std::memory_order_relaxed) && m_regs.spuInterrupt.exchange(false)) {
        g_emulator->m_spu->interrupt();
    }

    const uint32_t scheduleMask = m_regs.scheduleMask;

    uint64_t* targets = m_regs.scheduleTargets;

    if ((scheduleMask != 0) && (m_regs.lowestTarget <= cycle)) {
        // The callbacks may schedule more events, which lowers this one too.
        m_regs.lowestTarget = std::numeric_limits<int64_t>::max();
#define checkAndUpdate(irq_, act)                             \
    {                                                         \
        constexpr unsigned irq = static_cast<unsigned>(irq_); \
        constexpr uint32_t mask = 1 << irq;                   \
        if ((scheduleMask & mask) != 0) {                     \
            uint64_t target = targets[irq];                   \
            int64_t dist = target - cycle;                    \
            if (dist > 0) {                                   \
                if (target < m_regs.lowestTarget) {           \
                    m_regs.lowestTarget = target;             \
                }                                             \
            } else {                                          \
                m_regs.scheduleMask &= ~mask;                 \
                act();                                        \
            }                                                 \
        }                                                     \
    }
        checkAndUpdate(Schedule::SIO, g_emulator->m_sio->scheduledCallback);
        checkAndUpdate(Schedule::SIO1, g_emulator->m_sio1->scheduledCallback);
        checkAndUpdate(Schedule::CDRFIFO, g_emulator->m_cdrom->fifoScheduledCallback);
        checkAndUpdate(Schedule::CDRCOMMANDS, g_emulator->m_cdrom->commandsScheduledCallback);
        checkAndUpdate(Schedule::CDREAD, g_emulator->m_cdrom->readScheduledCallback);
        checkAndUpdate(Schedule::GPUDMA, GPU::gpuInterrupt);
        checkAndUpdate(Schedule::MDECOUTDMA, g_emulator->m_mdec->scheduledCallback1);
        checkAndUpdate(Schedule::SPUDMA, spuInterrupt);
        checkAndUpdate(Schedule::MDECINDMA, g_emulator->m_mdec->scheduledCallback0);
        checkAndUpdate(Schedule::GPUOTCDMA, gpuotcInterrupt);
        checkAndUpdate(Schedule::CDRDMA, g_emulator->m_cdrom->scheduledDmaCallback);
        checkAndUpdate(Schedule::LUA, [this] {
            g_emulator->m_lua->interrupt();
            // Scripts can write to the i-cache.
            memset(m_iCacheKnown, 0, sizeof(m_iCacheKnown));
        });
        checkAndUpdate(Schedule::SPUIRQ, [] { g_emulator->m_spu->eventDue(); });
        checkAndUpdate(Schedule::SIOTX, g_emulator->m_sio->transmitterCallback);
    }
    auto& mem = g_emulator->m_mem;
    auto istat = mem->readHardwareRegister<Memory::ISTAT>();
    auto imask = mem->readHardwareRegister<Memory::IMASK>();
    if ((istat & imask) && ((m_regs.CP0.n.Status & 0x401) == 0x401)) {
        // If the next instruction is a GTE instruction sans LWC2/SWC2, there's a hardware bug where the instruction
        // gets executed
        // But EPC still ends up pointing to the GTE instruction. In this case, the BIOS will add 4 to EPC to skip
        // the GTE instruction. To deal with this, we do not fire IRQs if the next instruction is a GTE instruction
        // https://psx-spx.consoledev.net/cpuspecifications/#interrupts-vs-gte-commands
        uint32_t next = mem->read32(m_regs.pc, Memory::ReadType::Instr);
        m_faultedFetch = c_noFetch;           // that was no fetch
        if (((next >> 24) & 0xfe) == 0x4a) {  // Return if it's a GTE instruction
            return;
        }

        // A load that the last instruction started lands before the handler's first one.
        landDelayedLoads();

        // A taken branch in the slot of another one leaves its own jump pending here. Taken or not, the next
        // instruction is that branch's delay slot. The interrupt is taken on that delay slot: EPC is the
        // branch with BD set, and the pending jump is dropped, since returning runs the branch again.
        bool jumps = false;
        for (auto& pending : m_delayedLoadInfo) {
            jumps = jumps || pending.pcActive;
            pending.pcActive = false;
            pending.fromLink = false;
        }
        if (m_nextIsBranchSlot) {
            m_nextIsBranchSlot = false;
            m_nextIsDelaySlot = false;
            if (R3000Acpu::exception(0x400, true)) {
                m_regs.CP0.n.EPC = m_nextSlotBranchPC;
                if (jumps) m_regs.CP0.n.Cause |= c_causeBT;
            }
            return;
        }
        exception(0x400, 0);
    }
}

void PCSX::R3000Acpu::psxSetPGXPMode(uint32_t pgxpMode) {
    SetPGXPMode(pgxpMode);
    // g_emulator->m_cpu->Reset();
}

std::unique_ptr<PCSX::R3000Acpu::Handoff> PCSX::R3000Acpu::release() {
    auto handoff = std::make_unique<Handoff>();
    memcpy(reinterpret_cast<void*>(&handoff->regs), &m_regs, sizeof(m_regs));
    handoff->symbols = std::move(m_symbols);
    std::copy(std::begin(m_scheduleScales), std::end(m_scheduleScales), std::begin(handoff->scheduleScales));
    handoff->shellStarted = m_shellStarted;
    handoff->frameDone = m_frameDone;
    handoff->inISR = m_inISR;
    handoff->stackBounds = m_stackBounds;
    exportDelayedLoad();
    handoff->delayedLoadInfo = m_delayedLoadInfo;
    handoff->currentDelayedLoad = m_currentDelayedLoad;
    std::copy(std::begin(m_gtePending), std::end(m_gtePending), handoff->gtePending.begin());
    handoff->gtePendingCount = m_gtePendingCount;
    while (!m_pcdrvFiles.empty()) {
        auto file = m_pcdrvFiles.begin();
        handoff->pcdrvFiles.insert(file->getKey(), &*file);
    }
    handoff->availableFDs = std::move(m_availableFDs);
    handoff->pcdrvArchive = std::move(m_pcdrvArchive);
    return handoff;
}

void PCSX::R3000Acpu::adopt(std::unique_ptr<Handoff>&& handoff) {
    memcpy(reinterpret_cast<void*>(&m_regs), &handoff->regs, sizeof(m_regs));
    m_symbols = std::move(handoff->symbols);
    std::copy(std::begin(handoff->scheduleScales), std::end(handoff->scheduleScales), std::begin(m_scheduleScales));
    m_shellStarted = handoff->shellStarted;
    m_frameDone = handoff->frameDone;
    m_inISR = handoff->inISR;
    m_stackBounds = handoff->stackBounds;
    m_delayedLoadInfo = handoff->delayedLoadInfo;
    m_currentDelayedLoad = handoff->currentDelayedLoad;
    importDelayedLoad(true);
    std::copy(handoff->gtePending.begin(), handoff->gtePending.end(), std::begin(m_gtePending));
    m_gtePendingCount = handoff->gtePendingCount;
    while (!handoff->pcdrvFiles.empty()) {
        auto file = handoff->pcdrvFiles.begin();
        m_pcdrvFiles.insert(file->getKey(), &*file);
    }
    m_availableFDs = std::move(handoff->availableFDs);
    m_pcdrvArchive = std::move(handoff->pcdrvArchive);
    // The recompilers do not keep the i-cache up to date.
    invalidateCache();
}

// What the last cpu deleted was built in, which the next one gets.
static void* s_freeStorage = nullptr;

void* PCSX::R3000Acpu::operator new(size_t size) {
    assert(size <= c_storageSize);
    if (s_freeStorage) return std::exchange(s_freeStorage, nullptr);
    return ::operator new(c_storageSize, c_storageAlignment);
}

void PCSX::R3000Acpu::operator delete(void* ptr) {
    if (!ptr) return;
    // With several emulators alive, as in the tests, there can be one already.
    void* const old = std::exchange(s_freeStorage, ptr);
    if (old) ::operator delete(old, c_storageAlignment);
}

std::unique_ptr<PCSX::R3000Acpu> PCSX::Cpus::Interpreted() {
    std::unique_ptr<PCSX::R3000Acpu> cpu = getInterpreted();
    if (cpu->Implemented()) return cpu;
    return nullptr;
}

std::unique_ptr<PCSX::R3000Acpu> PCSX::Cpus::DynaRec() {
    std::unique_ptr<PCSX::R3000Acpu> cpu = getDynaRec();
    // An architecture with no dynarec at all returns nullptr here, which is not
    // the same as one whose dynarec reports itself unimplemented.
    if (cpu && cpu->Implemented()) return cpu;
    return nullptr;
}

void PCSX::R3000Acpu::processA0KernelCall(uint32_t call) {
    auto& r = m_regs.GPR.n;

    switch (call) {
        case 0x03: {  // write
            if (r.a0 != 1) break;
            IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
            uint32_t size = r.a2;
            r.v0 = size;
            memFile->rSeek(r.a1);
            while (size--) {
                g_system->biosPutc(memFile->getc());
            }
            break;
        }
        case 0x09: {  // putc
            g_system->biosPutc(r.a0);
            break;
        }
        case 0x3c: {  // putchar
            g_system->biosPutc(r.a0);
            break;
        }
        case 0x3e: {  // puts
            IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
            memFile->rSeek(r.a0);
            auto str = memFile->gets<false>();
            for (auto c : str) {
                g_system->biosPutc(c);
            }
            break;
        }
    }
}

void PCSX::R3000Acpu::processB0KernelCall(uint32_t call) {
    auto& r = m_regs.GPR.n;

    switch (call) {
        case 0x35: {  // write
            if (r.a0 != 1) break;
            IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
            uint32_t size = r.a2;
            r.v0 = size;
            memFile->rSeek(r.a1);
            while (size--) {
                g_system->biosPutc(memFile->getc());
            }
            break;
        }
        case 0x3b: {  // putc
            g_system->biosPutc(r.a0);
            break;
        }
        case 0x3d: {  // putchar
            g_system->biosPutc(r.a0);
            break;
        }
        case 0x3f: {  // puts
            IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
            memFile->rSeek(r.a0);
            auto str = memFile->gets<false>();
            for (auto c : str) {
                g_system->biosPutc(c);
            }
            break;
        }
    }
}

std::pair<const uint32_t, std::string>* PCSX::R3000Acpu::findContainingSymbol(uint32_t addr) {
    return const_cast<std::pair<const uint32_t, std::string>*>(findContainingSymbol(m_symbols, addr));
}

const std::pair<const uint32_t, std::string>* PCSX::R3000Acpu::findContainingSymbol(
    const std::map<uint32_t, std::string>& symbols, uint32_t addr) {
    auto symBefore = symbols.upper_bound(addr);
    if (symBefore != symbols.begin()) {  // verify there is actually a symbol before addr
        symBefore--;
        if (symBefore->first != addr) {
            PCSX::PSXAddress addrInfo(addr);
            PCSX::PSXAddress symbolInfo(symBefore->first);
            if (addrInfo.segment != symbolInfo.segment) {
                // if the symbol is different and not in the same memory region, it'd be wrong
                return nullptr;
            }
        }
        return &*symBefore;
    }
    return nullptr;
}

std::string* PCSX::R3000Acpu::getSymbolAt(uint32_t addr) {
    auto symBefore = m_symbols.find(addr);
    if (symBefore != m_symbols.end()) {
        return &symBefore->second;
    }
    return nullptr;
}

void PCSX::R3000Acpu::loadSymbols(IO<File> file, std::map<uint32_t, std::string>& symbols) {
    while (!file->failed() && !file->eof()) {
        const std::string line = file->gets();
        auto tokens = StringsHelpers::split(std::string_view(line), " \t");
        // nm has the type of the symbol in between, as a letter.
        if ((tokens.size() == 3) && (tokens[1].size() == 1)) tokens.erase(tokens.begin() + 1);
        if (tokens.size() != 2) continue;
        auto number = tokens[0];
        if (StringsHelpers::startsWith(number, "0x") || StringsHelpers::startsWith(number, "0X")) {
            number.remove_prefix(2);
        }
        uint32_t address = 0;
        const auto result = std::from_chars(number.data(), number.data() + number.size(), address, 16);
        if ((result.ec != std::errc()) || (result.ptr != number.data() + number.size())) continue;
        symbols[address] = tokens[1];
    }
}
