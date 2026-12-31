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

TestCallGuest = {}

local CODE = 0x80100000
local SRC = 0x80140000
local DST = 0x80160000

local function ram32(addr) return ffi.cast('uint32_t*', PCSX.getMemPtr() + (addr - 0x80000000)) end

local function ram8(addr) return ffi.cast('uint8_t*', PCSX.getMemPtr() + (addr - 0x80000000)) end

local function assemble(addr, code) PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000) end

local RETURN = [[
    jr    $ra
    nop
]]

local function writeLutMapped() return ffi.cast('void**', PCSX.getWriteLUT())[0x8000] ~= nil end

-- The recompilers can't stop on an arbitrary pc, so under them callGuest must refuse.
local function interpreter()
    assemble(CODE, RETURN)
    local ok, err = pcall(PCSX.callGuest, { pc = CODE })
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

function TestCallGuest:test_refuses_without_interpreter() if interpreter() then lu.skip('running on the interpreter') end end

function TestCallGuest:test_stores_dropped_tracks_the_write_lut()
    if not interpreter() then lu.skip('needs the interpreter') end
    assemble(CODE, RETURN)
    local mapped = writeLutMapped()
    local r = PCSX.callGuest { pc = CODE }
    lu.assertEquals(r.storesDropped, not mapped)
    enableStores()
    lu.assertTrue(writeLutMapped())
end

function TestCallGuest:test_returns_value_and_restores_cpu()
    if not interpreter() then lu.skip('needs the interpreter') end
    local regs = PCSX.getRegisters()
    regs.GPR.n.t0 = 0x12345678
    regs.GPR.n.ra = 0xdeadbee0
    local pcBefore = regs.pc
    assemble(CODE, [[
        jr    $ra
        addu  $v0, $a0, $a1
    ]])
    local r = PCSX.callGuest { pc = CODE, args = { 40, 2 } }
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(r.v0, 42)
    lu.assertEquals(r.depth, 0)
    lu.assertTrue(r.cycles > 0)
    lu.assertEquals(regs.GPR.n.t0, 0x12345678)
    lu.assertEquals(regs.GPR.n.ra, 0xdeadbee0)
    lu.assertEquals(regs.pc, pcBefore)
end

function TestCallGuest:test_fifth_argument_goes_on_the_stack()
    if not interpreter() then lu.skip('needs the interpreter') end
    -- The fifth argument is written through the bus, so on a cold machine it would vanish.
    enableStores()
    assemble(CODE, [[
        lw    $v0, 16($sp)
        nop
        jr    $ra
        nop
    ]])
    local r = PCSX.callGuest { pc = CODE, args = { 1, 2, 3, 4, 0xcafe } }
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(r.v0, 0xcafe)
end

-- A load in the return jump's delay slot lands one instruction late, after the callee is done.
function TestCallGuest:test_load_in_the_return_delay_slot_lands()
    if not interpreter() then lu.skip('needs the interpreter') end
    ram32(SRC)[0] = 0xbeef
    assemble(CODE, [[
        jr    $ra
        lw    $v0, 0($a0)
    ]])
    local r = PCSX.callGuest { pc = CODE, args = { SRC } }
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(r.v0, 0xbeef)
end

-- The call ends while a unit is busy, and that must not be left for the next one.
local function checkRepeatedCalls(access, start)
    if not interpreter() then lu.skip('needs the interpreter') end
    assemble(CODE, 'nop\nnop\n' .. RETURN)
    ram32(CODE)[0] = access
    ram32(CODE)[1] = start
    local first = PCSX.callGuest { pc = CODE }
    lu.assertEquals(first.status, 'returned')
    for _ = 1, 10 do lu.assertEquals(PCSX.callGuest({ pc = CODE }).cycles, first.cycles) end
end

function TestCallGuest:test_busy_divider_does_not_outlive_the_call()
    checkRepeatedCalls(0x00001012, 0x0109001a) -- mflo $v0; div $t0, $t1
end

function TestCallGuest:test_busy_gte_does_not_outlive_the_call()
    if not interpreter() then lu.skip('needs the interpreter') end
    local cop0 = PCSX.getRegisters().CP0.r
    local status = cop0[12]
    cop0[12] = bit.bor(status, 0x40000000)
    checkRepeatedCalls(0x48080000, 0x4a280030) -- mfc2 $t0, $0; RTPT
    cop0[12] = status
end

