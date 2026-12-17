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
-- A save state from before the counters stored their beam flags kept the 480i field as the parity
-- of the vblanks counted (field_count), flipped by field_flags bit 1, and turned over between the
-- frame's last line and Y2. Loading one has to report that field in GPUSTAT bit 13.
local lu = require 'luaunit'
local pb = require 'pb'
local protoc = require 'protoc'

local schema = protoc.new()
assert(schema:load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

TestSStateLegacyField = {}

local CODE = 0x80100000

local function assemble(addr, code) PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000) end

local function interpreter()
    assemble(CODE, '    jr    $ra\n    nop\n')
    local ok, err = pcall(PCSX.callGuest, { pc = CODE })
    if ok then return true end
    lu.assertStrContains(tostring(err), 'needs the interpreter')
    return false
end

local function call(code, args)
    assemble(CODE, code)
    local r = PCSX.callGuest { pc = CODE, args = args, cycles = 4000000 }
    lu.assertEquals(r.status, 'returned')
    return r
end

-- NTSC 480i, Y1=10h, Y2=100h.
local SETUP = [[
    lui   $t0, 0x1f80
    sw    $zero, 0x1814($t0)
    lui   $t1, 0x0800
    ori   $t1, $t1, 0x24
    sw    $t1, 0x1814($t0)
    lui   $t1, 0x0704
    ori   $t1, $t1, 0x0010
    sw    $t1, 0x1814($t0)
    jr    $ra
    nop
]]

local READ = [[
    lui   $t0, 0x1f80
    lw    $v0, 0x1814($t0)
    jr    $ra
    nop
]]

local function toSlice(s)
    local slice = Support.File.createEmptySlice()
    slice:resize(#s)
    ffi.copy(slice.mutable, s, #s)
    return slice
end

-- Line 100 is 120 lines after the old NTSC vblank line 243, past the 6 lines that end a long frame
-- before Y2, so the reported field is the inverse of the parity one.
local function loadLegacy(fieldCount)
    call(SETUP)
    local state = pb.decode('SaveState', tostring(PCSX.createSaveState()))
    state.counters.beam = nil
    state.counters.hsync_count = 100
    state.counters.field_count = fieldCount
    state.gpu.field_flags = 2
    lu.assertTrue(PCSX.loadSaveState(toSlice(pb.encode('SaveState', state))))
    return bit.band(call(READ).v0, 0x2000)
end

function TestSStateLegacyField:test_odd_field_count()
    if not interpreter() then lu.skip('needs the interpreter') end
    lu.assertEquals(loadLegacy(1), 0)
end

function TestSStateLegacyField:test_even_field_count()
    if not interpreter() then lu.skip('needs the interpreter') end
    lu.assertEquals(loadLegacy(0), 0x2000)
end

-- Those states presented each frame on hblank 243 (NTSC), so a count past it has been presented,
-- and Y2 and the wrap must not present it again; before it, the next Y2 presents it. The loaded
-- flag comes back as bit 3 of the beam field of a state saved straight after.
local function presentedAfterLoad(hsync)
    call(SETUP)
    local state = pb.decode('SaveState', tostring(PCSX.createSaveState()))
    state.counters.beam = nil
    state.counters.hsync_count = hsync
    state.counters.field_count = 0
    state.gpu.field_flags = 0
    lu.assertTrue(PCSX.loadSaveState(toSlice(pb.encode('SaveState', state))))
    local saved = pb.decode('SaveState', tostring(PCSX.createSaveState()))
    lu.assertEquals(bit.band(saved.counters.beam, 1), 1)
    return bit.band(saved.counters.beam, 8) ~= 0
end

function TestSStateLegacyField:test_presented_before_vblank_line()
    if not interpreter() then lu.skip('needs the interpreter') end
    lu.assertFalse(presentedAfterLoad(5))
    lu.assertFalse(presentedAfterLoad(100))
    lu.assertFalse(presentedAfterLoad(242))
end

function TestSStateLegacyField:test_presented_after_vblank_line()
    if not interpreter() then lu.skip('needs the interpreter') end
    lu.assertTrue(presentedAfterLoad(243))
    lu.assertTrue(presentedAfterLoad(250))
    lu.assertTrue(presentedAfterLoad(260))
end
