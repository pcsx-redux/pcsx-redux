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
-- Opcodes with values in fields that their documentation leaves out, or with numbers it doesn't list. No assembler
-- emits them, but the CPU does something definite with each. The expected values are those of nugget's cpu/opcodes and
-- gte/unused-commands tests, which pass on consoles. Each case is one opcode in a small piece of guest code with its
-- own record, which gets the registers after it, plus Cause and EPC if it trapped.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local BASE, HANDLER, FIRST, RECORDS = 0x80000000, 0x80100000, 0x80101000, 0x80180000
local SLOT, RECORD = 0xf0, 0x40
local DONE = 0xa0 -- where every case ends, in its slot
-- SR before the opcode, unless a case has its own: all coprocessors are usable, and an RFE would set bit 0.
local SR = 0xf0000014
local V0, BPC, RGB, TRX = 0x00001111, 0x00a5a5a4, 0x12345678, 0x00004321 -- the registers before the opcode
local LOADED = 0x00c3c3c0 -- what a load right before the opcode reads

local function word(address) return (address - BASE) / 4 end

-- Writes code at an address, and returns the address following it.
local function emit(address, code)
    local words = PCSX.Assembler.New():parse(code):compileToUint32Table(address)
    for i, v in ipairs(words) do ram[word(address) + i - 1] = v end
    return address + 4 * #words
end
local function raw(address, code)
    ram[word(address)] = code
    return address + 4
end
local function branch(address, target) return string.format('b %d\nnop\n', (target - address - 4) / 4) end

