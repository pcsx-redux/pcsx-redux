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

-- COP0 breakpoints are checked by both cpu cores, debugger on or off, so this suite runs
-- under -interpreter and -dynarec alike.
TestCop0Breakpoints = {}

local CODE = 0x80100000
local TARGET = CODE + 0x80
-- The kernel filter covers the BIOS ROM and the first 64kB of RAM.
local KERNEL_RAM = 0x8000f000
local ROM = 0xbfc7ff00

local function asm(addr, fmt, ...)
    local base, ptr = 0x80000000, PCSX.getMemPtr()
    if addr >= 0xbfc00000 then base, ptr = 0xbfc00000, PCSX.getRomPtr() end
    PCSX.Assembler.New():parse(string.format(fmt, ...)):compileToMemory(ptr, addr, base)
end

local function seg(addr) return bit.band(addr, 0x0fffffff) end

-- Saves and restores the bytes a snippet overwrites outside of the test area.
local function saveBytes(addr, len)
    local ptr = addr >= 0xbfc00000 and PCSX.getRomPtr() + (addr - 0xbfc00000) or PCSX.getMemPtr() + (addr - 0x80000000)
    local saved = ffi.new('uint8_t[?]', len)
    ffi.copy(saved, ptr, len)
    return function() ffi.copy(ptr, saved, len) end
end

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

-- Runs until a breakpoint pauses, or until the next vsync when none does.
local function runUntilPaused(co)
    local vsync
    vsync = PCSX.Events.createEventListener('GPU::Vsync', function()
        vsync:remove()
        vsync = nil
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end)
    PCSX.resumeEmulator()
    coroutine.yield()
    if vsync then vsync:remove() end
end

