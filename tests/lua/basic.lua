--   Copyright (C) 2024 PCSX-Redux authors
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

TestBasic = {}

function TestBasic:test_basic() lu.assertEquals(1, 1) end

function TestBasic:test_breakpoint_invoker_error_stays_in_lua()
    local bp = PCSX.addBreakpoint(0x80010000, 'Exec', 4, 'test', function() error 'invoker failure' end)
    -- Call the FFI callback the debugger would call; the error must come back as a false return.
    local ok, keep = pcall(bp._invokercb, 0x80010000, 4, 'test')
    bp:remove()
    lu.assertTrue(ok, tostring(keep))
    lu.assertFalse(keep)
end

function TestBasic:test_breakpoint_invoker_unprintable_error()
    local bad = setmetatable({}, { __tostring = function() error 'no string for you' end })
    local bp = PCSX.addBreakpoint(0x80010000, 'Exec', 4, 'test', function() error(bad) end)
    local ok, keep = pcall(bp._invokercb, 0x80010000, 4, 'test')
    bp:remove()
    lu.assertTrue(ok, 'error escaped the callback')
    lu.assertFalse(keep)
end

function TestBasic:test_coroutine()
    local testCoroutine = coroutine.running()
    PCSX.nextTick(function() coroutine.resume(testCoroutine, 42) end)
    local r = coroutine.yield()
    lu.assertEquals(r, 42)
end

function TestBasic:test_event_listener_keeps_stack()
    -- Measures the room left on the listener's coroutine stack by recursing until it overflows.
    local depth = 0
    local function recurse(d)
        depth = d
        return recurse(d + 1) + 1
    end
    local function room()
        depth = 0
        pcall(recurse, 1)
        return depth
    end
    local calls, first, last = 0
    local listener = PCSX.Events.createEventListener('GUI::JumpToPC', function()
        calls = calls + 1
        if calls == 1 then first = room() end
        if calls == 3000 then last = room() end
    end)
    for i = 1, 3000 do PCSX.GUI.jumpToPC(0) end
    listener:remove()
    lu.assertEquals(calls, 3000)
    lu.assertTrue(first - last < 50, 'listener stack shrank from ' .. first .. ' to ' .. last)
end

function TestBasic:test_unknown_event_name()
    local ok, err = pcall(PCSX.Events.createEventListener, 'GPU::VSync', function() end)
    lu.assertFalse(ok)
    lu.assertStrContains(err, '\'GPU::VSync\'')
end

function TestBasic:test_webserver_handlers_table_exists()
    -- The web server looks handlers up in PCSX.WebServer.Handlers, so a script can add one directly.
    lu.assertEquals(type(PCSX.WebServer), 'table')
    lu.assertEquals(type(PCSX.WebServer.Handlers), 'table')
end

local CODE = 0x80100000

-- Runs a guest loop until its third pass. Breakpoints on CODE + 4 are reached once per pass.
local function runLoop()
    PCSX.Assembler.New():parse(string.format([[
        nop
        nop
        nop
        j     0x%x
        nop
    ]], bit.band(CODE, 0x0fffffff))):compileToMemory(PCSX.getMemPtr(), CODE, 0x80000000)
    PCSX.invalidateCache()
    local co = coroutine.running()
    local savedDebug = PCSX.settings.emulator.Debug.Debug
    local regs = PCSX.getRegisters()
    local savedPC = regs.pc
    PCSX.settings.emulator.Debug.Debug = true
    regs.pc = CODE
    local passes = 0
    local stop = PCSX.addBreakpoint(CODE + 8, 'Exec', 4, 'end of pass', function()
        passes = passes + 1
        if passes ~= 3 then return true end
        PCSX.pauseEmulator()
        -- The first event loop tick after a pause still runs on the emulation stack.
        local timer, ticks = luv.new_timer(), 0
        timer:start(0, 1, function()
            ticks = ticks + 1
            if ticks < 2 then return end
            timer:stop()
            timer:close()
            coroutine.resume(co)
        end)
        return true
    end)
    PCSX.resumeEmulator()
    coroutine.yield()
    stop:remove()
    regs.pc = savedPC
    PCSX.settings.emulator.Debug.Debug = savedDebug
    lu.assertEquals(passes, 3)
end

function TestBasic:test_breakpoint_removes_itself()
    if PCSX.settings.emulator.Dynarec then lu.skip('breakpoints need the interpreter') end
    for _, keep in ipairs({ false, true }) do
        local hits, bp = 0
        bp = PCSX.addBreakpoint(CODE + 4, 'Exec', 4, 'once', function()
            hits = hits + 1
            bp:remove()
            return keep
        end)
        runLoop()
        lu.assertEquals(hits, 1)
        lu.assertFalse(bp:isEnabled())
    end
end

function TestBasic:test_breakpoint_removes_another_on_the_same_address()
    if PCSX.settings.emulator.Dynarec then lu.skip('breakpoints need the interpreter') end
    local hits, bps = { 0, 0 }, {}
    for i = 1, 2 do
        bps[i] = PCSX.addBreakpoint(CODE + 4, 'Exec', 4, 'pair', function()
            hits[i] = hits[i] + 1
            bps[3 - i]:remove()
        end)
    end
    runLoop()
    for i = 1, 2 do bps[i]:remove() end
    -- Whichever runs first removes the other before it had its turn.
    lu.assertEquals(math.min(hits[1], hits[2]), 0)
    lu.assertEquals(math.max(hits[1], hits[2]), 3)
end

function TestBasic:test_breakpoint_methods_after_remove()
    local bp = PCSX.addBreakpoint(0x80010000, 'Exec', 4, 'test')
    lu.assertTrue(bp:isEnabled())
    bp:remove()
    lu.assertFalse(bp:isEnabled())
    bp:enable()
    lu.assertFalse(bp:isEnabled())
    bp:disable()
    bp:remove()
end