local cases = {}
-- The opcode, its load delay slot included, does what `expected` says, and otherwise leaves everything alone.
local function add(opcode, expected, options)
    local case = { opcode = opcode, expected = expected, rs = 0, rt = 0 }
    for k, v in pairs(options or {}) do case[k] = v end
    cases[#cases + 1] = case
end

local TAKEN, RESERVED = { path = 2 }, { path = 0, traps = 1, code = 10 }

-- BLEZ jumps if rs is negative or equal to rt, and BGTZ if neither.
local values = { 0, 1, 7, 0xffffffff, 0x80000000, 0x7fffffff }
for op = 6, 7 do
    for _, known in ipairs { 'none', 'rs', 'rt', 'both' } do
        for _, rs in ipairs(values) do
            for _, rt in ipairs(values) do
                local matches = rs >= 0x80000000 or rs == rt
                local expected = matches == (op == 6) and TAKEN or {}
                local opcode = op * 0x4000000 + 0x1090003 -- $t0, $t1, 3
                add(opcode, expected, { rs = rs, rt = rt, known = known })
                -- With rt still being loaded, it is its previous value that counts.
                if known == 'none' then
                    add(opcode, expected, { rs = rs, rt = rt, load = '$t1', loaded = rs == rt and 0x55 or rs })
                    -- An exception in the slot tells in Cause.BT if the branch was taken, even when it goes to the
                    -- instruction after the slot.
                    local BT = matches == (op == 6) and 1 or 0
                    add(opcode, { path = 0, traps = 1, code = 8, BT = BT }, { rs = rs, rt = rt, syscall = true })
                    add(opcode - 2, { path = 0, traps = 1, code = 8, BT = BT }, { rs = rs, rt = rt, syscall = true })
                end
            end
        end
    end
    for _, value in ipairs(values) do
        -- The same register twice, and $zero in rs, with rt known or not.
        for _, known in ipairs { 'none', 'both' } do
            add(op * 0x4000000 + 0x1080003, op == 6 and TAKEN or {}, { rs = value, known = known })
            add(op * 0x4000000 + 0x90003, (value == 0) == (op == 6) and TAKEN or {}, { rt = value, known = known })
        end
    end
end

-- COP0 with bit 25 set looks at bits 0-4 only.
for n = 0, 63 do
    local low = n % 32
    local expected = {}
    if low == 1 or low == 2 or low == 6 or low == 8 then expected = RESERVED end
    if low == 16 then expected = { SR = 0xf0000015 } end
    add(0x42000000 + n, expected)
    add(0x43ffffc0 + n, expected)
end

-- 8 and 0Ch in the rs field are the branches, CFC0 and CTC0 are reserved, and the other values that aren't moves do
-- nothing. The rt field is that of $v0, which makes the branches BCzF.
for cop = 0, 3 do
    for rs = 0, 15 do
        local opcode = 0x40020000 + cop * 0x4000000 + rs * 0x200000
        if rs == 8 or rs == 12 then
            add(opcode + 3, TAKEN)
            add(opcode + 0x10003, {})
        elseif rs > 8 then
            add(opcode + 3, {})
        elseif rs % 2 == 1 then
            add(opcode + 0x1800, {})
        elseif cop == 0 and (rs == 2 or rs == 6) then
            add(opcode + 0x1800, RESERVED)
        end
    end
end

-- With its CU bit clear, a coprocessor's branches raise the coprocessor unusable exception. So does everything else of
-- COP1 to COP3, but not of COP0 in kernel mode.
for cop = 0, 3 do
    local options = { SR = SR - 2 ^ (28 + cop) }
    local unusable = { path = 0, traps = 1, code = 11, CE = cop }
    for rs = 0, 15 do
        local opcode = 0x40020000 + cop * 0x4000000 + rs * 0x200000 + (rs < 8 and 0x1800 or 3)
        if cop ~= 0 or rs == 8 or rs == 12 then
            add(opcode, unusable, options)
        elseif rs == 2 or rs == 6 then
            add(opcode, RESERVED, options)
        elseif rs ~= 0 and rs ~= 4 then
            add(opcode, {}, options)
        end
    end
    add(0x42000000 + cop * 0x4000000, cop ~= 0 and unusable or {}, options)
    add(0x42000001 + cop * 0x4000000, cop ~= 0 and unusable or RESERVED, options)
end

-- MFC0 and MTC0 are reserved for the registers of the TLB, and do nothing for those from 16 on.
for reg = 0, 31 do
    local missing = reg <= 2 or reg == 4 or reg == 10
    if missing or reg >= 16 then
        for _, opcode in ipairs { 0x40020000, 0x40820000 } do
            for _, sr in ipairs { SR, SR - 2 ^ 28 } do
                add(opcode + reg * 0x800, missing and RESERVED or {}, { SR = sr })
            end
        end
    end
end

-- Bits 0-10 of the moves are ignored.
local moves = {
    { 0x40021800, function() return { v0 = BPC } end }, -- mfc0
    { 0x40821800, function() return { BPC = V0 } end }, -- mtc0
    { 0x48023000, function() return { v0 = RGB } end }, -- mfc2
    { 0x48422800, function() return { v0 = TRX } end }, -- cfc2
    { 0x48823000, function() return { RGB = V0 } end }, -- mtc2
    { 0x48c22800, function() return { TRX = V0 } end }, -- ctc2
}
for _, move in ipairs(moves) do
    for bitNumber = -1, 11 do
        local junk = bitNumber < 0 and 0 or bitNumber == 11 and 0x7ff or 2 ^ bitNumber
        local expected = move[2]()
        add(move[1] + junk, expected)
        -- Behind a load of $v0, a move from it reads the previous value, and one to it replaces what was loaded.
        local after = move[2]()
        after.v0 = after.v0 or LOADED
        add(move[1] + junk, after, { load = '$v0', loaded = LOADED })
    end
end

-- The numbers that aren't those of a GTE command raise no exception.
local commands = {}
for _, n in ipairs {
    0x01, 0x06, 0x0c, 0x10, 0x11, 0x12, 0x13, 0x14, 0x16, 0x1b, 0x1c, 0x1e, 0x20, 0x28, 0x29, 0x2a, 0x2d, 0x2e, 0x30,
    0x3d, 0x3e, 0x3f,
} do commands[n] = true end
for n = 0, 63 do
    if not commands[n] then
        add(0x4a000000 + n, {})
        -- A write to a GTE register right before one still arrives.
        add(0x4a000000 + n, { RGB = V0 }, { write = true })
    end
end

local function buildCase(n, case)
    local slot, record = FIRST + n * SLOT, RECORDS + n * RECORD
    local at = emit(slot, string.format([[
        li    $fp, %d
        li    $s7, %d
        lw    $t0, 0($fp)
        lw    $t1, 4($fp)
        li    $v0, 0x1111
        li    $t6, 0
    ]], record, slot + DONE))
    at = raw(at, 0x40901800) -- mtc0 $s0, bpc
    at = raw(at, 0x48913000) -- mtc2 $s1, rgb
    at = raw(at, 0x48d22800) -- ctc2 $s2, trx
    at = emit(at, 'mtc0 $s3, $sr\nnop\nnop\nnop')
    if case.known == 'rs' or case.known == 'both' then at = emit(at, 'li $t0, ' .. case.rs) end
    if case.known == 'rt' or case.known == 'both' then at = emit(at, 'li $t1, ' .. case.rt) end
    if case.load then at = emit(at, 'lw ' .. case.load .. ', 8($fp)') end
    if case.SR then at = emit(at, 'li $t2, ' .. case.SR .. '\nmtc0 $t2, $sr\nnop\nnop\nnop') end
    if case.write then at = raw(at, 0x48823000) end -- mtc2 $v0, rgb
    case.address = at
    at = raw(at, case.opcode)
    if case.syscall then at = raw(at, 0x0000000c) end
    at = emit(at, 'li $t6, 1')
    at = emit(at, branch(at, slot + DONE))
    at = emit(at, 'li $t6, 2')
    at = emit(at, branch(at, slot + DONE))
    assert(at <= slot + DONE)
    at = emit(slot + DONE, 'sw $v0, 0x0c($fp)\nsw $t6, 0x10($fp)\nmfc0 $k1, $sr\nnop\nsw $k1, 0x14($fp)')
    at = emit(at, 'mtc0 $s3, $sr\nnop\nnop\nnop')
    at = emit(raw(at, 0x401b1800), 'nop\nsw $k1, 0x18($fp)') -- mfc0 $k1, bpc
    at = emit(raw(at, 0x481b3000), 'nop\nsw $k1, 0x1c($fp)') -- mfc2 $k1, rgb
    at = emit(raw(at, 0x485b2800), 'nop\nsw $k1, 0x20($fp)') -- cfc2 $k1, trx
    assert(at + 8 <= slot + SLOT)
    emit(at, branch(at, slot + SLOT))
    local r = word(record)
    for i = 0, RECORD / 4 - 1 do ram[r + i] = 0 end
    ram[r], ram[r + 1], ram[r + 2] = case.rs, case.rt, case.loaded or 0
end

local function checkCase(n, case)
    local r = word(RECORDS + n * RECORD)
    local traps = ram[r + 12]
    local actual = {
        v0 = ram[r + 3],
        path = ram[r + 4],
        SR = ram[r + 5],
        BPC = ram[r + 6],
        RGB = ram[r + 7],
        TRX = ram[r + 8],
        traps = traps,
        code = bit.band(bit.rshift(ram[r + 10], 2), 31),
        BT = bit.band(bit.rshift(ram[r + 10], 30), 1),
        CE = bit.band(bit.rshift(ram[r + 10], 28), 3),
        EPC = ram[r + 11],
    }
    local expected = { v0 = V0, path = 1, SR = case.SR or SR, BPC = BPC, RGB = RGB, TRX = TRX }
    expected.traps, expected.code, expected.BT, expected.CE, expected.EPC = 0, 0, 0, 0, 0
    for name, value in pairs(case.expected) do expected[name] = value end
    if expected.traps == 1 then expected.EPC = case.address end
    local wrong = {}
    for name, value in pairs(expected) do
        if actual[name] ~= value then
            wrong[#wrong + 1] = string.format('%s is %x instead of %x', name, tonumber(actual[name]), value)
        end
    end
    if #wrong == 0 then return true end
    print(string.format('case %d: %08x, rs %x, rt %x, %s known, load of %s: %s', n, case.opcode, case.rs, case.rt,
                        case.known or 'none', case.load or 'nothing', table.concat(wrong, ', ')))
    return false
end

local last = FIRST + #cases * SLOT
assert(last < RECORDS and RECORDS + (#cases + 1) * RECORD < 0x80200000)
local marker = word(RECORDS + #cases * RECORD)
local frames = 0
OddOpcodesVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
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
        registers.CP0.r[12] = 0xf0000000
        registers.GPR.n.s0, registers.GPR.n.s1 = BPC, RGB
        registers.GPR.n.s2, registers.GPR.n.s3 = TRX, SR
        registers.pc = FIRST
    elseif frames > 120 and ram[marker] == 0x600d then
        local traps, failures = 0, 0
        for i, case in ipairs(cases) do
            if not checkCase(i - 1, case) then failures = failures + 1 end
            traps = traps + ram[word(RECORDS + (i - 1) * RECORD) + 12]
        end
        print(string.format('%d cases, %d exceptions, %d failures', #cases, traps, failures))
        PCSX.quit((failures == 0 and traps > 0) and 0 or 1)
    elseif frames > 400 then
        print('the cases never finished')
        PCSX.quit(2)
    end
end)
