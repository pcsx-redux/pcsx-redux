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
local ffi = require 'ffi'

TestRunSlice = {}

local CODE = 0x80100000
local OTHER = 0x80110000
local DATA = 0x80140000

local function ram32(addr) return ffi.cast('uint32_t*', PCSX.getMemPtr() + (addr - 0x80000000)) end

local function assemble(addr, code)
    PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000)
    -- The emulated i-cache keeps what it fetched before, whatever RAM says now.
    PCSX.invalidateCache()
end

local regs = PCSX.getRegisters()

-- The recompilers can't stop on an arbitrary pc, so under them runSlice must refuse.
local function interpreter()
    assemble(CODE, 'b -1\nnop')
    local ok, err = pcall(PCSX.runSlice, { cycles = 10 })
    if ok then return true end
    lu.assertStrContains(tostring(err), 'needs the interpreter')
    return false
end

-- A cold machine boots with the caches isolated, which nulls the RAM write LUT and makes
-- every guest store vanish. This is the BIOS reset code's BIU write; it's what makes stores land.
local function enableStores()
    assemble(CODE, [[
        lui   $t0, 0x0001
        ori   $t0, $t0, 0xe988
        lui   $at, 0xfffe
        sw    $t0, 0x130($at)
        jr    $ra
        nop
    ]])
    local r = PCSX.callGuest { pc = CODE }
    lu.assertEquals(r.status, 'returned')
    lu.assertFalse(r.storesDropped)
end

-- Kernel mode, BEV clear so exceptions vector to 0x80000080, a blank register file.
local function fresh(pc)
    ffi.fill(regs.GPR.r, 34 * 4, 0)
    regs.CP0.r[12] = 0
    regs.pc = pc
end

-- Cycles a single instruction costs, so the tests can aim a budget at an exact instruction.
local function bias()
    assemble(CODE, 'addiu $t0, $t0, 1\nb -1\nnop')
    fresh(CODE)
    local r = PCSX.runSlice { cycles = 1 }
    lu.assertEquals(r.status, 'cycles')
    lu.assertEquals(regs.pc, CODE + 4)
    return tonumber(r.cycles)
end

local function saveGPR()
    local saved = ffi.new('uint32_t[34]')
    ffi.copy(saved, regs.GPR.r, 34 * 4)
    return saved
end

local function loadGPR(saved) ffi.copy(regs.GPR.r, saved, 34 * 4) end

function TestRunSlice:test_refuses_without_interpreter() if interpreter() then lu.skip('running on the interpreter') end end

function TestRunSlice:test_rejects_bad_arguments()
    lu.assertFalse(pcall(PCSX.runSlice))
    lu.assertFalse(pcall(PCSX.runSlice, {}))
    lu.assertFalse(pcall(PCSX.runSlice, { cycles = 'many' }))
    lu.assertFalse(pcall(PCSX.runSlice, 100))
    lu.assertFalse(pcall(PCSX.runSlice, { cycles = -1 }))
    lu.assertFalse(pcall(PCSX.runSlice, { cycles = 0 / 0 }))
end

-- pcsxffi.lua declares psxRegisters by hand; this pins it to the C++ layout.
function TestRunSlice:test_register_struct_matches_the_core()
    lu.assertEquals(ffi.offsetof('psxRegisters', 'rawPC'), 520)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'code'), 524)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'cycle'), 528)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'previousCycles'), 536)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'scheduleMask'), 544)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'scheduleTargets'), 552)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'lowestTarget'), 808)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'muldivReady'), 816)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'gteReady'), 824)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'iCacheAddr'), 832)
    lu.assertEquals(ffi.offsetof('psxRegisters', 'iCacheCode'), 832 + 0x1000)
    lu.assertEquals(ffi.sizeof('psxRegisters'), 832 + 0x2000)
    local before = regs.cycle
    regs.cycle = before + 5
    lu.assertEquals(tonumber(regs.cycle - before), 5)
    regs.cycle = before
end

-- Arm 1: the slice is a window onto the same program, not a call.
local COUNTER = [[
    addiu $t0, $t0, 1
    b     -2
    nop
]]

