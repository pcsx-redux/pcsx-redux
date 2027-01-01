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
local bit = require 'bit'
local ffi = require 'ffi'
local pb = require 'pb'
local protoc = require 'protoc'

assert(protoc.new():load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

local bytes = PCSX.getMemPtr()

-- The pads in a multitap's slots B to D, with settings of their own and no host application: slot A a digital pad,
-- B a digital one with cross pressed, C empty, D an analog one with start pressed.

local BASE = 0x80110000

-- Sends the given bytes to port 1 through SIO0 and stores the replies at BASE. A -1 in the list drops and raises
-- the select line, which starts a new transfer. With goOn, they belong to the transfer that is under way.
local function guestCode(send, goOn)
    local lines = {}
    local function asm(fmt, ...) lines[#lines + 1] = string.format(fmt, ...) end
    asm('lui $t0, 0x1f80')
    asm('lui $t3, 0x%x', bit.rshift(BASE, 16))
    if not goOn then
        asm('ori $t1, $zero, 0x40')
        asm('sh $t1, 0x104a($t0)')
    end
    local n = 0
    for _, b in ipairs(send) do
        if b < 0 then
            asm('sh $zero, 0x104a($t0)')
            asm('ori $t1, $zero, 0x1003')
            asm('sh $t1, 0x104a($t0)')
        else
            asm('ori $t1, $zero, 0x%x', b)
            asm('sb $t1, 0x1040($t0)')
            asm('lhu $t2, 0x1044($t0)')
            asm('nop # load delay')
            asm('andi $t2, $t2, 2')
            asm('beq $t2, $zero, -4 # until the reply is in')
            asm('nop')
            asm('lbu $t2, 0x1040($t0)')
            asm('nop')
            asm('sb $t2, %d($t3)', n)
            n = n + 1
        end
    end
    asm('b -1')
    asm('nop')
    return table.concat(lines, '\n'), n
end

local count
local function plant(send, goOn)
    local code
    code, count = guestCode(send, goOn)
    PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), 0x80100000, 0x80000000)
    PCSX.invalidateCache()
    PCSX.pauseEmulator()
    local timer = luv.new_timer()
    timer:start(1, 0, function()
        timer:close()
        PCSX.getRegisters().pc = 0x80100000
        PCSX.resumeEmulator()
    end)
end

local function check(what, expected)
    local out = {}
    for i = 1, count do out[i] = string.format('%02x', bytes[BASE - 0x80000000 + i - 1]) end
    local got = table.concat(out, ' ')
    if got ~= expected then
        print(string.format('%s: [%s] expected [%s]', what, got, expected))
        PCSX.quit(1)
        return false
    end
    return true
end

local BUTTON = PCSX.CONSTS.PAD.BUTTON
local pads, slots = PCSX.settings.pads, PCSX.SIO0.slots[1].pads

-- The settings hold the two port pads first, then slots B to D of port 1.
local function setup(tap)
    pads[1].Multitap = tap
    pads[1].DeviceType, pads[1].Connected = 'Digital', true
    pads[3].DeviceType, pads[3].Connected = 'Digital', true
    pads[4].Connected = false
    pads[5].DeviceType, pads[5].Connected = 'Analog', true
    for i = 1, 4 do slots[i].map() end
    slots[4].setAnalogMode(true)
    slots[2].setOverride(BUTTON.CROSS)
    slots[4].setOverride(BUTTON.START)
end

local function read(address) return { -1, address, 0x42, 0x00, 0x00, 0x00 } end