function TestCallGuest:test_runaway_callee_runs_out_of_cycles()
    if not interpreter() then lu.skip('needs the interpreter') end
    local regs = PCSX.getRegisters()
    local pcBefore = regs.pc
    assemble(CODE, [[
        b     -1
        nop
    ]])
    local r = PCSX.callGuest { pc = CODE, cycles = 10000 }
    lu.assertEquals(r.status, 'cycles')
    lu.assertTrue(r.pc == CODE or r.pc == CODE + 4)
    lu.assertEquals(regs.pc, pcBefore)
end

-- Reading a device brings the machine up to date, and that must not wait for real time to pass: the
-- emulation, and the audio clock with it, is stopped here. Each of these spans several frames.
function TestCallGuest:test_device_reads_across_frames_return()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    for _, reg in ipairs { 0x1814, 0x1110, 0x1dae } do
        assemble(CODE, string.format([[
            lui   $t0, 0x1f80
            or    $t3, $a0, $zero
            lhu   $t1, 0x%04x($t0)
            addiu $t3, $t3, -1
            bne   $t3, $zero, -3
            nop
            jr    $ra
            nop
        ]], reg))
        for _ = 1, 3 do
            local r = PCSX.callGuest { pc = CODE, args = { 0x40000 }, cycles = 20000000 }
            lu.assertEquals(r.status, 'returned')
            lu.assertTrue(r.cycles > 2000000)
        end
        local regs = PCSX.getRegisters()
        local pc, ra = regs.pc, regs.GPR.n.ra
        regs.pc = CODE
        regs.GPR.n.a0 = 0x40000
        lu.assertEquals(PCSX.runSlice({ cycles = 2000000 }).status, 'cycles')
        regs.pc, regs.GPR.n.ra = pc, ra
    end
end

function TestCallGuest:test_faulting_callee_reports_the_exception()
    if not interpreter() then lu.skip('needs the interpreter') end
    local regs = PCSX.getRegisters()
    local pcBefore = regs.pc
    assemble(CODE, [[
        lw    $v0, 1($zero)
        nop
        jr    $ra
        nop
    ]])
    local r = PCSX.callGuest { pc = CODE }
    lu.assertEquals(r.status, 'exception')
    lu.assertEquals(r.exceptionCode, 4) -- AdEL
    lu.assertEquals(r.epc, CODE)
    lu.assertEquals(r.badVAddr, 1)
    lu.assertEquals(regs.pc, pcBefore)
end

-- Breakpoints aren't processed during a guest call, but an execSlots handler runs from the
-- store that triggers it, in the middle of the outer call. A second call from there is
-- refused, and the outer one still completes.
function TestCallGuest:test_nested_call_is_refused()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    local INNER = CODE + 0x100
    assemble(CODE, [[
        lui   $t0, 0x1f80
        addiu $t1, $zero, 1
        sb    $t1, 0x2081($t0)
        jr    $ra
        addiu $v0, $zero, 7
    ]])
    assemble(INNER, RETURN)
    local hits, ok, err = 0
    local savedSlot = PCSX.execSlots[1]
    PCSX.execSlots[1] = function()
        hits = hits + 1
        ok, err = pcall(PCSX.callGuest, { pc = INNER })
    end
    local r = PCSX.callGuest { pc = CODE }
    PCSX.execSlots[1] = savedSlot
    lu.assertEquals(hits, 1)
    lu.assertFalse(ok)
    lu.assertStrContains(tostring(err), 'can\'t be nested')
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(r.v0, 7)
end

function TestCallGuest:test_rejects_bad_arguments()
    lu.assertFalse(pcall(PCSX.callGuest, {}))
    lu.assertFalse(pcall(PCSX.callGuest, { pc = CODE + 2 }))
    lu.assertFalse(pcall(PCSX.callGuest, { pc = CODE, ra = 0x8f000001 }))
    lu.assertFalse(pcall(PCSX.callGuest, { pc = CODE, sp = 0x801ffff4 }))
    lu.assertFalse(pcall(PCSX.callGuest, { pc = CODE, isolate = 1 }))
    lu.assertFalse(pcall(PCSX.callGuest, { pc = CODE, isolate = 'disk' }))
    lu.assertFalse(pcall(PCSX.callGuest, { pc = CODE, args = 3 }))
    -- Five arguments put a frame on the stack, and 0x1f801100 is the timers, not memory.
    lu.assertFalse(pcall(PCSX.callGuest, { pc = CODE, sp = 0x1f801120, args = { 1, 2, 3, 4, 5 } }))
end