function TestRunSlice:test_counting_loop_is_resumable()
    if not interpreter() then lu.skip('needs the interpreter') end
    local N = 6000
    assemble(CODE, COUNTER)
    fresh(CODE)
    local r1 = PCSX.runSlice { cycles = N }
    local r2 = PCSX.runSlice { cycles = N }
    lu.assertEquals(r1.status, 'cycles')
    lu.assertEquals(r2.status, 'cycles')
    lu.assertEquals(r1.violations, 0)
    lu.assertTrue(r1.clean)
    lu.assertTrue(r2.clean)
    lu.assertTrue(r1.cycles >= N)
    lu.assertTrue(r2.cycles >= N)
    lu.assertTrue(r1.cycles - N < 10, 'overrun ' .. tostring(r1.cycles - N))
    lu.assertTrue(r2.cycles - N < 10, 'overrun ' .. tostring(r2.cycles - N))
    lu.assertEquals(r2.pc, regs.pc)
    local twoSlices = regs.GPR.n.t0
    local spent = r1.cycles + r2.cycles

    fresh(CODE)
    local r = PCSX.runSlice { cycles = 2 * N }
    lu.assertEquals(regs.GPR.n.t0, twoSlices)
    lu.assertEquals(r.cycles, spent)
    lu.assertTrue(twoSlices > 0)
end

-- Arm 2: whatever the budget lands on, the slice ends with nothing pending, and a different
-- program can have the cpu in between.
local function otherProgram()
    assemble(OTHER, [[
        addiu $t1, $zero, 0x77
        addiu $t5, $t1, 1
        b     -1
        nop
    ]])
end

function TestRunSlice:test_slice_ends_past_a_branch_delay_slot()
    if not interpreter() then lu.skip('needs the interpreter') end
    local B = bias()
    -- Counts t0 up to a0, then leaves v0 = t0 + 100 and spins.
    assemble(CODE, [[
        addiu $t0, $t0, 1
        bne   $t0, $a0, -2
        nop
        addiu $v0, $t0, 100
        b     -1
        nop
    ]])
    otherProgram()
    fresh(CODE)
    regs.GPR.n.a0 = 50
    -- addiu then bne: the budget runs out on the branch, with its delay slot still to run.
    local r = PCSX.runSlice { cycles = 2 * B }
    lu.assertEquals(r.status, 'cycles')
    lu.assertEquals(regs.pc, CODE, 'slice stopped inside the delay slot')
    lu.assertEquals(r.pc, CODE)
    lu.assertEquals(r.cycles, 3 * B)
    lu.assertEquals(regs.GPR.n.t0, 1)

    local savedA = saveGPR()
    fresh(OTHER)
    local rb = PCSX.runSlice { cycles = 12 * B }
    lu.assertEquals(rb.status, 'cycles')
    lu.assertEquals(regs.GPR.n.t1, 0x77)
    lu.assertEquals(regs.GPR.n.t5, 0x78)
    lu.assertTrue(regs.pc >= OTHER and regs.pc < OTHER + 16, 'other program was pulled off its code')

    loadGPR(savedA)
    regs.pc = CODE
    PCSX.runSlice { cycles = 2000 }
    lu.assertEquals(regs.GPR.n.t0, 50)
    lu.assertEquals(regs.GPR.n.v0, 150)
end

function TestRunSlice:test_slice_ends_past_a_pending_load()
    if not interpreter() then lu.skip('needs the interpreter') end
    local B = bias()
    ram32(DATA)[0] = 0x2222
    assemble(CODE, [[
        lw    $t1, 0($a0)
        addu  $t2, $t1, $zero
        addu  $t3, $t1, $zero
        addiu $t4, $t4, 1
        b     -3 # back to the second addu: a rerun of the lw would hand t2 the new value
        nop
    ]])
    otherProgram()
    fresh(CODE)
    regs.GPR.n.a0 = DATA
    regs.GPR.n.t1 = 0x1111
    -- The budget runs out on the lw itself, whose result lands after the next instruction.
    local r = PCSX.runSlice { cycles = B }
    lu.assertEquals(r.status, 'cycles')
    lu.assertEquals(regs.pc, CODE + 8, 'slice stopped with the load in flight')
    lu.assertEquals(r.cycles, 2 * B + 1) -- the lw's data access costs one more
    lu.assertEquals(regs.GPR.n.t1, 0x2222)
    lu.assertEquals(regs.GPR.n.t2, 0x1111, 'the delay slot saw the new value')

    local savedA = saveGPR()
    fresh(OTHER)
    PCSX.runSlice { cycles = 12 * B }
    lu.assertEquals(regs.GPR.n.t1, 0x77, 'a load left in flight landed in the other register file')
    lu.assertEquals(regs.GPR.n.t5, 0x78)

    loadGPR(savedA)
    regs.pc = CODE + 8
    PCSX.runSlice { cycles = 100 }
    lu.assertEquals(regs.GPR.n.t3, 0x2222)
    lu.assertEquals(regs.GPR.n.t2, 0x1111)
    lu.assertTrue(regs.GPR.n.t4 > 0)