-- A long read is asked for by the third byte of a read of slot A, and is the one after it.
local longRead = { -1, 0x01, 0x42, 0x01, 0x00, 0x00, -1, 0x01, 0x42, 0x00 }
for _ = 1, 4 do
    longRead[#longRead + 1] = 0x42
    for _ = 1, 7 do longRead[#longRead + 1] = 0x00 end
end

-- The same one, cut in the middle of slot D's block.
local cut, rest, state = {}, {}, nil
for i, b in ipairs(longRead) do table.insert(i <= #longRead - 5 and cut or rest, b) end
-- And cut before slot B's block, whose reply the pad has not made yet: it does so from what it sampled when the
-- read started.
local cutEarly, restEarly = {}, {}
for i, b in ipairs(longRead) do table.insert(i <= #longRead - 24 and cutEarly or restEarly, b) end

-- The state, with other input sampled by the pads in slots B and D: square, and the sticks off center.
local function withOtherSamples(slice)
    local decoded = pb.decode('SaveState', tostring(slice))
    local tapPads = decoded.sio.tap_pads
    if tapPads[1].sample ~= '\255\255\128\128\128\128\0\0' or #tapPads[3].sample ~= 8 then
        print('unexpected samples in the state')
        PCSX.quit(4)
    end
    tapPads[1].sample = '\255\127\128\128\128\128\0\0'
    tapPads[3].sample = '\255\255\1\2\3\4\1\0'
    local s = pb.encode('SaveState', decoded)
    local ret = Support.File.createEmptySlice()
    ret:resize(#s)
    ffi.copy(ret.mutable, s, #s)
    return ret
end

local steps = {
    function() setup(true) plant(read(1)) end,
    function() return check('slot A', 'ff 41 5a ff ff') and plant(read(2)) end,
    function() return check('slot B', 'ff 41 5a ff bf') and plant(read(3)) end,
    function() return check('slot C', 'ff ff ff ff ff') and plant(read(4)) end,
    function() return check('slot D', 'ff 73 5a f7 ff') and plant(longRead) end,
    function()
        return check('long read', 'ff 41 5a ff ff ff 80 5a 41 5a ff ff ff ff ff ff 41 5a ff bf ff ff ff ff ' ..
                         'ff ff ff ff ff ff ff ff 73 5a f7 ff 80 80 80 80') and
                   (slots[2].getButton(BUTTON.CROSS) and not slots[1].getButton(BUTTON.CROSS) or PCSX.quit(2)) and
                   plant(cut)
    end,
    function()
        state = PCSX.createSaveState()
        plant(rest, true)
    end,
    function() return check('rest of the long read', 'ff 80 80 80 80') and plant(read(1)) end,
    function() plant(rest, true) end,
    function()
        -- What was cut short is gone, so the check after the load says something.
        local out = {}
        for i = 1, count do out[i] = string.format('%02x', bytes[BASE - 0x80000000 + i - 1]) end
        if table.concat(out, ' ') == 'ff 80 80 80 80' then PCSX.quit(3) end
        PCSX.loadSaveState(state)
    end,
    function() plant(rest, true) end,
    function()
        return check('rest of the long read after a load', 'ff 80 80 80 80') and plant(cutEarly)
    end,
    function()
        state = withOtherSamples(PCSX.createSaveState())
        plant(restEarly, true)
    end,
    function()
        return check('slots B to D of the long read', '41 5a ff bf ff ff ff ff ff ff ff ff ff ff ff ff ' ..
                         '73 5a f7 ff 80 80 80 80') and PCSX.loadSaveState(state)
    end,
    function() plant(restEarly, true) end,
    function()
        return check('slots B to D of the long read after a load', '41 5a ff 3f ff ff ff ff ff ff ff ff ff ff ff ff ' ..
                         '73 5a f7 ff 01 02 03 04') and plant(read(1))
    end,
    function()
        -- A mouse, with no GUI to take the host's from.
        pads[4].DeviceType, pads[4].Connected = 'Mouse', true
        slots[3].map()
        plant(read(3))
    end,
    function() return check('mouse in slot C', 'ff 12 5a ff fc') and (setup(false) or plant(read(2))) end,
    function() return check('slot B without a tap', 'ff ff ff ff ff') and PCSX.quit(0) end,
}

local frames, step = 0, 0
MultitapSlotsListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames < 30 or frames % 2 == 1 then return end
    step = step + 1
    if steps[step] then steps[step]() end
end)
