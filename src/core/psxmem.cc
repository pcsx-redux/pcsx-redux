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

#include "core/psxmem.h"

#include <zlib.h>

#include <bit>
#include <map>
#include <string_view>

#include "core/alloc-tracker.h"
#include "core/pio-cart.h"
#include "core/psxhw.h"
#include "core/r3000a.h"
#include "mips-common/util/encoder.hh"
#include "support/file.h"
#include "supportpsx/binloader.h"

static const std::map<uint32_t, std::string_view> s_knownBioses = {
#ifdef USE_ADLER
    {0x1002e6b5, "SCPH-1002 (EU)"},
    {0x1ac46cf1, "SCPH-5000 (JP)"},
    {0x24e21a0e, "SCPH-7003 (US)"},
    {0x38f5c1fe, "SCPH-1000 (JP)"},
    {0x42ea6879, "SCPH-1002 - DTLH-3002 (EU)"},
    {0x48ba1524, "????"},
    {0x4e501b56, "SCPH-5502 - SCPH-5552 (2) (EU)"},
    {0x560e2da1, "????"},
    {0x61e5b760, "SCPH-7001 (US)"},
    {0x649db764, "SCPH-7502 (EU)"},
    {0x68d2dd36, "????"},
    {0x68ee15cc, "SCPH-5502 - SCPH-5552 (EU)"},
    {0x7de956a4, "SCPH-101"},
    {0x80a156a8, "????"},
    {0x9e7d4faa, "SCPH-3000 (JP)"},
    {0x9eff111b, "SCPH-7000 (JP)"},
    {0xa6cf18fe, "SCPH-5500 (JP)"},
    {0xa8e56981, "SCPH-3500 (JP)"},
    {0xb6ef0d64, "????"},
    {0xd10b6509, "????"},
    {0xdaa2e0a6, "SCPH-1001 - DTLH-3000 (US)"},
    {0xe7ca4fad, "????"},
    {0xf380c9ff, "SCPH-5000"},
    {0xfb4afc11, "SCPH-5000 (2)"},
#else
    {0x0bad7ea9, "????"},
    {0x171bdcec, "SCPH-101"},
    {0x1e26792f, "SCPH-1002 - DTLH-3002 (EU)"},
    {0x24fc7e17, "SCPH-5000 (JP)"},
    {0x318178bf, "SCPH-7502 (EU)"},
    {0x3539def6, "SCPH-3000 (JP)"},
    {0x37157331, "SCPH-1001 - DTLH-3000 (US)"},
    {0x3b601fc8, "SCPH-1000 (JP)"},
    {0x4d9e7c86, "SCPH-5502 - SCPH-5552 (2) (EU)"},
    {0x502224b6, "SCPH-7001 (US)"},
    {0x55847d8c, "????"},
    {0x76b880e5, "????"},
    {0x826ac185, "SCPH-5000"},
    {0x86c30531, "????"},
    {0x8c93a399, "SCPH-5000 (2)"},
    {0x8d8cb7e4, "SCPH-7003 (US)"},
    {0x9bb87c4b, "SCPH-1002 (EU)"},
    {0xaff00f2f, "????"},
    {0xbc190209, "SCPH-3500 (JP)"},
    {0xd786f0b9, "SCPH-5502 - SCPH-5552 (EU)"},
    {0xdecb22f5, "????"},
    {0xec541cd0, "SCPH-7000 (JP)"},
    {0xf2af798b, "????"},
    {0xff3eeb8c, "SCPH-5500 (JP)"},
#endif
};

PCSX::Memory::Memory() : m_listener(g_system->m_eventBus) {
    m_listener.listen<Events::ExecutionFlow::Reset>([this](auto &) {
        // Soft resets too: the next program may reuse the memory.
        m_profilerHeader = 0;
        free(m_msanRAM);
        free(m_msanUsableBitmap);
        free(m_msanInitializedBitmap);
        m_msanRAM = nullptr;
        m_msanUsableBitmap = nullptr;
        m_msanInitializedBitmap = nullptr;
        m_msanAllocs.clear();
    });
}

int PCSX::Memory::init() {
    m_readLUT = (uint8_t **)calloc(0x10000, sizeof(void *));
    m_writeLUT = (uint8_t **)calloc(0x10000, sizeof(void *));

    // Init all memory as named mappings
    bool success = m_wramShared.init("wram", 0x00800000, true);
    if (!success) g_system->message(_("SharedMem failed to share memory for wram, falling back to memory alloc\n"));
    m_wram = m_wramShared.getPtr();

    m_exp1 = (uint8_t *)calloc(0x00800000, 1);
    m_hard = (uint8_t *)calloc(0x00010000, 1);
    m_bios = (uint8_t *)calloc(0x00080000, 1);
    m_sram = (uint8_t *)calloc(0x00200000, 1);

    if (m_readLUT == NULL || m_writeLUT == NULL || m_wram == NULL || m_exp1 == NULL || m_bios == NULL ||
        m_sram == NULL || m_hard == NULL) {
        g_system->message("%s", _("Error allocating memory!"));
        return -1;
    }

    // EXP1
    if (g_emulator->settings.get<Emulator::SettingPIOConnected>().value) {
        // Don't overwrite LUTs if not connected, in case these have been set externally
        g_emulator->m_pioCart->setLuts();
    }

    for (int i = 0; i < 0x08; i++) {
        m_readLUT[i + 0x1fc0] = (uint8_t *)&m_bios[i << 16];
    }

    memcpy(m_readLUT + 0x9fc0, m_readLUT + 0x1fc0, 0x08 * sizeof(void *));
    memcpy(m_readLUT + 0xbfc0, m_readLUT + 0x1fc0, 0x08 * sizeof(void *));

    // DTL-H2000 dev board BIOS SRAM: 2MB of writable static RAM at 0x1fa00000,
    // mirrored across kuser/kseg0/kseg1. setLuts() only touches the main-RAM pages,
    // so these entries are safe to set once here.
    for (int i = 0; i < 0x20; i++) {
        m_readLUT[i + 0x1fa0] = (uint8_t *)&m_sram[i << 16];
        m_writeLUT[i + 0x1fa0] = (uint8_t *)&m_sram[i << 16];
    }
    memcpy(m_readLUT + 0x9fa0, m_readLUT + 0x1fa0, 0x20 * sizeof(void *));
    memcpy(m_readLUT + 0xbfa0, m_readLUT + 0x1fa0, 0x20 * sizeof(void *));
    memcpy(m_writeLUT + 0x9fa0, m_writeLUT + 0x1fa0, 0x20 * sizeof(void *));
    memcpy(m_writeLUT + 0xbfa0, m_writeLUT + 0x1fa0, 0x20 * sizeof(void *));

    setLuts();

    m_memoryAsFile = new MemoryAsFile(this);

    return 0;
}

bool PCSX::Memory::loadEXP1FromFile(std::filesystem::path rom_path) {
    const size_t exp1_size = 0x00040000;
    bool result = false;

    auto &exp1Path = rom_path;
    if (!exp1Path.empty()) {
        IO<File> f(new PosixFile(exp1Path.string()));
        if (f->failed()) {
            g_system->printf(_("Could not open EXP1:\"%s\".\n"), exp1Path.string());
        }

        if (!f->failed()) {
            size_t rom_size = (f->size() > exp1_size) ? exp1_size : f->size();
            memset(m_exp1, 0xff, exp1_size);
            f->read(m_exp1, rom_size);
            f->close();
            g_system->printf(_("Loaded %i bytes to EXP1 from file: %s\n"), rom_size, exp1Path.string());
            result = true;
        }
    } else {
        // Empty path passed to function, wipe memory and treat as success
        memset(m_exp1, 0xff, exp1_size);
        result = true;
    }

    if (result) {
        g_emulator->settings.get<Emulator::SettingEXP1Filepath>().value = rom_path;
    }

    return result;
}

