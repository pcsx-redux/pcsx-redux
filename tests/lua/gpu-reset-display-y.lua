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
-- GP1(00h) sets display Y back to 0. Outside the display range GPUSTAT bit 31 is display Y's
-- parity, so after GP1(05h) with Y=1, the vblank lines that follow GP1(00h) read bit 31 as 0, and
-- as 1 once GP1(05h) writes Y=1 again (SCPH-1001, 5501, 7001, four runs each).
local lu = require 'luaunit'

TestGPUResetDisplayY = {}

local CODE = 0x80100000

local function assemble(addr, code) PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000) end

local function interpreter()
    assemble(CODE, '    jr    $ra\n    nop\n')
    local ok, err = pcall(PCSX.callGuest, { pc = CODE })
    if ok then return true end
    lu.assertStrContains(tostring(err), 'needs the interpreter')
    return false
end

-- GP1(05h)=a0, GP1(00h), then GP1(05h)=a1 when a1 is not 0. GP1(00h) restarts the beam just before
-- line 0, and the 0x400 GPUSTAT reads that follow stay well inside the 16 lines of vblank before
-- Y1. Returns the OR of the reads in v0 and their AND in v1.
local SAMPLE = [[
    lui   $t0, 0x1f80
    sw    $a0, 0x1814($t0)
    sw    $zero, 0x1814($t0)
    beq   $a1, $zero, 2
    nop
    sw    $a1, 0x1814($t0)
    or    $v0, $zero, $zero
    addiu $v1, $zero, -1
    ori   $t3, $zero, 0x400
    lw    $t1, 0x1814($t0)  # loop:
    addiu $t3, $t3, -1
    or    $v0, $v0, $t1
    and   $v1, $v1, $t1
    bne   $t3, $zero, -5    # loop
    nop
    jr    $ra
    nop
]]

local function sample(y, after)
    assemble(CODE, SAMPLE)
    local r = PCSX.callGuest { pc = CODE, args = { y, after }, cycles = 4000000 }
    lu.assertEquals(r.status, 'returned')
    lu.assertTrue(r.cycles < 30000, 'cycles ' .. tostring(r.cycles))
    return r
end

function TestGPUResetDisplayY:test_reset_clears_display_y()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = sample(0x05000400, 0)
    lu.assertEquals(bit.band(r.v0, 0x80000000), 0)
end

function TestGPUResetDisplayY:test_display_y_written_after_reset()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = sample(0x05000400, 0x05000400)
    lu.assertEquals(bit.band(r.v1, 0x80000000), bit.tobit(0x80000000))
end
