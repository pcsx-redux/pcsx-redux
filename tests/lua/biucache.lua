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
-- BIU_CONFIG (0xfffe0130) is decoded by its bits: IS1 (bit 11) with TAG (bit 2) set, or with DS
-- (bit 7) clear, is a cache maintenance configuration, and while it is in place COP0 SR.IsC decides
-- whether a store reaches RAM.
local lu = require 'luaunit'
local ffi = require 'ffi'

TestBIUCache = {}

local CODE = 0x80100000
local UNCACHED = 0xa0100000
local PROBE = 0x80180000

local function ram8(addr) return ffi.cast('uint8_t*', PCSX.getMemPtr() + (addr - 0x80000000)) end

local function ram32(addr) return ffi.cast('uint32_t*', PCSX.getMemPtr() + (addr - 0x80000000)) end

local function assemble(addr, code) PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000) end

local function writeLutMapped() return ffi.cast('void**', PCSX.getWriteLUT())[0x8000] ~= nil end

local function interpreter()
    assemble(CODE, '    jr    $ra\n    nop\n')
    local ok, err = pcall(PCSX.callGuest, { pc = CODE })
    if ok then return true end
    lu.assertStrContains(tostring(err), 'needs the interpreter')
    return false
end

-- Writes a0 to BIU_CONFIG, sets SR to a1, runs the store in a2's place, clears SR, then puts
-- BIU_CONFIG back to 1e988h. Runs uncached, as a flush routine does.
local function isolatedStore(store)
    assemble(CODE, [[
        mfc0  $t0, $sr
        mtc0  $zero, $sr
        lui   $t1, 0xfffe
        sw    $a0, 0x130($t1)
        mtc0  $a1, $sr
        nop
        ]] .. store .. [[

        mtc0  $zero, $sr
        nop
        lui   $t2, 0x0001
        ori   $t2, $t2, 0xe988
        sw    $t2, 0x130($t1)
        mtc0  $t0, $sr
        jr    $ra
        nop
    ]])
end

-- ps1-bare-metal's flushCache() ORs TAG and IS1 into the running 1e988h, leaving DS set.
-- The recompilers store to RAM through the write LUT without calling back, so it has to empty.
function TestBIUCache:test_tag_mode_with_ds_set_empties_the_write_lut()
    if not interpreter() then lu.skip('needs the interpreter') end
    assemble(CODE, [[
        lui   $t1, 0xfffe
        sw    $a0, 0x130($t1)
        jr    $ra
        nop
    ]])
    lu.assertEquals(PCSX.callGuest({ pc = UNCACHED, args = { 0x1e988 } }).status, 'returned')
    lu.assertTrue(writeLutMapped())
    lu.assertEquals(PCSX.callGuest({ pc = UNCACHED, args = { 0x1e98c } }).status, 'returned')
    local mapped = writeLutMapped()
    lu.assertEquals(PCSX.callGuest({ pc = UNCACHED, args = { 0x1e988 } }).status, 'returned')
    lu.assertFalse(mapped)
    lu.assertTrue(writeLutMapped())
end

-- With IsC set, sub-word stores and stores through KSEG1 don't reach RAM either.
function TestBIUCache:test_isolated_stores_skip_ram_with_ds_set()
    if not interpreter() then lu.skip('needs the interpreter') end
    for _, case in ipairs({
        { 'sb    $a2, 0($a3)', PROBE }, { 'sh    $a2, 0($a3)', PROBE }, { 'sw    $a2, 0($a3)', PROBE + 0x20000000 },
    }) do
        ram32(PROBE)[0] = 0x11223344
        isolatedStore(case[1])
        local r = PCSX.callGuest { pc = UNCACHED, args = { 0x1e98c, 0x10000, 0xaabbccdd, case[2] } }
        lu.assertEquals(r.status, 'returned')
        lu.assertEquals(ram32(PROBE)[0], 0x11223344, case[1])
    end
end

