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
local lu = require 'luaunit'
local ffi = require 'ffi'

-- The ProtectGPUChains setting: a write to a linked list between its DMA and the next flip pauses.
TestGPUChainProtect = {}

local CODE = 0x80100000
local DATA = 0x80110000
-- The first instruction after the list is sent.
local BODY = CODE + 0x100

local function asm(addr, code)
    PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000)
end

local function resumeFromMainLoop(co)
    local timer = luv.new_timer()
    local ticks = 0
    timer:start(0, 1, function()
        ticks = ticks + 1
        if ticks < 2 then return end
        timer:stop()
        timer:close()
        coroutine.resume(co)
    end)
end

-- Runs until something pauses, and returns where. Returns nil when nothing does before the next vsync.
local function runUntilPaused(co)
    local where, vsync, pause
    vsync = PCSX.Events.createEventListener('GPU::Vsync', function()
        pause:remove()
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end)
    pause = PCSX.Events.createEventListener('ExecutionFlow::Pause', function()
        where = tonumber(PCSX.getRegisters().pc)
        resumeFromMainLoop(co)
    end)
    PCSX.resumeEmulator()
    coroutine.yield()
    vsync:remove()
    pause:remove()
    return where
end

-- Sends two nodes, a header and one word at DATA then a header and two words at DATA + 10h, and runs body.
local function start(body)
    local ram = ffi.cast('uint32_t*', PCSX.getMemPtr() + (DATA - 0x80000000))
    ffi.fill(ram, 0x40)
    ram[0] = 0x01110010
    ram[4] = 0x02ffffff
    asm(CODE, string.format([[
        lui   $s0, 0x1f80
        lui   $t0, 0x0400
        ori   $t0, $t0, 2
        sw    $t0, 0x1814($s0)
        lw    $t0, 0x10f0($s0)
        nop
        ori   $t0, $t0, 0x800
        sw    $t0, 0x10f0($s0)
        lui   $t0, 0x0011
        sw    $t0, 0x10a0($s0)
        sw    $zero, 0x10a4($s0)
        lui   $t0, 0x0100
        ori   $t0, $t0, 0x401
        lui   $s1, 0x8011
        sw    $t0, 0x10a8($s0)
        j     0x%x
        nop
    ]], bit.band(BODY, 0x0fffffff)))
    asm(BODY, body)
    -- An endless loop after the code under test.
    asm(BODY + 0x80, string.format('j 0x%x\nnop', bit.band(BODY + 0x80, 0x0fffffff)))
    PCSX.invalidateCache()
    PCSX.getRegisters().pc = CODE
end

local settings = PCSX.settings.emulator.Debug
local savedDebug, savedProtect, savedStatus

function TestGPUChainProtect:setUp()
    savedDebug, savedProtect = settings.Debug, settings.ProtectGPUChains
    settings.Debug = true
    settings.ProtectGPUChains = true
    local regs = PCSX.getRegisters()
    savedStatus = regs.CP0.r[12]
    regs.CP0.r[12] = 0
end

function TestGPUChainProtect:tearDown()
    settings.Debug, settings.ProtectGPUChains = savedDebug, savedProtect
    PCSX.getRegisters().CP0.r[12] = savedStatus
end

function TestGPUChainProtect:test_writes_pause()
    local co = coroutine.running()
    for _, code in ipairs({
        'sw $zero, 0($s1)', 'sw $zero, 4($s1)', 'sb $zero, 7($s1)', 'sb $zero, 0x13($s1)', 'sh $zero, 0x1a($s1)',
        'swl $zero, 0x18($s1)', 'swr $zero, 0x1b($s1)',
    }) do
        start(code .. '\nj 0x100180\nnop')
        lu.assertEquals(runUntilPaused(co), BODY, code)
    end
end

