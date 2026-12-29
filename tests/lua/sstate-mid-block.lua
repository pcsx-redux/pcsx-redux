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
-- A load whose delay slot holds a store that takes a save state from Lua still lands. Runs on both CPUs.
local ffi = require('ffi')
local CODE, DATA = 0x80100000, 0x80110000
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local data = ram + bit.band(DATA, 0x1fffff) / 4

-- Writing to 1f802081 calls PCSX.execSlots. The code does it twice, an odd number of instructions apart: the
-- recompilers hold the loaded value in one of two places in turn.
local code = string.format([[
    li    $a0, %d
    lui   $a1, 0x1f80
    li    $t0, 5
    nop
    lw    $t0, 0($a0)
    sb    $t0, 0x2081($a1)
    nop
    sw    $t0, 4($a0)
    li    $t0, 5
    nop
    nop
    lw    $t0, 0($a0)
    sb    $t0, 0x2081($a1)
    nop
    sw    $t0, 8($a0)
    b     @0x%x
    nop
]], DATA, CODE + 0x80)
local idle = string.format('nop\nb @0x%x\nnop\n', CODE + 0x80)
local function asm(address, source)
    PCSX.Assembler.New():parse(source):compileToMemory(PCSX.getMemPtr(), address, 0x80000000)
end

local saves, vsyncs = 0, 0
PCSX.execSlots[5] = function()
    saves = saves + 1
    PCSX.createSaveState()
end
SSTATE_MID_BLOCK = PCSX.Events.createEventListener('GPU::Vsync', function()
    vsyncs = vsyncs + 1
    if vsyncs == 20 then
        asm(CODE, code)
        asm(CODE + 0x80, idle)
        data[0], data[1], data[2] = 0x2222, 0, 0
        PCSX.invalidateCache()
        local regs = PCSX.getRegisters()
        regs.CP0.r[12] = 0
        regs.pc = CODE
    elseif vsyncs == 24 then
        print(string.format('%d save states between a load and its landing, loaded %x and %x', saves, data[1], data[2]))
        PCSX.quit((saves == 2 and data[1] == 0x2222 and data[2] == 0x2222) and 0 or 1)
    end
end)
