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
local lu = require 'luaunit'

-- STAT bits 11-31 of both serial ports, read after a BAUD write and once more after a while, next
-- to root counter 2 at the system clock. Measured the same on SCPH-1000, 1001, 5501, 7001 and
-- 9002: the field counts down by one every cycle, from BAUD * factor / 2 on SIO0 and from
-- BAUD / 2 on SIO1, whatever the factor there. An odd BAUD makes every other pass one cycle
-- longer, the first pass included, and that cycle reads 0.
TestSIOBaudTimer = {}

local WRITE = 0x80100000
local PARK = WRITE + 26 * 4
local RESET = PARK + 8
local LANES = RESET + 10 * 4
local SIO0, SIO1 = 0x1f801040, 0x1f801050

local function resumeFromMainLoop(co)
    local timer = luv.new_timer()
    local ticks = 0
    timer:start(0, 1, function()
        ticks = ticks + 1
        if ticks < 2 then return end
        timer:stop()
        timer:close()
        coroutine.resume(co)
    end)
end

-- Runs the code at pc and returns both readings of the field, and the cycles between them.
local function run(pc, port, mode, baud, spin)
    local co = coroutine.running()
    local hit = false
    local bp = PCSX.addBreakpoint(PARK, 'Exec', 4, 'sio baud timer park', function()
        if hit then return false end
        hit = true
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
        return false
    end)
    local regs = PCSX.getRegisters()
    regs.GPR.n.a0 = port
    regs.GPR.n.a1 = mode
    regs.GPR.n.a2 = baud
    regs.GPR.n.a3 = spin
    regs.pc = pc
    PCSX.resumeEmulator()
    coroutine.yield()
    bp:remove()
    lu.assertTrue(hit)
    regs = PCSX.getRegisters().GPR.n
    local first = bit.rshift(regs.t1, 11)
    local second = bit.rshift(regs.t3, 11)
    return first, second, bit.band(regs.t4 - regs.t2, 0xffff)
end

-- The field elapsed cycles after a load, when two loads add up to sum.
local function expected(elapsed, sum)
    local phase = elapsed % sum
    local half = math.floor(sum / 2)
    if phase < sum - half then return half - phase end
    return sum - phase
end

-- The first reading comes a few cycles after the write, and places the second one exactly.
local function check(port, mode, baud, sum, spins)
    local half = math.floor(sum / 2)
    for _, spin in ipairs(spins) do
        local first, second, cycles = run(WRITE, port, mode, baud, spin)
        lu.assertTrue(first <= half and first > half - 40, string.format('first reading %d of %d', first, half))
        lu.assertEquals(second, expected(half - first + cycles, sum))
    end
end

local savedDebug, savedSR

function TestSIOBaudTimer:setUp()
    if PCSX.settings.emulator.Dynarec then lu.skip('breakpoints need the interpreter') end
    savedDebug = PCSX.settings.emulator.Debug.Debug
    PCSX.settings.emulator.Debug.Debug = true
    local regs = PCSX.getRegisters()
    savedSR = regs.CP0.r[12]
    regs.CP0.r[12] = bit.band(savedSR, bit.bnot(1))
    PCSX.Assembler.New():parse([[
        lui   $t0, 0x1f80
        sh    $zero, 0x1124($t0)
        addiu $t5, $zero, 0x40
        sh    $t5, 10($a0)
        sh    $a1, 8($a0)
        sh    $a2, 14($a0)
        lw    $t1, 4($a0)
        lhu   $t2, 0x1120($t0)
        nop
        nop
        nop
        nop
        nop
        nop
        nop
        nop
        nop
        nop
        nop
        nop
        bne   $a3, $zero, -1
        addiu $a3, $a3, -1
        lw    $t3, 4($a0)
        lhu   $t4, 0x1120($t0)
        nop
        nop
        b     -1
        nop
        lui   $t0, 0x1f80
        lw    $t1, 4($a0)
        lhu   $t2, 0x1120($t0)
        addiu $t5, $zero, 0x40
        sh    $t5, 10($a0)
        lw    $t3, 4($a0)
        lhu   $t4, 0x1120($t0)
        nop
        b     -11
        nop
        lui   $t0, 0x1f80
        lw    $t1, 4($a0)
        lhu   $t2, 0x1120($t0)
        bne   $a3, $zero, -1
        addiu $a3, $a3, -1
        lhu   $t3, 6($a0)
        lhu   $t4, 0x1120($t0)
        lbu   $t5, 6($a0)
        b     -21
        nop
    ]]):compileToMemory(PCSX.getMemPtr(), WRITE, 0x80000000)
    PCSX.invalidateCache()
