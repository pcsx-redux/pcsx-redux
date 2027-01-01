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
-- A guest stuck in a loop doesn't stop the emulator: Vsyncs keep coming, and a pause is a pause. Without that, this
-- script never ends. Runs on both CPUs.
local bit = require('bit')
local bytes = PCSX.getMemPtr()
local ram = ffi.cast('uint32_t*', bytes)
local CODE = 0x80100000

local function put(address, ...)
    for i, word in ipairs({ ... }) do ram[bit.band(address, 0x1fffff) / 4 + i - 1] = word end
end
local function jump(from, to) put(from, bit.bor(0x08000000, bit.band(to, 0x0fffffff) / 4), 0) end
-- Goes to another segment. lui $k0, ori $k0, jr $k0.
local function far(from, to)
    put(from, 0x3c1a0000 + bit.band(bit.rshift(to, 16), 0xffff), 0x375a0000 + bit.band(to, 0xffff), 0x03400008, 0)
end
local function ring(blocks, last)
    for i = 0, blocks - 2 do jump(CODE + i * 0x100, CODE + (i + 1) * 0x100) end
    last(CODE + (blocks - 1) * 0x100)
end

-- An exception inside the exception handler, which then starts over.
local function handler(...)
    put(0x80000080, ...)
    put(CODE, 0x0000000c, 0)
end
local rounds = {}
local function round(name, setup, pauses) rounds[#rounds + 1] = { name = name, setup = setup, pauses = pauses } end
round('coprocessor instruction in the handler', function() handler(0x44000000) end)
round('unaligned load in the handler', function() handler(0, 0x8c1a0001, 0) end)
-- lui $k0, 0x1f80; sw $zero, 0x1200($k0). No device answers there.
round('store to nowhere in the handler', function() handler(0x3c1a1f80, 0xaf401200, 0) end)
round('syscall in the handler', function() handler(0, 0, 0x0000000c) end)
round('coprocessor instruction in a slot in the handler', function() handler(0x10000001, 0x44000000) end)
for _, blocks in ipairs { 1, 2, 3, 4, 50 } do
    round(blocks .. ' blocks in a ring', function() ring(blocks, function(at) jump(at, CODE) end) end)
    round(blocks .. ' blocks in a ring, through KUSEG',
          function() ring(blocks, function(at) far(at, 0x00100000) end) end)
end
round('a ring entered from a block outside it', function() ring(4, function(at) jump(at, CODE + 0x100) end) end)
round('20000 blocks in a ring', function() for i = 0, 19999 do jump(CODE + i * 8, CODE + (i + 1) % 20000 * 8) end end)
-- lui $k0, 0x1f80; ori $k1, $zero, 7; sb $k1, 0x2081($k0); nop; syscall. The store runs the Lua function.
round('pause in the handler', function() handler(0x3c1a1f80, 0x341b0007, 0xa35b2081, 0, 0x0000000c) end, true)

local current, start, frames, pausing, saved, failed = 0, nil, 0, false
local function fail(why)
    print(why)
    failed = true
    PCSX.quit(1)
end
local function run()
    if failed then return end
    current = current + 1
    local round = rounds[current]
    if not round then
        print(#rounds .. ' loops, all left')
        PCSX.quit(0)
        return
    end
    print(round.name)
    ffi.copy(ram, saved, 0x200)
    round.setup()
    PCSX.invalidateCache()
    start = frames
    pausing = false
    PCSX.getRegisters().pc = CODE
    PCSX.resumeEmulator()
end
local function next()
    start = nil
    PCSX.pauseEmulator()
    local timer = luv.new_timer()
    timer:start(1, 0, function()
        timer:close()
        run()
    end)
end
NoExitLoopsVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if pausing then
        fail('it went on after the pause')
    elseif current == 0 and frames == 20 then
        saved = ffi.new('uint8_t[0x200]')
        ffi.copy(saved, ram, 0x200)
        next()
    elseif start and frames == start + 10 and not rounds[current].pauses then
        next()
    elseif start and frames == start + 60 then
        fail('it did not pause')
    end
end)
PCSX.execSlots[7] = function()
    if start then
        pausing = true
        next()
    end
end
