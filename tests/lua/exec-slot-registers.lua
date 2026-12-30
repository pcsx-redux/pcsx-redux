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
-- A function in PCSX.execSlots reads the registers the guest has at its write to 1f802081. Runs on both CPUs.
local ffi = require('ffi')
local bit = require('bit')
local CODE, DATA = 0x80100000, 0x80110000
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local data = ram + bit.band(DATA, 0x1fffff) / 4
local VALUES = { 0x11223344, 0x55667788, 0x19aabbcc, 0x5deeff01 }

local setConstants = string.format([[
    li    $v1, 0x%x
    li    $a1, 0x%x
    li    $s0, 0x%x
    li    $t9, 0x%x
]], unpack(VALUES))
local setLoaded = [[
    lw    $v1, 0($a0)
    lw    $a1, 4($a0)
    lw    $s0, 8($a0)
    lw    $t9, 12($a0)
    nop
]]
local clear = [[
    move  $v1, $zero
    move  $a1, $zero
    move  $s0, $zero
    move  $t9, $zero
]]
-- With the address of the port known when the code is compiled, as constants and as values from memory. Then
-- with an address which comes from memory, so that it is not known. The last call comes right after a load, which
-- hasn't landed then.
local code = string.format('li $a0, 0x%x\nli $t0, 5\nlui $t1, 0x1f80\nlw $t2, 16($a0)\nnop\n', DATA) .. setConstants ..
                 'sb $t0, 0x2081($t1)\n' .. clear .. setLoaded .. 'sb $t0, 0x2081($t1)\n' .. clear .. setConstants ..
                 'sb $t0, 0x2081($t2)\n' .. clear .. setLoaded .. 'sb $t0, 0x2081($t2)\n' ..
                 string.format('b @0x%x\nnop\n', CODE + 0x200)
local afterLoad = 'li $t0, 6\nlui $t1, 0x1f80\nli $v1, 0x55\nnop\nlw $v1, 0($a0)\nsb $t0, 0x2081($t1)\nnop\n' ..
                      string.format('b @0x%x\nnop\n', CODE + 0x400)
local idle = string.format('nop\nb @0x%x\nnop\n', CODE + 0x400)
local function asm(address, source)
    PCSX.Assembler.New():parse(source):compileToMemory(PCSX.getMemPtr(), address, 0x80000000)
end

local calls, wrong, vsyncs = 0, 0, 0
PCSX.execSlots[5] = function()
    calls = calls + 1
    local r = PCSX.getRegisters().GPR.n
    for i, v in ipairs({ r.v1, r.a1, r.s0, r.t9 }) do
        if v ~= VALUES[i] then
            print(string.format('call %d: register %d reads %08x, expected %08x', calls, i, v, VALUES[i]))
            wrong = wrong + 1
        end
    end
    -- So that the next call can't read what this one left behind.
    r.v1, r.a1, r.s0, r.t9 = 0, 0, 0, 0
end
local beforeLoad
PCSX.execSlots[6] = function() beforeLoad = PCSX.getRegisters().GPR.n.v1 end
EXEC_SLOT_REGISTERS = PCSX.Events.createEventListener('GPU::Vsync', function()
    vsyncs = vsyncs + 1
    if vsyncs == 20 then
        asm(CODE, code)
        asm(CODE + 0x200, afterLoad)
        asm(CODE + 0x400, idle)
        for i, v in ipairs(VALUES) do data[i - 1] = v end
        data[4] = 0x1f800000
        PCSX.invalidateCache()
        local regs = PCSX.getRegisters()
        regs.CP0.r[12] = 0
        regs.pc = CODE
    elseif vsyncs == 24 then
        print(string.format('%d calls, %d wrong registers, %x before the load lands', calls, wrong, beforeLoad or 0))
        PCSX.quit((calls == 4 and wrong == 0 and beforeLoad == 0x55) and 0 or 1)
    end
end)
