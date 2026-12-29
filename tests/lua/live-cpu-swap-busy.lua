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

-- Asks for a CPU switch at two awkward points:
--  - from an execSlots handler called by a store that PCSX.runSlice() is executing. The switch has
--    to wait until that is over;
--  - paused on an mfc2 right after an mtc2, whose write has not landed. That mfc2 must still read
--    the old value, and a later one the new value.

local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local regs = PCSX.getRegisters()

local function fail(exitCode, msg)
    print(msg)
    PCSX.quit(exitCode)
end

local function check(f)
    return function()
        local ok, err = xpcall(f, debug.traceback)
        if not ok then fail(10, err) end
    end
end

-- The first tick can come from the update() that vsync runs inside Execute(), where any switch is
-- queued. The second one can't.
local function later(f)
    PCSX.pauseEmulator()
    local t, ticks = luv.new_timer(), 0
    t:start(1, 1, function()
        ticks = ticks + 1
        if ticks < 2 then return end
        t:close()
        check(f)()
    end)
end

local function whenSwitched(want, k, tries)
    tries = tries or 0
    if PCSX.CPU.isDynarec() == want then return k() end
    if tries == 200 then return fail(5, 'the core did not change') end
    local t = luv.new_timer()
    t:start(1, 0, function()
        t:close()
        check(function() whenSwitched(want, k, tries + 1) end)()
    end)
end

local function assemble(code)
    PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), 0x80100000, 0x80000000)
    PCSX.invalidateCache()
    regs.pc = 0x80100000
end

local function ask(dynarec)
    PCSX.settings.emulator.Dynarec = dynarec
    return PCSX.applyBackendSettings()
end

local breakpoint

local function gteWrite()
    ram[0x100200 / 4], ram[0x100204 / 4] = 0, 0
    assemble([[
        lui   $s0, 0x8010
        lui   $t0, 0x4000
        mtc0  $t0, $sr
        addiu $t2, $zero, 0x11
        nop
        nop
        mtc2  $t2, $ir0
        nop
        nop
        nop
        nop
        addiu $t2, $zero, 0x22
        mtc2  $t2, $ir0
        mfc2  $t1, $ir0     # at 0x80100034
        nop
        nop
        mfc2  $t3, $ir0
        nop
        sw    $t1, 0x200($s0)
        sw    $t3, 0x204($s0)
        j     0x100050
        nop
    ]])
    PCSX.settings.emulator.Debug.Debug = true
    breakpoint = PCSX.addBreakpoint(0x80100034, 'Exec', 4, 'live swap', function()
        later(function()
            breakpoint:remove()
            PCSX.settings.emulator.Debug.Debug = false
            if regs.pc ~= 0x80100034 then return fail(6, string.format('paused at %08x', regs.pc)) end
            if not ask(true) then return fail(7, 'second switch refused') end
            if not PCSX.CPU.isDynarec() then return fail(8, 'the second switch was not immediate') end
            PCSX.resumeEmulator()
            local t = luv.new_timer()
            t:start(200, 0, function()
                t:close()
                local first, second = tonumber(ram[0x100200 / 4]), tonumber(ram[0x100204 / 4])
                if first ~= 0x11 or second ~= 0x22 then
                    return fail(9, string.format('the mfc2 read %02x and %02x', first, second))
                end
                PCSX.quit(0)
            end)
        end)
        return true
    end)
    PCSX.resumeEmulator()
end

local function slice()
    assemble([[
        lui   $t0, 0x1f80
        addiu $t1, $zero, 1
        sb    $t1, 0x2081($t0)
        nop
        j     0x100010
        nop
    ]])
    local calls, inside = 0, nil
    PCSX.execSlots[1] = function()
        calls = calls + 1
        ask(true)
        inside = PCSX.CPU.isDynarec()
    end
    PCSX.runSlice { cycles = 200 }
    PCSX.execSlots[1] = nil
    if calls ~= 1 then return fail(2, 'the handler ran ' .. calls .. ' times') end
    if inside then return fail(3, 'switched under runSlice') end
    whenSwitched(true, function()
        if not ask(false) then return fail(4, 'could not switch back') end
        whenSwitched(false, gteWrite)
    end)
end

local frames = 0
LiveCPUSwapBusyListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 30 then later(slice) end
end)
