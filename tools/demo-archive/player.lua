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

-- The player of a demo archive. builder.lua puts it in the archive as its autoexec.lua, after a line that
-- sets `demo`:
--   demo.id           the name of the archive
--   demo.title        what the window is called
--   demo.items[i]     name (in the archive), title, and seconds for a PSF that says how long it is
local demo = demo

local CYCLES_PER_SECOND = 33868800

local player = { current = 1 }
-- What the next boot has to load, and when the current item has to end.
local pending, endsAt
-- Another number for each time something starts or ends.
local playback = 0
-- The same for all the players there are, for each start.
DemoPlayerStarts = DemoPlayerStarts or { count = 0 }
-- How many of the resets going on were made here, as opposed to all others.
local resets = 0

local function reset()
    resets = resets + 1
    PCSX.softResetEmulator()
    resets = resets - 1
end

local function over() pending, endsAt, player.playing, playback = nil, nil, false, playback + 1 end

local function boot(index)
    playback = playback + 1
    DemoPlayerStarts.count = DemoPlayerStarts.count + 1
    local mine, start = playback, DemoPlayerStarts.count
    reset()
    -- A listener of the reset has started or stopped something else.
    if mine ~= playback then return end
    if start ~= DemoPlayerStarts.count then return over() end
    pending, endsAt = index, nil
    PCSX.resumeEmulator()
end

function player.play(index)
    index = index or player.current
    if not demo.items[index] then error('There is no item ' .. tostring(index) .. ' in this demo archive') end
    player.current, player.playing, player.message = index, true, nil
    boot(index)
end

function player.stop()
    over()
    local mine, start = playback, DemoPlayerStarts.count
    reset()
    if mine == playback and start == DemoPlayerStarts.count then PCSX.pauseEmulator() end
end

-- Goes around at both ends. When nothing plays, it only selects.
local function step(by)
    local index = (player.current - 1 + by) % #demo.items + 1
    if player.playing then
        player.play(index)
    else
        player.current = index
    end
end
function player.next() step(1) end
function player.prev() step(-1) end

local function load(item)
    local file = Support.extra.open(item.name)
    if file:failed() then error(item.name .. ' is not in the archive') end
    local info = PCSX.Binary.load(file, PCSX.getMemoryAsFile())
    if not info or not info.pc then error(item.name .. ' is not a program') end
    PCSX.invalidateCache()
    PCSX.getRegisters().pc = info.pc
    if info.gp then PCSX.setGPR(28, info.gp) end
    if info.sp then PCSX.setGPR(29, info.sp) end
    local settings = PCSX.settings.emulator
    if info.region and settings.AutoVideo then settings.Video = 'PSX_TYPE_' .. info.region end
end

-- These have to stay referenced for as long as they are needed.
player.listeners = {
    PCSX.Events.createEventListener('ExecutionFlow::ShellReached', function()
        if not pending then return end
        local item = demo.items[pending]
        pending = nil
        local success, message = pcall(load, item)
        if not success then
            player.playing, player.message = false, tostring(message)
            PCSX.pauseEmulator()
            print(message)
            return
        end
        if item.seconds then endsAt = PCSX.getCPUCycles() + item.seconds * CYCLES_PER_SECOND end
    end),
    PCSX.Events.createEventListener('GPU::Vsync', function()
        if not endsAt or PCSX.getCPUCycles() < endsAt then return end
        endsAt = nil
        local ended = playback
        -- Not from inside of the emulated program.
        PCSX.nextTick(function()
            -- Something else has started or stopped since.
            if ended ~= playback then return end
            if player.current == #demo.items then
                player.stop()
            else
                player.next()
            end
        end)
    end),
    -- Someone else's reset, or a save state: whatever runs from there on is something else.
    PCSX.Events.createEventListener('ExecutionFlow::Reset', function()
        if resets == 0 then over() end
    end),
    PCSX.Events.createEventListener('ExecutionFlow::SaveStateLoaded', over),
}

local open = true
-- For good: another archive has taken the place of this one.
function player.close()
    open = false
    over()
end

local function draw()
    if not open then return end
    imgui.SetNextWindowSize(360, 300, imgui.constant.Cond.FirstUseEver)
    local _, stillOpen = imgui.safe.Begin(demo.title .. '###DemoArchive' .. demo.id, true, function()
        if imgui.Button('Prev') then player.prev() end
        imgui.SameLine()
        if imgui.Button('Play') then player.play() end
        imgui.SameLine()
        if imgui.Button('Stop') then player.stop() end
        imgui.SameLine()
        if imgui.Button('Next') then player.next() end
        imgui.Separator()
        for i, item in ipairs(demo.items) do
            local label = item.title
            if item.seconds then
                label = string.format('%s (%d:%02d)', label, math.floor(item.seconds / 60), math.floor(item.seconds % 60))
            end
            -- ImGui has its own use for this.
            label = label:gsub('##', '# #')
            if player.playing and i == player.current then label = '> ' .. label end
            if imgui.Selectable(label .. '###item' .. i, i == player.current) then player.play(i) end
        end
        if player.message then
            imgui.Separator()
            imgui.PushTextWrapPos(0)
            imgui.TextUnformatted(player.message)
            imgui.PopTextWrapPos()
        end
    end)
    open = stillOpen
end

local before = DrawImguiFrame
function DrawImguiFrame()
    if before then before() end
    draw()
end

-- For other scripts: DemoPlayers['the name of the archive'].next()
DemoPlayers = DemoPlayers or {}
if DemoPlayers[demo.id] then DemoPlayers[demo.id].close() end
DemoPlayers[demo.id] = player
