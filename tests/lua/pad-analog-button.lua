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
-- The Analog button of a pad: once the pad got config commands, pushing it also turns the second ID
-- byte from 5Ah to 00h, which is how software tells the player's choice from a pad that was reset.
local sio = dofile('tests/lua/sio-send.lua')
local plant, replies = sio.plant, sio.replies

local poll = { -1, 0x01, 0x42, 0x00 }
local configure = {
    -1, 0x01, 0x43, 0x00, 0x01, 0x00,
    -1, 0x01, 0x44, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00,
    -1, 0x01, 0x43, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
}

local pad = PCSX.SIO0.slots[1].pads[1]
local base = 0x80110000
-- What to do before the poll, and the ID bytes it has to return.
local steps = {
    { 'power on', false, '41 5a' },
    { 'button, no command yet', function() pad.setAnalogMode(true) end, '73 5a' },
    { 'button again', function() pad.setAnalogMode(false) end, '41 5a' },
    { 'switched by software', configure, '73 5a' },
    { 'button after commands', function() pad.setAnalogMode(false) end, '41 00' },
    { 'and back', function() pad.setAnalogMode(true) end, '73 00' },
}

local frames = 0
local step = 1
PadAnalogButtonListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 1 then
        PCSX.settings.pads[1].DeviceType = 'Analog'
        PCSX.settings.pads[1].Connected = true
        pad.map()
        pad.setAnalogMode(false)
    end
    if frames < 30 then return end
    local phase = (frames - 30) % 6
    local name, action, expected = table.unpack(steps[step])
    if phase == 0 then
        if type(action) == 'function' then action() end
        if type(action) == 'table' then plant(action, base, true) end
    elseif phase == 3 then
        plant(poll, base, true)
    elseif phase == 5 then
        local got = replies(base, 3):sub(4)
        if got ~= expected then
            print(name .. ': [' .. got .. '] expected [' .. expected .. ']')
            PCSX.quit(step)
            return
        end
        step = step + 1
        if step > #steps then PCSX.quit(0) end
    end
end)
