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
-- LH, LHU, LW, LWC2, SH, SW and SWC2 raise an address error when their address isn't a multiple of their size, with
-- the address in BadVAddr, and leave everything as it was before them. Each case is a small piece of guest code with
-- its own record, which gets the registers after the instruction, plus Cause, EPC and BadVAddr if it trapped. The
-- cases go through the address being known when the code is compiled or not, through the base and the offset both
-- taking part in it, and through what surrounds the instruction.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local BASE, HANDLER, FIRST, RECORDS = 0x80000000, 0x80100000, 0x80101000, 0x80180000
local SLOT, RECORD = 0xa0, 0x40
local DONE = 0x70 -- where every case ends, in its slot
local TARGET = 0x3c -- the word the instruction goes for, in its record
local INITIAL, GTE = 0x8182c384, 0x5162f364 -- the target and a GTE register before the instruction
local NEWBASE = 0x12345678 -- what 'baseload' loads into the base register right before the instruction

local function word(address) return (address - BASE) / 4 end

-- Writes code at an address, and returns the address following it.
local function emit(address, code)
    local words = PCSX.Assembler.New():parse(code):compileToUint32Table(address)
    for i, v in ipairs(words) do ram[word(address) + i - 1] = v end
    return address + 4 * #words
end
local function branch(address, target) return string.format('b %d\nnop\n', (target - address - 4) / 4) end

local sizes = { lh = 2, lhu = 2, lw = 4, lwc2 = 4, sh = 2, sw = 4, swc2 = 4 }
local operands = {
    lh = { '$v0', '$t0', '$v1', '$zero' },
    lhu = { '$v0', '$t0', '$v1', '$zero' },
    lw = { '$v0', '$t0', '$v1', '$zero' },
    lwc2 = { '$rgb' },
    sh = { '$t1', '$t0', '$v1' },
    sw = { '$t1', '$t0', '$v1' },
    swc2 = { '$rgb' },
}
-- What is added to the address of the target in the base register, and the offset in the instruction.
local addresses = { { 0, 0 }, { 1, 0 }, { 2, 0 }, { 3, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 1 }, { 3, -1 },
                    { 2, -2 } }

local cases = {}
for _, around in ipairs { 'plain', 'load', 'blockload', 'baseload', 'gtewrite', 'slot', 'condslot' } do
    for _, known in ipairs { true, false } do
        for _, op in ipairs { 'lh', 'lhu', 'lw', 'lwc2', 'sh', 'sw', 'swc2' } do
            for _, rt in ipairs(operands[op]) do
                for _, a in ipairs(addresses) do
                    cases[#cases + 1] = { op = op, rt = rt, known = known, base = a[1], offset = a[2], around = around }
                end
            end
        end
    end
end

local function buildCase(n, case)
    local slot, record = FIRST + n * SLOT, RECORDS + n * RECORD
    local base = record + TARGET + case.base
    local at = emit(slot, string.format([[
        li    $fp, %d
        li    $s7, %d
        li    $v0, 0x1111
        li    $v1, 0x2222
        lw    $t0, 0($fp)
        lui   $t1, 0x4455
        ori   $t1, $t1, 0x6677
        li    $t8, 0x1234
        li    $t6, 0
        addu  $t9, $t0, $t8
    ]], record, slot + DONE))
    if case.known then at = emit(at, 'li $t0, ' .. base) end
    if case.around == 'load' then
        at = emit(at, 'lw $v1, 8($fp)')
    elseif case.around == 'blockload' then
        at = emit(at, 'b 1\nlw $v1, 8($fp)')
    elseif case.around == 'baseload' then
        at = emit(at, 'lw $t0, 0x38($fp)')
    elseif case.around == 'gtewrite' then
        at = emit(at, 'mtc2 $t1, $rgb')
    elseif case.around == 'slot' then
        at = emit(at, 'b 4')
    elseif case.around == 'condslot' then
        at = emit(at, 'bne $t9, $zero, 4')
    end
    case.address = at
    at = emit(at, string.format('%s %s, %d($t0)\nli $t6, 1', case.op, case.rt, case.offset))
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
        mfc2  $k1, $rgb
        nop
        sw    $k1, 0x20($fp)
        mtc2  $s6, $rgb
    ]])
    assert(emit(at, branch(at, slot + SLOT)) <= slot + SLOT)
    local r = word(record)
    for i = 0, RECORD / 4 - 1 do ram[r + i] = 0 end
    ram[r], ram[r + 2], ram[r + 14], ram[r + TARGET / 4] = base, 0x3333, NEWBASE, INITIAL
