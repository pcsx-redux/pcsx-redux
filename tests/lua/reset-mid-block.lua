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
-- A reset asked for while the guest is in the middle of a block sticks: the console boots, and the rest of the
-- program doesn't go on. Runs on both CPUs.
local ffi = require('ffi')
local bit = require('bit')
local CODE, DATA = 0x80100000, 0x80110000
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local counter = ram + bit.band(DATA, 0x1fffff) / 4

-- The store runs a Lua function, and a loop in another block counts from then on.
local function program(address, imm)
    return string.format([[
        lui   $t0, 0x%x
        li    $t1, 7
        li    $a0, 0x%x
        li    $s0, 0
        sb    $t1, 0x%x($t0)
        b     @0x%x
        nop
    ]], address, DATA, imm, CODE + 0x100)
end
local loop = string.format('addiu $s0, $s0, 1\nsw $s0, 0($a0)\nb @0x%x\nnop\n', CODE + 0x100)
local function asm(address, source)
    PCSX.Assembler.New():parse(source):compileToMemory(PCSX.getMemPtr(), address, 0x80000000)
end

local function hardThenSoft()
    PCSX.hardResetEmulator()
    PCSX.softResetEmulator()
end
local rounds = {
    { name = 'soft reset from an exec slot', reset = PCSX.softResetEmulator, address = 0x1f80, imm = 0x2081 },
    { name = 'hard reset from an exec slot', reset = PCSX.hardResetEmulator, address = 0x1f80, imm = 0x2081,
      hard = true }, {
        name = 'hard and soft reset from an exec slot',
        reset = hardThenSoft,
        address = 0x1f80,
        imm = 0x2081,
        hard = true,
        both = true,
    }, { name = 'soft reset from UnknownMemoryWrite', reset = PCSX.softResetEmulator, address = 0x1f40, imm = 0 },
    {
        name = 'hard reset from UnknownMemoryWrite',
        reset = PCSX.hardResetEmulator,
        address = 0x1f40,
        imm = 0,
        hard = true,
    },
}
local round, vsyncs, asked, resets, failed = 0, 0, 0, 0, 0
local lastRound
local atReset, sawHard
local function ask()
    asked = asked + 1
    rounds[round].reset()
end
PCSX.execSlots[7] = ask
function UnknownMemoryWrite(address, size, value)
    if address ~= 0x1f400000 or not rounds[round] then return false end
    ask()
    return true
end
RESET_MID_BLOCK = {
    PCSX.Events.createEventListener('ExecutionFlow::Reset', function(event)
        resets = resets + 1
        if event.hard then sawHard = true end
        atReset = counter[0]
    end), PCSX.Events.createEventListener('GPU::Vsync', function()
        vsyncs = vsyncs + 1
        if vsyncs == 4 and round > 0 then
            local r = rounds[round]
            local pc = tonumber(PCSX.getRegisters().pc)
            local booting = bit.rshift(pc, 20) == 0xbfc
            -- The interpreter does both resets, one after the other. The recompilers do the hard one only.
            local ok =
                asked == 1 and (resets == 1 or (r.both and resets == 2)) and counter[0] == atReset and booting and
                    (sawHard or false) == (r.hard or false)
            print(string.format('%s: %s, asked %d, resets %d, pc %s, counter %d', rounds[round].name,
                                ok and 'ok' or 'FAILED', asked, resets, bit.tohex(pc), counter[0]))
            if not ok then failed = failed + 1 end
        end
        if vsyncs < 20 then return end
        round, vsyncs, asked, resets, sawHard = round + 1, 0, 0, 0, nil
        if not rounds[round] then return lastRound() end
        asm(CODE, program(rounds[round].address, rounds[round].imm))
        asm(CODE + 0x100, loop)
        counter[0] = 0
        PCSX.invalidateCache()
        local regs = PCSX.getRegisters()
        regs.CP0.r[12] = 0
        regs.pc = CODE
    end),
}

-- A restoreState() replaces a hard reset asked for before it in the same function. Nothing of that reset may be left
-- for a soft reset later on, which would clear the memory then.
lastRound = function()
    RESET_MID_BLOCK[2]:remove()
    PCSX.captureState()
    asm(CODE, program(0x1f80, 0x2081))
    asm(CODE + 0x100, loop)
    PCSX.invalidateCache()
    asked, vsyncs = 0, 0
    PCSX.execSlots[7] = function()
        asked = asked + 1
        PCSX.hardResetEmulator()
        PCSX.restoreState()
    end
    local regs = PCSX.getRegisters()
    regs.CP0.r[12] = 0
    regs.pc = CODE
    RESET_MID_BLOCK[2] = PCSX.Events.createEventListener('GPU::Vsync', function()
        vsyncs = vsyncs + 1
        if vsyncs < 4 then return end
        counter[0] = 0x1234
        resets, sawHard = 0, nil
        PCSX.restoreState()
        PCSX.softResetEmulator()
        local ok = asked == 1 and resets == 1 and not sawHard and counter[0] == 0x1234
        print(string.format('soft reset after a replaced hard one: %s, asked %d, resets %d, hard %s, memory %x',
                            ok and 'ok' or 'FAILED', asked, resets, tostring(sawHard), counter[0]))
        PCSX.quit((ok and failed == 0) and 0 or 1)
    end)
end