-- The same BIU values with IsC clear leave RAM reachable.
function TestBIUCache:test_stores_reach_ram_with_isc_clear()
    if not interpreter() then lu.skip('needs the interpreter') end
    for _, biu in ipairs({ 0, 0x800, 0x804, 0x1e90c, 0x1e98c }) do
        ram32(PROBE)[0] = 0x11223344
        isolatedStore('sw    $a2, 0($a3)')
        local r = PCSX.callGuest { pc = UNCACHED, args = { biu, 0, 0xaabbccdd, PROBE } }
        lu.assertEquals(r.status, 'returned')
        lu.assertEquals(ram32(PROBE)[0], 0xaabbccdd, string.format('%x', biu))
        ram8(PROBE)[0] = 0
        isolatedStore('sb    $a2, 0($a3)')
        r = PCSX.callGuest { pc = UNCACHED, args = { biu, 0, 0xaabbccdd, PROBE } }
        lu.assertEquals(ram8(PROBE)[0], 0xdd, string.format('%x', biu))
    end
end

-- The tag store itself goes to the i-cache, not to RAM.
function TestBIUCache:test_tag_store_with_ds_set_skips_ram()
    if not interpreter() then lu.skip('needs the interpreter') end
    ram32(PROBE)[0] = 0x11223344
    isolatedStore('sw    $a2, 0($a3)')
    local r = PCSX.callGuest { pc = UNCACHED, args = { 0x1e98c, 0x10000, 0, PROBE } }
    lu.assertEquals(r.status, 'returned')
    lu.assertEquals(ram32(PROBE)[0], 0x11223344)
end

-- callGuest drops the i-cache on every call, so a sequence of isolated accesses runs as one
-- guest routine. Each step is { biu, sr, op, value, addr }; op is sw, sh, sb or lw. Returns what
-- each step's lw read, saved uncached after BIU_CONFIG is back to 1e988h.
local RESULTS = 0x801c0000

local function li(reg, value)
    return string.format('        lui   %s, 0x%x\n        ori   %s, %s, 0x%x\n', reg, (value >> 16) & 0xffff, reg, reg,
                         value & 0xffff)
end

local function isolatedSequence(steps)
    local asm = '        mfc0  $t0, $sr\n        mtc0  $zero, $sr\n        lui   $t1, 0xfffe\n' .. li('$t6', 0x1e988) ..
                    li('$t7', RESULTS + 0x20000000)
    for i, step in ipairs(steps) do
        local biu, sr, op, value, addr = step[1], step[2], step[3], step[4], step[5]
        local access = op:sub(1, 1) == 'l' and string.format('        %s    $v0, 0($t5)\n        nop\n', op) or
                           string.format('        %s    $t4, 0($t5)\n', op)
        asm = asm .. li('$t2', biu) .. li('$t3', sr) .. li('$t4', value) .. li('$t5', addr) ..
                  '        move  $v0, $zero\n        sw    $t2, 0x130($t1)\n        mtc0  $t3, $sr\n        nop\n' ..
                  access .. '        mtc0  $zero, $sr\n        nop\n        sw    $t6, 0x130($t1)\n' ..
                  string.format('        sw    $v0, %d($t7)\n', (i - 1) * 4)
    end
    asm = asm .. '        mtc0  $t0, $sr\n        jr    $ra\n        nop\n'
    assemble(CODE, asm)
    lu.assertEquals(PCSX.callGuest({ pc = UNCACHED }).status, 'returned')
    local results = {}
    for i = 1, #steps do results[i] = ram32(RESULTS)[i - 1] end
    return results
end

local ISC = 0x10000
local function tagWrite(addr, value) return { 0x1e90c, ISC, 'sw', value, addr } end
local function tagRead(addr) return { 0x1e90c, ISC, 'lw', 0, addr } end
local function codeWrite(addr, value) return { 0x1e908, ISC, 'sw', value, addr } end
local function codeRead(addr) return { 0x1e908, ISC, 'lw', 0, addr } end

-- The expectations below are what nugget tests/cpu/bcc-store reads on silicon.

