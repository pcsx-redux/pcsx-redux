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
-- A load in the slot of a branch lands after the first instruction at the target. Here a loop checks that it does,
-- while save states are taken and loaded back between the two. Runs on both CPUs.
local ffi = require('ffi')
local CODE, DATA = 0x80100000, 0x80110000
local ROUNDS = 40
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local data = ram + bit.band(DATA, 0x1fffff) / 4

local code = string.format([[
    li    $a0, %d
    li    $s1, 0x1111
    li    $s2, 0x2222
    li    $s3, 0
    li    $s4, 0
    b     @0x%x
    nop
]], DATA, CODE + 0xa0)
local loop = string.format([[
    move  $s0, $t0
    bne   $s0, $s1, @0x%x
    nop
    bne   $t0, $s2, @0x%x
    nop
    li    $t0, 0x1111
    addiu $s3, $s3, 1
    sw    $s3, 8($a0)
    b     @0x%x
    lw    $t0, 0($a0)
]], CODE + 0x80, CODE + 0x80, CODE + 0x40)
local entry = string.format('li $t0, 0x1111\nb @0x%x\nlw $t0, 0($a0)\n', CODE + 0x40)
local bad = string.format('addiu $s4, $s4, 1\nsw $s4, 4($a0)\nb @0x%x\nnop\n', CODE + 0xa0)
local function asm(address, source)
    PCSX.Assembler.New():parse(source):compileToMemory(PCSX.getMemPtr(), address, 0x80000000)
end

-- Goes on from the main loop, once the CPU has returned from Execute().
local function resumeFromMainLoop(co)
    local timer, ticks = luv.new_timer(), 0
    timer:start(0, 1, function()
        ticks = ticks + 1
        if ticks < 2 then return end
        timer:stop()
        timer:close()
        local ok, err = coroutine.resume(co)
        if not ok then
            print(err)
            PCSX.quit(2)
        end
    end)
end
local function runFor(vsyncs)
    local co, listener = coroutine.running(), nil
    listener = PCSX.Events.createEventListener('GPU::Vsync', function()
        vsyncs = vsyncs - 1
        if vsyncs > 0 then return end
        listener:remove()
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end)
    PCSX.resumeEmulator()
    coroutine.yield()
end

coroutine.wrap(function()
    runFor(20)
    asm(CODE, code)
    asm(CODE + 0x40, loop)
    asm(CODE + 0x80, bad)
    asm(CODE + 0xa0, entry)
    data[0], data[1], data[2] = 0x2222, 0, 0
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.CP0.r[12] = 0
    regs.pc = CODE
    runFor(2)
    for i = 1, ROUNDS do
        local state = PCSX.createSaveState()
        runFor(1)
        PCSX.loadSaveState(state)
        runFor(1)
    end
    print(string.format('load delay across save states: %d loops, %d bad', data[2], data[1]))
    PCSX.quit((data[1] == 0 and data[2] > 1000) and 0 or 1)
end)()
