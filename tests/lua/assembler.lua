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

TestAssembler = {}

local function words(text) return PCSX.Assembler.New():parse(text):compileToUint32Table(0x80100000) end

function TestAssembler:test_shift_by_immediate()
    lu.assertEquals(words('sll $t0, $t1, 3'), { 0x000940c0 })
    lu.assertEquals(words('srl $t0, 3'), { 0x000840c2 })
end

-- The variable shifts take the shift amount in rs.
function TestAssembler:test_shift_by_register()
    lu.assertEquals(words('sllv $t2, $t2, $t1'), { 0x012a5004 })
    lu.assertEquals(words('srlv $v0, $a0, $a1'), { 0x00a41006 })
    lu.assertEquals(words('srav $s0, $s1, $s2'), { 0x02518007 })
    lu.assertEquals(words('sllv $t0, $t1'), { 0x01284004 })
end

-- Like the GNU assembler: with two arguments, the first one gets the return address.
function TestAssembler:test_jalr()
    lu.assertEquals(words('jalr $s0'), { 0x0200f809 })
    lu.assertEquals(words('jalr $v1, $s0'), { 0x02001809 })
end

-- Instructions are unsigned, whatever their top bit.
function TestAssembler:test_words_are_unsigned() lu.assertEquals(words('lw $t0, 4($t1)'), { 0x8d280004 }) end

function TestAssembler:test_tabs()
    lu.assertEquals(words('\tlw\t$t0, 4($t1)\t# comment\n\tnop\n'), { 0x8d280004, 0 })
    lu.assertEquals(words('addu\t$t0,\t$t1,\t$t2'), { 0x012a4021 })
end

-- Registers by number, as in most listings, mfc0 above all
function TestAssembler:test_registers_by_number()
    lu.assertEquals(words('lw $8, 4($9)'), { 0x8d280004 })
    lu.assertEquals(words('mfc0 $t0, $12'), { 0x40086000 })
    lu.assertEquals(words('mtc0 $2, $12'), { 0x40826000 })
    lu.assertEquals(words('mfc2 $2, $9'), { 0x48024800 })
    lu.assertEquals(words('ctc2 $2, $31'), { 0x48c2f800 })
    lu.assertErrorMsgContains('32', words, 'move $32, $ra')
    lu.assertErrorMsgContains('32', words, 'mfc0 $t0, $32')
end

-- The names the disassembler gives
function TestAssembler:test_register_names()
    lu.assertEquals(words('mfc0 $t0, $Status'), { 0x40086000 })
    lu.assertEquals(words('mfc0 $t0, $BadVAddr'), { 0x40084000 })
    lu.assertEquals(words('addu $s8, $ra, $zero'), { 0x03e0f021 })
end

function TestAssembler:test_li()
    lu.assertEquals(words('li $t0, -1'), { 0x2408ffff })
    lu.assertEquals(words('li $t0, -0x8000'), { 0x24088000 })
    lu.assertEquals(words('li $t0, 0x8000'), { 0x34088000 })
    lu.assertEquals(words('li $t0, 0xffff'), { 0x3408ffff })
    lu.assertEquals(words('li $t0, -0x8001'), { 0x3c08ffff, 0x35087fff })
    lu.assertEquals(words('li $t0, 0x80010000'), { 0x3c088001 })
end

function TestAssembler:test_branches_on_a_comparison()
    lu.assertEquals(words('blt $t1, $t0, 2'), { 0x0128082a, 0x14200002 })
    lu.assertEquals(words('bltu $t1, $t0, 2'), { 0x0128082b, 0x14200002 })
    lu.assertEquals(words('bgt $t0, $t1, 2'), { 0x0128082a, 0x14200002 })
    lu.assertEquals(words('bgtu $t0, $t1, 2'), { 0x0128082b, 0x14200002 })
end

