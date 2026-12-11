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

TestFrameStep = {}

local CODE = 0x80100000

local function asm(addr, fmt, ...)
    PCSX.Assembler.New():parse(string.format(fmt, ...)):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000)
end

-- Resumes co after the main loop went through ticks iterations, so out of Execute().
local function resumeFromMainLoop(co, ticks)
    ticks = ticks or 2
    local timer = luv.new_timer()
    local count = 0
    timer:start(0, 1, function()
        count = count + 1
        if count < ticks then return end
        timer:stop()
        timer:close()
        coroutine.resume(co)
    end)
end

local vsyncs = 0
local pauses = 0
-- Called from the vsync listener, after vsyncs counted that vsync.
local onVSync
local function counters()
    local vsync = PCSX.Events.createEventListener('GPU::Vsync', function()
        vsyncs = vsyncs + 1
        if onVSync then onVSync() end
    end)
    local pause = PCSX.Events.createEventListener('ExecutionFlow::Pause', function() pauses = pauses + 1 end)
    return function()
        vsync:remove()
        pause:remove()
        onVSync = nil
    end
end

-- Runs until the next vsync and pauses there, then hands back from the main loop.
local function pauseAtNextVSync(co)
    onVSync = function()
        onVSync = nil
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end
    PCSX.resumeEmulator()
    coroutine.yield()
end

-- Frame step from the main loop: one vsync, and paused again.
function TestFrameStep:test_steps_one_vsync()
    local co = coroutine.running()
    local done = counters()
    pauseAtNextVSync(co)
    for _ = 1, 3 do
        local before = vsyncs
        local pausesBefore = pauses
        local pause
        pause = PCSX.Events.createEventListener('ExecutionFlow::Pause', function()
            pause:remove()
            resumeFromMainLoop(co)
        end)
        PCSX.frameStepEmulator()
        coroutine.yield()
        lu.assertEquals(vsyncs, before + 1)
        lu.assertEquals(pauses, pausesBefore + 1)
        -- Still paused: the main loop goes around without any vsync.
        resumeFromMainLoop(co, 20)
        coroutine.yield()
        lu.assertEquals(vsyncs, before + 1)
    end
    done()
end

-- Frame step asked for from inside a vsync listener: that vsync doesn't count.
function TestFrameStep:test_from_vsync_listener_waits_for_next_vsync()
    local co = coroutine.running()
    local done = counters()
    pauseAtNextVSync(co)
    local stepAt
    onVSync = function()
        onVSync = nil
        PCSX.pauseEmulator()
        PCSX.frameStepEmulator()
        stepAt = vsyncs
        local pause
        pause = PCSX.Events.createEventListener('ExecutionFlow::Pause', function()
            pause:remove()
            resumeFromMainLoop(co)
        end)
    end
    PCSX.resumeEmulator()
    coroutine.yield()
    lu.assertEquals(vsyncs, stepAt + 1)
    resumeFromMainLoop(co, 20)
    coroutine.yield()
    lu.assertEquals(vsyncs, stepAt + 1)
    done()
end

-- A breakpoint hit before the vsync pauses there, and the frame step is gone: resuming
-- afterwards runs on past the next vsync.
function TestFrameStep:test_breakpoint_cancels_frame_step()
    if PCSX.settings.emulator.Dynarec then lu.skip('breakpoints need the interpreter') end
    local savedDebug = PCSX.settings.emulator.Debug.Debug
    PCSX.settings.emulator.Debug.Debug = true
    local co = coroutine.running()
    local done = counters()
    pauseAtNextVSync(co)

    asm(CODE, [[
        nop
        j     0x%x
        nop
    ]], bit.band(CODE, 0x0fffffff))
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.pc = CODE
    local before = vsyncs
    local bp = PCSX.addBreakpoint(CODE + 4, 'Exec', 4, 'frame step', function()
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
        return true
    end)
    PCSX.frameStepEmulator()
    coroutine.yield()
    bp:remove()
    lu.assertEquals(vsyncs, before)
    lu.assertEquals(regs.pc, CODE + 4)

    local pausesBefore = pauses
    local seen = 0
    onVSync = function()
        seen = seen + 1
        if seen < 3 then return end
        onVSync = nil
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end
    PCSX.resumeEmulator()
    coroutine.yield()
    lu.assertEquals(seen, 3)
    lu.assertEquals(pauses, pausesBefore + 1)
    done()
    PCSX.settings.emulator.Debug.Debug = savedDebug
end

-- Does nothing while running.
function TestFrameStep:test_ignored_while_running()
    local co = coroutine.running()
    local done = counters()
    pauseAtNextVSync(co)
    local pausesBefore = pauses
    local seen = 0
    onVSync = function()
        seen = seen + 1
        if seen == 1 then PCSX.frameStepEmulator() end
        if seen < 3 then return end
        onVSync = nil
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end
    PCSX.resumeEmulator()
    coroutine.yield()
    lu.assertEquals(seen, 3)
    lu.assertEquals(pauses, pausesBefore + 1)
    done()
end
