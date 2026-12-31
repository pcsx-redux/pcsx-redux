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

-- Breakpoints on CPU registers need the interpreter with the debugger on.
TestGprBreakpoints = {}

local CODE = 0x80100000
local DATA = 0x80110000
local VECTOR = 0x80000080

local NAMES = {
    [0] = 'r0', 'at', 'v0', 'v1', 'a0', 'a1', 'a2', 'a3', 't0', 't1', 't2', 't3', 't4', 't5', 't6', 't7', 's0', 's1',
    's2', 's3', 's4', 's5', 's6', 's7', 't8', 't9', 'k0', 'k1', 'gp', 'sp', 'fp', 'ra', 'lo', 'hi',
}
local T0, T1, RA = 8, 9, 31

local function asm(addr, fmt, ...)
    PCSX.Assembler.New():parse(string.format(fmt, ...)):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000)
end

local function seg(addr) return bit.band(addr, 0x0fffffff) end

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

-- Runs until a breakpoint pauses, or until the next vsync when none does.
local function runUntilPaused(co)
    local vsync
    vsync = PCSX.Events.createEventListener('GPU::Vsync', function()
        vsync:remove()
        vsync = nil
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end)
    PCSX.resumeEmulator()
    coroutine.yield()
    if vsync then vsync:remove() end
end

