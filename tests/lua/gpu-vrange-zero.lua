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
-- GP1(07h) with Y1=Y2=0 is a range like any other: no line is displayed, so GPUSTAT bit 31 stays at
-- GP1(05h) Y's parity. A zero range must not stand in for the default Y1=10h, Y2=100h.
local lu = require 'luaunit'

TestGPUVRangeZero = {}

local CODE = 0x80100000

local function assemble(addr, code) PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000) end

local function interpreter()
    assemble(CODE, '    jr    $ra\n    nop\n')
    local ok, err = pcall(PCSX.callGuest, { pc = CODE })
    if ok then return true end
    lu.assertStrContains(tostring(err), 'needs the interpreter')
    return false
end

-- Resets the GPU (NTSC, progressive), sets display Y to 0 and GP1(07h) to a0, then ORs GPUSTAT over
-- a1 reads. GP1(00h) restarts the beam just before line 0, and the reads run past line 16 but stay
-- well short of the frame's end.
local SAMPLE = [[
    lui   $t0, 0x1f80
    sw    $zero, 0x1814($t0)
    lui   $t1, 0x0500
    sw    $t1, 0x1814($t0)
    sw    $a0, 0x1814($t0)
    or    $v0, $zero, $zero
    or    $t3, $a1, $zero
    lw    $t1, 0x1814($t0)  # loop:
    addiu $t3, $t3, -1
    or    $v0, $v0, $t1
    bne   $t3, $zero, -4    # loop
    nop
    jr    $ra
    nop
]]

local function sample(range)
    assemble(CODE, SAMPLE)
    local r = PCSX.callGuest { pc = CODE, args = { range, 0x2000 }, cycles = 4000000 }
    lu.assertEquals(r.status, 'returned')
    return r
end

function TestGPUVRangeZero:test_default_range_shows_lines()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = sample(0x07000000 + 0x100 * 1024 + 0x10)
    lu.assertTrue(r.cycles > 40000 and r.cycles < 400000, 'cycles ' .. tostring(r.cycles))
    lu.assertEquals(bit.band(r.v0, 0x80000000), bit.tobit(0x80000000))
end

function TestGPUVRangeZero:test_zero_range_shows_none()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = sample(0x07000000)
    lu.assertTrue(r.cycles > 40000 and r.cycles < 400000, 'cycles ' .. tostring(r.cycles))
    lu.assertEquals(bit.band(r.v0, 0x80000000), 0)
end
