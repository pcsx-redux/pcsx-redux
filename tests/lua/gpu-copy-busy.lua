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
-- GP0(80h) keeps GPUSTAT bit 26 clear while the copy runs. The bounds are SCPH-1001 and SCPH-7001
-- timings (timed with root counter 2 on the system clock), with room for the
-- interpreter's own loop cost: 128x64 took 10461 cycles, 256x256 85200, 1x1 under 100.
local lu = require 'luaunit'

TestGPUCopyBusy = {}

local CODE = 0x80100000

local function assemble(addr, code) PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000) end

local function interpreter()
    assemble(CODE, '    jr    $ra\n    nop\n')
    local ok, err = pcall(PCSX.callGuest, { pc = CODE })
    if ok then return true end
    lu.assertStrContains(tostring(err), 'needs the interpreter')
    return false
end

-- Resets the GPU, copies a0 (h << 16 | w) pixels from (0,0) to (512,0), returns the GPUSTAT read
-- right after the size word, then polls until bit 26 sets.
local COPY = [[
    lui   $t0, 0x1f80
    sw    $zero, 0x1814($t0)
    lui   $t1, 0x8000
    sw    $t1, 0x1810($t0)
    sw    $zero, 0x1810($t0)
    ori   $t1, $zero, 0x200
    sw    $t1, 0x1810($t0)
    lui   $t2, 0x0400
    sw    $a0, 0x1810($t0)
    lw    $v0, 0x1814($t0)
    nop
    lw    $t1, 0x1814($t0)  # poll:
    nop
    and   $t1, $t1, $t2
    beq   $t1, $zero, -4    # poll
    nop
    jr    $ra
    nop
]]

-- The same copy with no reset and no poll: a1 is the destination x.
local ISSUE = [[
    lui   $t0, 0x1f80
    lui   $t1, 0x8000
    sw    $t1, 0x1810($t0)
    sw    $zero, 0x1810($t0)
    sw    $a1, 0x1810($t0)
    sw    $a0, 0x1810($t0)
    jr    $ra
    nop
]]

local POLL = [[
    lui   $t0, 0x1f80
    lui   $t2, 0x0400
    lw    $t1, 0x1814($t0)  # poll:
    nop
    and   $t1, $t1, $t2
    beq   $t1, $zero, -4    # poll
    nop
    jr    $ra
    nop
]]

local function call(code, args)
    assemble(CODE, code)
    local r = PCSX.callGuest { pc = CODE, args = args, cycles = 4000000 }
    lu.assertEquals(r.status, 'returned')
    return r
end

local function copy(w, h)
    assemble(CODE, COPY)
    local r = PCSX.callGuest { pc = CODE, args = { h * 65536 + w }, cycles = 4000000 }
    lu.assertEquals(r.status, 'returned')
    return r
end

function TestGPUCopyBusy:test_bit26_clear_during_copy()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = copy(128, 64)
    lu.assertEquals(bit.band(r.v0, 0x04000000), 0)
    lu.assertTrue(r.cycles >= 9000 and r.cycles <= 12500, 'cycles ' .. tostring(r.cycles))
end

function TestGPUCopyBusy:test_busy_scales_with_area()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = copy(256, 256)
    lu.assertTrue(r.cycles >= 78000 and r.cycles <= 92000, 'cycles ' .. tostring(r.cycles))
end

function TestGPUCopyBusy:test_one_pixel_copy_is_short()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = copy(1, 1)
    lu.assertTrue(r.cycles < 300, 'cycles ' .. tostring(r.cycles))
end

function TestGPUCopyBusy:test_queued_copy_waits_for_the_running_one()
    if not interpreter() then lu.skip('needs the interpreter') end
    copy(1, 1)
    call(ISSUE, { 256 * 65536 + 256, 512 })
    call(ISSUE, { 65536 + 1, 768 })
    local r = call(POLL)
    lu.assertTrue(r.cycles >= 78000, 'cycles ' .. tostring(r.cycles))
end

function TestGPUCopyBusy:test_busy_survives_a_save_state()
    if not interpreter() then lu.skip('needs the interpreter') end
    copy(1, 1)
    call(ISSUE, { 256 * 65536 + 256, 512 })
    local state = PCSX.createSaveState()
    -- callGuest puts the cycle counter back, so polling here would leave the deadline live;
    -- a reset clears it, and only the loaded state can bring it back.
    copy(1, 1)
    lu.assertTrue(PCSX.loadSaveState(state))
    local r = call(POLL)
    lu.assertTrue(r.cycles >= 78000, 'cycles ' .. tostring(r.cycles))
end

local RESET = [[
    lui   $t0, 0x1f80
    sw    $a0, 0x1814($t0)
    jr    $ra
    nop
]]

-- GP1(00h) and GP1(01h) end a running copy (SCPH-1001, SCPH-7001: bit 26 sets on the next read).
function TestGPUCopyBusy:test_gp1_reset_and_clear_end_a_copy()
    if not interpreter() then lu.skip('needs the interpreter') end
    for _, cmd in ipairs({ 0, 0x01000000 }) do
        copy(1, 1)
        call(ISSUE, { 256 * 65536 + 256, 512 })
        call(RESET, { cmd })
        local r = call(POLL)
        lu.assertTrue(r.cycles < 300, string.format('GP1 %08x: cycles %d', cmd, r.cycles))
    end
end
