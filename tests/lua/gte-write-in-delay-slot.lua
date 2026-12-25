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

-- A GTE register write in the delay slot of a branch, with N = 0 to 2 nops at
-- the branch target before the register is used. Up to N = 1 the consoles still
-- use the old value (nugget's tests/gte/store-delay-branch). In the recompiler
-- the write and its use are in different blocks.
local ffi = require('ffi')

local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local OUT = 0x120000 / 4

-- the use, its result with the old value and with the new one
-- (the third one has another write in flight, from the block that uses it)
local USES = {
    { '    mfc2  $t2, $ir1', 0x100, 0x200 },
    { '    sqr\n    nop\n    nop\n    mfc2  $t2, $mac1', 0x10, 0x40 },
    { '    mtc2  $t1, $ir2\n    sqr\n    nop\n    nop\n    mfc2  $t2, $mac1', 0x10, 0x40, 0 },
}

local asm = {
    [[
    mfc0  $t1, $sr        # interrupts off, COP2 on
    nop
    li    $t2, -2
    and   $t1, $t1, $t2
    lui   $t2, 0x4000
    or    $t1, $t1, $t2
    mtc0  $t1, $sr
    nop
    nop
    lui   $s0, 0x8012
]],
}
local expected = {}
for _, use in ipairs(USES) do
    for n = 0, 2 do
        table.insert(asm, [[
    li    $t1, 0x100
    mtc2  $t1, $ir1
    mtc2  $zero, $mac1
    nop
    nop
    nop
    nop
    li    $t1, 0x200
    b     2
    mtc2  $t1, $ir1
    li    $t1, 0          # skipped. A branch to here would not end the block.
]] .. string.rep('    nop\n', n) .. use[1] .. '\n    nop\n    nop\n    sw    $t2, ' .. 4 * #expected .. '($s0)\n')
        table.insert(expected, n <= (use[4] or 1) and use[2] or use[3])
    end
end
table.insert(asm, '    li    $t1, 0x600d\n    sw    $t1, ' .. 4 * #expected .. '($s0)\n    b     -1\n    nop\n')

local frames = 0
GteDelaySlotListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 120 then
        PCSX.Assembler.New():parse(table.concat(asm)):compileToMemory(PCSX.getMemPtr(), 0x80100000, 0x80000000)
        for i = 0, #expected do ram[OUT + i] = 0 end
        PCSX.getRegisters().pc = 0x80100000
    elseif frames > 120 and ram[OUT + #expected] == 0x600d then
        local code = 0
        for i, value in ipairs(expected) do
            if ram[OUT + i - 1] ~= value then
                print(string.format('case %d: %x, not %x', i, ram[OUT + i - 1], value))
                code = 1
            end
        end
        PCSX.quit(code)
    elseif frames > 400 then
        PCSX.quit(2)
    end
end)
