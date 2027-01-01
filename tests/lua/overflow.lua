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
-- ADD, ADDI and SUB trap on signed overflow and leave everything as it was before them. Each case is a
-- small piece of guest code with its own record, which gets the registers after the instruction, plus Cause
-- and EPC if it trapped. The cases go through the operands being known when the code is compiled or not,
-- through every way the destination can be one of the operands, and through what surrounds the instruction.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local BASE, HANDLER, FIRST, RECORDS = 0x80000000, 0x80100000, 0x80101000, 0x80180000
local SLOT, RECORD = 0xa0, 0x40
local DONE = 0x70 -- where every case ends, in its slot

local function u32(v) return v % 0x100000000 end
local function s32(v) return v >= 0x80000000 and v - 0x100000000 or v end
local function word(address) return (address - BASE) / 4 end

-- Writes code at an address, and returns the address following it.
local function emit(address, code)
    local words = PCSX.Assembler.New():parse(code):compileToUint32Table(address)
    for i, v in ipairs(words) do ram[word(address) + i - 1] = v end
    return address + 4 * #words
end
local function branch(address, target) return string.format('b %d\nnop\n', (target - address - 4) / 4) end

local cases = {}
local function addCase(op, a, b, aKnown, bKnown, rd, same, around)
    cases[#cases + 1] = { op = op, a = a, b = b, aKnown = aKnown, bKnown = bKnown, rd = rd, same = same,
                          around = around }
end

local pairs32 = {
    { 0x7fffffff, 1 }, { 1, 0x7fffffff }, { 0x80000000, 0xffffffff }, { 0x80000000, 1 }, { 0x7fffffff, 0xffffffff },
    { 0, 0x80000000 }, { 0x80000000, 0 }, { 0x7fffffff, 0x80000000 }, { 0x80000000, 0x80000000 }, { 1, 2 },
    { 0xffffffff, 1 }, { 0x40000000, 0x40000000 }, { 0x3fffffff, 0x40000000 },
}
local pairs16 = {
    { 0x7fffffff, 1 }, { 0x7fff8001, 0x7fff }, { 0x7fff8000, 0x7fff }, { 0x80000000, 0xffffffff },
    { 0x80007fff, 0xffff8000 }, { 0x80008000, 0xffff8000 }, { 0x80000000, 0 }, { 5, 0xfffffffd }, { 0, 1 },
}
for _, around in ipairs { 'plain', 'load', 'blockload', 'slot', 'condslot' } do
    for _, aKnown in ipairs { true, false } do
        for _, rd in ipairs { '$v0', '$t0', '$v1', '$zero' } do
            for _, v in ipairs(pairs16) do addCase('addi', v[1], v[2], aKnown, true, rd, false, around) end
        end
        for _, bKnown in ipairs { true, false } do
            for _, op in ipairs { 'add', 'sub' } do
                for _, rd in ipairs { '$v0', '$t0', '$t1', '$v1', '$zero' } do
                    for _, v in ipairs(pairs32) do
                        addCase(op, v[1], v[2], aKnown, bKnown, rd, false, around)
                    end
                end
            end
        end
        for _, a in ipairs { 0x40000000, 0x3fffffff, 0x80000000 } do
            addCase('add', a, a, aKnown, aKnown, '$t0', true, around)
        end
    end
end

local function buildCase(n, case)
    local slot, record = FIRST + n * SLOT, RECORDS + n * RECORD
    local at = emit(slot, string.format([[
        li    $fp, %d
        li    $s7, %d
        li    $v0, 0x1111
        li    $v1, 0x2222
        lw    $t0, 0($fp)
        lw    $t1, 4($fp)
        li    $t8, 0x1234
        li    $t6, 0
        addu  $t9, $t0, $t8
    ]], record, slot + DONE))
    if case.aKnown then at = emit(at, 'li $t0, ' .. case.a) end
    if case.bKnown then at = emit(at, 'li $t1, ' .. case.b) end
    if case.around == 'load' then
        at = emit(at, 'lw $v1, 8($fp)')
    elseif case.around == 'blockload' then
        at = emit(at, 'b 1\nlw $v1, 8($fp)')
    elseif case.around == 'slot' then
        at = emit(at, 'b 4')
    elseif case.around == 'condslot' then
        at = emit(at, 'bne $t9, $zero, 4')
    end
    case.address = at
    local second = case.op == 'addi' and tostring(s32(case.b)) or (case.same and '$t0' or '$t1')
    at = emit(at, string.format('%s %s, $t0, %s\nli $t6, 1', case.op, case.rd, second))
    at = emit(at, branch(at, slot + DONE))
    -- The target of the branches, four instructions after their delay slot starts.
    at = emit(at, 'li $t6, 2')
    at = emit(at, branch(at, slot + DONE))
    assert(at <= slot + DONE)
    at = emit(slot + DONE, [[
        sw    $v0, 0x0c($fp)
        sw    $v1, 0x10($fp)
        sw    $t0, 0x14($fp)
        sw    $t1, 0x18($fp)
        sw    $t6, 0x1c($fp)
        sw    $t8, 0x20($fp)
        sw    $t9, 0x24($fp)
    ]])
    assert(emit(at, branch(at, slot + SLOT)) <= slot + SLOT)
    local r = word(record)
    for i = 0, RECORD / 4 - 1 do ram[r + i] = 0 end
    ram[r], ram[r + 1], ram[r + 2] = case.a, case.b, 0x3333
