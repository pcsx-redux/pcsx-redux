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
-- Code run through KSEG1 is fetched from memory every time, so it sees each store made to it. The same
-- code run through KSEG0 keeps running what the i-cache holds. Vib-Ribbon patches a branch out of
-- SpuSetTransferStartAddr, then calls it through KSEG1, without flushing anything.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local BASE, MAIN, RESULTS = 0x80000000, 0x80100000, 0x80110000
-- Far enough apart, and from MAIN, that none of them shares an i-cache line with another.
local PATCHED, UNCACHED, SELF, LINK = 0x80100800, 0x80100880, 0x80100900, 0x80100a00

local function word(address) return (address - BASE) / 4 end
local function encode(code, address) return PCSX.Assembler.New():parse(code):compileToUint32Table(address or MAIN) end
local function emit(address, code)
    for i, v in ipairs(encode(code, address)) do ram[word(address) + i - 1] = v end
end

local main, expected, names = {}, {}, {}
local function add(code) main[#main + 1] = code end
-- Runs a routine through KSEG0 or KSEG1, and records its $v0.
local function call(name, address, value)
    add(string.format('li $t0, %d\njalr $t0\nnop\nsw $v0, %d($s0)\n', address, #expected * 4))
    expected[#expected + 1], names[#names + 1] = value, name
end
local function store(address, code)
    add(string.format('li $t0, %d\nli $t1, %d\nsw $t1, 0($t0)\n', address, encode(code)[1]))
end
local function uncached(address) return address + 0x20000000 end

-- Every routine starts with instructions of its own, so the patched word isn't where a block starts.
local routine = [[
    li    $v0, 1
    nop
    nop
    addiu $v0, $v0, 0x10
    jr    $ra
    nop
]]

call('cached, before the store', PATCHED, 0x11)
store(PATCHED + 12, 'addiu $v0, $v0, 0x20')
call('uncached, after the store', uncached(PATCHED), 0x21)
call('cached, after the store', PATCHED, 0x11)

call('never cached, before the store', uncached(UNCACHED), 0x11)
for i = 2, 4 do
    store(UNCACHED + 12, string.format('addiu $v0, $v0, %d', i * 0x10))
    call('never cached, after store ' .. i - 1, uncached(UNCACHED), i * 0x10 + 1)
end
store(uncached(UNCACHED) + 12, 'addiu $v0, $v0, 0x50')
call('never cached, after a store through KSEG1', uncached(UNCACHED), 0x51)

-- This one stores to an address it is given, which is further down in its own code.
add(string.format('li $a0, %d\nli $a1, %d\n', SELF + 44, encode('addiu $v0, $v0, 0x20')[1]))
call('uncached, storing ahead of itself', uncached(SELF), 0x21)
add(string.format('li $a1, %d\n', encode('addiu $v0, $v0, 0x30')[1]))
call('uncached, storing ahead of itself again', uncached(SELF), 0x31)

-- A call links to the segment it is made from, whichever segment the code ran from first.
call('return address through KSEG0', LINK, LINK + 12)
call('return address through KSEG1', uncached(LINK), uncached(LINK) + 12)

local marker = word(RESULTS) + #expected
local frames = 0
UncachedCodeVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 120 then
        emit(PATCHED, routine)
        emit(UNCACHED, routine)
        emit(SELF, 'li $v0, 1\nsw $a1, 0($a0)\n' .. string.rep('nop\n', 9) .. 'addiu $v0, $v0, 0x10\njr $ra\nnop\n')
        emit(LINK, 'move $t2, $ra\nbal 1\nnop\nmove $v0, $ra\njr $t2\nnop\n')
        emit(MAIN, 'li $s0, ' .. RESULTS .. '\n' .. table.concat(main) ..
                 string.format('li $t0, 0x600d\nsw $t0, %d($s0)\nb -1\nnop\n', #expected * 4))
        for i = 0, #expected do ram[word(RESULTS) + i] = 0 end
        PCSX.invalidateCache()
        local registers = PCSX.getRegisters()
        registers.CP0.r[12] = 0
        registers.pc = MAIN
    elseif frames > 120 and ram[marker] == 0x600d then
        local failures = 0
        for i, value in ipairs(expected) do
            local actual = ram[word(RESULTS) + i - 1]
            if actual ~= value then
                failures = failures + 1
                print(string.format('%s: %x instead of %x', names[i], actual, value))
            end
        end
        print(string.format('%d calls, %d failures', #expected, failures))
        PCSX.quit(failures == 0 and 0 or 1)
    elseif frames > 400 then
        print('the calls never finished')
        PCSX.quit(2)
    end
end)
