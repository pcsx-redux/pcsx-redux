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

local bytes = ffi.cast('uint8_t*', PCSX.getMemPtr())

-- Selects port 1, sends a read command, and stores the five replies at 0x80110000.
local code = [[
    lui   $t0, 0x1f80
    lui   $t3, 0x8011
    ori   $t1, $zero, 0x40
    sh    $t1, 0x104a($t0)
    sh    $zero, 0x104a($t0)
    ori   $t1, $zero, 0x1003
    sh    $t1, 0x104a($t0)
]]
for i, b in ipairs({ 0x01, 0x42, 0x00, 0x00, 0x00 }) do
    code = code .. string.format([[
    ori   $t1, $zero, 0x%x
    sb    $t1, 0x1040($t0)
    lhu   $t2, 0x1044($t0)
    nop
    andi  $t2, $t2, 2
    beq   $t2, $zero, -4 # until the reply is in
    nop
    lbu   $t2, 0x1040($t0)
    nop
    sb    $t2, %d($t3)
]], b, i - 1)
end
code = code .. [[
    b     -1
    nop
]]

local function readPad()
    ffi.fill(bytes + 0x110000, 5)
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
        local got = {}
        for i = 0, 4 do got[#got + 1] = string.format('%02x', bytes[0x110000 + i]) end
        got = table.concat(got, ' ')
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
