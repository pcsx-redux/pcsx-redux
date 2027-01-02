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
-- Loads and stores that no device answers raise a data bus error. EPC is the instruction after the access, as on a
-- console that runs uncached code, or the branch in whose slot it is. Consoles take the one in the slot of a taken
-- branch later, at the target, which isn't emulated. Nothing is loaded or stored, BadVaddr stays, and the load just
-- before it lands.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local scratchpad = ffi.cast('uint32_t*', PCSX.getScratchPtr())
local BASE, HANDLER, FIRST, RECORDS = 0x80000000, 0x80100000, 0x80101000, 0x80180000
local SLOT, RECORD = 0x100, 0x40
local DONE = 0xc0 -- where every case ends, in its slot
local OLD, LOADED, BADV = 0x11111111, 0x00c3c3c0, 0x80180001

local function word(address) return (address - BASE) / 4 end

-- Writes code at an address, and returns the address following it.
local function emit(address, code)
    local words = PCSX.Assembler.New():parse(code):compileToUint32Table(address)
    for i, v in ipairs(words) do ram[word(address) + i - 1] = v end
    return address + 4 * #words
end

local ops = {
    lb = 0x20,
    lh = 0x21,
    lwl = 0x22,
    lw = 0x23,
    lbu = 0x24,
    lhu = 0x25,
    lwr = 0x26,
    lwc2 = 0x32,
    sb = 0x28,
    sh = 0x29,
    swl = 0x2a,
    sw = 0x2b,
    swr = 0x2e,
    swc2 = 0x3a,
}
local partial = { lwl = true, lwr = true, swl = true, swr = true }
-- What the opcodes make of MEMORY and of $v0 = OLD. SWC2 stores a GTE register, and LWC2 loads one.
local MEMORY = 0x81c2d384
local loads = {
    lb = 0xffffff84,
    lbu = 0x84,
    lh = 0xffffd384,
    lhu = 0xd384,
    lw = MEMORY,
    lwl = 0x84111111,
    lwr = MEMORY,
    lwc2 = OLD,
}
local stores = { sb = 0x81c2d311, sh = 0x81c21111, sw = OLD, swl = 0x81c2d311, swr = OLD }
local taken, untaken = 0x10000008, 0x14000008 -- b, bnez $0