void PCSX::Memory::reset() {
    const uint8_t memsetValue = g_emulator->settings.get<Emulator::SettingMemoryFillValue>().value;
    const uint32_t bios_size = 0x00080000;
    const uint32_t exp1_size = 0x00040000;
    memset(m_wram, memsetValue, 0x00800000);
    memset(m_exp1, 0xff, exp1_size);
    memset(m_bios, 0, bios_size);
    memset(m_sram, 0, 0x00200000);
    m_psyqoHeapMetadata = 0;
    m_profilerHeader = 0;
    // Every tracked block, and every pending return capture, belongs to the
    // machine we are about to throw away.
    g_emulator->m_allocTracker->reset();
    static const uint32_t nobios[7] = {
        Mips::Encoder::lui(Mips::Encoder::Reg::V0, 0xbfc0),  // v0 = 0xbfc00000
        Mips::Encoder::lui(Mips::Encoder::Reg::V1, 0x1f80),  // v1 = 0x1f800000
        Mips::Encoder::addiu(Mips::Encoder::Reg::T0, Mips::Encoder::Reg::V0, sizeof(nobios)),
        Mips::Encoder::sw(Mips::Encoder::Reg::T0, 0x2084, Mips::Encoder::Reg::V1),  // display notification
        Mips::Encoder::li(Mips::Encoder::Reg::T1, -1),
        Mips::Encoder::j(0xbfc00000),
        // exit code: quits in test mode, pauses otherwise
        Mips::Encoder::sh(Mips::Encoder::Reg::T1, 0x2082, Mips::Encoder::Reg::V1),
    };

    int index = 0;
    for (auto w : nobios) {
        m_bios[index++] = w & 0xff;
        w >>= 8;
        m_bios[index++] = w & 0xff;
        w >>= 8;
        m_bios[index++] = w & 0xff;
        w >>= 8;
        m_bios[index++] = w & 0xff;
        w >>= 8;
    }
    std::string nobiosMessage = fmt::format("\n{:19}{}\n\n{}\n", "", _("No BIOS loaded, emulation halted."),
                                            _("Set a BIOS file into the configuration, and do a hard reset of the "
                                              "emulator.\nThe distributed OpenBIOS.bin file can be an appropriate "
                                              "BIOS replacement."));
    strcpy((char *)m_bios + index, nobiosMessage.c_str());

    uint32_t nobioscrc = crc32(0L, Z_NULL, 0);
    nobioscrc = crc32(nobioscrc, m_bios, bios_size);

    // Load BIOS
    {
        auto &biosPath = g_emulator->settings.get<Emulator::SettingBios>().value;
        IO<File> f(new PosixFile(biosPath.string()));
        if (f->failed()) {
            g_system->printf(_("Could not open BIOS:\"%s\". Retrying with the OpenBIOS\n"), biosPath.string());

            // Prefer the elf: it loads the same ROM bytes, and also brings in the BIOS symbols.
            auto openFallback = [&f](const std::filesystem::path &filename) {
                f.setFile(new PosixFile(filename));
                return !f->failed();
            };
            for (auto name : {"openbios.elf", "openbios.bin"}) {
                if (g_system->findResource(openFallback, name, "resources",
                                           std::filesystem::path("src") / "mips" / "openbios")) {
                    break;
                }
            }
            if (f->failed()) {
                g_system->printf(
                    _("Could not open OpenBIOS fallback. Things won't work properly.\nAdd a valid BIOS in the "
                      "configuration "
                      "and hard reset.\n"));
            } else {
                biosPath = f->filename();
            }
        }

        if (!f->failed()) {
            BinaryLoader::Info i;
            if (!BinaryLoader::load(f, getMemoryAsFile(), i, g_emulator->m_cpu->m_symbols)) {
                f->rSeek(0);
                f->read(m_bios, bios_size);
            }
            f->close();
            g_system->printf(_("Loaded BIOS: %s\n"), biosPath.string());
        }
    }

    if (!g_emulator->settings.get<Emulator::SettingEXP1Filepath>().value.empty()) {
        loadEXP1FromFile(g_emulator->settings.get<Emulator::SettingEXP1Filepath>().value);
    }
    if (g_emulator->settings.get<Emulator::SettingPIOConnected>().value) g_emulator->m_pioCart->setLuts();

    uint32_t crc = crc32(0L, Z_NULL, 0);
    m_biosCRC = crc = crc32(crc, m_bios, bios_size);
    auto it = s_knownBioses.find(crc);
    if (it != s_knownBioses.end()) {
        g_system->printf(_("Known BIOS detected: %s (%08x)\n"), it->second, crc);
    } else if (strncmp((const char *)&m_bios[0x78], "OpenBIOS", 8) == 0) {
        g_system->printf(_("OpenBIOS detected (%08x)\n"), crc);
    } else if (crc != nobioscrc) {
        g_system->printf(_("Unknown bios loaded (%08x)\n"), crc);
    }
    m_BIU = 0;
    m_biuWritten = false;
}

void PCSX::Memory::shutdown() {
    free(m_exp1);
    free(m_hard);
    free(m_bios);
    free(m_sram);

    free(m_readLUT);
    free(m_writeLUT);

    free(m_msanRAM);
    free(m_msanUsableBitmap);
    free(m_msanInitializedBitmap);
    m_msanRAM = nullptr;
    m_msanUsableBitmap = nullptr;
    m_msanInitializedBitmap = nullptr;
    m_msanAllocs.clear();
}

uint8_t PCSX::Memory::read8(uint32_t address, bool guest) {
    g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
    if (m_sandbox && sandboxBlocks(address)) [[unlikely]]
        return 0;
    if (isolatedLoad(address)) [[unlikely]] {
        return g_emulator->m_cpu->readICacheIsolated(address, m_BIU & c_biuTag) >> ((address & 3) * 8);
    }
    const uint32_t page = address >> 16;
    const auto pointer = (uint8_t *)m_readLUT[page];
    countNonRamAccess(address, page);
    const bool pioConnected = g_emulator->settings.get<Emulator::SettingPIOConnected>().value;

    if (pointer != nullptr) {
        // The BIOS ROM pages are mapped whole; past the window its delay/size register sets, a
        // guest load is a gap like the unmapped ones.
        if (((page & 0x1fc0) == 0x1fc0) && takeBusError(address, false, guest)) [[unlikely]] {
            return busErrorRead(address, 1);
        }
        if (msanInitialized() && inMsanRange(address)) [[unlikely]] {
            switch (msanGetStatus<1>(address)) {
                case MsanStatus::UNINITIALIZED:
                    g_system->log(LogClass::CPU, _("8-bit read from usable but uninitialized msan memory: %8.8lx\n"),
                                  address);
                    break;
                case MsanStatus::UNUSABLE:
                    g_system->log(LogClass::CPU, _("8-bit read from unusable msan memory: %8.8lx\n"), address);
                    break;
                case MsanStatus::OK:
                    return m_msanRAM[address - c_msanStart];
            }
            g_system->testQuit(c_msanExitCode);
            return 0;
        }
        [[likely]];
        const uint32_t offset = address & 0xffff;
        if (loadFillsScratchpad(address)) [[unlikely]]
            fillScratchpad(address);
        return *(pointer + offset);
    } else if (takeBusError(address, false, guest)) [[unlikely]] {
        return busErrorRead(address, 1);
    } else if (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) {
        if ((address & 0xffff) < 0x400) {
            return m_hard[address & 0x3ff];
        } else {
            return g_emulator->m_hw->read8(address);
        }
    } else if ((page & 0x1fff) >= 0x1f00 && (page & 0x1fff) < 0x1f80 && pioConnected) {
        return g_emulator->m_pioCart->read8(address);
    } else if (sendReadToLua(address, 1)) {
        auto L = *g_emulator->m_lua;
        const uint8_t ret = L.tonumber();
        L.pop();
        return ret;
    } else if (inEmptyExpansion(address)) {
        emptyExpansionAccess(address, false);
    } else if (isiCacheEnabled()) {
        g_system->log(LogClass::CPU, _("8-bit read from unknown address: %8.8lx\n"), address);
        if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
            g_system->pause();
        }
    }
    return 0xff;
}