-- Under the running 1e988h, an isolated sw lands in the code word and leaves RAM and the tag alone.
function TestBIUCache:test_isolated_store_under_running_config_reaches_the_code_word()
    if not interpreter() then lu.skip('needs the interpreter') end
    ram32(PROBE)[0] = 0x11223344
    local r = isolatedSequence {
        tagWrite(PROBE, 0), codeWrite(PROBE, 0xdeadbee5), { 0x1e988, ISC, 'sw', 0x55aa55a5, PROBE }, codeRead(PROBE),
        tagRead(PROBE),
    }
    lu.assertEquals(ram32(PROBE)[0], 0x11223344)
    lu.assertEquals(r[4], 0x55aa55a5)
    lu.assertEquals(r[5], 0x10)
end

-- The expectations below are what nugget tests/cpu/spad-isc and tests/cpu/isc-bus read on silicon.

-- Under the running 1e988h, an isolated sh or sb replaces the whole code word with the register.
function TestBIUCache:test_isolated_sub_word_store_under_running_config_writes_the_whole_word()
    if not interpreter() then lu.skip('needs the interpreter') end
    for _, addr in ipairs({ PROBE, PROBE - 0x80000000 }) do
        for _, op in ipairs({ 'sh', 'sb' }) do
            ram32(PROBE)[0] = 0x11223344
            local r = isolatedSequence {
                tagWrite(PROBE, 0), codeWrite(PROBE, 0xdeadbee5), { 0x1e988, ISC, op, 0x55aa55a5, addr },
                codeRead(PROBE),
            }
            local what = string.format('%x %s', addr, op)
            lu.assertEquals(r[4], 0x55aa55a5, what)
            lu.assertEquals(ram32(PROBE)[0], 0x11223344, what)
        end
    end
end

-- Under the running 1e988h, an isolated load returns the code word, lh and lb its low lanes. That is
-- SCPH-1000, 1001 and 5501; SCPH-7001 and 9002 AND the low half with the scratchpad word.
function TestBIUCache:test_isolated_load_under_running_config_reads_the_code_word()
    if not interpreter() then lu.skip('needs the interpreter') end
    ram32(PROBE)[0] = 0x11223344
    local r = isolatedSequence {
        codeWrite(PROBE, 0xc0de8085), { 0x1e988, ISC, 'lw', 0, PROBE }, { 0x1e988, ISC, 'lh', 0, PROBE },
        { 0x1e988, ISC, 'lb', 0, PROBE },
    }
    lu.assertEquals(r[2], 0xc0de8085)
    lu.assertEquals(r[3], 0xffff8085)
    lu.assertEquals(r[4], 0xffffff85)
end

-- With IsC set, an address outside RAM reaches the i-cache word its bits 11-2 pick, upper bits
-- ignored, under the running configuration and in code mode alike.
function TestBIUCache:test_isolated_access_outside_ram_reaches_the_code_word()
    if not interpreter() then lu.skip('needs the interpreter') end
    for _, addr in ipairs({ 0x1f801404, 0x1f800414, 0x20000428, 0xc000043c, 0x00800440, 0xfffe0464 }) do
        for _, biu in ipairs({ 0x1e988, 0x1e908 }) do
            local ram = PROBE + (addr & 0xffc)
            local r = isolatedSequence {
                codeWrite(ram, 0), { biu, ISC, 'sb', 0x55aa55a5, addr }, codeRead(ram), codeWrite(ram, 0xcd00f101),
                { biu, ISC, 'lw', 0, addr },
            }
            local what = string.format('%x %x', addr, biu)
            lu.assertEquals(r[3], 0x55aa55a5, what)
            lu.assertEquals(r[5], 0xcd00f101, what)
        end
    end
end

