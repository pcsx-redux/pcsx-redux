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
local plant, replies = sio.plant, sio.replies

-- The state's own schema, so the state can be read and edited as a table.
local pb = require 'pb'
local protoc = require 'protoc'
local schema = protoc.new()
assert(schema:load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

-- The same state as a build from before the pad messages existed would have written it.
local function stripPads(s)
    local state = pb.decode('SaveState', s)
    state.sio.pad1 = nil
    state.sio.pad2 = nil
    return pb.encode('SaveState', state)
end

-- PadTransfer fields 2 to 11 (sstate.h), by field number.
local PAD_FIELDS = {
    [2] = 'cmd',
    [3] = 'config_mode',
    [4] = 'analog_mode',
    [5] = 'buffer_len',
    [6] = 'current_byte',
    [7] = 'buffer',
    [8] = 'motor_mapping',
    [9] = 'config_commands_used',
    [10] = 'old_method_latch',
    [11] = 'analog_button_used',
}

local function padField(s, num)
    local sio = pb.decode('SaveState', s).sio
    local pad = sio and sio.pad1
    local v = pad and pad[PAD_FIELDS[num]]
    if v == nil or v == false then return 0 end
    return v
end

local function toSlice(s)
    local slice = Support.File.createEmptySlice()
    slice:resize(#s)
    ffi.copy(slice.mutable, s, #s)
    return slice
end

local first = { -1, 0x01, 0x45, 0x00 }
local rest = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }
local leaveConfig = { -1, 0x01, 0x43, 0x00, 0x00, 0x00 }
local enterConfig = { -1, 0x01, 0x43, 0x00, 0x01, 0x00 }
local function join(a, b)
    local out = {}
    for _, v in ipairs(a) do out[#out + 1] = v end
    for _, v in ipairs(b) do out[#out + 1] = v end
    return out
end

local frames = 0
local mid, control, afterRest, disturbed
PadSaveStateListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 30 then
        PCSX.settings.pads[1].DeviceType = 'Analog'
        PCSX.settings.pads[1].Connected = true
        PCSX.SIO0.slots[1].pads[1].map()
        plant(join(enterConfig, first), 0x80110000, true)
    elseif frames == 32 then
        mid = tostring(PCSX.createSaveState())
        plant(rest, 0x80110100, false)
    elseif frames == 34 then
        control = replies(0x80110100, #rest)
        if control:find('^ff ff ff') or control == '00 00 00 00 00 00' then
            print('control transfer did not answer like a pad in config mode: ' .. control)
            PCSX.quit(1)
            return
        end
        plant(leaveConfig, 0x80110200, false)
    elseif frames == 36 then
        PCSX.loadSaveState(toSlice(mid))
    elseif frames == 38 then
        plant(rest, 0x80110300, false)
    elseif frames == 40 then
        local got = replies(0x80110300, #rest)
        if got ~= control then
            print('pad did not resume the transfer after load: [' .. got .. '] expected [' .. control .. ']')
            PCSX.quit(2)
            return
        end
        plant(leaveConfig, 0x80110400, false)
    elseif frames == 42 then
        disturbed = tostring(PCSX.createSaveState())
        PCSX.loadSaveState(toSlice(stripPads(mid)))
    elseif frames == 44 then
        local after = tostring(PCSX.createSaveState())
        if padField(disturbed, 5) == 0 then
            print('no pad1 message found in the saved state')
            PCSX.quit(4)
            return
        end
        for _, num in ipairs({ 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 }) do
            if padField(after, num) ~= padField(disturbed, num) then
                print('a state without pad messages changed the pad: field ' .. num)
                PCSX.quit(3)
                return
            end
        end
        PCSX.quit(0)
    end
end)
