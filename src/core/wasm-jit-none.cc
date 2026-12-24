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

// Only a browser can run what WasmJit makes.
#ifndef __EMSCRIPTEN__

bool PCSX::WasmJit::available() { return false; }
void PCSX::WasmJit::instantiate(uint32_t, const std::vector<uint8_t>&, const std::vector<uint32_t>&, const uint32_t*,
                                uint32_t) {}
uint32_t PCSX::WasmJit::growTable(uint32_t) { return 0; }
void PCSX::WasmJit::recordState(const psxRegisters&) {}

#endif  // !__EMSCRIPTEN__