end

-- A divide in flight is settled before the slice ends: the clock moves to when it completes,
-- so the next program, which keeps the same monotonic clock, doesn't inherit the stall.
function TestRunSlice:test_slice_settles_a_divide_in_flight()
    if not interpreter() then lu.skip('needs the interpreter') end
    local B = bias()
    assemble(CODE, [[
        div   $a0, $a1
        b     -1
        nop
    ]])
    -- Ten instructions, an mflo in the middle, then a spin.
    local block = {}
    for i = 1, 10 do block[#block + 1] = 'addiu $t0, $t0, 1' end
    block[#block + 1] = 'mflo $t1'
    for i = 1, 10 do block[#block + 1] = 'addiu $t0, $t0, 1' end
    block[#block + 1] = 'b -1'
    block[#block + 1] = 'nop'
    assemble(OTHER, table.concat(block, '\n'))

    fresh(OTHER)
    regs.muldivReady = 0
    local base = PCSX.runSlice { cycles = 21 * B }
    lu.assertEquals(base.cycles, 21 * B)

    fresh(CODE)
    regs.GPR.n.a0 = 1000
    regs.GPR.n.a1 = 7
    local r = PCSX.runSlice { cycles = B }
    lu.assertEquals(regs.pc, CODE + 4)
    lu.assertTrue(r.cycles > B + 10, 'the divide latency was not charged to the slice')
    lu.assertTrue(regs.muldivReady <= regs.cycle, 'a divide is still in flight')

    fresh(OTHER)
    local after = PCSX.runSlice { cycles = 21 * B }
    lu.assertEquals(after.cycles, base.cycles, 'the next program was stalled by the previous one')
end

-- Arm 3
function TestRunSlice:test_stop_slice_from_an_exec_slot()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, [[
        lui   $t0, 0x1f80
        addiu $t1, $zero, 7
        sb    $t1, 0x2081($t0)
        addu  $t3, $t3, $v0
        addiu $a0, $a0, 1
        b     -4
        nop
    ]])
    fresh(CODE)
    regs.GPR.n.a0 = 100
    local calls, seen = 0, {}
    local savedSlot = PCSX.execSlots[7]
    PCSX.execSlots[7] = function()
        calls = calls + 1
        seen[calls] = regs.GPR.n.a0
        regs.GPR.n.v0 = 500 + calls
        if calls == 3 then PCSX.stopSlice() end
    end
    -- Nothing is running, so this has to be a no-op rather than a stop waiting for the next slice.
    PCSX.stopSlice()
    local r = PCSX.runSlice { cycles = 100000 }
    PCSX.execSlots[7] = savedSlot
    lu.assertEquals(r.status, 'stopped')
    lu.assertEquals(calls, 3)
    lu.assertEquals(seen, { 100, 101, 102 })
    lu.assertEquals(regs.pc, CODE + 12)
    -- The sb ended the slice before the addu consumed the third v0.
    lu.assertEquals(regs.GPR.n.t3, 1003)
    PCSX.execSlots[7] = function() calls = calls + 1 end
    local r2 = PCSX.runSlice { cycles = 1 }
    PCSX.execSlots[7] = savedSlot
    lu.assertEquals(r2.status, 'cycles')
    lu.assertEquals(regs.GPR.n.t3, 1506)
    lu.assertEquals(calls, 3)
end

function TestRunSlice:test_stop_slice_from_a_delay_slot()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    -- The store is in a delay slot: the slice ends once the branch has landed, not before.
    assemble(CODE, [[
        lui   $t0, 0x1f80
        addiu $t1, $zero, 7
        b     1
        sb    $t1, 0x2081($t0)
        nop
        addiu $t2, $zero, 9
        b     -1
        nop
    ]])
    fresh(CODE)
    local savedSlot = PCSX.execSlots[7]
    PCSX.execSlots[7] = function() PCSX.stopSlice() end
    local r = PCSX.runSlice { cycles = 100000 }
    PCSX.execSlots[7] = savedSlot
    lu.assertEquals(r.status, 'stopped')
    lu.assertEquals(regs.pc, CODE + 16) -- the branch target
    lu.assertEquals(regs.GPR.n.t2, 0)
end

-- Charging the clock from a handler comes out of the slice's budget.
function TestRunSlice:test_handler_can_charge_the_clock()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, [[
        lui   $t0, 0x1f80
        addiu $t1, $zero, 1
        sb    $t1, 0x2081($t0)
        addiu $t3, $t3, 1
        b     -3
        nop
    ]])
    local savedSlot = PCSX.execSlots[1]
    local function run(charge)
        fresh(CODE)
        local charged = false
        PCSX.execSlots[1] = function()
            if charge and not charged then
                charged = true
                regs.cycle = regs.cycle + 1000
            end
        end
        local r = PCSX.runSlice { cycles = 4000 }
        PCSX.execSlots[1] = savedSlot
        lu.assertTrue(r.cycles >= 4000)
        return tonumber(regs.GPR.n.t3), r
    end
    local free, rFree = run(false)
    local charged, rCharged = run(true)
    local perIteration = tonumber(rFree.cycles) / free
    lu.assertTrue(charged < free)
    lu.assertTrue(math.abs((free - charged) - 1000 / perIteration) <= 2,
                  'free ' .. free .. ' charged ' .. charged .. ' per ' .. perIteration)
end

-- Arm 4
function TestRunSlice:test_exceptions_are_taken_and_the_slice_continues()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    -- Records EPC and Cause, then skips the faulting instruction on the rfe path.
    assemble(0x80000080, [[
        mfc0  $k0, $epc
        mfc0  $k1, $cause
        sw    $k0, 0x7f00($zero)
        sw    $k1, 0x7f04($zero)
        addiu $k0, $k0, 4
        jr    $k0
        rfe
    ]])
    assemble(CODE, [[
        addiu $t1, $zero, 1
        lw    $v0, 1($zero)
        addiu $t2, $zero, 0x55
        addiu $t3, $t3, 1
        b     -2
        nop
    ]])
    ram32(0x80007f00)[0] = 0
    ram32(0x80007f04)[0] = 0
    local paused = 0
    local listener = PCSX.Events.createEventListener('ExecutionFlow::Pause', function() paused = paused + 1 end)
    fresh(CODE)
    local r = PCSX.runSlice { cycles = 500 }
    listener:remove()
    lu.assertEquals(r.status, 'cycles')
    lu.assertEquals(r.violations, 0)
    lu.assertEquals(ram32(0x80007f00)[0], CODE + 4)
    lu.assertEquals(ram32(0x80007f04)[0] & 0x7c, 4 << 2) -- AdEL
    lu.assertEquals(regs.CP0.r[8], 1) -- BadVAddr
    lu.assertEquals(regs.GPR.n.t1, 1)
    lu.assertEquals(regs.GPR.n.t2, 0x55)
    lu.assertTrue(regs.GPR.n.t3 > 10, 'the slice stopped at the exception')
    lu.assertEquals(paused, 0)
    -- Running again from here works as it did, the exception left nothing behind.
    local before = regs.GPR.n.t3
    PCSX.runSlice { cycles = 500 }
    lu.assertTrue(regs.GPR.n.t3 > before)
end

-- Nesting is refused both ways round, and the outer slice carries on.
function TestRunSlice:test_nested_runs_are_refused()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, [[
        lui   $t0, 0x1f80
        addiu $t1, $zero, 2
        sb    $t1, 0x2081($t0)
        addiu $t3, $t3, 1
        b     -3
        nop
    ]])
    local savedSlot = PCSX.execSlots[2]
    local runSliceOk, runSliceErr, callOk, callErr
    PCSX.execSlots[2] = function()
        runSliceOk, runSliceErr = pcall(PCSX.runSlice, { cycles = 10 })
        callOk, callErr = pcall(PCSX.callGuest, { pc = OTHER })
        PCSX.stopSlice()
    end
    fresh(CODE)
    local r = PCSX.runSlice { cycles = 1000 }
    PCSX.execSlots[2] = savedSlot
    lu.assertEquals(r.status, 'stopped')
    lu.assertFalse(runSliceOk)
    lu.assertStrContains(tostring(runSliceErr), 'can\'t be nested')
    lu.assertFalse(callOk)
    lu.assertStrContains(tostring(callErr), 'can\'t be nested')
end

-- Arm 5
local PROBE = [[
    lui   $t0, 0x1f80
    addiu $t1, $zero, 0x1234
    addiu $t5, $zero, 5
    addiu $t6, $zero, 0xdead
    sw    $zero, 0x1810($t0)
    lw    $t6, 0x1070($t0)
    nop
    sb    $zero, 0x2081($t0)
    sb    $t5, 0x2081($t0)
    sw    $t1, 0($a0)
    sw    $t1, 0x10($t0)
    lw    $t7, 0x10($t0)
    nop
    lui   $t2, 0x9f80
    lw    $t4, 0x10($t2)
    nop
    b     -1
    nop
]]

local function probe(sandbox)
    assemble(CODE, PROBE)
    ram32(DATA)[0] = 0
    fresh(CODE)
    regs.GPR.n.a0 = DATA
    local slot5 = 0
    local savedSlot = PCSX.execSlots[5]
    PCSX.execSlots[5] = function() slot5 = slot5 + 1 end
    local r = PCSX.runSlice { cycles = 200, sandbox = sandbox }
    PCSX.execSlots[5] = savedSlot
    return r, slot5
end

function TestRunSlice:test_sandbox_blocks_everything_but_ram_and_scratchpad()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    local r, slot5 = probe(true)
    lu.assertEquals(r.status, 'cycles')
    lu.assertEquals(r.violations, 3) -- GPU, I_STAT, slot 0
    lu.assertEquals(slot5, 1)
    lu.assertEquals(regs.GPR.n.t6, 0, 'a refused read returns zero')
    lu.assertEquals(ram32(DATA)[0], 0x1234)
    lu.assertEquals(regs.GPR.n.t7, 0x1234)
    lu.assertEquals(regs.GPR.n.t4, 0x1234, 'scratchpad mirror at 0x9f80')
end

function TestRunSlice:test_without_sandbox_nothing_is_a_violation()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    local r, slot5 = probe(false)
    lu.assertEquals(r.violations, 0)
    lu.assertEquals(slot5, 1)
    lu.assertEquals(ram32(DATA)[0], 0x1234)
end

-- The exec slot is reachable through every segment the hardware registers are, and in each a
-- zero is the pause and a nonzero is the call.
function TestRunSlice:test_sandbox_exec_slot_through_every_segment()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    local calls = 0
    local savedSlot = PCSX.execSlots[3]
    PCSX.execSlots[3] = function() calls = calls + 1 end
    for _, base in ipairs { 0x1f80, 0x9f80, 0xbf80 } do
        assemble(CODE, string.format([[
            lui   $t0, 0x%04x
            addiu $t1, $zero, 3
            sb    $t1, 0x2081($t0)
            sb    $zero, 0x2081($t0)
            b     -1
            nop
        ]], base))
        fresh(CODE)
        local before = calls
        local r = PCSX.runSlice { cycles = 100, sandbox = true }
        lu.assertEquals(calls - before, 1)
        lu.assertEquals(r.violations, 1)
    end
    PCSX.execSlots[3] = savedSlot
end

-- Every mirror of RAM is allowed.
function TestRunSlice:test_sandbox_allows_every_ram_mirror()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    ram32(DATA)[1] = 0xabcd
    for _, hi in ipairs { 0x0014, 0x8014, 0xa014 } do
        assemble(CODE, string.format([[
            lui   $t0, 0x%04x
            lw    $t1, 4($t0)
            nop
            sw    $t1, 8($t0)
            b     -1
            nop
        ]], hi))
        ram32(DATA)[2] = 0
        fresh(CODE)
        local r = PCSX.runSlice { cycles = 100, sandbox = true }
        lu.assertEquals(r.violations, 0)
        lu.assertEquals(ram32(DATA)[2], 0xabcd)
    end
end

-- The DTL SRAM and the BIOS are LUT hits, not RAM, so they have to be refused as well.
function TestRunSlice:test_sandbox_blocks_sram_and_rom()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    local sram = ffi.cast('uint32_t*', ffi.cast('void**', PCSX.getReadLUT())[0xbfa0])
    local rom = ffi.cast('uint32_t*', PCSX.getRomPtr())
    lu.assertTrue(sram ~= nil)
    sram[0] = 0xcafe
    sram[1] = 0
    local romWord = rom[0]
    lu.assertTrue(romWord ~= 0, 'needs a BIOS whose first word is not zero')
    assemble(CODE, [[
        lui   $t0, 0xbfa0
        lui   $t3, 0xbfc0
        addiu $t1, $zero, 0x1234
        lw    $t2, 0($t0)
        sw    $t1, 4($t0)
        lw    $t4, 0($t3)
        nop
        b     -1
        nop
    ]])
    fresh(CODE)
    local r = PCSX.runSlice { cycles = 100, sandbox = true }
    lu.assertEquals(r.violations, 3)
    lu.assertEquals(regs.GPR.n.t2, 0)
    lu.assertEquals(regs.GPR.n.t4, 0)
    lu.assertEquals(sram[1], 0)
    lu.assertEquals(sram[0], 0xcafe)

    fresh(CODE)
    r = PCSX.runSlice { cycles = 100, sandbox = false }
    lu.assertEquals(r.violations, 0)
    lu.assertEquals(regs.GPR.n.t2, 0xcafe)
    lu.assertEquals(regs.GPR.n.t4, romWord)
    lu.assertEquals(sram[1], 0x1234)
    sram[0], sram[1] = 0, 0
end

-- Jumps to a0, with a load from DATA in the delay slot so one is in flight at the target.
local function jumpTo()
    assemble(CODE, [[
        addiu $t1, $zero, 0x99
        jr    $a0
        lw    $t4, 0($a1)
    ]])
end

local SENTINEL = 0x5a5a

-- The BIOS's first instruction, for what running it does to the register file.
local function romFirst()
    local word = ffi.cast('uint32_t*', PCSX.getRomPtr())[0]
    lu.assertEquals(bit.rshift(word, 16), 0x3c08, 'needs a BIOS that starts with lui $t0')
    return bit.lshift(bit.band(word, 0xffff), 16)
end

-- Under the sandbox only RAM can be executed: a jump into ROM ends the slice on the target,
-- before it runs.
function TestRunSlice:test_sandbox_refuses_a_fetch_from_rom()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    romFirst()
    ram32(DATA)[0] = 0x4321
    jumpTo()
    fresh(CODE)
    regs.GPR.n.a0 = 0xbfc00000
    regs.GPR.n.a1 = DATA
    regs.GPR.n.t0 = SENTINEL
    local r = PCSX.runSlice { cycles = 1000, sandbox = true }
    lu.assertEquals(r.status, 'fetchViolation')
    lu.assertEquals(r.violations, 1)
    lu.assertTrue(r.clean, 'the jump and its delay slot both retired')
    lu.assertEquals(r.pc, 0xbfc00000)
    lu.assertEquals(regs.pc, 0xbfc00000)
    lu.assertEquals(regs.GPR.n.t1, 0x99)
    lu.assertEquals(regs.GPR.n.t4, 0x4321, 'the load in flight lands')
    lu.assertEquals(regs.GPR.n.t0, SENTINEL, 'the ROM instruction ran')

    -- Starting on the refused instruction: nothing runs and no time passes.
    local cycle = regs.cycle
    r = PCSX.runSlice { cycles = 1000, sandbox = true }
    lu.assertEquals(r.status, 'fetchViolation')
    lu.assertEquals(r.violations, 1)
    lu.assertEquals(r.cycles, 0)
    lu.assertEquals(regs.cycle, cycle)
    lu.assertEquals(regs.pc, 0xbfc00000)
    lu.assertEquals(regs.GPR.n.t0, SENTINEL)
end

-- A jump into ROM with another jump in its delay slot: the refused instruction is the second
-- jump's delay slot, so that jump is still pending and the slice can't end clean.
function TestRunSlice:test_sandbox_refused_delay_slot_is_not_clean()
    if not interpreter() then lu.skip('needs the interpreter') end
    otherProgram()
    assemble(CODE, [[
        jr    $a0
        jr    $a1
        nop
    ]])
    fresh(CODE)
    regs.GPR.n.a0 = 0xbfc00000
    regs.GPR.n.a1 = OTHER
    regs.GPR.n.t0 = SENTINEL
    local r = PCSX.runSlice { cycles = 1000, sandbox = true }
    lu.assertEquals(r.status, 'fetchViolation')
    lu.assertEquals(r.violations, 1)
    lu.assertFalse(r.clean, 'the jump to OTHER is still pending')
    lu.assertEquals(r.pc, 0xbfc00000)
    lu.assertEquals(regs.GPR.n.t0, SENTINEL, 'the ROM instruction ran')
    lu.assertEquals(regs.GPR.n.t1, 0, 'OTHER ran')
end

-- The same jump to a KSEG1 mirror of RAM is allowed.
function TestRunSlice:test_sandbox_runs_code_from_a_ram_mirror()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    ram32(DATA)[0] = 0x4321
    otherProgram()
    jumpTo()
    fresh(CODE)
    regs.GPR.n.a0 = OTHER - 0x80000000 + 0xa0000000
    regs.GPR.n.a1 = DATA
    local r = PCSX.runSlice { cycles = 1000, sandbox = true }
    lu.assertEquals(r.status, 'cycles')
    lu.assertEquals(r.violations, 0)
    lu.assertEquals(regs.GPR.n.t4, 0x4321)
    lu.assertEquals(regs.GPR.n.t1, 0x77)
    lu.assertEquals(regs.GPR.n.t5, 0x78)
    local base = OTHER - 0x80000000 + 0xa0000000
    lu.assertTrue(regs.pc >= base and regs.pc < base + 16, 'left the KSEG1 mirror')
end

-- Without the sandbox the ROM runs. The budget only reaches its first instruction, which
-- touches nothing but $t0.
function TestRunSlice:test_without_sandbox_rom_runs()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    local t0 = romFirst()
    local B = bias()
    ram32(DATA)[0] = 0x4321
    jumpTo()
    fresh(CODE)
    regs.GPR.n.a0 = 0xbfc00000
    regs.GPR.n.a1 = DATA
    regs.GPR.n.t0 = SENTINEL
    local r = PCSX.runSlice { cycles = 4 * B, sandbox = false }
    lu.assertEquals(r.status, 'cycles')
    lu.assertEquals(r.violations, 0)
    lu.assertEquals(regs.pc, 0xbfc00004)
    lu.assertEquals(regs.GPR.n.t0, t0)
end

-- A budget too large for 64 bits means no limit, and so does one close enough to the top that
-- adding it to the clock would wrap: neither may end the slice before it starts.
function TestRunSlice:test_a_budget_past_the_top_means_no_limit()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    -- Moves the clock far enough along for the last budget to wrap it.
    assemble(CODE, 'b -1\nnop')
    fresh(CODE)
    PCSX.runSlice { cycles = 8192 }
    assemble(CODE, [[
        lui   $t0, 0x1f80
        addiu $t1, $zero, 3
        addiu $t3, $t3, 1
        sb    $t1, 0x2081($t0)
        b     -3
        nop
    ]])
    local savedSlot = PCSX.execSlots[3]
    local calls
    PCSX.execSlots[3] = function()
        calls = calls + 1
        if calls == 3 then PCSX.stopSlice() end
    end
    for _, budget in ipairs { math.huge, 2 ^ 64, 2 ^ 64 - 2048 } do
        calls = 0
        fresh(CODE)
        lu.assertTrue(regs.cycle > 4096, 'needs a clock far enough along for the budget to wrap it')
        local r = PCSX.runSlice { cycles = budget }
        lu.assertEquals(r.status, 'stopped', tostring(budget))
        lu.assertEquals(calls, 3, tostring(budget))
        lu.assertEquals(regs.GPR.n.t3, 3, tostring(budget))
    end
    PCSX.execSlots[3] = savedSlot
end

-- Outside any slice, an execSlots handler still runs from the middle of the store that calls it,
-- here one sitting in a taken branch's delay slot. A guest run started from there is refused
-- before it executes anything, the fallthrough in particular.
function TestRunSlice:test_runs_from_inside_an_instruction_are_refused()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(OTHER, 'jr $ra\nnop')
    assemble(CODE, [[
        lui   $t0, 0x1f80
        addiu $t1, $zero, 9
        b     2
        sb    $t1, 0x2081($t0)
        addiu $t2, $t2, 1
        b     -1
        nop
    ]])
    fresh(CODE)
    local co = coroutine.running()
    local calls, runSliceOk, runSliceErr, callOk, callErr = 0
    local savedSlot = PCSX.execSlots[9]
    PCSX.execSlots[9] = function()
        calls = calls + 1
        runSliceOk, runSliceErr = pcall(PCSX.runSlice, { cycles = 0 })
        callOk, callErr = pcall(PCSX.callGuest, { pc = OTHER })
        PCSX.pauseEmulator()
        -- The first event loop tick after the pause still runs on the emulation stack.
        local timer, ticks = luv.new_timer(), 0
        timer:start(0, 1, function()
            ticks = ticks + 1
            if ticks < 2 then return end
            timer:stop()
            timer:close()
            coroutine.resume(co)
        end)
    end
    PCSX.resumeEmulator()
    coroutine.yield()
    PCSX.execSlots[9] = savedSlot
    lu.assertEquals(calls, 1)
    lu.assertFalse(runSliceOk)
    lu.assertStrContains(tostring(runSliceErr), 'can\'t be nested')
    lu.assertFalse(callOk)
    lu.assertStrContains(tostring(callErr), 'can\'t be nested')
    lu.assertEquals(regs.GPR.n.t2, 0, 'the branch fallthrough ran')
end

-- SWL and SWR read the word whose bytes they keep, but that read is the emulator's: one refused
-- store is one violation.
function TestRunSlice:test_sandbox_counts_a_refused_swl_or_swr_once()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    local sram = ffi.cast('uint32_t*', ffi.cast('void**', PCSX.getReadLUT())[0xbfa0])
    lu.assertTrue(sram ~= nil)
    sram[1] = 0
    assemble(CODE, [[
        lui   $t0, 0xbfa0
        lui   $t1, 0x1234
        swl   $t1, 5($t0)
        swr   $t1, 6($t0)
        b     -1
        nop
    ]])
    fresh(CODE)
    local r = PCSX.runSlice { cycles = 100, sandbox = true }
    lu.assertEquals(r.violations, 2)
    lu.assertEquals(sram[1], 0)
end

-- MSAN memory is no more reachable through the unaligned loads and stores than through LW and SW.
function TestRunSlice:test_sandbox_covers_msan_through_unaligned_accesses()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    local lut = ffi.cast('void**', PCSX.getReadLUT())
    -- MSAN can be started only once per run, and nothing here can stop it again.
    if lut[0x2000] == nil then
        assemble(CODE, [[
            lui   $t0, 0x1f80
            sb    $zero, 0x2089($t0)
            b     -1
            nop
        ]])
        fresh(CODE)
        PCSX.runSlice { cycles = 20 }
        lu.assertTrue(lut[0x2000] ~= nil, 'MSAN did not start')
    end
    -- Allocates a word and sets it, so reading it back is legal for MSAN.
    assemble(CODE, [[
        lui   $t0, 0x1f80
        addiu $a0, $zero, 16
        lw    $s0, 0x208c($t0)
        lui   $t1, 0x1122
        ori   $t1, $t1, 0x3344
        sw    $t1, 0($s0)
        b     -1
        nop
    ]])
    fresh(CODE)
    PCSX.runSlice { cycles = 50 }
    local word = regs.GPR.n.s0
    lu.assertTrue(word >= 0x20000000 and word < 0x80000000, string.format('s0 = 0x%08x', word))
    assemble(CODE, [[
        lui   $t1, 0xaabb
        ori   $t1, $t1, 0xccdd
        lwl   $t2, 3($s0)
        lwr   $t3, 0($s0)
        swl   $t1, 3($s0)
        swr   $t1, 0($s0)
        b     -1
        nop
    ]])
    fresh(CODE)
    regs.GPR.n.s0 = word
    local r = PCSX.runSlice { cycles = 100, sandbox = true }
    lu.assertEquals(r.violations, 4)
    lu.assertEquals(regs.GPR.n.t2, 0)
    lu.assertEquals(regs.GPR.n.t3, 0)
    assemble(CODE, [[
        lw    $t4, 0($s0)
        nop
        b     -1
        nop
    ]])
    fresh(CODE)
    regs.GPR.n.s0 = word
    PCSX.runSlice { cycles = 50 }
    lu.assertEquals(regs.GPR.n.t4, 0x11223344)
end

-- PCdrv would reach host files, and guest memory from the emulator's side. Under the sandbox a
-- BREAK takes the guest's own exception instead.
function TestRunSlice:test_sandbox_turns_pcdrv_off()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(0x80000080, [[
        mfc0  $k0, $epc
        mfc0  $k1, $cause
        sw    $k0, 0x7f00($zero)
        sw    $k1, 0x7f04($zero)
        addiu $k0, $k0, 4
        jr    $k0
        rfe
    ]])
    assemble(CODE, [[
        break 0x101
        b     -1
        nop
    ]])
    local function run(sandbox)
        ram32(0x80007f00)[0] = 0
        ram32(0x80007f04)[0] = 0
        fresh(CODE)
        regs.GPR.n.v0 = 0x55
        return PCSX.runSlice { cycles = 200, sandbox = sandbox }
    end
    local savedPCdrv = PCSX.settings.emulator.Debug.PCdrv
    PCSX.settings.emulator.Debug.PCdrv = true
    -- Without the sandbox PCinit answers in v0, and no exception is taken.
    local ok, err = pcall(run, false)
    local plainV0, plainEPC = regs.GPR.n.v0, ram32(0x80007f00)[0]
    local r
    if ok then ok, r = pcall(run, true) end
    PCSX.settings.emulator.Debug.PCdrv = savedPCdrv
    lu.assertTrue(ok, tostring(err or r))
    lu.assertEquals(plainV0, 0)
    lu.assertEquals(plainEPC, 0)
    lu.assertEquals(r.status, 'cycles')
    lu.assertEquals(ram32(0x80007f00)[0], CODE)
    lu.assertEquals(bit.band(ram32(0x80007f04)[0], 0x7c), 9 * 4) -- Bp
    lu.assertEquals(regs.GPR.n.v0, 0x55)
end