uint16_t PCSX::Memory::read16(uint32_t address, bool guest) {
    g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
    if (m_sandbox && sandboxBlocks(address)) [[unlikely]]
        return 0;
    if (isolatedLoad(address)) [[unlikely]] {
        return g_emulator->m_cpu->readICacheIsolated(address, m_BIU & c_biuTag) >> ((address & 2) * 8);
    }
    const uint32_t page = address >> 16;
    const auto pointer = (uint8_t *)m_readLUT[page];
    countNonRamAccess(address, page);
    const bool pioConnected = g_emulator->settings.get<Emulator::SettingPIOConnected>().value;

    if (pointer != nullptr) {
        // The BIOS ROM pages are mapped whole; past the window its delay/size register sets, a
        // guest load is a gap like the unmapped ones.
        if (((page & 0x1fc0) == 0x1fc0) && takeBusError(address, false, guest)) [[unlikely]] {
            return busErrorRead(address, 2);
        }
        if (msanInitialized() && inMsanRange(address)) {
            switch (msanGetStatus<2>(address)) {
                case MsanStatus::UNINITIALIZED:
                    g_system->log(LogClass::CPU, _("16-bit read from usable but uninitialized msan memory: %8.8lx\n"),
                                  address);
                    break;
                case MsanStatus::UNUSABLE:
                    g_system->log(LogClass::CPU, _("16-bit read from unusable msan memory: %8.8lx\n"), address);
                    break;
                case MsanStatus::OK:
                    return SWAP_LEu16(*(uint16_t *)&m_msanRAM[address - c_msanStart]);
            }
            g_system->testQuit(c_msanExitCode);
            return 0;
        }
        [[likely]];
        const uint32_t offset = address & 0xffff;
        if (loadFillsScratchpad(address)) [[unlikely]]
            fillScratchpad(address);
        return SWAP_LEu16(*(uint16_t *)(pointer + offset));
    } else if (takeBusError(address, false, guest)) [[unlikely]] {
        return busErrorRead(address, 2);
    } else if (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) {
        if ((address & 0xffff) < 0x400) {
            uint16_t *ptr = (uint16_t *)&m_hard[address & 0x3ff];
            return SWAP_LEu16(*ptr);
        } else {
            return g_emulator->m_hw->read16(address);
        }
    } else if ((page & 0x1fff) >= 0x1f00 && (page & 0x1fff) < 0x1f80 && pioConnected) {
        return g_emulator->m_pioCart->read16(address);
    } else if (sendReadToLua(address, 2)) {
        auto L = *g_emulator->m_lua;
        const uint16_t ret = L.tonumber();
        L.pop();
        return ret;
    } else if (inEmptyExpansion(address)) {
        emptyExpansionAccess(address, false);
    } else if (isiCacheEnabled()) {
        g_system->log(LogClass::CPU, _("16-bit read from unknown address: %8.8lx\n"), address);
        if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
            g_system->pause();
        }
    }
    return 0xffff;
}

/* Outside the running BIU configuration the RAM write LUT is empty, and SR.IsC decides whether a
   store reaches RAM: with IsC clear it does, with IsC set it doesn't (isolatedStore takes the
   ones the i-cache gets). Until the guest first writes BIU_CONFIG, RAM stays unwritable as before. */
uint8_t *PCSX::Memory::unisolatedRamStore(uint32_t page) const {
    if (!m_biuWritten) return nullptr;
    if (g_emulator->m_cpu->m_regs.CP0.n.Status & 0x10000) return nullptr;
    const uint32_t segment = page & 0xe000;
    if ((segment != 0x0000) && (segment != 0x8000) && (segment != 0xa000)) return nullptr;
    if ((page & 0x1fff) >= 0x80) return nullptr;
    return (uint8_t *)m_readLUT[page];
}

/* COP0 SR.IsC set with BIU_CONFIG.IS1 set sends loads and stores into the i-cache (see
   R3000Acpu::readICacheIsolated), and nothing raises DBE. Only address bits 11-2 pick the i-cache
   word, so RAM, the scratchpad, I/O, unmapped space and KSEG2 all land there; sh and sb write the
   whole register, as sw does. No isolated store reaches RAM under any BIU_CONFIG. Under the running
   configuration a store to the scratchpad also writes the whole register to its scratchpad word.
   nugget tests/cpu/bcc-store, isc-bus and spad-isc have the measurements. KSEG1 was only measured
   for RAM stores, so KSEG1 loads and KSEG1 stores outside RAM keep going to memory, and BIU_CONFIG
   itself stays reachable. */
bool PCSX::Memory::isolatedLoad(uint32_t address) const {
    if (((m_BIU & c_biuIS1) == 0) || ((address >> 29) == 5) || (address == 0xfffe0130)) return false;
    return (g_emulator->m_cpu->m_regs.CP0.n.Status & 0x10000) != 0;
}

bool PCSX::Memory::isolatedStore(uint32_t address) const {
    if (((m_BIU & c_biuIS1) == 0) || (address == 0xfffe0130)) return false;
    if (((address >> 29) == 5) && ((address & 0xff800000) != 0xa0000000)) return false;
    return (g_emulator->m_cpu->m_regs.CP0.n.Status & 0x10000) != 0;
}

void PCSX::Memory::writeIsolated(uint32_t address, uint32_t value) {
    g_emulator->m_cpu->writeICacheIsolated(address, value, m_BIU & c_biuTag);
    if (biuRunning(m_BIU) && ((address & 0x7ffffc00) == 0x1f800000)) {
        uint32_t *ptr = (uint32_t *)&m_hard[address & 0x3fc];
        *ptr = SWAP_LEu32(value);
    }
}

void PCSX::Memory::fillScratchpad(uint32_t address) {
    memcpy(&m_hard[address & 0x3fc], m_readLUT[address >> 16] + (address & 0xfffc), 4);
}

uint32_t PCSX::Memory::read32(uint32_t address, ReadType readType) {
    const bool isData = readType != ReadType::Instr;
    const bool guest = readType == ReadType::Guest;
    if (isData) g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
    if (m_sandbox && isData && sandboxBlocks(address)) [[unlikely]]
        return 0;
    if (isData && isolatedLoad(address)) [[unlikely]] {
        return g_emulator->m_cpu->readICacheIsolated(address, m_BIU & c_biuTag);
    }
    const uint32_t page = address >> 16;
    const auto pointer = (uint8_t *)m_readLUT[page];
    countNonRamAccess(address, page);
    const bool pioConnected = g_emulator->settings.get<Emulator::SettingPIOConnected>().value;

    if (pointer != nullptr) {
        // The BIOS ROM pages are mapped whole; past the window its delay/size register sets, a
        // guest load is a gap like the unmapped ones.
        if (((page & 0x1fc0) == 0x1fc0) && takeBusError(address, false, guest)) [[unlikely]] {
            return busErrorRead(address, 4);
        }
        if (msanInitialized() && inMsanRange(address)) {
            switch (msanGetStatus<4>(address)) {
                case MsanStatus::UNINITIALIZED:
                    g_system->log(LogClass::CPU, _("32-bit read from usable but uninitialized msan memory: %8.8lx\n"),
                                  address);
                    break;
                case MsanStatus::UNUSABLE:
                    g_system->log(LogClass::CPU, _("32-bit read from unusable msan memory: %8.8lx\n"), address);
                    break;
                case MsanStatus::OK:
                    return SWAP_LEu32(*(uint32_t *)&m_msanRAM[address - c_msanStart]);
            }
            g_system->testQuit(c_msanExitCode);
            return 0;
        }
        [[likely]];
        const uint32_t offset = address & 0xffff;
        const bool isLoad = guest || (readType == ReadType::Data);
        if (isLoad && loadFillsScratchpad(address)) [[unlikely]]
            fillScratchpad(address);
        return SWAP_LEu32(*(uint32_t *)(pointer + offset));
    } else if ((readType == ReadType::Instr) && fetchFaults(address)) {
        g_emulator->m_cpu->fetchFaulted(address);
        return 0xffffffff;
    } else if (takeBusError(address, false, guest)) [[unlikely]] {
        return busErrorRead(address, 4);
    } else if (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) {
        if ((address & 0xffff) < 0x400) {
            uint32_t *ptr = (uint32_t *)&m_hard[address & 0x3ff];
            return SWAP_LEu32(*ptr);
        } else {
            return g_emulator->m_hw->read32(address);
        }
    } else if ((page & 0x1fff) >= 0x1f00 && (page & 0x1fff) < 0x1f80 && pioConnected) {
        return g_emulator->m_pioCart->read32(address);
    } else if (address == 0xfffe0130) {
        return m_BIU;
    } else if (sendReadToLua(address, 4)) {
        auto L = *g_emulator->m_lua;
        const uint32_t ret = L.tonumber();
        L.pop();
        return ret;
    } else if (isData && inEmptyExpansion(address)) {
        emptyExpansionAccess(address, false);
    } else if (isiCacheEnabled()) {
        g_system->log(LogClass::CPU, _("32-bit read from unknown address: %8.8lx\n"), address);
        if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
            g_system->pause();
        }
    }
    return 0xffffffff;
}

