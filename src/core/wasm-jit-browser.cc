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

#include "core/wasm-jit.h"

#ifdef __EMSCRIPTEN__

#include <emscripten/emscripten.h>

#include <string>

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "fmt/format.h"

bool PCSX::WasmJit::available() { return true; }

// Fragments share this module's memory, and call its functions through its table.
// clang-format off
EM_JS(void, wasmJitInstantiate, (void* jit, uint32_t batch, const uint8_t* data, uint32_t size, const uint32_t* slots, const uint32_t* helpers, uint32_t helperCount, bool atOnce), {
    const imports = {m: {m: wasmMemory}, h: {}};
    for (let i = 0; i < helperCount; i++) imports.h[i] = wasmTable.get(HEAPU32[(helpers >>> 2) + i]);
    // Pointers past 2 GB arrive negative. The copy is because the compiler can't read shared memory.
    data >>>= 0;
    slots >>>= 2;
    const code = HEAPU8.slice(data, data + size);
    const install = (instance) => {
        for (const i in instance.exports) wasmTable.set(HEAPU32[slots + Number(i)], instance.exports[i]);
        _pcsxFragmentsInstalled(jit, batch, true);
    };
    const fail = (e) => {
        console.error("Could not compile guest code, interpreting it", e);
        _pcsxFragmentsInstalled(jit, batch, false);
    };
    if (atOnce) {
        try {
            install(new WebAssembly.Instance(new WebAssembly.Module(code), imports));
        } catch (e) {
            fail(e);
        }
        return;
    }
    WebAssembly.instantiate(code, imports).then(({instance}) => install(instance)).catch(fail);
});
EM_JS(uint32_t, wasmJitGrowTable, (uint32_t count), {
    return wasmTable.grow(count);
});
// clang-format on

extern "C" EMSCRIPTEN_KEEPALIVE void pcsxFragmentsInstalled(void* jit, uint32_t batch, bool worked) {
    reinterpret_cast<PCSX::WasmJit*>(jit)->installed(batch, worked);
}

uint32_t PCSX::WasmJit::growTable(uint32_t count) { return wasmJitGrowTable(count); }

void PCSX::WasmJit::instantiate(uint32_t batch, const std::vector<uint8_t>& module, const std::vector<uint32_t>& slots,
                                const uint32_t* helpers, uint32_t helperCount) {
    wasmJitInstantiate(this, batch, module.data(), module.size(), slots.data(), helpers, helperCount, s_atOnce);
}

// Two runs of a program that do the same thing go through the same states, whichever CPU runs them.
// The CPU returns after each vsync, so that is where they are compared: cycle count, pc, and digests
// of RAM, the scratchpad, the registers, COP0, the hardware registers, the i-cache and the GTE's registers.
static unsigned s_statesToRecord = 0;
static std::string s_states;
static uint32_t s_blocksBefore = 0, s_blocksRecorded = 0;

extern "C" EMSCRIPTEN_KEEPALIVE void pcsxRecordStates(unsigned count) {
    s_statesToRecord = count;
    s_blocksBefore = PCSX::WasmJit::s_blocksRun;
}
extern "C" EMSCRIPTEN_KEEPALIVE void pcsxCompileAtOnce() { PCSX::WasmJit::s_atOnce = true; }
extern "C" EMSCRIPTEN_KEEPALIVE const uint32_t* pcsxInterpretedCode() { return PCSX::WasmJit::s_interpreted; }
extern "C" EMSCRIPTEN_KEEPALIVE uint32_t pcsxAllBlocksRun() { return PCSX::WasmJit::s_blocksRun; }
extern "C" EMSCRIPTEN_KEEPALIVE const char* pcsxRecordedStates() { return s_states.c_str(); }
extern "C" EMSCRIPTEN_KEEPALIVE uint32_t pcsxCompiledBlocksRun() { return s_blocksRecorded; }

void PCSX::WasmJit::recordState(const psxRegisters& regs) {
    if (!s_statesToRecord) return;
    s_statesToRecord--;
    s_blocksRecorded = PCSX::WasmJit::s_blocksRun - s_blocksBefore;
    const auto digest = [](const void* data, size_t size) {
        const uint64_t* words = reinterpret_cast<const uint64_t*>(data);
        uint64_t h = size;
        for (size_t i = 0; i < size / sizeof(uint64_t); i++) {
            h = (h ^ words[i]) * 0x9e3779b97f4a7c15;
            h ^= h >> 29;
        }
        return h;
    };
    const auto& mem = *g_emulator->m_mem;
    s_states += fmt::format("{} {:08x} {:016x} {:016x} {:016x} {:016x} {:016x} {:016x} {:016x}\n", regs.cycle,
                            uint32_t(regs.pc), digest(mem.m_wram, mem.ramSize()), digest(mem.m_hard, 0x400),
                            digest(&regs.GPR, sizeof(regs.GPR)), digest(&regs.CP0, sizeof(regs.CP0)),
                            digest(mem.m_hard + 0x1000, 0xc00),
                            digest(regs.iCacheAddr, sizeof(regs.iCacheAddr) + sizeof(regs.iCacheCode)),
                            digest(&regs.CP2D, sizeof(regs.CP2D)) ^ (digest(&regs.CP2C, sizeof(regs.CP2C)) << 1));
}

#endif  // __EMSCRIPTEN__