end

function TestSIOBaudTimer:tearDown()
    if savedDebug == nil then return end
    run(RESET, SIO0, 0, 0, 0)
    run(RESET, SIO1, 0, 0, 0)
    local regs = PCSX.getRegisters()
    regs.CP0.r[12] = savedSR
    regs.pc = PARK
    PCSX.settings.emulator.Debug.Debug = savedDebug
    savedDebug = nil
end

function TestSIOBaudTimer:test_sio0_multiplies_by_the_factor()
    check(SIO0, 0x4d, 0x0100, 0x0100, { 0, 40, 77, 1000 })
    check(SIO0, 0x4e, 0x0100, 0x1000, { 0, 40, 777, 3000 })
    check(SIO0, 0x4f, 0x8000, 0x200000, { 0, 9000 })
end

function TestSIOBaudTimer:test_sio1_ignores_the_factor()
    check(SIO1, 0x4d, 0x0100, 0x0100, { 0, 40, 77, 1000 })
    check(SIO1, 0x4e, 0x0100, 0x0100, { 0, 40, 77, 1000 })
    check(SIO1, 0x4f, 0x8000, 0x8000, { 0, 5000, 9000 })
end

function TestSIOBaudTimer:test_odd_baud_is_not_rounded()
    for spin = 0, 140 do check(SIO1, 0x4e, 0x0101, 0x0101, { spin }) end
    check(SIO0, 0x4d, 0x0101, 0x0101, { 0, 40, 77, 1000 })
end

-- Bits 16-31 alone, long after a full read
function TestSIOBaudTimer:test_upper_half()
    for port, mode in pairs({ [SIO0] = 0x4e, [SIO1] = 0x4d }) do
        run(WRITE, port, mode, 0xfffe, 0)
        local first, _, cycles = run(LANES, port, 0, 0, 2000)
        local regs = PCSX.getRegisters().GPR.n
        lu.assertTrue(cycles > 2000 and first > cycles + 64)
        lu.assertEquals(regs.t3, bit.rshift(first - cycles, 5))
        lu.assertTrue(bit.band(regs.t3 - regs.t5, 0xff) <= 1)
    end
end

function TestSIOBaudTimer:test_reset()
    run(WRITE, SIO0, 0x4e, 0x1000, 0)
    local first, second = run(RESET, SIO0, 0, 0, 0)
    lu.assertTrue(first > 0)
    lu.assertEquals(second, 0)
    -- SIO1 counts on through the reset
    run(WRITE, SIO1, 0x4e, 0xffff, 0)
    local cycles
    first, second, cycles = run(RESET, SIO1, 0, 0, 0)
    lu.assertTrue(first > cycles)
    lu.assertEquals(second, first - cycles)
end

function TestSIOBaudTimer:test_save_state()
    run(WRITE, SIO1, 0x4e, 0x0101, 13)
    run(WRITE, SIO0, 0x4e, 0x0101, 13)
    local state = PCSX.createSaveState()
    local sio0 = run(RESET, SIO0, 0, 0, 0)
    local sio1 = run(RESET, SIO1, 0, 0, 0)
    lu.assertTrue(sio0 > 0 and sio1 > 0)
    run(WRITE, SIO1, 0x4d, 0x4321, 5)
    run(WRITE, SIO0, 0x4d, 0x4321, 5)
    PCSX.loadSaveState(state)
    lu.assertEquals(run(RESET, SIO0, 0, 0, 0), sio0)
    lu.assertEquals(run(RESET, SIO1, 0, 0, 0), sio1)
end