int PCSX::Memory::sendReadToLua(const uint32_t address, const size_t size) {
    // Grab a local pointer for our Lua VM interpreter
    auto L = *g_emulator->m_lua;
    int nresult = 0;
    // Try getting the symbol 'UnknownMemoryRead' from the global space, and put it on top of the stack
    L.getfield("UnknownMemoryRead", LUA_GLOBALSINDEX);
    // If top-of-stack is not nil, then we're going to try calling it.
    if (!L.isnil()) {
        try {
            // Call the function. Technically we should empty
            // the stack afterward to clean potential return
            // values from the Lua code, this is a bug in the gui code.
            const int top = L.gettop();
            L.push(lua_Number(address));
            L.push(lua_Number(size));
            nresult = L.pcall(2);
            // Discard anything more than 1 result
            for (int n = 1; n < nresult; n++) {
                L.pop();
            }
        } catch (...) {
            // If there is any error while executing the Lua code,
            // push the string "UnknownMemoryRead" on top of the stack,
            L.push("UnknownMemoryRead");
            // then push the value "nil" (rough equivalent of NULL in Lua)
            L.push();
            // This will pop a key/value pair from the stack, and set
            // the corresponding value in the global space. This effectively
            // deletes the global function on errors.
            L.settable(LUA_GLOBALSINDEX);
        }
    } else {
        // This pops the nil from the stack.
        L.pop();
    }

    return nresult;
}

bool PCSX::Memory::takeBusError(uint32_t address, bool write, bool guest) {
    if (!guest || !decodesBusError(address)) return false;
    if (!luaHandlesUnknown(write)) g_emulator->m_cpu->m_busErrorTaken = true;
    return true;
}

void PCSX::Memory::busErrorWrite(uint32_t address, size_t size, uint32_t value) {
    if (!g_emulator->m_cpu->m_busErrorTaken) sendWriteToLua(address, size, value);
}

uint32_t PCSX::Memory::busErrorRead(uint32_t address, size_t size) {
    if (!g_emulator->m_cpu->m_busErrorTaken && sendReadToLua(address, size)) {
        auto L = *g_emulator->m_lua;
        const uint32_t ret = L.tonumber();
        L.pop();
        return ret;
    }
    return 0xffffffff;
}

bool PCSX::Memory::luaHandlesUnknown(bool write) const {
    auto L = *g_emulator->m_lua;
    L.getfield(write ? "UnknownMemoryWrite" : "UnknownMemoryRead", LUA_GLOBALSINDEX);
    const bool handled = !L.isnil();
    L.pop();
    return handled;
}

bool PCSX::Memory::sendWriteToLua(const uint32_t address, const size_t size, uint32_t value) {
    auto L = *g_emulator->m_lua;
    bool write_handled = false;

    L.getfield("UnknownMemoryWrite", LUA_GLOBALSINDEX);
    if (!L.isnil()) {
        try {
            const int top = L.gettop();
            L.push(lua_Number(address));
            L.push(lua_Number(size));
            L.push(lua_Number(value));
            int nresult = L.pcall(3);

            if (nresult > 0) {
                // Discard anything more than 1 result
                for (int n = 1; n < nresult; n++) {
                    L.pop();
                }

                write_handled = L.toboolean();
                L.pop();
            }

        } catch (...) {
            L.push("UnknownMemoryWrite");
            L.push();
            L.settable(LUA_GLOBALSINDEX);
        }
    } else {
        L.pop();
    }

    return write_handled;
}

void PCSX::Memory::write8(uint32_t address, uint32_t value, bool guest) {
    g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
    if (m_sandbox && sandboxBlocksByteStore(address, value)) [[unlikely]]
        return;
    if (isolatedStore(address)) [[unlikely]] {
        writeIsolated(address, value);
        return;
    }
    const uint32_t page = address >> 16;
    const auto pointer = (uint8_t *)m_writeLUT[page];
    countNonRamAccess(address, page);
    const bool pioConnected = g_emulator->settings.get<Emulator::SettingPIOConnected>().value;

    if (pointer != nullptr) {
        if (msanInitialized() && inMsanRange(address)) {
            if (msanValidateWrite<1>(address)) {
                m_msanRAM[address - c_msanStart] = value;
            } else {
                g_system->log(LogClass::CPU, _("8-bit write to unusable msan memory: %8.8lx\n"), address);
                g_system->testQuit(c_msanExitCode);
            }
        }
        [[likely]];
        const uint32_t offset = address & 0xffff;
        *(pointer + offset) = static_cast<uint8_t>(value);
        g_emulator->m_cpu->ClearStore(address & (~3));
    } else if (const auto ram = unisolatedRamStore(page)) {
        *(ram + (address & 0xffff)) = static_cast<uint8_t>(value);
        g_emulator->m_cpu->ClearStore(address & (~3));
    } else if (takeBusError(address, true, guest)) [[unlikely]] {
        busErrorWrite(address, 1, value);
    } else if (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) {
        if ((address & 0xffff) < 0x400) {
            m_hard[address & 0x3ff] = value;
        } else {
            g_emulator->m_hw->write8(address, value);
        }
    } else if ((page & 0x1fff) >= 0x1f00 && (page & 0x1fff) < 0x1f80 && pioConnected) {
        g_emulator->m_pioCart->write8(address, value);
    } else if ((address & ~3) == 0xfffe0130) {
        // The whole CPU register, but only from its own address.
        if (address == 0xfffe0130) writeBIU(value);
    } else if (sendWriteToLua(address, 1, value)) {
    } else if (inEmptyExpansion(address)) {
        emptyExpansionAccess(address, true);
    } else if (isiCacheEnabled()) {
        g_emulator->m_cpu->ClearStore(address);
        g_system->log(LogClass::CPU, _("8-bit write to unknown address: %8.8lx\n"), address);
        if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
            g_system->pause();
        }
    }
}

void PCSX::Memory::write16(uint32_t address, uint32_t value, bool guest) {
    g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
    if (m_sandbox && sandboxBlocks(address)) [[unlikely]]
        return;
    if (isolatedStore(address)) [[unlikely]] {
        writeIsolated(address, value);
        return;
    }
    const uint32_t page = address >> 16;
    const auto pointer = (uint8_t *)m_writeLUT[page];
    countNonRamAccess(address, page);
    const bool pioConnected = g_emulator->settings.get<Emulator::SettingPIOConnected>().value;

    if (pointer != nullptr) {
        if (msanInitialized() && inMsanRange(address)) {
            if (msanValidateWrite<2>(address)) {
                *(uint16_t *)&m_msanRAM[address - c_msanStart] = SWAP_LEu16(value);
            } else {
                g_system->log(LogClass::CPU, _("16-bit write to unusable msan memory: %8.8lx\n"), address);
                g_system->testQuit(c_msanExitCode);
            }
        }
        [[likely]];
        const uint32_t offset = address & 0xffff;
        *(uint16_t *)(pointer + offset) = SWAP_LEu16(static_cast<uint16_t>(value));
        g_emulator->m_cpu->ClearStore(address & (~3));
    } else if (const auto ram = unisolatedRamStore(page)) {
        *(uint16_t *)(ram + (address & 0xffff)) = SWAP_LEu16(static_cast<uint16_t>(value));
        g_emulator->m_cpu->ClearStore(address & (~3));
    } else if (takeBusError(address, true, guest)) [[unlikely]] {
        busErrorWrite(address, 2, value);
    } else if (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) {
        if ((address & 0xffff) < 0x400) {
            uint16_t *ptr = (uint16_t *)&m_hard[address & 0x3ff];
            *ptr = SWAP_LEu16(value);
        } else {
            g_emulator->m_hw->write16(address, value);
        }
    } else if ((page & 0x1fff) >= 0x1f00 && (page & 0x1fff) < 0x1f80 && pioConnected) {
        g_emulator->m_pioCart->write16(address, value);
    } else if ((address & ~3) == 0xfffe0130) {
        // The whole CPU register, but only from its own address.
        if (address == 0xfffe0130) writeBIU(value);
    } else if (sendWriteToLua(address, 2, value)) {
    } else if (inEmptyExpansion(address)) {
        emptyExpansionAccess(address, true);
    } else if (isiCacheEnabled()) {
        g_emulator->m_cpu->ClearStore(address);
        g_system->log(LogClass::CPU, _("16-bit write to unknown address: %8.8lx\n"), address);
        if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
            g_system->pause();
        }
    }
}