function TestGPUChainProtect:test_other_accesses_go_on()
    local co = coroutine.running()
    for _, code in ipairs({
        -- Beside the nodes, and reads of them.
        'sw $zero, 8($s1)', 'sw $zero, 0x1c($s1)', 'sw $zero, -4($s1)', 'lw $t0, 0($s1)', 'lb $t0, 0x13($s1)',
        -- The flip.
        'lui $t0, 0x0500\nsw $t0, 0x1814($s0)\nsw $zero, 0($s1)',
        -- A reset of the GPU.
        'sw $zero, 0x1814($s0)\nsw $zero, 0($s1)',
    }) do
        start(code .. '\nj 0x100180\nnop')
        lu.assertNil(runUntilPaused(co), code)
    end
    settings.ProtectGPUChains = false
    start('sw $zero, 0($s1)\nj 0x100180\nnop')
    lu.assertNil(runUntilPaused(co))
end

function TestGPUChainProtect:test_uncached_address_is_the_same_memory()
    local co = coroutine.running()
    start('lui $s1, 0xa011\nsw $zero, 0($s1)\nj 0x100180\nnop')
    lu.assertEquals(runUntilPaused(co), BODY + 4)
end

function TestGPUChainProtect:test_each_node_pauses_once()
    local co = coroutine.running()
    start([[
        sw $zero, 4($s1)
        sw $zero, 0($s1)
        sw $zero, 0x14($s1)
        sw $zero, 0x18($s1)
        j  0x100180
        nop
    ]])
    lu.assertEquals(runUntilPaused(co), BODY)
    lu.assertEquals(runUntilPaused(co), BODY + 8)
    lu.assertNil(runUntilPaused(co))
end

function TestGPUChainProtect:test_ordering_table_dma()
    local co = coroutine.running()
    -- Channel 6 clears four words down from DATA + 0ch.
    start([[
        lw    $t0, 0x10f0($s0)
        lui   $t1, 0x0800
        or    $t0, $t0, $t1
        sw    $t0, 0x10f0($s0)
        lui   $t0, 0x0011
        ori   $t0, $t0, 0x0c
        sw    $t0, 0x10e0($s0)
        addiu $t0, $zero, 4
        sw    $t0, 0x10e4($s0)
        lui   $t0, 0x1100
        ori   $t0, $t0, 2
        sw    $t0, 0x10e8($s0)
        nop
        j     0x100180
        nop
    ]])
    local where = runUntilPaused(co)
    lu.assertNotNil(where)
    lu.assertTrue(where >= BODY + 0x2c and where <= BODY + 0x30, string.format('%08x', where))
end

function TestGPUChainProtect:test_loading_a_state_releases()
    local co = coroutine.running()
    -- Pauses at the first store, with the second node still protected.
    local code = 'sw $zero, 0($s1)\nnop\nsw $zero, 0x10($s1)\nj 0x100180\nnop'
    start(code)
    lu.assertEquals(runUntilPaused(co), BODY)
    lu.assertEquals(runUntilPaused(co), BODY + 8)
    start(code)
    lu.assertEquals(runUntilPaused(co), BODY)
    PCSX.loadSaveState(PCSX.createSaveState())
    lu.assertNil(runUntilPaused(co))
end

function TestGPUChainProtect:test_node_across_the_end_of_ram()
    local co = coroutine.running()
    local size = PCSX.settings.emulator['8Megs'] and 0x800000 or 0x200000
    local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
    local last = size / 4 - 2
    local saved = {ram[last], ram[last + 1], ram[0], ram[1]}
    start(string.format([[
        lui $s1, 0x8000
        sw  $zero, 8($s1)
        sw  $zero, 4($s1)
        lui $s1, 0x%x
        sw  $zero, -4($s1)
        j   0x100180
        nop
    ]], 0x8000 + size / 0x10000))
    -- The second node is replaced by one of three words, 8 bytes before the end: the last two are at 0 and 4.
    ram[(DATA - 0x80000000) / 4] = bit.bor(0x01000000, size - 8)
    ram[last] = 0x03ffffff
    ram[last + 1], ram[0], ram[1] = 0, 0, 0
    lu.assertEquals(runUntilPaused(co), BODY + 8)
    -- The other part of the node was reported with it.
    lu.assertNil(runUntilPaused(co))
    ram[last], ram[last + 1], ram[0], ram[1] = saved[1], saved[2], saved[3], saved[4]
end