-- The left half is at the far end of the word.
function TestAssembler:test_unaligned_words()
    lu.assertEquals(words('ulw $t0, 4($t1)'), { 0x89280007, 0x99280004 })
    lu.assertEquals(words('usw $t0, 4($t1)'), { 0xa9280007, 0xb9280004 })
    lu.assertEquals(words('ulw $t0, -1($t1)'), { 0x89280002, 0x9928ffff })
    lu.assertEquals(words('usw $t0, 0xffff($t1)'), { 0xa9280002, 0xb928ffff })
    lu.assertEquals(words('usw $t0, 0x7ffc($t1)'), { 0xa9287fff, 0xb9287ffc })
    -- Three bytes further the offset would turn negative.
    lu.assertErrorMsgContains('out of range', words, 'ulw $t0, 0x7ffd($t1)')
    lu.assertErrorMsgContains('out of range', words, 'usw $t0, 0x7fff($t1)')
end

-- Labels: the high half goes through $at where the register can't hold it.
function TestAssembler:test_labels()
    PCSX.insertSymbol(0x80018000, 'asm_test_label')
    local ok, err = pcall(function()
        lu.assertEquals(words('la $t0, asm_test_label'), { 0x3c088002, 0x25088000 })
        lu.assertEquals(words('lw $t0, asm_test_label'), { 0x3c088002, 0x8d088000 })
        lu.assertEquals(words('sw $t0, asm_test_label'), { 0x3c018002, 0xac288000 })
        lu.assertEquals(words('swl $t0, asm_test_label'), { 0x3c018002, 0xa8288000 })
        lu.assertEquals(words('swr $t0, asm_test_label'), { 0x3c018002, 0xb8288000 })
        lu.assertEquals(words('lwl $t0, asm_test_label'), { 0x3c018002, 0x88288000 })
        lu.assertEquals(words('lwr $t0, asm_test_label'), { 0x3c018002, 0x98288000 })
        lu.assertEquals(words('ulw $t0, asm_test_label($t1)'), { 0x89288003, 0x99288000 })
        lu.assertEquals(words('usw $t0, asm_test_label($t1)'), { 0xa9288003, 0xb9288000 })
        lu.assertEquals(words('lwc2 $vxy0, asm_test_label($t1)'), { 0xc9208000 })
        lu.assertEquals(words('swc2 $sxy2, asm_test_label($t1)'), { 0xe92e8000 })
        lu.assertEquals(words('jal asm_test_label'), { 0x0c006000 })
    end)
    PCSX.removeSymbol('asm_test_label')
    if not ok then error(err, 0) end
end

-- The high half is the same for the whole word.
function TestAssembler:test_unaligned_word_at_a_label()
    PCSX.insertSymbol(0x80017ffe, 'asm_test_label')
    local ok, err = pcall(words, 'usw $t0, asm_test_label($t1)')
    PCSX.removeSymbol('asm_test_label')
    lu.assertFalse(ok)
    lu.assertStrContains(tostring(err), 'boundary')
end

function TestAssembler:test_jumps()
    lu.assertEquals(words('j 0x80010000'), { 0x08004000 })
    lu.assertEquals(words('jal 0x8fff0000'), { 0x0fffc000 })
    lu.assertEquals(words('jal 0x00010000'), { 0x0c004000 })
    -- In another 256MB
    lu.assertErrorMsgContains('range', words, 'j 0xbfc00000')
    lu.assertErrorMsgContains('multiple of 4', words, 'j 0x80010002')
end

-- What the hardware is given by the macros everybody uses: the lighting commands keep the light sums
-- above zero.
function TestAssembler:test_gte_lighting()
    local lm = { 'ncs', 'nct', 'nccs', 'ncct', 'ncds', 'ncdt', 'cc', 'cdp' }
    for _, op in ipairs(lm) do lu.assertEquals(bit.band(words(op)[1], 0x80400), 0x80400, op) end
    for _, op in ipairs({ 'rtps', 'rtpt', 'dpcs', 'dpct', 'dcpl', 'intpl' }) do
        lu.assertEquals(bit.band(words(op)[1], 0x80400), 0x80000, op)
    end
end