void PCSX::Memory::writeBIU(uint32_t value) {
    // Decoded by its bits: 800h, 804h and 1E90Ch (OpenBIOS, and TOCA World Touring Cars, SLES-02572,
    // whose FlushCache runs from 0xa002f79c),
    // ps1-bare-metal's 1E98Ch and the i-cache probes' 1E908h all set up cache maintenance.
    // The recompilers load constant RAM addresses straight from host memory, so the blocks compiled
    // before the data cache starts filling the scratchpad have to go.
    const bool startsFilling = biuDataCacheFills(value) && !biuDataCacheFills(m_BIU);
    m_BIU = value;
    m_biuWritten = true;
    if (setLuts() || biuCacheMaintenance(value) || startsFilling) g_emulator->m_cpu->biuCacheFlush();
}

void PCSX::Memory::write32(uint32_t address, uint32_t value, bool guest) {
    g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
    if (m_sandbox && sandboxBlocks(address)) [[unlikely]]
        return;
    if (isolatedStore(address)) [[unlikely]] {
        writeIsolated(address, value);
        return;
    }
    const uint32_t page = address >> 16;
    const auto pointer = (uint8_t *)m_writeLUT[page];
    countNonRamAccess(address, page);
    const bool pioConnected = g_emulator->settings.get<Emulator::SettingPIOConnected>().value;

    if (pointer != nullptr) {
        if (msanInitialized() && inMsanRange(address)) {
            if (msanValidateWrite<4>(address)) {
                *(uint32_t *)&m_msanRAM[address - c_msanStart] = SWAP_LEu32(value);
            } else {
                g_system->log(LogClass::CPU, _("32-bit write to unusable msan memory: %8.8lx\n"), address);
                g_system->testQuit(c_msanExitCode);
            }
        }
        [[likely]];
        const uint32_t offset = address & 0xffff;
        *(uint32_t *)(pointer + offset) = SWAP_LEu32(value);
        g_emulator->m_cpu->ClearStore(address & (~3));
    } else if (const auto ram = unisolatedRamStore(page)) {
        *(uint32_t *)(ram + (address & 0xffff)) = SWAP_LEu32(value);
        g_emulator->m_cpu->ClearStore(address & (~3));
    } else if (takeBusError(address, true, guest)) [[unlikely]] {
        busErrorWrite(address, 4, value);
    } else if (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) {
        if ((address & 0xffff) < 0x400) {
            uint32_t *ptr = (uint32_t *)&m_hard[address & 0x3ff];
            *ptr = SWAP_LEu32(value);
        } else {
            g_emulator->m_hw->write32(address, value);
        }
    } else if ((page & 0x1fff) >= 0x1f00 && (page & 0x1fff) < 0x1f80 && pioConnected) {
        g_emulator->m_pioCart->write32(address, value);
    } else if (address == 0xfffe0130) {
        writeBIU(value);
    } else if (sendWriteToLua(address, 4, value)) {
    } else if (inEmptyExpansion(address)) {
        emptyExpansionAccess(address, true);
    } else if (isiCacheEnabled()) {
        g_emulator->m_cpu->ClearStore(address);
        g_system->log(LogClass::CPU, _("32-bit write to unknown address: %8.8lx\n"), address);
        if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
            g_system->pause();
        }
    }
}

// The ports where a read takes something out of a FIFO: CD-ROM, SIO0 and SIO1 data, GPUREAD, MDEC data.
static constexpr bool isFIFOPort(uint32_t address) {
    const uint32_t port = address & 0x1fffffff;
    return (port == 0x1f801800) || (port == 0x1f801040) || (port == 0x1f801050) || (port == 0x1f801810) ||
           (port == 0x1f801820);
}

uint32_t PCSX::Memory::read32Masked(uint32_t address, uint32_t byteMask) {
    if (msanInitialized() && inMsanRange(address)) [[unlikely]] {
        g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
        if (m_sandbox && sandboxBlocks(address)) [[unlikely]]
            return 0;
        switch (msanGetStatus(address, byteMask)) {
            case MsanStatus::UNINITIALIZED:
                g_system->log(LogClass::CPU, _("32-bit read from usable but uninitialized msan memory: %8.8lx\n"),
                              address);
                break;
            case MsanStatus::UNUSABLE:
                g_system->log(LogClass::CPU, _("32-bit read from unusable msan memory: %8.8lx\n"), address);
                break;
            case MsanStatus::OK:
                return SWAP_LEu32(*(uint32_t *)&m_msanRAM[address - c_msanStart]);
        }
        g_system->testQuit(c_msanExitCode);
        return 0;
    }
    // Nothing of it is wanted: SWL and SWR ask for the bytes they keep, and the guest never made that read.
    // A register that takes more than the bytes stored gets what is on the bus, and that is 0 there.
    if ((byteMask == 0) && (isFIFOPort(address) || (HW::storeWidth(address) != HW::StoreWidth::Bytes)) &&
        !isolatedLoad(address)) [[unlikely]] {
        g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
        return 0;
    }
    return read32(address, byteMask == 0 ? ReadType::Preserved : ReadType::Guest);
}

/* The word SWL and SWR read for the bytes they keep. That read is the emulator's, not the guest's:
   under the sandbox a refused address reads 0 and charges its cycle as read32Masked would, but
   counts nothing, and the store that follows counts the one forbidden access. */
uint32_t PCSX::Memory::read32Preserved(uint32_t address) {
    if (m_sandbox && !sandboxAllowsData(address)) [[unlikely]] {
        g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
        return 0;
    }
    return read32Masked(address, 0);
}

// Msan doesn't check any of the preserved bytes, since they aren't consumed. The read is the
// emulator's own, not a guest access: the store alone decides a bus error, as for SW. A gap has
// nothing to preserve unless a Lua read handler stands in for a device there; that handler
// supplies the preserved bytes, since the Lua write path receives a whole word.
uint32_t PCSX::Memory::read32ForMerge(uint32_t address) {
    if (decodesBusError(address)) {
        if (!luaHandlesUnknown(false)) return 0;
        // A gap read goes to the Lua handler alone, never to the scratchpad or I/O behind it.
        if (!m_sandbox || sandboxAllowsData(address)) {
            g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
            return busErrorRead(address, 4);
        }
    }
    return read32Preserved(address);
}

