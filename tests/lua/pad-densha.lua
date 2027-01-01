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
local sio = dofile('tests/lua/sio-send.lua')
local bytes = ffi.cast('uint8_t*', PCSX.getMemPtr())

-- Selects port 1, sends a read command, and stores the five replies at BASE.
local BASE = 0x80110000
local function readPad()
    ffi.fill(bytes + 0x110000, 5)
    sio.plant({ -1, 0x01, 0x42, 0x00, 0x00, 0x00 }, BASE, true)
end

-- The id of a digital pad, then the two button bytes at N.
local expected = 'ff 41 5a 0f f4'

-- The choices of "Device type" in the pad configuration window.
local inputs = { 'Auto', 'Controller', 'Keyboard' }

local frames = 0
local current = 0
local failed = false
PadDenshaListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames < 30 or frames % 2 == 1 then return end
    if current > 0 then
        local got = sio.replies(BASE, 5)
        if got ~= expected then
            print(inputs[current] .. ': the pad answered [' .. got .. '], expected [' .. expected .. ']')
            failed = true
        end
    end
    current = current + 1
    if current > #inputs then
        PCSX.quit(failed and 1 or 0)
        return
    end
    local pad = PCSX.settings.pads[1]
    pad.DeviceType = 'DenshaDeGo'
    pad.PadType = inputs[current]
    pad.Connected = true
    PCSX.SIO0.slots[1].pads[1].map()
    readPad()
end)