-- A breakpoint that records its hits and pauses.
local function recordingBreakpoint(reg, bptype, co, hits)
    return PCSX.addBreakpoint(reg, bptype, 1, 'test', function(address, width, cause)
        hits[#hits + 1] = { address = address, width = width, cause = cause, pc = PCSX.getRegisters().pc }
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end)
end

local savedDebug

function TestCop0Breakpoints:setUp()
    savedDebug = PCSX.settings.emulator.Debug.Debug
    local regs = PCSX.getRegisters()
    regs.CP0.r[3] = 0
    regs.CP0.r[7] = 0
end

function TestCop0Breakpoints:tearDown()
    PCSX.settings.emulator.Debug.Debug = savedDebug
end

local function writeSnippet(addr)
    asm(addr, [[
        lui   $t0, 0x8012
        ori   $t0, $t0, 0x3456
        mtc0  $t0, $bpc
        addiu $t1, $zero, 1
        j     0x%x
        nop
    ]], seg(addr + 16))
end

-- The breakpoint runs before the mtc0, which then completes, and the cpu stops right after it, with
-- the debugger off (block execution) and on (per instruction execution).
function TestCop0Breakpoints:test_write_fires_and_stops_after_the_move()
    for _, debug in ipairs({ false, true }) do
        PCSX.settings.emulator.Debug.Debug = debug
        writeSnippet(CODE)
        PCSX.invalidateCache()
        local regs = PCSX.getRegisters()
        regs.GPR.n.t1 = 0
        regs.CP0.r[3] = 0
        regs.pc = CODE

        local co = coroutine.running()
        local hits = {}
        local bp = recordingBreakpoint(3, 'Cop0Write', co, hits)
        runUntilPaused(co)
        bp:remove()

        lu.assertEquals(#hits, 1, 'debug=' .. tostring(debug))
        lu.assertEquals(hits[1].address, 3)
        lu.assertEquals(hits[1].width, 1)
        lu.assertEquals(hits[1].cause, string.format('mtc0 BPC (r3) = 80123456 at %08x', CODE + 8))
        lu.assertEquals(regs.pc, CODE + 12)
        lu.assertEquals(regs.CP0.r[3], 0x80123456)
        lu.assertEquals(regs.GPR.n.t1, 0)
    end
end

function TestCop0Breakpoints:test_read_fires()
    asm(CODE, [[
        nop
        mfc0  $t2, $bpc
        addiu $t1, $zero, 1
        j     0x%x
        nop
    ]], seg(CODE + 12))
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.GPR.n.t1 = 0
    regs.pc = CODE

    local co = coroutine.running()
    local hits = {}
    local writes = {}
    local bp = recordingBreakpoint(3, 'Cop0Read', co, hits)
    local bpw = recordingBreakpoint(3, 'Cop0Write', co, writes)
    runUntilPaused(co)
    bp:remove()
    bpw:remove()

    lu.assertEquals(#hits, 1)
    lu.assertEquals(#writes, 0)
    lu.assertEquals(hits[1].cause, string.format('mfc0 BPC (r3) at %08x', CODE + 4))
    lu.assertEquals(regs.pc, CODE + 8)
    lu.assertEquals(regs.GPR.n.t1, 0)
end

-- In a delay slot, the move completes and the branch is taken before the cpu stops.
function TestCop0Breakpoints:test_write_in_delay_slot()
    asm(CODE, [[
        j     0x%x
        mtc0  $t0, $bpc
    ]], seg(TARGET))
    asm(TARGET, [[
        addiu $t1, $zero, 1
        j     0x%x
        nop
    ]], seg(TARGET + 4))
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.GPR.n.t0 = 0x80105678
    regs.GPR.n.t1 = 0
    regs.pc = CODE

    local co = coroutine.running()
    local hits = {}
    local bp = recordingBreakpoint(3, 'Cop0Write', co, hits)
    runUntilPaused(co)
    bp:remove()

    lu.assertEquals(#hits, 1)
    lu.assertEquals(hits[1].cause, string.format('mtc0 BPC (r3) = 80105678 at %08x', CODE + 4))
    lu.assertEquals(regs.pc, TARGET)
    lu.assertEquals(regs.CP0.r[3], 0x80105678)
    lu.assertEquals(regs.GPR.n.t1, 0)
end

-- Breakpoints on other registers, or on the other direction, stay quiet: the snippet runs into its
-- parking loop and the vsync stops it.
function TestCop0Breakpoints:test_unselected_register_does_not_fire()
    writeSnippet(CODE)
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.GPR.n.t1 = 0
    regs.pc = CODE

    local co = coroutine.running()
    local hits = {}
    local bps = {
        recordingBreakpoint(5, 'Cop0Write', co, hits),
        recordingBreakpoint(9, 'Cop0Write', co, hits),
        recordingBreakpoint(3, 'Cop0Read', co, hits),
    }
    runUntilPaused(co)
    for _, bp in ipairs(bps) do bp:remove() end

    lu.assertEquals(#hits, 0)
    lu.assertEquals(regs.CP0.r[3], 0x80123456)
    lu.assertEquals(regs.GPR.n.t1, 1)
    lu.assertTrue(regs.pc == CODE + 16 or regs.pc == CODE + 20, string.format('pc = %08x', regs.pc))
end

-- The negative control: nothing armed, the same run gets to the parking loop.
function TestCop0Breakpoints:test_no_breakpoint()
    writeSnippet(CODE)
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.GPR.n.t1 = 0
    regs.pc = CODE

    runUntilPaused(coroutine.running())

    lu.assertEquals(regs.CP0.r[3], 0x80123456)
    lu.assertEquals(regs.GPR.n.t1, 1)
    lu.assertTrue(regs.pc == CODE + 16 or regs.pc == CODE + 20, string.format('pc = %08x', regs.pc))
end

-- With the kernel filter, the move fires from user RAM, and not from kernel RAM nor from the ROM.
-- Without it, it fires from all three.
function TestCop0Breakpoints:test_kernel_filter()
    local co = coroutine.running()
    local regs = PCSX.getRegisters()
    for _, skip in ipairs({ true, false }) do
        for _, addr in ipairs({ CODE, KERNEL_RAM, ROM }) do
            local restore = saveBytes(addr, 24)
            writeSnippet(addr)
            PCSX.invalidateCache()
            regs.GPR.n.t1 = 0
            regs.CP0.r[3] = 0
            regs.pc = addr

            local hits = {}
            local bp = recordingBreakpoint(3, 'Cop0Write', co, hits)
            bp:setSkipKernel(skip)
            lu.assertEquals(bp:skipsKernel(), skip)
            runUntilPaused(co)
            bp:remove()
            restore()
            PCSX.invalidateCache()

            local where = string.format('%08x skip=%s', addr, tostring(skip))
            lu.assertEquals(regs.CP0.r[3], 0x80123456, where)
            if skip and addr ~= CODE then
                lu.assertEquals(#hits, 0, where)
                lu.assertEquals(regs.GPR.n.t1, 1, where)
            else
                lu.assertEquals(#hits, 1, where)
                lu.assertEquals(regs.pc, addr + 12, where)
                lu.assertEquals(regs.GPR.n.t1, 0, where)
            end
        end
    end
end

-- A breakpoint that returns false is deleted after its hit, and a disabled one doesn't fire.
function TestCop0Breakpoints:test_one_shot_and_disabled()
    writeSnippet(CODE)
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.GPR.n.t1 = 0
    regs.pc = CODE

    local co = coroutine.running()
    local disabledHits = {}
    local disabled = recordingBreakpoint(3, 'Cop0Write', co, disabledHits)
    disabled:disable()
    local count = 0
    local oneShot = PCSX.addBreakpoint(3, 'Cop0Write', 1, 'one shot', function()
        count = count + 1
        return false
    end)
    runUntilPaused(co)
    disabled:remove()

    lu.assertEquals(count, 1)
    lu.assertEquals(#disabledHits, 0)
    lu.assertEquals(regs.GPR.n.t1, 1)
    oneShot = nil
end

-- A breakpoint added once the move has already been compiled and run still fires, with no
-- cache invalidation from the test.
function TestCop0Breakpoints:test_breakpoint_added_after_the_code_ran()
    local co = coroutine.running()
    local regs = PCSX.getRegisters()
    -- Not the ROM address the other tests use, whose block may have been compiled with a check.
    for _, addr in ipairs({ CODE, ROM - 0x100 }) do
        local where = string.format('%08x', addr)
        local restore = saveBytes(addr, 24)
        writeSnippet(addr)
        PCSX.invalidateCache()
        regs.GPR.n.t1 = 0
        regs.pc = addr
        runUntilPaused(co)
        lu.assertEquals(regs.GPR.n.t1, 1, where)

        regs.GPR.n.t1 = 0
        regs.CP0.r[3] = 0
        regs.pc = addr
        local hits = {}
        local bp = recordingBreakpoint(3, 'Cop0Write', co, hits)
        bp:setSkipKernel(false)
        runUntilPaused(co)
        bp:remove()
        restore()

        lu.assertEquals(#hits, 1, where)
        lu.assertEquals(regs.pc, addr + 12, where)
        lu.assertEquals(regs.GPR.n.t1, 0, where)
    end
end
