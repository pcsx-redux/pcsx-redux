--   Copyright (C) 2026 PCSX-Redux authors
--
--   This program is free software; you can redistribute it and/or modify
--   it under the terms of the GNU General Public License as published by
--   the Free Software Foundation; either version 2 of the License, or
--   (at your option) any later version.
--
--   This program is distributed in the hope that it will be useful,
--   but WITHOUT ANY WARRANTY; without even the implied warranty of
--   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
--   GNU General Public License for more details.
--
--   You should have received a copy of the GNU General Public License
--   along with this program; if not, write to the
--   Free Software Foundation, Inc.,
--   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
-- GPUREAD's value and the bits a GP1(10h) answer keeps above its field survive a save state.
local lu = require 'luaunit'

TestGPUReadSaveState = {}

local CODE = 0x80100000

local function assemble(addr, code) PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000) end

local function interpreter()
    assemble(CODE, '    jr    $ra\n    nop\n')
    local ok, err = pcall(PCSX.callGuest, { pc = CODE })
    if ok then return true end
    lu.assertStrContains(tostring(err), 'needs the interpreter')
    return false
end

local function call(code)
    assemble(CODE, code)
    local r = PCSX.callGuest { pc = CODE, cycles = 4000000 }
    lu.assertEquals(r.status, 'returned')
    return r
end

-- Resets the GPU, uploads 4x1 pixels whose first word is 0xabc00000, reads them back and drains both
-- words, which leaves the first one in GPUREAD, then sets GP0(E2h) to 1.
local SETUP = [[
    lui   $t0, 0x1f80
    sw    $zero, 0x1814($t0)
    lui   $t1, 0xa000
    sw    $t1, 0x1810($t0)
    sw    $zero, 0x1810($t0)
    lui   $t2, 1
    ori   $t2, $t2, 4
    sw    $t2, 0x1810($t0)
    lui   $t1, 0xabc0
    sw    $t1, 0x1810($t0)
    sw    $zero, 0x1810($t0)
    lui   $t1, 0xc000
    sw    $t1, 0x1810($t0)
    sw    $zero, 0x1810($t0)
    sw    $t2, 0x1810($t0)
    lw    $v0, 0x1810($t0)
    nop
    lw    $v1, 0x1810($t0)
    nop
    lui   $t1, 0xe200
    ori   $t1, $t1, 1
    sw    $t1, 0x1810($t0)
    jr    $ra
    nop
]]

-- GP1(00h), which zeroes the kept bits, then GP1(10h) index 7, which sets GPUREAD to 2.
local CLOBBER = [[
    lui   $t0, 0x1f80
    sw    $zero, 0x1814($t0)
    lui   $t1, 0x1000
    ori   $t1, $t1, 7
    sw    $t1, 0x1814($t0)
    jr    $ra
    nop
]]

-- v0: GPUREAD as it stands; v1: GPUREAD after GP1(10h) index 2.
local QUERY = [[
    lui   $t0, 0x1f80
    lw    $v0, 0x1810($t0)
    nop
    lui   $t1, 0x1000
    ori   $t1, $t1, 2
    sw    $t1, 0x1814($t0)
    lw    $v1, 0x1810($t0)
    nop
    jr    $ra
    nop
]]

function TestGPUReadSaveState:test_query_keeps_the_latched_bits()
    if not interpreter() then lu.skip('needs the interpreter') end
    call(SETUP)
    local r = call(QUERY)
    lu.assertEquals({ bit.tohex(r.v0), bit.tohex(r.v1) }, { 'abc00000', 'abc00001' })
end

function TestGPUReadSaveState:test_read_value_and_kept_bits_survive_a_save_state()
    if not interpreter() then lu.skip('needs the interpreter') end
    call(SETUP)
    local state = PCSX.createSaveState()
    call(CLOBBER)
    lu.assertTrue(PCSX.loadSaveState(state))
    local r = call(QUERY)
    lu.assertEquals({ bit.tohex(r.v0), bit.tohex(r.v1) }, { 'abc00000', 'abc00001' })
end
