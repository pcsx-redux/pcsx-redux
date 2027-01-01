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
-- With 8MB of RAM, RAM_SIZE decides whether the second 2MB repeat the first or hold memory of their own.
-- Code compiled before it changes has to follow: both the instructions it was compiled from and the data
-- it reads at addresses known in advance.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local BASE, MAIN, RESULTS = 0x80000000, 0x80100000, 0x80110000
local DATA, LOAD, SWITCH, MIRROR = 0x80120000, 0x80100800, 0x80100900, 0x200000
-- Starts in the last two words of the first 2MB, and goes on in the next.
local ACROSS = 0x801ffff8
local MIRRORED, SEPARATE = 0x0a88, 0x0b88

local function word(address) return (address - BASE) / 4 end
local function emit(address, code)
    local words = PCSX.Assembler.New():parse(code):compileToUint32Table(address)
    for i, v in ipairs(words) do ram[word(address) + i - 1] = v end
end

local main, expected, names = {}, {}, {}
local function add(...) main[#main + 1] = string.format(...) end
local function call(name, address, value)
    add('li $t0, %d\njalr $t0\nnop\nsw $v0, %d($s0)\n', address, #expected * 4)
    expected[#expected + 1], names[#names + 1] = value, name
end
local function ramSize(value) add('li $t0, 0xbf801060\nli $t1, %d\nsw $t1, 0($t0)\nnop\n', value) end

for i = 1, 2 do
    ramSize(MIRRORED)
    call('data, mirrored ' .. i, LOAD, 0x1111)
    call('uncached code, mirrored ' .. i, ACROSS + 0x20000000, 0x11)
    call('cached code, mirrored ' .. i, ACROSS, 0x11)
    ramSize(SEPARATE)
    call('data, separate ' .. i, LOAD, 0x2222)
    call('uncached code, separate ' .. i, ACROSS + 0x20000000, 0x21)
end

ramSize(MIRRORED)
call('data, in the routine that sets RAM_SIZE', SWITCH, 0x2222)
ramSize(MIRRORED)
call('data, mirrored again', LOAD, 0x1111)
-- A halfword store changes the register, and the word store after it moves the memory.
add('li $t0, 0xbf801060\nli $t1, %d\nsh $t1, 0($t0)\nnop\n', SEPARATE)
ramSize(SEPARATE)
call('data, after a halfword and a word store', LOAD, 0x2222)

local marker = word(RESULTS) + #expected
local frames = 0
RamRemapVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 120 then
        emit(LOAD, string.format('lui $t2, 0x%x\nlw $v0, 0($t2)\nnop\njr $ra\nnop\n', bit.rshift(DATA + MIRROR, 16)))
        emit(SWITCH,
             string.format('lui $t0, 0xbf80\nli $t1, %d\nsw $t1, 0x1060($t0)\nlui $t2, 0x%x\nlw $v0, 0($t2)\nnop\n' ..
                               'jr $ra\nnop\n', SEPARATE, bit.rshift(DATA + MIRROR, 16)))
        emit(ACROSS, 'li $v0, 1\nnop\n')
        emit(BASE, 'addiu $v0, $v0, 0x10\njr $ra\nnop\n')
        emit(BASE + MIRROR, 'addiu $v0, $v0, 0x20\njr $ra\nnop\n')
        ram[word(DATA)], ram[word(DATA + MIRROR)] = 0x1111, 0x2222
        emit(MAIN, string.format('li $s0, %d\n', RESULTS) .. table.concat(main) ..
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