void PCSX::Memory::write32Masked(uint32_t address, uint32_t value, uint32_t byteMask) {
    if (msanInitialized() && inMsanRange(address)) [[unlikely]] {
        g_emulator->m_cpu->m_regs.cycle += g_emulator->m_cpu->m_accessCycles;
        if (m_sandbox && sandboxBlocks(address)) [[unlikely]]
            return;
        if (!msanValidateWrite(address, byteMask)) {
            g_system->log(LogClass::CPU, _("32-bit write to unusable msan memory: %8.8lx\n"), address);
            g_system->testQuit(c_msanExitCode);
        }
        *(uint32_t *)&m_msanRAM[address - c_msanStart] = SWAP_LEu32(value);
        g_emulator->m_cpu->ClearStore(address);
        return;
    }
    if ((byteMask != 0xf) && (HW::storeWidth(address) == HW::StoreWidth::Halfword) && !isolatedStore(address))
        [[unlikely]] {
        // The bytes of SWL start at the word's first one, and those of SWR end at its last.
        const unsigned first = std::countr_zero(byteMask);
        if (std::has_single_bit(byteMask)) {
            write8(address + first, value >> (first * 8), true);
        } else {
            write16(address + (first & 2), value >> ((first & 2) * 8), true);
        }
        return;
    }
    write32(address, value, true);
}

const void *PCSX::Memory::pointerRead(uint32_t address) {
    const auto page = address >> 16;

    if (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) {
        if ((address & 0xffff) < 0x400)
            return &m_hard[address & 0x3ff];
        else {
            switch (address) {  // IO regs that are safe to read from directly
                case 0x1f801080:
                case 0x1f801084:
                case 0x1f801088:
                case 0x1f801090:
                case 0x1f801094:
                case 0x1f801098:
                case 0x1f8010a0:
                case 0x1f8010a4:
                case 0x1f8010a8:
                case 0x1f8010b0:
                case 0x1f8010b4:
                case 0x1f8010b8:
                case 0x1f8010c0:
                case 0x1f8010c4:
                case 0x1f8010c8:
                case 0x1f8010d0:
                case 0x1f8010d4:
                case 0x1f8010d8:
                case 0x1f8010e0:
                case 0x1f8010e4:
                case 0x1f8010e8:
                case 0x1f801070:
                case 0x1f801074:
                case 0x1f8010f0:
                case 0x1f8010f4:
                    return &m_hard[address & 0xffff];

                default:
                    return nullptr;
            }
        }
    } else {
        const auto pointer = (char *)(m_readLUT[page]);
        if (pointer != nullptr) {
            return (void *)(pointer + (address & 0xffff));
        }
        return nullptr;
    }
}

const void *PCSX::Memory::pointerWrite(uint32_t address, int size) {
    const auto page = address >> 16;

    if (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) {
        if ((address & 0xffff) < 0x400)
            return &m_hard[address & 0x3ff];
        else {
            switch (address) {
                // IO regs that are safe to write to directly. For some of these,
                // Writing a 8-bit/16-bit value actually writes the entire 32-bit reg, so they're not safe to write
                // directly
                case 0x1f801084:
                case 0x1f801094:
                case 0x1f8010a4:
                case 0x1f8010b4:
                case 0x1f8010c4:
                case 0x1f8010d4:
                case 0x1f8010e4:
                    return size == 32 ? &m_hard[address & 0xffff] : nullptr;

                default:
                    return nullptr;
            }
        }
    } else {
        const auto pointer = (char *)(m_writeLUT[page]);
        if (pointer != nullptr) {
            return (void *)(pointer + (address & 0xffff));
        }
        return nullptr;
    }
}

uint32_t PCSX::Memory::ramSize() const {
    if ((m_hard[0x1061] & 0x1) && g_emulator->settings.get<Emulator::Setting8MB>()) return 8 * 1024 * 1024;
    return 2 * 1024 * 1024;
}

uint32_t PCSX::Memory::ramBank0(uint32_t ramSizeRegister) {
    const uint32_t bit11 = (ramSizeRegister >> 11) & 1;
    return 0x100000 << ((((ramSizeRegister >> 9) & 1) << 1) | bit11);
}

uint32_t PCSX::Memory::ramWindow(uint32_t ramSizeRegister) {
    const uint32_t bit11 = (ramSizeRegister >> 11) & 1;
    const uint32_t ras1 = (ramSizeRegister & 0x400) ? 0x100000 << ((((ramSizeRegister >> 8) & 1) << 1) | bit11) : 0;
    return ramBank0(ramSizeRegister) + ras1;
}

/* Where a CPU load or store with SR.IsC clear raises DBE, as measured on SCPH-1001, SCPH-5501, SCPH-7001
   and SCPH-9002 (nugget tests/cpu/bus-boundary). KUSEG, KSEG0 and KSEG1 decode alike, except that the
   scratchpad is not reachable through KSEG1. Every range here holds a measured fault; addresses nothing
   was measured at keep their old behaviour.
   - The scratchpad is 1KB: the rest of 1F800000h-1F800FFFh faults.
   - Gaps between the I/O register blocks, and EXP2 past the window its delay/size register sets.
   - RAM past the window RAM_SIZE decodes, up to the 16MB the two banks can span. RAM_SIZE reads 0 until
     the BIOS sets it, and nothing faults then.
   - EXP1 and the BIOS ROM past the window their delay/size registers set, once those are written. */
bool PCSX::Memory::decodesBusError(uint32_t address) const {
    if (g_emulator->m_cpu->m_regs.CP0.n.Status & 0x10000) return false;
    const uint32_t segment = address >> 29;
    if ((segment != 0) && (segment != 4) && (segment != 5)) return false;
    const uint32_t physical = address & 0x1fffffff;
    // Bits 16-20 of a delay/size register give its window, 1 << size bytes; 0 is the reset value.
    const auto pastWindow = [](uint32_t offset, uint32_t delaySize) {
        if (delaySize == 0) return false;
        const uint32_t size = (delaySize >> 16) & 0x1f;
        return (size < 32) && (offset >= (uint32_t(1) << size));
    };

    if ((physical >> 16) == 0x1f80) {
        const uint32_t offset = physical & 0xffff;
        if (offset < 0x1000) return (segment == 5) || (offset >= c_scratchpadSize);
        if ((offset >= 0x1024) && (offset < 0x1040)) return true;  // past the memory control block
        if ((offset >= 0x1064) && (offset < 0x1070)) return true;  // past RAM_SIZE
        if ((offset >= 0x1200) && (offset < 0x1800)) return true;  // past the timers (1F801130h does not fault)
        if ((offset >= 0x1830) && (offset < 0x1c00)) return true;  // past MDEC, up to the SPU
        if ((offset >= 0x2000) && (offset < 0x4000)) {
            // The EXP2 window never shrinks below the emulator's own registers at 1F802080h-1F8020FFh.
            if (readHardwareRegister<0x1004>() != 0x1f802000) return false;
            const uint32_t window = readHardwareRegister<0x101c>();
            return (offset - 0x2000 >= 0x100) && pastWindow(offset - 0x2000, window);
        }
        return false;
    }
    if (physical < 0x01000000) {
        const uint32_t ramSizeRegister = readHardwareRegister<0x1060>();
        return (ramSizeRegister != 0) && (physical >= ramWindow(ramSizeRegister));
    }
    if ((physical >= 0x1f000000) && (physical < 0x1f800000)) {
        if (g_emulator->settings.get<Emulator::SettingPIOConnected>().value) return false;
        if (readHardwareRegister<0x1000>() != 0x1f000000) return false;
        return pastWindow(physical - 0x1f000000, readHardwareRegister<0x1008>());
    }
    if (physical >= 0x1fc00000) return pastWindow(physical - 0x1fc00000, readHardwareRegister<0x1010>());
    return false;
}

/* As measured on SCPH-1000, 1001, 5501, 7001 and 9002 (nugget tests/cpu/fetch-map). A fetch faults where a load does,
   and in the scratchpad through KUSEG and KSEG0 too. I/O registers and the bases of the expansion regions answer it.
   The gaps between regions, 512MB to 2GB, and KSEG2 were each tried at one address or more. 1FB00000h faults on a
   console too, but here the DTL-H2000's SRAM is there. */
bool PCSX::Memory::fetchFaults(uint32_t address) const {
    const uint32_t segment = address >> 29;
    const uint32_t physical = address & 0x1fffffff;
    if (m_readLUT[address >> 16]) return false;
    bool faults = (segment != 0) && (segment != 4) && (segment != 5);
    faults = faults || ((physical >= 0x01000000) && (physical < 0x1f000000));
    faults = faults || ((physical >= 0x1f804000) && (physical < 0x1fa00000));
    faults = faults || decodesBusError(address);
    // The scratchpad isn't unknown memory
    const bool scratchpad = (physical >= 0x1f800000) && (physical < 0x1f801000);
    return scratchpad || (faults && !luaHandlesUnknown(false));
}

