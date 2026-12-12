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
local lu = require 'luaunit'

TestFrameStep = {}

local CODE = 0x80100000

local function asm(addr, fmt, ...)
    PCSX.Assembler.New():parse(string.format(fmt, ...)):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000)
end

-- Every wait() bumps the generation, so a wake-up meant for an earlier wait, one that timed
-- out, is dropped instead of resuming the test at the wrong place.
local generation = 0

-- Resumes co after the main loop went through ticks iterations, so out of Execute().
local function resumeFromMainLoop(co, ticks)
    ticks = ticks or 2
    local g = generation
    local timer = luv.new_timer()
    local count = 0
    timer:start(0, 1, function()
        count = count + 1
        if count < ticks then return end
        timer:stop()
        timer:close()
        if g == generation then coroutine.resume(co) end
    end)
end

-- Yields until woken up, failing instead of hanging when nothing does.
local function wait()
    local co = coroutine.running()
    local g = generation
    local timedOut = false
    local timer = luv.new_timer()
    timer:start(10000, 0, function()
        timer:close()
        if g ~= generation then return end
        timedOut = true
        coroutine.resume(co)
    end)
    coroutine.yield()
    generation = generation + 1
    if timedOut then
        PCSX.pauseEmulator()
        lu.fail('timed out')
    end
    timer:stop()
    timer:close()
end

local vsyncs = 0
local pauses = 0
-- Called from the vsync listener, after vsyncs counted that vsync.
local onVSync
local listeners = {}

local function listen(event, cb)
    local listener = PCSX.Events.createEventListener(event, cb)
    table.insert(listeners, listener)
    return listener
end

function TestFrameStep:setUp()
    listen('GPU::Vsync', function()
        vsyncs = vsyncs + 1
        if onVSync then onVSync() end
    end)
    listen('ExecutionFlow::Pause', function() pauses = pauses + 1 end)
end

function TestFrameStep:tearDown()
    PCSX.pauseEmulator()
    onVSync = nil
    -- Here rather than in the test, which a failed wait() leaves at any point.
    if self.savedDebug ~= nil then
        PCSX.settings.emulator.Debug.Debug = self.savedDebug
        self.savedDebug = nil
    end
    for _, listener in ipairs(listeners) do listener:remove() end
    listeners = {}
end

-- The next pause wakes the test up.
local function wakeOnPause(co)
    local pause
    pause = listen('ExecutionFlow::Pause', function()
        pause:remove()
        resumeFromMainLoop(co)
    end)
end

-- Runs until the next vsync and pauses there.
local function pauseAtNextVSync(co)
    onVSync = function()
        onVSync = nil
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end
    PCSX.resumeEmulator()
    wait()
end

-- Frame step from the main loop: one vsync, and paused again.
function TestFrameStep:test_steps_one_vsync()
    local co = coroutine.running()
    pauseAtNextVSync(co)
    for _ = 1, 3 do
        local before = vsyncs
        local pausesBefore = pauses
        wakeOnPause(co)
        PCSX.frameStepEmulator()
        wait()
        lu.assertEquals(vsyncs, before + 1)
        lu.assertEquals(pauses, pausesBefore + 1)
        -- Still paused: the main loop goes around without any vsync.
        resumeFromMainLoop(co, 20)
        wait()
        lu.assertEquals(vsyncs, before + 1)
    end
end

-- Frame step asked for from inside a vsync listener: that vsync doesn't count.
function TestFrameStep:test_from_vsync_listener_waits_for_next_vsync()
    local co = coroutine.running()
    pauseAtNextVSync(co)
    local stepAt
    onVSync = function()
        onVSync = nil
        PCSX.pauseEmulator()
        PCSX.frameStepEmulator()
        stepAt = vsyncs
        wakeOnPause(co)
    end
    PCSX.resumeEmulator()
    wait()
    lu.assertEquals(vsyncs, stepAt + 1)
    resumeFromMainLoop(co, 20)
    wait()
    lu.assertEquals(vsyncs, stepAt + 1)
end

-- Same, but the listener cancels a frame step that is under way: the new one still waits
-- for the next vsync rather than ending on this one.
function TestFrameStep:test_restep_from_vsync_listener_waits_for_next_vsync()
    local co = coroutine.running()
    pauseAtNextVSync(co)
    local stepAt
    onVSync = function()
        onVSync = nil
        PCSX.pauseEmulator()
        PCSX.frameStepEmulator()
        stepAt = vsyncs
        wakeOnPause(co)
    end
    PCSX.frameStepEmulator()
    wait()
    lu.assertEquals(vsyncs, stepAt + 1)
    resumeFromMainLoop(co, 20)
    wait()
    lu.assertEquals(vsyncs, stepAt + 1)
end

-- A breakpoint hit before the vsync pauses there, and the frame step is gone: resuming
-- afterwards runs on past the next vsync.
function TestFrameStep:test_breakpoint_cancels_frame_step()
    if PCSX.settings.emulator.Dynarec then lu.skip('breakpoints need the interpreter') end
    self.savedDebug = PCSX.settings.emulator.Debug.Debug
    PCSX.settings.emulator.Debug.Debug = true
    local co = coroutine.running()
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
    local ok, err = pcall(wait)
    bp:remove()
    PCSX.settings.emulator.Debug.Debug = self.savedDebug
    if not ok then error(err, 0) end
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
    wakeOnPause(co)
    PCSX.resumeEmulator()
    wait()
    lu.assertEquals(seen, 3)
    lu.assertEquals(pauses, pausesBefore + 1)
end

-- Does nothing while running.
function TestFrameStep:test_ignored_while_running()
    local co = coroutine.running()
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
    wakeOnPause(co)
    PCSX.resumeEmulator()
    wait()
    lu.assertEquals(seen, 3)
    lu.assertEquals(pauses, pausesBefore + 1)
end
