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
-- Where the CPU can run code from. A jump to an address nothing answers, or into the scratchpad, raises an instruction
-- bus error, with EPC at the target. A jump to an address that is not word aligned raises an address error there. Code
-- in RAM runs through any of its mirrors. The expected values are those of nugget's cpu/fetch-map and
-- cpu/exception-state tests, which pass on consoles.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local BASE, HANDLER, FIRST, RECORDS, TARGET = 0x80000000, 0x80100000, 0x80101000, 0x80180000, 0x80140000
local SLOT, RECORD = 0x100, 0x40
local DONE = 0xc0 -- where every case ends, in its slot
local LOADED, BADV = 0x00c3c3c0, 0x80180001

local function word(address) return (address - BASE) / 4 end

-- Writes code at an address, and returns the address following it.
local function emit(address, code)
    local words = PCSX.Assembler.New():parse(code):compileToUint32Table(address)
    for i, v in ipairs(words) do ram[word(address) + i - 1] = v end
    return address + 4 * #words
end

local cases = {}
for _, segment in ipairs { 0, 0x80000000, 0xa0000000 } do
    for _, mirror in ipairs { 0, 0x200000, 0x400000, 0x600000 } do
        cases[#cases + 1] = { target = TARGET - BASE + segment + mirror, runs = true }
    end
    for _, address in ipairs {
        0x00800000, 0x00940000, 0x10000000, 0x1f800000, 0x1f8003f8, 0x1f800400, 0x1f804000, 0x1f900000, 0x1fc80000,
        0x1fe00000,
    } do cases[#cases + 1] = { target = address + segment } end
end
for _, address in ipairs { 0x20140000, 0x40140000, 0x60140000, 0xc0000000, 0xc0001000, 0xd0000000, 0xfffe0000 } do
    cases[#cases + 1] = { target = address }
end
for _, segment in ipairs { 0, 0x80000000, 0xa0000000 } do
    for offset = 1, 3 do cases[#cases + 1] = { target = TARGET - BASE + segment + offset, code = 4 } end
end
cases[#cases + 1] = { target = 0x1f800002, code = 4 }
-- Code that runs off the end of RAM. The case writes the last word before it jumps there.
local END, LAST = 0x00800000, 0xa01ffffc
local lastLoad, taken, untaken = 0x8fc20008, 0x10000004, 0x14000004 -- lw $v0, 8($fp), b, bnez $0
cases[#cases + 1] = { target = 0x807ffffc, last = lastLoad, epc = 0x80000000 + END, v0 = LOADED }
cases[#cases + 1] = { target = 0xa07ffffc, last = lastLoad, epc = 0xa0000000 + END, v0 = LOADED }
cases[#cases + 1] = { target = 0xa07ffffc, last = taken, epc = 0xa07ffffc, BD = 1, BT = 1 }
cases[#cases + 1] = { target = 0xa07ffffc, last = untaken, epc = 0xa07ffffc, BD = 1 }
-- RAM_SIZE for 2 MB, where the mirrors end earlier.
for i = 1, 2 do cases[#cases + 1] = { target = 0x80340000, ramSize = 0x888 } end
cases[#cases + 1] = { target = 0x80140000, ramSize = 0x888, runs = true }
-- Once more with JALR and an address the recompilers don't know when they compile the jump.
for i = 1, #cases do cases[#cases + 1] = setmetatable({ loaded = true }, { __index = cases[i] }) end

-- The target's fetch is the delay slot of a branch in the jump's own slot.
for _, branch in ipairs { taken, untaken } do
    local BT = branch == taken and 1 or 0
    cases[#cases + 1] = { target = TARGET + 2, code = 4, slot = branch, BD = 1, BT = BT }
    cases[#cases + 1] = { target = 0x1f800000, slot = branch, BD = 1, BT = BT }
    cases[#cases + 1] = { target = 0x80800000, slot = branch, BD = 1, BT = BT }
end

local function buildCase(n, case)
    local slot, record = FIRST + n * SLOT, RECORDS + n * RECORD
    -- The load in the delay slot arrives before the handler starts.
    local at = slot
    local function store(address, value)
        return string.format('li $t0, %d\nli $t1, %d\nsw $t1, 0($t0)', address, value)
    end
    if case.last then at = emit(at, store(LAST, case.last)) end
    if case.ramSize then at = emit(at, store(0xbf801060, case.ramSize)) end
    at = emit(at, string.format([[
        li    $fp, %d
        li    $s7, %d
        %s
        li    $v0, 0
        li    $v1, 0
        li    $ra, 0
        %s
        lw    $v1, 8($fp)
    ]], record, slot + DONE, case.loaded and 'lw $a0, 4($fp)' or 'li $a0, ' .. case.target,
                                case.loaded and 'jalr $a0' or 'jr $a0'))
    case.link = case.loaded and at or 0
    if case.slot then ram[word(at - 4)], case.epc = case.slot, at - 4 end
    assert(at <= slot + DONE)
    at = emit(slot + DONE, 'sw $v0, 0x0c($fp)\nsw $v1, 0x10($fp)\nsw $ra, 0x14($fp)\n' .. store(0xbf801060, 0xb88))
    emit(at, string.format('b %d\nnop', (slot + SLOT - at - 4) / 4))
    local r = word(record)
    for i = 0, RECORD / 4 - 1 do ram[r + i] = 0 end
    ram[r + 1] = case.target
    ram[r + 2] = LOADED
end

local badv = BADV
local function checkCase(n, case)
    local r = word(RECORDS + n * RECORD)
    local cause = ram[r + 10]
    local actual = {
        v0 = ram[r + 3],
        v1 = ram[r + 4],
        ra = ram[r + 5],
        traps = ram[r + 12],
        code = bit.band(bit.rshift(cause, 2), 31),
        BD = bit.rshift(cause, 31),
        BT = bit.band(bit.rshift(cause, 30), 1),
        EPC = ram[r + 11],
        BadVAddr = ram[r + 13],
    }
    local expected = {
        v0 = 1,
        v1 = case.slot and 0 or LOADED,
        ra = case.link,
        traps = 0,
        code = 0,
        BD = 0,
        BT = 0,
        EPC = 0,
        BadVAddr = 0,
    }
    if not case.runs then
        expected.v0, expected.traps, expected.code = case.v0 or 0, 1, case.code or 6
        expected.EPC, expected.BD, expected.BT = case.epc or case.target, case.BD or 0, case.BT or 0
        -- A bus error leaves it alone, so it is still the target of the last address error.
        if case.code == 4 then badv = case.target end
        expected.BadVAddr = badv
    end
    local wrong = {}
    for name, value in pairs(expected) do
        if actual[name] ~= value then
            wrong[#wrong + 1] = string.format('%s is %x instead of %x', name, tonumber(actual[name]), value)
        end
    end
    if #wrong == 0 then return true end
    print(string.format('case %d, %08x: %s', n, case.target, table.concat(wrong, ', ')))
    return false
end

local last = FIRST + #cases * SLOT
assert(last < TARGET)
local marker = word(RECORDS + #cases * RECORD)
local frames = 0
local done = false
-- A recompiler that can't go on resets and pauses.
FetchFaultsPause = PCSX.Events.createEventListener('ExecutionFlow::Pause',
                                                   function() if not done then PCSX.quit(3) end end)
FetchFaultsVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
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
        emit(TARGET, 'jr $s7\nli $v0, 1')
        for i, case in ipairs(cases) do buildCase(i - 1, case) end
        emit(last, 'li $fp, ' .. RECORDS + #cases * RECORD .. '\nli $t0, 0x600d\nsw $t0, 0($fp)\nb -1\nnop')
        ram[marker] = 0
        -- The kernel's own handler has been running from there.
        PCSX.invalidateCache()
        local registers = PCSX.getRegisters()
        registers.CP0.r[8] = BADV
        registers.CP0.r[12] = 0x40000000
        registers.pc = FIRST
    elseif frames > 120 and ram[marker] == 0x600d then
        local failures = 0
        for i, case in ipairs(cases) do if not checkCase(i - 1, case) then failures = failures + 1 end end
        print(string.format('%d cases, %d failures', #cases, failures))
        done = true
        PCSX.quit(failures == 0 and 0 or 1)
    elseif frames > 400 then
        print('the cases never finished')
        done = true
        PCSX.quit(2)
    end
end)