local cases = {}
for name in pairs(ops) do
    for _, address in ipairs { 0x1f800400, 0x9f800ffc, 0xbf800000, 0x1f801200, 0x80800000, 0xa0ffffc0, 0xbfc80000 } do
        for _, loaded in ipairs { false, true } do
            for _, before in ipairs { false, 'load', 'block', taken, untaken } do
                cases[#cases + 1] = { op = name, address = address, loaded = loaded, before = before }
                if partial[name] and address == 0x80800000 then
                    for offset = 1, 3 do
                        cases[#cases + 1] = { op = name, address = address + offset, loaded = loaded, before = before }
                    end
                end
            end
        end
    end
    -- RAM and the scratchpad answer.
    for _, segment in ipairs { BASE, 0x1f800000, 0xa0400000 } do
        for _, loaded in ipairs { false, true } do
            cases[#cases + 1] = { op = name, segment = segment, loaded = loaded, answers = true }
        end
    end
end

-- The ROM ends where the window set at 1F801010h does: 256KB here.
local ROM_WINDOW = 0xbf801010
for _, address in ipairs { 0xbfc40000, 0x9fc7fffc } do
    for _, loaded in ipairs { false, true } do
        cases[#cases + 1] = { op = 'lw', address = address, loaded = loaded, romWindow = 0x0012243f }
        cases[#cases + 1] = { op = 'lw', address = address, loaded = loaded, romWindow = 0x0012243f, again = true }
        cases[#cases + 1] = { op = 'lw', address = address, loaded = loaded, answers = true }
    end
end

-- On a 16-bit bus without auto increment, a word from the ROM is its first byte twice. The store that sets this is in
-- the same block as the load. Its address comes from memory, as a store to a constant one of these ends the block.
for _, loaded in ipairs { false, true } do
    cases[#cases + 1] = { op = 'lw', address = 0xbfc00000, loaded = loaded, romWindow = 0x0013143f, answers = true }
end

local scratchpadCases = 0
local function buildCase(n, case)
    local slot, record = FIRST + n * SLOT, RECORDS + 0x100 + n * RECORD
    local at = slot
    local function store(address, value)
        return string.format('li $t0, %d\nli $t1, %d\nsw $t1, 0($t0)', address, value)
    end
    if case.segment == 0x1f800000 then
        case.address = case.segment + 0x200 + scratchpadCases * 4
        scratchpadCases = scratchpadCases + 1
        scratchpad[(case.address - 0x1f800000) / 4] = MEMORY
    elseif case.segment then
        case.address = case.segment + record + 0x38 - BASE
    end
    if case.romWindow and case.answers then
        at = emit(at, string.format('li $fp, %d\nli $t1, %d\nlw $t0, 0x1c($fp)\nnop\nsw $t1, 0($t0)', record,
                                    case.romWindow))
    elseif case.romWindow and not case.again then
        at = emit(at, store(ROM_WINDOW, case.romWindow))
    end
    if case.again then at = emit(at, 'li $t7, 1\nb 2\nnop\nnop') end
    local start = at
    at = emit(at, string.format([[
        li    $fp, %d
        li    $s7, %d
        %s
        li    $v0, %d
        li    $v1, 0
    ]], record, slot + DONE, case.loaded and 'lw $a0, 4($fp)' or 'li $a0, ' .. case.address, OLD))
    if case.before == 'load' then
        at = emit(at, 'lw $v0, 8($fp)')
    elseif case.before == 'block' then
        -- The load is in the slot of a branch, so the access starts a block with it in flight. A branch to what
        -- follows its slot would not end one.
        at = emit(at, 'b 2\nlw $v0, 8($fp)\nnop')
    elseif case.before then
        ram[word(at)] = case.before
        at = at + 4
    end
    ram[word(at)] = bit.bor(bit.lshift(ops[case.op], 26), 0x00820000) -- $v0 or $2, 0($a0)
    case.access = at
    if case.again then
        -- The window ends before the load only when the same code runs again.
        at = emit(at + 4, 'addiu $v1, $v1, 1\nxori $t9, $zero, 0\nbeq $t7, $zero, 3\nli $t7, 0\nb 3\nnop\njr $s7\nnop')
        at = emit(at, store(ROM_WINDOW, case.romWindow))
        at = emit(at, string.format('b %d\nnop', (start - at - 4) / 4)) - 4
    end
    at = emit(at + 4, 'addiu $v1, $v1, 1\nxori $t9, $zero, 0\nb 7\nnop\nnop\nnop\nnop\nnop\nnop\nnop')
    at = emit(at, 'jr $s7\naddiu $v1, $v1, 1')
    assert(at <= slot + DONE)
    at = emit(slot + DONE, 'sw $v0, 0x0c($fp)\nsw $v1, 0x10($fp)\nsw $t7, 0x18($fp)\n' ..
                  store(ROM_WINDOW, PCSX.getMemoryAsFile():readU32At(0x1f801010)))
    emit(at, string.format('b %d\nnop', (slot + SLOT - at - 4) / 4))
    local r = word(record)
    for i = 0, RECORD / 4 - 1 do ram[r + i] = 0 end
    ram[r + 1] = case.address
    ram[r + 2] = LOADED
    ram[r + 7] = ROM_WINDOW
    ram[r + 14] = MEMORY
end

local function checkCase(n, case)
    local r = word(RECORDS + 0x100 + n * RECORD)
    local cause = ram[r + 10]
    local actual = {
        v0 = ram[r + 3],
        ran = ram[r + 4] ~= 0 and 1 or 0,
        traps = ram[r + 12],
        firstRun = ram[r + 6],
        code = bit.band(bit.rshift(cause, 2), 31),
        CE = bit.band(bit.rshift(cause, 28), 3),
        BD = bit.rshift(cause, 31),
        BT = bit.band(bit.rshift(cause, 30), 1),
        EPC = ram[r + 11],
        BadVAddr = ram[r + 13],
    }
    local expected
    if case.answers then
        expected = { ran = 1, traps = 0, v0 = case.segment and (loads[case.op] or OLD) }
        if case.romWindow then
            expected.v0 = 0xff00ff00 + PCSX.getMemoryAsFile():readU8At(0x1fc00000) * 0x10001
        end
        if case.segment == 0x1f800000 then
            actual.memory = scratchpad[(case.address - 0x1f800000) / 4]
        else
            actual.memory = ram[r + 14]
        end
        expected.memory = case.op ~= 'swc2' and case.segment and (stores[case.op] or MEMORY) or nil
    else
        local slot = type(case.before) == 'number'
        expected = {
            v0 = (case.before == 'load' or case.before == 'block') and LOADED or OLD,
            ran = 0,
            traps = 1,
            code = 7,
            CE = 2,
            BD = slot and 1 or 0,
            BT = case.before == taken and 1 or 0,
            EPC = case.access + (slot and -4 or 4),
            BadVAddr = BADV,
            firstRun = case.again and 0 or nil,
        }
    end
    local wrong = {}
    for name, value in pairs(expected) do
        if actual[name] ~= value then
            wrong[#wrong + 1] = string.format('%s is %x instead of %x', name, tonumber(actual[name]), value)
        end
    end
    if #wrong == 0 then return true end
    local before = type(case.before) == 'number' and string.format('%08x', case.before) or case.before
    print(string.format('case %d, %s %08x, loaded %s, before %s: %s', n, case.op, case.address, case.loaded, before,
                        table.concat(wrong, ', ')))
    return false
end

local last = FIRST + #cases * SLOT
assert(last < RECORDS)
local marker = word(RECORDS + 0x100 + #cases * RECORD)
local frames = 0
local done = false
DataFaultsPause = PCSX.Events.createEventListener('ExecutionFlow::Pause',
                                                  function() if not done then PCSX.quit(3) end end)
DataFaultsVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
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
        emit(last, 'li $fp, ' .. RECORDS + 0x100 + #cases * RECORD .. '\nli $t0, 0x600d\nsw $t0, 0($fp)\nb -1\nnop')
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