bool PCSX::Memory::inEmptyExpansion(uint32_t address) const {
    const uint32_t segment = address >> 29;
    if ((segment != 0) && (segment != 4) && (segment != 5)) return false;
    if (g_emulator->settings.get<Emulator::SettingPIOConnected>().value) return false;
    const uint32_t base = 0x1f000000 | (readHardwareRegister<0x1000>() & 0x00ffffff);
    // 0 is the reset value, before the BIOS sets the window.
    const uint32_t delaySize = readHardwareRegister<0x1008>();
    const uint32_t size = delaySize == 0 ? 0x00800000 : uint32_t(1) << ((delaySize >> 16) & 0x1f);
    const uint32_t physical = address & 0x1fffffff;
    return (physical >= base) && ((physical - base) < size) && (physical < 0x1f800000);
}

void PCSX::Memory::emptyExpansionAccess(uint32_t address, bool write) {
    const auto &debugSettings = g_emulator->settings.get<Emulator::SettingDebugSettings>();
    if (!debugSettings.get<Emulator::DebugSettings::EmptyExpansion>()) return;
    g_system->log(
        LogClass::CPU,
        write ? _("Write to the empty expansion port: %8.8lx\n") : _("Read from the empty expansion port: %8.8lx\n"),
        address);
    if (debugSettings.get<Emulator::DebugSettings::Debug>()) g_system->pause();
}

std::optional<std::string> PCSX::Memory::checkLoadSpan(uint32_t address, uint64_t size) const {
    if (size == 0) return {};
    const uint64_t end = uint64_t(address) + size;
    const auto isRAM = [this](const uint8_t *p) { return (p >= m_wram) && (p < m_wram + 0x00800000); };
    const auto isBIOS = [this](const uint8_t *p) { return (p >= m_bios) && (p < m_bios + 0x00080000); };
    for (uint64_t page = address >> 16; page <= ((end - 1) >> 16); page++) {
        const auto p = (const uint8_t *)(page < 0x10000 ? m_readLUT[page] : nullptr);
        if (!isRAM(p) && !isBIOS(p)) {
            return fmt::format("Binary spans 0x{:08x}-0x{:08x}, and 0x{:08x} is neither RAM nor the BIOS ROM.", address,
                               end, std::max(uint64_t(address), page << 16));
        }
    }
    const uint32_t ram = ramSize();
    if (isRAM((const uint8_t *)m_readLUT[address >> 16]) && (size > ram)) {
        return fmt::format("Binary is {} bytes, which is {} bytes more than the {} kB of RAM.", size, size - ram,
                           ram / 1024);
    }
    return {};
}

bool PCSX::Memory::setLuts() {
    // RAM_SIZE reads 0 from reset until the BIOS sets it, which keeps the whole window mapped.
    // The LUTs only cover 8MB of window; past that, pages stay unmapped.
    constexpr uint32_t c_lutWindow = 0x00800000;
    const uint32_t ramSizeRegister = readHardwareRegister<0x1060>();
    uint32_t window = ramSizeRegister == 0 ? c_lutWindow : std::min(ramWindow(ramSizeRegister), c_lutWindow);
    // With 2MB of RAM the chips sit on /RAS0, and an enabled /RAS1 is an empty bank: it reads FFFFFFFFh
    // and drops stores, without a bus error, which is what an unmapped page outside decodesBusError does.
    if ((ramSizeRegister != 0) && (ramSize() == 0x00200000)) window = std::min(window, ramBank0(ramSizeRegister));
    const int max = ramSize() >> 16;
    bool moved = false;
    for (int i = 0; i < 0x80; i++) {
        uint8_t *const ram = (uint32_t(i) << 16) < window ? (uint8_t *)&m_wram[(i & (max - 1)) << 16] : nullptr;
        moved |= m_readLUT[i] != ram;
        m_readLUT[i] = ram;
    }
    memcpy(m_readLUT + 0x8000, m_readLUT, 0x80 * sizeof(void *));
    memcpy(m_readLUT + 0xa000, m_readLUT, 0x80 * sizeof(void *));
    if (isiCacheEnabled()) {
        memcpy(m_writeLUT + 0x0000, m_readLUT, 0x80 * sizeof(void *));
        memcpy(m_writeLUT + 0x8000, m_readLUT, 0x80 * sizeof(void *));
        memcpy(m_writeLUT + 0xa000, m_readLUT, 0x80 * sizeof(void *));
    } else {
        memset(m_writeLUT + 0x0000, 0, 0x80 * sizeof(void *));
        memset(m_writeLUT + 0x8000, 0, 0x80 * sizeof(void *));
        memset(m_writeLUT + 0xa000, 0, 0x80 * sizeof(void *));
    }
    g_system->m_eventBus->signal(PCSX::Events::Memory::SetLuts{});
    return moved;
}

std::string_view PCSX::Memory::getBiosVersionString() {
    auto it = s_knownBioses.find(m_biosCRC);
    if (it == s_knownBioses.end()) return "Unknown";
    return it->second;
}

std::string PCSX::Memory::describeBios(const uint8_t *rom) {
    uint32_t crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, rom, 0x00080000);
    auto it = s_knownBioses.find(crc);
    if (it != s_knownBioses.end()) return fmt::format("{} ({:08x})", it->second, crc);
    if (strncmp(reinterpret_cast<const char *>(&rom[0x78]), "OpenBIOS", 8) == 0) {
        return fmt::format("OpenBIOS ({:08x})", crc);
    }
    return fmt::format(f_("unknown BIOS ({:08x})"), crc);
}

// A position in this file is a guest address, often straight from a register. Where ssize_t is
// 32 bits (wasm32) a KSEG0 or KSEG1 address arrives negative, so a SEEK_SET takes the bits as
// the unsigned address they are. A 64-bit ssize_t holds every 32-bit address as is.
ssize_t PCSX::Memory::MemoryAsFile::rSeek(ssize_t pos, int wheel) {
    if (sizeof(ssize_t) == 4 && wheel == SEEK_SET) {
        m_ptrR = size_t(pos);
    } else {
        m_ptrR = seekTarget(m_ptrR, c_size, pos, wheel, c_size);
    }
    return m_ptrR;
}

ssize_t PCSX::Memory::MemoryAsFile::wSeek(ssize_t pos, int wheel) {
    if (sizeof(ssize_t) == 4 && wheel == SEEK_SET) {
        m_ptrW = size_t(pos);
    } else {
        m_ptrW = seekTarget(m_ptrW, c_size, pos, wheel, c_size);
    }
    return m_ptrW;
}

ssize_t PCSX::Memory::MemoryAsFile::readAt(void *dest, size_t size, size_t ptr) {
    if (ptr >= c_size) return 0;
    size_t ret = size = cappedSize(size, ptr);
    while (size) {
        auto blockSize = std::min(size, c_blockSize - (ptr % c_blockSize));
        readBlock(dest, blockSize, ptr);
        size -= blockSize;
        ptr += blockSize;
        dest = (char *)dest + blockSize;
    }
    return ret;
}

ssize_t PCSX::Memory::MemoryAsFile::writeAt(const void *src, size_t size, size_t ptr) {
    if (ptr >= c_size) return 0;
    size_t ret = size = cappedSize(size, ptr);
    while (size) {
        auto blockSize = std::min(size, c_blockSize - (ptr % c_blockSize));
        writeBlock(src, blockSize, ptr);
        size -= blockSize;
        ptr += blockSize;
        src = (char *)src + blockSize;
    }
    return ret;
}