end

local function checkCase(n, case)
    local a, b = s32(case.a), s32(case.b)
    local result = case.op == 'sub' and a - b or a + b
    local trap = result < -0x80000000 or result > 0x7fffffff
    local inSlot = case.around == 'slot' or case.around == 'condslot'
    local loads = case.around == 'load' or case.around == 'blockload'
    local expected = {
        ['$v0'] = 0x1111,
        ['$v1'] = loads and 0x3333 or 0x2222,
        ['$t0'] = case.a,
        ['$t1'] = case.b,
        ['$t6'] = trap and 0 or (inSlot and 2 or 1),
        ['$t8'] = 0x1234,
        ['$t9'] = u32(case.a + 0x1234),
        traps = trap and 1 or 0,
        code = trap and 12 or 0,
        BD = trap and inSlot and 1 or 0,
        EPC = trap and case.address - (inSlot and 4 or 0) or 0,
    }
    if not trap and case.rd ~= '$zero' then expected[case.rd] = u32(result) end
    local r = word(RECORDS + n * RECORD)
    local cause = ram[r + 10]
    local actual = {
        ['$v0'] = ram[r + 3],
        ['$v1'] = ram[r + 4],
        ['$t0'] = ram[r + 5],
        ['$t1'] = ram[r + 6],
        ['$t6'] = ram[r + 7],
        ['$t8'] = ram[r + 8],
        ['$t9'] = ram[r + 9],
        traps = ram[r + 12],
        code = bit.band(bit.rshift(cause, 2), 31),
        BD = bit.rshift(cause, 31),
        EPC = ram[r + 11],
    }
    local wrong = {}
    for name, value in pairs(expected) do
        if actual[name] ~= value then
            wrong[#wrong + 1] = string.format('%s is %x instead of %x', name, actual[name], value)
        end
    end
    if #wrong == 0 then return trap, true end
    print(string.format('case %d: %s %s, %08x, %08x, known %s %s, %s: %s', n, case.op, case.rd, case.a, case.b,
                        tostring(case.aKnown), tostring(case.bKnown), case.around, table.concat(wrong, ', ')))
    return trap, false
end

local last = FIRST + #cases * SLOT
assert(last < RECORDS and RECORDS + (#cases + 1) * RECORD < 0x80200000)
local marker = word(RECORDS + #cases * RECORD)
local frames = 0
OverflowVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 120 then
        -- The exception vector jumps to the handler. It is replaced from here, so interrupts have to be off already.
        emit(BASE + 0x80, 'li $k0, ' .. HANDLER .. '\njr $k0\nnop')
        emit(HANDLER, [[
            mfc0  $k0, $cause
            nop
            sw    $k0, 0x28($fp)
            mfc0  $k0, $epc
            nop
            sw    $k0, 0x2c($fp)
            lw    $k0, 0x30($fp)
            nop
            addiu $k0, $k0, 1
            sw    $k0, 0x30($fp)
            jr    $s7
            rfe
        ]])
        for i, case in ipairs(cases) do buildCase(i - 1, case) end
        emit(last, 'li $fp, ' .. RECORDS + #cases * RECORD .. '\nli $t0, 0x600d\nsw $t0, 0($fp)\nb -1\nnop')
        ram[marker] = 0
        -- The kernel's own handler has been running from there.
        PCSX.invalidateCache()
        local registers = PCSX.getRegisters()
        registers.CP0.r[12] = 0
        registers.pc = FIRST
    elseif frames > 120 and ram[marker] == 0x600d then
        local traps, failures = 0, 0
        for i, case in ipairs(cases) do
            local trap, good = checkCase(i - 1, case)
            if trap then traps = traps + 1 end
            if not good then failures = failures + 1 end
        end
        print(string.format('%d cases, %d of them overflowing, %d failures', #cases, traps, failures))
        PCSX.quit((failures == 0 and traps > 0) and 0 or 1)
    elseif frames > 400 then
        print('the cases never finished')
        PCSX.quit(2)
    end
end)