end

local function checkCase(n, case)
    local record = RECORDS + n * RECORD
    local address = record + TARGET + case.base + case.offset
    local trap = address % sizes[case.op] ~= 0
    local isStore = case.op:sub(1, 1) == 's'
    local inSlot = case.around == 'slot' or case.around == 'condslot'
    local loads = case.around == 'load' or case.around == 'blockload'
    local expected = {
        ['$v0'] = 0x1111,
        ['$v1'] = loads and 0x3333 or 0x2222,
        ['$t0'] = case.around == 'baseload' and NEWBASE or record + TARGET + case.base,
        ['$t1'] = 0x44556677,
        ['$t6'] = trap and 0 or (inSlot and 2 or 1),
        ['$rgb'] = case.around == 'gtewrite' and 0x44556677 or GTE,
        memory = INITIAL,
        traps = trap and 1 or 0,
        code = trap and (isStore and 5 or 4) or 0,
        BD = trap and inSlot and 1 or 0,
        EPC = trap and case.address - (inSlot and 4 or 0) or 0,
        BadVAddr = trap and address or 0,
    }
    local high = address % 4 == 2
    if not trap and isStore then
        -- A load or a GTE write right before the store hasn't landed when it reads the register.
        local before = { ['$v1'] = 0x2222, ['$t0'] = record + TARGET + case.base, ['$rgb'] = GTE }
        local value = before[case.rt] or expected[case.rt]
        if case.op ~= 'sh' then
            expected.memory = value
        elseif high then
            expected.memory = value % 0x10000 * 0x10000 + INITIAL % 0x10000
        else
            expected.memory = INITIAL - INITIAL % 0x10000 + value % 0x10000
        end
    elseif not trap and case.rt ~= '$zero' then
        local value = INITIAL
        if sizes[case.op] == 2 then
            value = high and math.floor(INITIAL / 0x10000) or INITIAL % 0x10000
            if case.op == 'lh' and value >= 0x8000 then value = value + 0xffff0000 end
        end
        expected[case.rt] = value
    end
    local r = word(record)
    local cause = ram[r + 10]
    local actual = {
        ['$v0'] = ram[r + 3],
        ['$v1'] = ram[r + 4],
        ['$t0'] = ram[r + 5],
        ['$t1'] = ram[r + 6],
        ['$t6'] = ram[r + 7],
        ['$rgb'] = ram[r + 8],
        memory = ram[r + TARGET / 4],
        traps = ram[r + 12],
        code = bit.band(bit.rshift(cause, 2), 31),
        BD = bit.rshift(cause, 31),
        EPC = ram[r + 11],
        BadVAddr = ram[r + 13],
    }
    local wrong = {}
    for name, value in pairs(expected) do
        if actual[name] ~= value then
            wrong[#wrong + 1] = string.format('%s is %x instead of %x', name, actual[name], value)
        end
    end
    if #wrong == 0 then return trap, true end
    print(string.format('case %d: %s %s, %d(target + %d), %s, %s: %s', n, case.op, case.rt, case.offset, case.base,
                        case.known and 'known' or 'unknown', case.around, table.concat(wrong, ', ')))
    return trap, false
end

local last = FIRST + #cases * SLOT
assert(last < RECORDS and RECORDS + (#cases + 1) * RECORD < 0x80200000)
local marker = word(RECORDS + #cases * RECORD)
local frames = 0
UnalignedVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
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
            mfc0  $k0, $badv
            nop
            sw    $k0, 0x34($fp)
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
        registers.CP0.r[12] = 0x40000000
        registers.GPR.n.s6 = GTE
        registers.CP2D.r[6] = GTE
        registers.pc = FIRST
    elseif frames > 120 and ram[marker] == 0x600d then
        local traps, failures = 0, 0
        for i, case in ipairs(cases) do
            local trap, good = checkCase(i - 1, case)
            if trap then traps = traps + 1 end
            if not good then failures = failures + 1 end
        end
        print(string.format('%d cases, %d of them unaligned, %d failures', #cases, traps, failures))
        PCSX.quit((failures == 0 and traps > 0) and 0 or 1)
    elseif frames > 400 then
        print('the cases never finished')
        PCSX.quit(2)
    end
end)