-- memcpy(a1, a0, a2) a byte at a time.
local COPIER = [[
    lbu   $t0, 0($a0)       # loop:
    addiu $a2, $a2, -1
    sb    $t0, 0($a1)
    addiu $a0, $a0, 1
    bne   $a2, $zero, -5    # loop
    addiu $a1, $a1, 1
    jr    $ra
    nop
]]

local function payload(n)
    local t = {}
    for i = 1, n do t[i] = string.char((i * 7 + 3) & 0xff) end
    return table.concat(t)
end

function TestCallGuest:test_stage_fetch_without_isolation_keeps_the_writes()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, COPIER)
    local data = payload(256)
    ffi.fill(ram8(DST), 256, 0)
    local r = PCSX.callGuest {
        pc = CODE,
        args = { SRC, DST, #data },
        dirty = true,
        stage = { { addr = SRC, data = data } },
        fetch = { { addr = DST, size = #data } },
    }
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(r.out[1], data)
    lu.assertEquals(r.dirty, { 0x80160000 })
    lu.assertEquals(ffi.string(ram8(DST), #data), data)
end

-- Several fetch ranges come back in the order they were given, each with its own size.
function TestCallGuest:test_fetch_returns_every_range_in_order()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, COPIER)
    local data = payload(256)
    ffi.fill(ram8(DST), 256, 0)
    local r = PCSX.callGuest {
        pc = CODE,
        args = { SRC, DST, #data },
        stage = { { addr = SRC, data = data } },
        fetch = { { addr = DST + 128, size = 16 }, { addr = DST, size = 4 }, { addr = SRC, size = 0 } },
    }
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(#r.out, 3)
    lu.assertEquals(r.out[1], data:sub(129, 144))
    lu.assertEquals(r.out[2], data:sub(1, 4))
    lu.assertEquals(r.out[3], '')
end

function TestCallGuest:test_ram_isolation_rolls_back_writes_and_staging()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, COPIER)
    local data = payload(256)
    local srcBefore = string.rep('S', 256)
    local dstBefore = string.rep('D', 256)
    ffi.copy(ram8(SRC), srcBefore, 256)
    ffi.copy(ram8(DST), dstBefore, 256)
    local r = PCSX.callGuest {
        pc = CODE,
        args = { SRC, DST, #data },
        isolate = 'ram',
        stage = { { addr = SRC, data = data } },
        fetch = { { addr = DST, size = #data } },
    }
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(r.out[1], data)
    -- Only the page the callee wrote, not the one we staged into.
    lu.assertEquals(r.dirty, { 0x80160000 })
    lu.assertEquals(r.nonRamAccesses, 0)
    lu.assertEquals(ffi.string(ram8(DST), 256), dstBefore)
    lu.assertEquals(ffi.string(ram8(SRC), 256), srcBefore)
end

function TestCallGuest:test_full_isolation_rolls_back_writes_and_staging()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, COPIER)
    local data = payload(64)
    local srcBefore = string.rep('G', 64)
    local dstBefore = string.rep('F', 64)
    ffi.copy(ram8(SRC), srcBefore, 64)
    ffi.copy(ram8(DST), dstBefore, 64)
    local r = PCSX.callGuest {
        pc = CODE,
        args = { SRC, DST, #data },
        isolate = 'full',
        stage = { { addr = SRC, data = data } },
        fetch = { { addr = DST, size = #data } },
    }
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(r.out[1], data)
    lu.assertEquals(ffi.string(ram8(DST), 64), dstBefore)
    lu.assertEquals(ffi.string(ram8(SRC), 64), srcBefore)
end

-- The fifth argument goes on the stack; isolation has to take it back off.
function TestCallGuest:test_isolation_rolls_back_stack_arguments()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, [[
        lw    $v0, 16($sp)
        nop
        jr    $ra
        nop
    ]])
    -- A 24-byte frame under sp = 0x801ffe00 puts the fifth argument at 0x801ffdf8.
    local slot = ram32(0x801ffdf8)
    for _, mode in ipairs({ 'ram', 'full' }) do
        slot[0] = 0x12345678
        local r = PCSX.callGuest { pc = CODE, sp = 0x801ffe00, args = { 1, 2, 3, 4, 0xcafe }, isolate = mode }
        lu.assertEquals(r.v0, 0xcafe, mode)
        lu.assertEquals(slot[0], 0x12345678, mode)
    end
end

-- A bad fetch range is caught before the guest runs, not after, when nothing would roll it back.
function TestCallGuest:test_bad_fetch_leaves_the_machine_alone()
    if not interpreter() then lu.skip('needs the interpreter') end
    enableStores()
    assemble(CODE, COPIER)
    local srcBefore = string.rep('H', 16)
    local dstBefore = string.rep('I', 16)
    ffi.copy(ram8(SRC), srcBefore, 16)
    ffi.copy(ram8(DST), dstBefore, 16)
    local ok, err = pcall(PCSX.callGuest, {
        pc = CODE,
        args = { SRC, DST, 16 },
        isolate = 'ram',
        stage = { { addr = SRC, data = payload(16) } },
        fetch = { { addr = 0x801ffff0, size = 0x100 } },
    })
    lu.assertFalse(ok)
    lu.assertStrContains(tostring(err), 'runs off the end of RAM')
    lu.assertEquals(ffi.string(ram8(SRC), 16), srcBefore)
    lu.assertEquals(ffi.string(ram8(DST), 16), dstBefore)
end

function TestCallGuest:test_hardware_access_is_counted()
    if not interpreter() then lu.skip('needs the interpreter') end
    assemble(CODE, [[
        lui   $at, 0x1f80
        lw    $v0, 0x1070($at)
        nop
        jr    $ra
        nop
    ]])
    local r = PCSX.callGuest { pc = CODE, isolate = 'ram' }
    lu.assertEquals(r.status, 'returned')
    lu.assertTrue(r.nonRamAccesses > 0)
    -- And the scratchpad, which a RAM snapshot covers, doesn't count.
    assemble(CODE, [[
        lui   $at, 0x1f80
        lw    $v0, 0x10($at)
        nop
        jr    $ra
        nop
    ]])
    r = PCSX.callGuest { pc = CODE, isolate = 'ram' }
    lu.assertEquals(r.nonRamAccesses, 0)
end

-- There is nothing to bring back before the first capture, and an empty slot would zero the machine.
function TestCallGuest:test_restore_state_needs_a_capture()
    local ok, err = pcall(PCSX.restoreState)
    lu.assertFalse(ok)
    lu.assertStrContains(tostring(err), 'call captureState() first')
end

-- A fully isolated guest call snapshots too, but not into the slot captureState() filled.
function TestCallGuest:test_restore_state_survives_a_guest_call()
    local word = ram32(0x801f0014)
    word[0] = 0x33333333
    PCSX.captureState()
    word[0] = 0x44444444
    if interpreter() then
        assemble(CODE, RETURN)
        lu.assertEquals(PCSX.callGuest({ pc = CODE, isolate = 'full' }).status, 'returned')
    end
    PCSX.restoreState()
    lu.assertEquals(word[0], 0x33333333)
end

-- restoreState() from a vsync listener runs in the middle of Counters::update(). Like a save
-- state load, it has to wait for the main loop rather than swap the state under that frame.
function TestCallGuest:test_restore_state_waits_for_the_main_loop()
    local loop = CODE + 0x200
    -- j takes the address within the 256MB segment.
    assemble(loop, string.format([[
        j     0x%08x
        nop
    ]], loop & 0x0fffffff))
    PCSX.invalidateCache()
    PCSX.getRegisters().pc = loop
    local word = ram32(0x801f0010)
    word[0] = 0x11111111
    PCSX.captureState()
    word[0] = 0x22222222

    local co = coroutine.running()
    local r = { inListener = false }
    local loaded = PCSX.Events.createEventListener('ExecutionFlow::SaveStateLoaded', function()
        r.loadedInListener = r.inListener
        r.loaded = true
    end)
    local vsync
    vsync = PCSX.Events.createEventListener('GPU::Vsync', function()
        if not r.asked then
            r.asked = true
            r.inListener = true
            PCSX.restoreState()
            r.inListener = false
            r.wordAfterCall = word[0]
            r.captureError = select(2, pcall(PCSX.captureState))
        elseif r.loaded then
            vsync:remove()
            loaded:remove()
            PCSX.pauseEmulator()
            -- The first event loop tick after a vsync pause still runs on the emulation stack.
            local timer, ticks = luv.new_timer(), 0
            timer:start(0, 1, function()
                ticks = ticks + 1
                if ticks < 2 then return end
                timer:stop()
                timer:close()
                coroutine.resume(co)
            end)
        end
    end)
    PCSX.resumeEmulator()
    coroutine.yield()

    lu.assertEquals(r.wordAfterCall, 0x22222222)
    lu.assertStrContains(tostring(r.captureError), 'still waiting for the main loop')
    lu.assertFalse(r.loadedInListener, 'state replaced under the vsync listener')
    lu.assertEquals(word[0], 0x11111111)
end