-- Under the running 1e988h an isolated store to the scratchpad writes the whole register into the
-- scratchpad word and the code word both. A load leaves the scratchpad alone and reads the code word.
function TestBIUCache:test_isolated_scratchpad_store_under_running_config_writes_both()
    if not interpreter() then lu.skip('needs the interpreter') end
    local spad = ffi.cast('uint32_t*', PCSX.getScratchPtr())
    for _, addr in ipairs({ 0x1f800000, 0x9f800000 }) do
        for _, op in ipairs({ 'sw', 'sh', 'sb' }) do
            spad[0] = 0x5a5a0000
            local r = isolatedSequence {
                codeWrite(PROBE, 0xc0de0080), { 0x1e988, ISC, op, 0xaabbcc05, addr }, codeRead(PROBE),
            }
            local what = string.format('%x %s', addr, op)
            lu.assertEquals(spad[0], 0xaabbcc05, what)
            lu.assertEquals(r[3], 0xaabbcc05, what)
        end
        spad[0] = 0x5a5a0003
        local r = isolatedSequence { codeWrite(PROBE, 0xc0de0083), { 0x1e988, ISC, 'lw', 0, addr } }
        lu.assertEquals(r[2], 0xc0de0083)
        lu.assertEquals(spad[0], 0x5a5a0003)
    end
    -- Outside the running configuration the scratchpad stays as it was.
    spad[0] = 0x5a5a0010
    local r = isolatedSequence {
        codeWrite(PROBE, 0xc0de0090), { 0x1e908, ISC, 'sh', 0xaabbcd05, 0x1f800000 }, codeRead(PROBE),
    }
    lu.assertEquals(spad[0], 0x5a5a0010)
    lu.assertEquals(r[3], 0xaabbcd05)
end

-- In tag test mode, with DS set or clear, sh and sb write the tag, valid bits from the data.
function TestBIUCache:test_tag_mode_sub_word_stores_write_the_tag()
    if not interpreter() then lu.skip('needs the interpreter') end
    for _, biu in ipairs({ 0x1e90c, 0x1e98c }) do
        for _, op in ipairs({ 'sh', 'sb' }) do
            ram32(PROBE)[0] = 0x11223344
            local r = isolatedSequence { tagWrite(PROBE, 0), { biu, ISC, op, 0xaabbcc95, PROBE }, tagRead(PROBE) }
            local what = string.format('%x %s', biu, op)
            lu.assertEquals(r[3], 0x15, what)
            lu.assertEquals(ram32(PROBE)[0], 0x11223344, what)
        end
    end
end

-- A tag store through KSEG1 sets the valid bits, but its page doesn't match the KSEG0 address.
function TestBIUCache:test_kseg1_tag_store_sets_valid_bits_without_a_match()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = isolatedSequence { tagWrite(PROBE, 0), tagWrite(PROBE + 0x20000000, 0xaabbcc85), tagRead(PROBE) }
    lu.assertEquals(r[3], 0x05)
end

-- A tag read carries the match and valid bits only; the code word doesn't show through.
function TestBIUCache:test_tag_read_has_no_code_word_bits()
    if not interpreter() then lu.skip('needs the interpreter') end
    local r = isolatedSequence { tagWrite(PROBE, 0), codeWrite(PROBE, 0xdeadbee5), codeRead(PROBE), tagRead(PROBE) }
    lu.assertEquals(r[3], 0xdeadbee5)
    lu.assertEquals(r[4], 0x10)
end

-- A save state keeps a written 0 apart from cold start.
function TestBIUCache:test_save_state_keeps_explicit_zero()
    if not interpreter() then lu.skip('needs the interpreter') end
    assemble(CODE, [[
        lui   $t1, 0xfffe
        sw    $a0, 0x130($t1)
        jr    $ra
        nop
    ]])
    lu.assertEquals(PCSX.callGuest({ pc = UNCACHED, args = { 0 } }).status, 'returned')
    local state = PCSX.createSaveState()
    PCSX.loadSaveState(state)
    ram32(PROBE)[0] = 0x11223344
    assemble(CODE, [[
        sw    $a2, 0($a3)
        jr    $ra
        nop
    ]])
    lu.assertEquals(PCSX.callGuest({ pc = UNCACHED, args = { 0, 0, 0xaabbccdd, PROBE } }).status, 'returned')
    lu.assertEquals(ram32(PROBE)[0], 0xaabbccdd)
    assemble(CODE, [[
        lui   $t1, 0xfffe
        sw    $a0, 0x130($t1)
        jr    $ra
        nop
    ]])
    lu.assertEquals(PCSX.callGuest({ pc = UNCACHED, args = { 0x1e988 } }).status, 'returned')
end