void PCSX::Memory::MemoryAsFile::readBlock(void *dest_, size_t size, size_t ptr) {
    auto dest = reinterpret_cast<uint8_t *>(dest_);
    auto block = m_memory->debugPointer(ptr / c_blockSize);
    if (!block) {
        memset(dest, 0, size);
        if (m_memory->msanInitialized()) {
            for (size_t i = 0; i < size; ++i) {
                size_t msanPtr = ptr + i;
                if (inMsanRange(msanPtr) && (m_memory->msanGetStatus<1>(msanPtr) == MsanStatus::OK)) {
                    dest[i] = m_memory->m_msanRAM[msanPtr - c_msanStart];
                }
            }
        }
        return;
    }
    auto offset = ptr % c_blockSize;
    auto toCopy = std::min(size, c_blockSize - offset);
    memcpy(dest, block + offset, toCopy);
}

void PCSX::Memory::MemoryAsFile::writeBlock(const void *src_, size_t size, size_t ptr) {
    // The read LUT, on purpose, and not a typo. The write LUT describes what the guest's current
    // BIU cache configuration lets a store reach, and it goes empty for main RAM whenever the
    // cache is isolated. That's transient guest state; a write coming in from a debugger has no
    // business being subject to it. The read LUT is the table that describes what memory is
    // actually there.
    auto src = reinterpret_cast<const uint8_t *>(src_);
    const auto page = ptr / c_blockSize;
    auto block = m_memory->m_readLUT[page];
    auto offset = ptr % c_blockSize;
    if (!block) {
        // The scratchpad is plain memory and safe to poke. The hardware registers sharing its page
        // are stateful, and writing to their shadow behind the hardware's back would only desync
        // the two, so those are silently dropped.
        if ((page == 0x1f80) || (page == 0x9f80) || (page == 0xbf80)) {
            if (offset < c_scratchpadSize) {
                memcpy(m_memory->m_hard + offset, src, std::min<size_t>(size, c_scratchpadSize - offset));
            }
            return;
        }
        if (m_memory->msanInitialized()) {
            for (size_t i = 0; i < size; ++i) {
                size_t msanPtr = ptr + i;
                if (inMsanRange(msanPtr)) {
                    m_memory->m_msanRAM[msanPtr - c_msanStart] = src[i];
                }
            }
        }
        return;
    }
    auto toCopy = std::min(size, c_blockSize - offset);
    memcpy(block + offset, src, toCopy);
}

void PCSX::Memory::initMsan(bool reset) {
    if (reset) {
        free(m_msanRAM);
        free(m_msanUsableBitmap);
        free(m_msanInitializedBitmap);
        m_msanRAM = nullptr;
        m_msanUsableBitmap = nullptr;
        m_msanInitializedBitmap = nullptr;
        m_msanAllocs.clear();
        m_msanChainRegistry.clear();
    }
    if (msanInitialized()) {
        g_system->printf(_("MSAN system was already initialized.\n"));
        g_system->testQuit(c_msanExitCode);
        return;
    }

    // 1.5GB of RAM, with 384MB worth of bitmap, between 0x20000000 and 0x80000000
    m_msanRAM = (uint8_t *)calloc(c_msanSize, 1);
    m_msanUsableBitmap = (uint8_t *)calloc(c_msanSize / 8, 1);
    m_msanInitializedBitmap = (uint8_t *)calloc(c_msanSize / 8, 1);
    m_msanPtr = 1024;
    for (uint32_t segment = c_msanStart; segment < c_msanEnd; segment += 0x10000) {
        m_readLUT[segment >> 16] = m_msanRAM + (segment - c_msanStart);
        m_writeLUT[segment >> 16] = m_msanRAM + (segment - c_msanStart);
    }
}

uint32_t PCSX::Memory::msanAlloc(uint32_t size) {
    // Allocate 1kB more than requested, to redzone the allocation.
    // This is to detect out-of-bounds accesses.
    // The size comes from the guest, so this has to hold for all 32 bits of it.
    uint64_t actualSize = uint64_t(size) + 1 * 1024;
    // Then round up to the next 16-byte boundary.
    actualSize = (actualSize + 15) & ~uint64_t(15);

    // Check if we still have enough memory.
    if (m_msanPtr + actualSize > c_msanSize) {
        g_system->printf(_("Out of memory in MsanAlloc\n"));
        g_system->testQuit(c_msanExitCode);
        return 0;
    }

    // Allocate the memory.
    uint32_t ptr = m_msanPtr;
    m_msanPtr += actualSize;
    // Mark the allocation as usable.
    for (uint32_t i = 0; i < size; i++) {
        m_msanUsableBitmap[(ptr + i) / 8] |= 1 << ((ptr + i) % 8);
    }

    // Insert the allocation into the list of allocations.
    m_msanAllocs.insert({ptr, size});
    return ptr + c_msanStart;
}

void PCSX::Memory::msanFree(uint32_t ptr) {
    if (ptr == 0) {
        return;
    }
    // Check if the pointer is valid.
    if (!inMsanRange(ptr)) {
        g_system->printf(_("Invalid pointer passed to MsanFree: %08x\n"), ptr);
        g_system->testQuit(c_msanExitCode);
        return;
    }
    ptr -= c_msanStart;
    auto it = m_msanAllocs.find(ptr);
    if (it == m_msanAllocs.end()) {
        g_system->printf(_("Invalid pointer passed to MsanFree: %08x\n"), ptr);
        g_system->testQuit(c_msanExitCode);
        return;
    }
    // Mark the allocation as unusable.
    for (uint32_t i = 0; i < m_msanAllocs[ptr]; i++) {
        m_msanUsableBitmap[(ptr + i) / 8] &= ~(1 << ((ptr + i) % 8));
    }
    // Remove the allocation from the list of allocations.
    m_msanAllocs.erase(ptr);
}

uint32_t PCSX::Memory::msanRealloc(uint32_t ptr, uint32_t size) {
    if (ptr == 0) {
        return msanAlloc(size);
    }
    if (size == 0) {
        msanFree(ptr);
        return 0;
    }
    // Check if the pointer is valid.
    if (!inMsanRange(ptr)) {
        g_system->printf(_("Invalid pointer passed to MsanRealloc: %08x\n"), ptr);
        g_system->testQuit(c_msanExitCode);
        return 0;
    }
    ptr -= c_msanStart;
    auto it = m_msanAllocs.find(ptr);
    if (it == m_msanAllocs.end()) {
        g_system->printf(_("Invalid pointer passed to MsanRealloc: %08x\n"), ptr);
        g_system->testQuit(c_msanExitCode);
        return 0;
    }
    auto oldSize = it->second;

    // Allocate new memory.
    uint32_t newPtr = msanAlloc(size);
    if (!newPtr) return 0;
    newPtr -= c_msanStart;

    // Copy the old memory to the new memory.
    memcpy(m_msanRAM + newPtr, m_msanRAM + ptr, std::min(size, oldSize));

    // Mark the old allocation as unusable
    for (uint32_t i = 0; i < oldSize; i++) {
        m_msanUsableBitmap[(ptr + i) / 8] &= ~(1 << ((ptr + i) % 8));
    }
    // Mark the new allocation as written to
    auto toCopy = std::min(size, oldSize);
    for (uint32_t i = 0; i < toCopy; i++) {
        m_msanInitializedBitmap[(newPtr + i) / 8] |= 1 << ((newPtr + i) % 8);
    }
    // Remove the allocation from the list of allocations.
    m_msanAllocs.erase(ptr);
    return newPtr + c_msanStart;
}

uint32_t PCSX::Memory::msanSetChainPtr(uint32_t headerAddr, uint32_t nextPtr, uint32_t wordCount) {
    if (!inMsanRange(headerAddr)) {
        headerAddr &= 0xffffff;
    }
    if (inMsanRange(nextPtr)) {
        // map the location of an entry to the real pointer it's supposed to contain
        m_msanChainRegistry[headerAddr] = nextPtr;
        return c_msanChainMarker | wordCount << 24;
    }
    return (nextPtr & 0xffffff) | wordCount << 24;
}

uint32_t PCSX::Memory::msanGetChainPtr(uint32_t headerAddr) const {
    auto it = m_msanChainRegistry.find(headerAddr);
    if (it == m_msanChainRegistry.end()) {
        g_system->printf(_("Unregistered msan chain header at %08x\n"), headerAddr);
        g_system->testQuit(c_msanExitCode);
        return 0xffffffff;
    }
    return it->second;
}
