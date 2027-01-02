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
-- Sends bytes to port 1 from a small guest program: local sio = dofile('tests/lua/sio-send.lua')
local bytes = ffi.cast('uint8_t*', PCSX.getMemPtr())

-- Sends the given bytes to the selected port through SIO0 and stores the replies at base.
-- A -1 in the list drops and raises the select line, which starts a new transfer; reset
-- also empties the receive FIFO first. gp1, if given, is a list of words for GP1, sent before all this.
local function guestCode(send, base, reset, gp1)
    local lines = {}
    local function asm(fmt, ...) lines[#lines + 1] = string.format(fmt, ...) end
    asm('lui $t0, 0x1f80')
    asm('lui $t3, 0x%x', bit.rshift(base, 16))
    asm('ori $t3, $t3, 0x%x', bit.band(base, 0xffff))
    for _, word in ipairs(gp1 or {}) do
        asm('lui $t1, 0x%x', bit.rshift(word, 16))
        asm('ori $t1, $t1, 0x%x', bit.band(word, 0xffff))
        asm('sw $t1, 0x1814($t0)')
    end
    if reset then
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
            asm('nop # load delay')
            asm('sb $t2, %d($t3)', n)
            n = n + 1
        end
    end
    asm('b -1')
    asm('nop')
    return table.concat(lines, '\n')
end

local function plant(send, base, reset, gp1)
    PCSX.Assembler.New():parse(guestCode(send, base, reset, gp1)):compileToMemory(PCSX.getMemPtr(), 0x80100000, 0x80000000)
    PCSX.invalidateCache()
    PCSX.pauseEmulator()
    local timer = luv.new_timer()
    timer:start(1, 0, function()
        timer:close()
        PCSX.getRegisters().pc = 0x80100000
        PCSX.resumeEmulator()
    end)
end

local function replies(base, n)
    local out = {}
    for i = 1, n do out[i] = string.format('%02x', bytes[base - 0x80000000 + i - 1]) end
    return table.concat(out, ' ')
end

return { plant = plant, replies = replies }