local function pausingBreakpoint(reg, bptype, co, hits)
    return PCSX.addBreakpoint(reg, bptype, 1, 'test', function(address, width, cause)
        hits[#hits + 1] = { address = address, width = width, cause = cause }
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
    end)
end

local savedDebug, savedStatus

function TestGprBreakpoints:setUp()
    savedDebug = PCSX.settings.emulator.Debug.Debug
    PCSX.settings.emulator.Debug.Debug = true
    local regs = PCSX.getRegisters()
    -- No interrupts, and the GTE usable.
    savedStatus = regs.CP0.r[12]
    regs.CP0.r[12] = 0x40000000
    ffi.fill(PCSX.getMemPtr() + (DATA - 0x80000000), 16, 0x11)
end

function TestGprBreakpoints:tearDown()
    PCSX.settings.emulator.Debug.Debug = savedDebug
    PCSX.getRegisters().CP0.r[12] = savedStatus
end

-- Every instruction, with the registers it reads and the ones it writes.
local function instructions()
    local list = {
        { 'sll $t0, $t1, 3', 't1', 't0' },
        { 'srl $t0, $t1, 3', 't1', 't0' },
        { 'sra $t0, $t1, 3', 't1', 't0' },
        { 'sllv $t0, $t1, $t2', 't1 t2', 't0' },
        { 'srlv $t0, $t1, $t2', 't1 t2', 't0' },
        { 'srav $t0, $t1, $t2', 't1 t2', 't0' },
        { 'mfhi $t0', 'hi', 't0' },
        { 'mthi $t0', 't0', 'hi' },
        { 'mflo $t0', 'lo', 't0' },
        { 'mtlo $t0', 't0', 'lo' },
        { 'mult $t0, $t1', 't0 t1', 'lo hi' },
        { 'multu $t0, $t1', 't0 t1', 'lo hi' },
        { 'div $t0, $t1', 't0 t1', 'lo hi' },
        { 'divu $t0, $t1', 't0 t1', 'lo hi' },
        { 'lui $t0, 0x1234', '', 't0' },
        { 'beq $t0, $t1, 4', 't0 t1', '' },
        { 'bne $t0, $t1, 4', 't0 t1', '' },
        { 'blez $t0, 4', 't0', '' },
        { 'bgtz $t0, 4', 't0', '' },
        { 'bltz $t0, 4', 't0', '' },
        { 'bgez $t0, 4', 't0', '' },
        -- bltzal is not taken, and still links.
        { 'bltzal $t0, 4', 't0', 'ra' },
        { 'bgezal $t0, 4', 't0', 'ra' },
        { string.format('jal 0x%x', seg(CODE + 12)), '', 'ra' },
        { 'jr $s0', 's0', '' },
        { 'jalr $s0', 's0', 'ra' },
        { 'mfc0 $t0, $sr', '', 't0' },
        { 'mtc0 $t0, $bpc', 't0', '' },
        -- As words: blez and bgtz with an rt, then mfc0 and mtc0 of register 16, which do nothing.
        { 0x19090004, 't0 t1', '' },
        { 0x1d090004, 't0 t1', '' },
        { 0x40088000, '', '' },
        { 0x40888000, '', '' },
        { 'mfc2 $t0, 1', '', 't0' },
        { 'cfc2 $t0, 1', '', 't0' },
        { 'mtc2 $t0, 1', 't0', '' },
        { 'ctc2 $t0, 1', 't0', '' },
        { 'lwc2 1, 0($s1)', 's1', '' },
        { 'swc2 1, 0($s1)', 's1', '' },
        { 'nop', '', '' },
        { 'addiu $zero, $t0, 1', 't0', '' },
        { 'addu $t0, $zero, $zero', '', 't0' },
        { 'addu $t0, $t0, $t0', 't0', 't0' },
    }
    for _, op in ipairs({ 'add', 'addu', 'sub', 'subu', 'and', 'or', 'xor', 'nor', 'slt', 'sltu' }) do
        list[#list + 1] = { op .. ' $t0, $t1, $t2', 't1 t2', 't0' }
    end
    for _, op in ipairs({ 'addi', 'addiu', 'slti', 'sltiu', 'andi', 'ori', 'xori' }) do
        list[#list + 1] = { op .. ' $t0, $t1, 5', 't1', 't0' }
    end
    for _, op in ipairs({ 'lb', 'lh', 'lw', 'lbu', 'lhu' }) do
        list[#list + 1] = { op .. ' $t0, 0($s1)', 's1', 't0' }
    end
    -- These two merge into the register.
    list[#list + 1] = { 'lwl $t0, 1($s1)', 's1 t0', 't0' }
    list[#list + 1] = { 'lwr $t0, 1($s1)', 's1 t0', 't0' }
    for _, op in ipairs({ 'sb', 'sh', 'sw', 'swl', 'swr' }) do
        list[#list + 1] = { op .. ' $t0, 0($s1)', 's1 t0', '' }
    end
    return list
end

local function set(names)
    local ret = {}
    for name in names:gmatch('%S+') do ret[name] = true end
    return ret
end

-- One breakpoint over all 34 registers, both ways, on each instruction.
function TestGprBreakpoints:test_every_instruction()
    local co = coroutine.running()
    local regs = PCSX.getRegisters()
    local seen
    local function record(kind)
        return function(address, width, cause)
            local pc = tonumber(cause:match('at (%x+)$'), 16)
            if pc == CODE then seen[kind][NAMES[address]] = true end
        end
    end
    local reads = PCSX.addBreakpoint(0, 'GprRead', 34, 'reads', record('reads'))
    local writes = PCSX.addBreakpoint(0, 'GprWrite', 34, 'writes', record('writes'))
    for _, entry in ipairs(instructions()) do
        local code = entry[1]
        -- The reads of an instruction are looked at after the one before it, so start there. Branches land
        -- among the nops.
        asm(CODE - 4, 'nop\n%s\nnop\nnop\nnop\nnop\nnop\nnop\nnop\nj 0x%x\nnop',
            type(code) == 'string' and code or 'nop', seg(CODE + 32))
        if type(code) == 'number' then
            ffi.cast('uint32_t*', PCSX.getMemPtr() + (CODE - 0x80000000))[0] = code
        end
        PCSX.invalidateCache()
        for i = 1, 31 do regs.GPR.r[i] = i end
        regs.GPR.n.s0 = CODE + 12
        regs.GPR.n.s1 = DATA
        seen = { reads = {}, writes = {} }
        regs.pc = CODE - 4
        runUntilPaused(co)
        lu.assertEquals(seen.reads, set(entry[2]), code .. ': reads')
        lu.assertEquals(seen.writes, set(entry[3]), code .. ': writes')
    end
    reads:remove()
    writes:remove()
end

function TestGprBreakpoints:test_write_stops_after_the_instruction()
    asm(CODE, [[
        nop
        addiu $t0, $zero, 0x123
        addiu $t1, $zero, 1
        j     0x%x
        nop
    ]], seg(CODE + 12))
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    -- Already holding the value: a write is a write.
    regs.GPR.n.t0 = 0x123
    regs.GPR.n.t1 = 0
    regs.pc = CODE
    local co = coroutine.running()
    local hits = {}
    local bp = pausingBreakpoint(T0, 'GprWrite', co, hits)
    runUntilPaused(co)
    bp:remove()
    lu.assertEquals(#hits, 1)
    lu.assertEquals(hits[1].address, T0)
    lu.assertEquals(hits[1].width, 1)
    lu.assertEquals(hits[1].cause, string.format('write t0 = 00000123 at %08x', CODE + 4))
    lu.assertEquals(regs.pc, CODE + 8)
    lu.assertEquals(regs.GPR.n.t1, 0)
end

-- A load is reported when it runs, with the value it is bringing in, and its delay slot reads the old one.
function TestGprBreakpoints:test_load_and_its_delay_slot()
    asm(CODE, [[
        nop
        lw    $t0, 0($s1)
        addu  $t1, $t0, $zero
        addu  $t2, $t0, $zero
        j     0x%x
        nop
    ]], seg(CODE + 16))
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.GPR.n.s1 = DATA
    regs.GPR.n.t0 = 0x55
    regs.pc = CODE
    local co = coroutine.running()
    local causes = {}
    local function record(address, width, cause) causes[#causes + 1] = cause end
    local reads = PCSX.addBreakpoint(T0, 'GprRead', 1, 'reads', record)
    local writes = PCSX.addBreakpoint(T0, 'GprWrite', 1, 'writes', record)
    runUntilPaused(co)
    reads:remove()
    writes:remove()
    lu.assertEquals(causes, {
        string.format('write t0 = 11111111 at %08x', CODE + 4),
        string.format('read t0 = 00000055 at %08x', CODE + 8),
        string.format('read t0 = 11111111 at %08x', CODE + 12),
    })
end

-- The second half of an unaligned load merges into what the first one is bringing in.
function TestGprBreakpoints:test_unaligned_load()
    asm(CODE, [[
        nop
        lwl   $t0, 4($s1)
        lwr   $t0, 1($s1)
        j     0x%x
        nop
    ]], seg(CODE + 12))
    PCSX.invalidateCache()
    local ptr = PCSX.getMemPtr() + (DATA - 0x80000000)
    for i = 0, 7 do ptr[i] = 0x10 + i end
    local regs = PCSX.getRegisters()
    regs.GPR.n.s1 = DATA
    regs.GPR.n.t0 = 0x55667788
    regs.pc = CODE
    local co = coroutine.running()
    local causes = {}
    local function record(address, width, cause) causes[#causes + 1] = cause end
    local reads = PCSX.addBreakpoint(T0, 'GprRead', 1, 'reads', record)
    local writes = PCSX.addBreakpoint(T0, 'GprWrite', 1, 'writes', record)
    runUntilPaused(co)
    reads:remove()
    writes:remove()
    lu.assertEquals(causes, {
        string.format('read t0 = 55667788 at %08x', CODE + 4),
        string.format('write t0 = 14667788 at %08x', CODE + 4),
        string.format('read t0 = 14667788 at %08x', CODE + 8),
        string.format('write t0 = 14131211 at %08x', CODE + 8),
    })
    lu.assertEquals(regs.GPR.n.t0, 0x14131211)
end

function TestGprBreakpoints:test_read_stops_before_the_instruction()
    asm(CODE, [[
        nop
        addiu $t1, $t0, 1
        j     0x%x
        nop
    ]], seg(CODE + 8))
    PCSX.invalidateCache()
    local regs = PCSX.getRegisters()
    regs.GPR.n.t0 = 0x41
    regs.GPR.n.t1 = 0
    regs.pc = CODE
    local co = coroutine.running()
    local hits = {}
    local bp = pausingBreakpoint(T0, 'GprRead', co, hits)
    runUntilPaused(co)
    bp:remove()
    lu.assertEquals(#hits, 1)
    lu.assertEquals(hits[1].cause, string.format('read t0 = 00000041 at %08x', CODE + 4))
    lu.assertEquals(regs.pc, CODE + 4)
    lu.assertEquals(regs.GPR.n.t1, 0)
end

-- A load that faults and an add that overflows write nothing.
function TestGprBreakpoints:test_faulting_instructions_write_nothing()
    local vector = PCSX.getMemPtr() + (VECTOR - 0x80000000)
    local saved = ffi.new('uint8_t[20]')
    ffi.copy(saved, vector, 20)
    asm(VECTOR, [[
        mfc0  $k0, $epc
        nop
        addiu $k0, $k0, 4
        jr    $k0
        rfe
    ]])
    local co = coroutine.running()
    local regs = PCSX.getRegisters()
    -- The same two without the fault do write. A jalr links, then faults on its target.
    for _, entry in ipairs({
        { 'lw $t0, 1($s1)', T0, true },
        { 'lw $t0, 4($s1)', T0, false },
        { 'add $t0, $t1, $t1', T0, true },
        { 'addu $t0, $t1, $t1', T0, false },
        { 'jalr $t3', RA, false },
        -- A data bus error. The handler goes on one instruction later.
        { 'lw $t0, 0($s2)\nnop', T0, true },
    }) do
        local code, reg, faults = entry[1], entry[2], entry[3]
        asm(CODE, 'nop\n%s\naddiu $t2, $zero, 7\nj 0x%x\nnop', code, seg(CODE + 12))
        PCSX.invalidateCache()
        regs.GPR.n.s1 = DATA
        regs.GPR.n.s2 = 0x1f801024
        regs.GPR.n.t1 = 0x7fffffff
        regs.GPR.n.t2 = 0
        regs.GPR.n.t3 = CODE + 2
        regs.pc = CODE
        local count = 0
        local bp = PCSX.addBreakpoint(reg, 'GprWrite', 1, 'writes', function() count = count + 1 end)
        runUntilPaused(co)
        bp:remove()
        lu.assertEquals(count, faults and 0 or 1, code)
        lu.assertEquals(regs.GPR.n.t2, 7, code)
    end
    ffi.copy(vector, saved, 20)
    PCSX.invalidateCache()
end

function TestGprBreakpoints:test_removed()
    local bp = PCSX.addBreakpoint(T0, 'GprRead', 1, 'reads')
    bp:remove()
    bp:setSkipKernel(true)
    lu.assertFalse(bp:skipsKernel())
end

function TestGprBreakpoints:test_kernel_filter()
    local KERNEL = 0x8000f000
    local ptr = PCSX.getMemPtr() + (KERNEL - 0x80000000)
    local saved = ffi.new('uint8_t[20]')
    ffi.copy(saved, ptr, 20)
    asm(KERNEL, 'nop\naddiu $t1, $t0, 1\nj 0x%x\nnop', seg(KERNEL + 8))
    PCSX.invalidateCache()
    local co = coroutine.running()
    local regs = PCSX.getRegisters()
    for _, skip in ipairs({ true, false }) do
        local count = 0
        local bps = {
            PCSX.addBreakpoint(T0, 'GprRead', 1, '', function() count = count + 1 end),
            PCSX.addBreakpoint(T1, 'GprWrite', 1, '', function() count = count + 1 end),
        }
        for _, bp in ipairs(bps) do bp:setSkipKernel(skip) end
        regs.pc = KERNEL
        runUntilPaused(co)
        for _, bp in ipairs(bps) do bp:remove() end
        lu.assertEquals(count, skip and 0 or 2)
    end
    ffi.copy(ptr, saved, 20)
    PCSX.invalidateCache()
end
