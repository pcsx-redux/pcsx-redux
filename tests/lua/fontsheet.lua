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

require 'resources.fileviewers'

TestFontSheet = {}

local function u16(v) return string.char(v & 0xff, (v >> 8) & 0xff) end
local function u32(v) return u16(v & 0xffff) .. u16((v >> 16) & 0xffff) end

-- A TIM of 28 x 16 pixels, whose pixel at x, y holds pixelAt(x, y).
local WIDTH, HEIGHT = 28, 16
local function pixelAt(x, y) return (x + 3 * y) % 16 end
local function makeTim(bpp, clut, lengthField, tail)
    local pixels = {}
    for y = 0, HEIGHT - 1 do
        if bpp == 8 then
            for x = 0, WIDTH - 1 do pixels[#pixels + 1] = string.char(pixelAt(x, y) + 16 * (x % 3)) end
        else
            for x = 0, WIDTH - 1, 2 do pixels[#pixels + 1] = string.char(pixelAt(x, y) | (pixelAt(x + 1, y) << 4)) end
        end
    end
    pixels = table.concat(pixels)
    local head = u32(0x10) .. u32((bpp == 8 and 1 or 0) | (clut and 8 or 0))
    if clut then head = head .. u32(12 + #clut) .. u16(0) .. u16(480) .. u16(#clut / 2) .. u16(1) .. clut end
    return head .. u32(lengthField or 12 + #pixels) .. u16(320) .. u16(0) .. u16(WIDTH * bpp / 16) .. u16(HEIGHT) ..
               pixels .. (tail or '')
end

-- Values 0 and 3 to 15 have the same colour, as in a real game's font.
local clut16 = u16(0) .. u16(0x7bde) .. u16(0x0421) .. string.rep(u16(0), 13)
local clut256 = string.rep(clut16, 16)

local function memory(bytes)
    local file = Support.File.buffer()
    file:write(bytes)
    return file
end

-- Cells of 9 x 8: three columns and one pixel over, two rows.
local function open(bytes, opts)
    local file = memory(bytes)
    local tim = assert(PCSX.FileViewers.parseTim(file))
    opts = opts or {}
    opts.cellWidth, opts.cellHeight = 9, 8
    return assert(PCSX.FileViewers.fontSheet(file, tim, opts))
end

function TestFontSheet:testUneditedComesBackByteForByte()
    local cases = {
        { '4 bpp', makeTim(4, clut16) }, { '8 bpp', makeTim(8, clut256) }, { 'no CLUT', makeTim(4) },
        { 'bytes after the pixels', makeTim(4, clut16, nil, 'tail!') },
        { 'pixel block length larger than the pixels', makeTim(4, clut16, 4096) },
    }
    for _, c in ipairs(cases) do
        local sheet = open(c[2])
        lu.assertEquals(sheet:bytes(), c[2], c[1])
        for cell = 0, sheet:count() - 1 do
            for y = 0, 7 do for x = 0, 8 do sheet:set(cell, x, y, sheet:get(cell, x, y)) end end
        end
        lu.assertEquals(sheet:bytes(), c[2], c[1])
    end
end

function TestFontSheet:testCells()
    local sheet = open(makeTim(4, clut16))
    lu.assertEquals(sheet:count(), 6)
    lu.assertEquals(sheet:get(2, 8, 0), pixelAt(26, 0))
    lu.assertEquals(sheet:get(3, 0, 0), pixelAt(0, 8))
    lu.assertEquals(sheet:get(4, 2, 1), pixelAt(11, 9))
end

-- The pixel at 9, 10 of the sheet, an odd x, and the one after it.
function TestFontSheet:testSetChangesOnePixel()
    local cases = {
        -- bpp, x in the cell, offset in the pixels, the byte there before and after
        { 4, 0, 10 * 14 + 4, 0x76, 0xc6 }, { 4, 1, 10 * 14 + 5, 0x98, 0x9c },
        { 8, 0, 10 * 28 + 9, 0x07, 0x0c }, { 8, 1, 10 * 28 + 10, 0x18, 0x0c },
    }
    for _, c in ipairs(cases) do
        local bpp, x, offset, old, new = table.unpack(c)
        local before = makeTim(bpp, bpp == 4 and clut16 or clut256)
        local at = #before - WIDTH * HEIGHT * bpp / 8 + offset + 1
        lu.assertEquals(before:byte(at), old)
        local sheet = open(before)
        sheet:set(4, x, 2, 12)
        lu.assertEquals(sheet:get(4, x, 2), 12)
        lu.assertEquals(sheet:bytes(), before:sub(1, at - 1) .. string.char(new) .. before:sub(at + 1))
    end
end

-- 0 and 5 have the same colour.
function TestFontSheet:testValuesNotColours()
    local sheet = open(makeTim(4, clut16))
    sheet:set(0, 0, 0, 5)
    lu.assertEquals(sheet:get(0, 0, 0), 5)
    sheet = open(makeTim(8, clut256))
    sheet:set(0, 0, 0, 255)
    lu.assertEquals(sheet:get(0, 0, 0), 255)
end

function TestFontSheet:testCodesAndText()
    local tbl = assert(PCSX.TextTable.parse('4D=é\n4E=è\nFF=<END>\n0102=ő\n'))
    local sheet = open(makeTim(4, clut16), { firstCode = 0x4c, table = tbl })
    lu.assertEquals(sheet:code(1), 0x4d)
    lu.assertNil(sheet:text(0))
    lu.assertEquals(sheet:text(1), 'é')
    lu.assertEquals(sheet:text(2), 'è')
    sheet = open(makeTim(4, clut16), { firstCode = 0xfe, table = tbl })
    lu.assertEquals(sheet:text(1), '<END>')
    lu.assertEquals(sheet:code(4), 0x102)
    lu.assertEquals(sheet:text(4), 'ő')
    -- Both bytes are in the table, the code is not.
    sheet = open(makeTim(4, clut16), { firstCode = 0x4d4e, table = tbl })
    lu.assertNil(sheet:text(0))
    tbl = assert(PCSX.TextTable.parse('FFFF=WAIT %d!\n'))
    sheet = open(makeTim(4, clut16), { firstCode = 0xffff, table = tbl })
    lu.assertEquals(sheet:text(0), 'WAIT %d!')
    lu.assertNil(sheet:text(1))
end

function TestFontSheet:testWidths()
    local blank = makeTim(4, clut16)
    blank = blank:sub(1, #blank - WIDTH * HEIGHT / 2) .. string.rep('\0', WIDTH * HEIGHT / 2)
    local widths = { [0x4d] = 4, [0x4e] = 0 }
    local sheet = open(blank, { firstCode = 0x4d, widths = widths })
    lu.assertEquals(sheet:width(0), 4)
    lu.assertNil(sheet:widthProblem(1))
    sheet:set(1, 0, 0, 1)
    lu.assertIsString(sheet:widthProblem(1))
    sheet:set(0, 5, 7, 1)
    lu.assertIsString(sheet:widthProblem(0))
    sheet:setWidth(0, 6)
    lu.assertEquals(sheet:width(0), 6)
    lu.assertNil(sheet:widthProblem(0))
    lu.assertEquals(widths, { [0x4d] = 4, [0x4e] = 0 })
    -- One column too many, and a value with the colour of 0.
    sheet:setWidth(0, 5)
    lu.assertIsString(sheet:widthProblem(0))
    sheet:set(0, 5, 7, 5)
    lu.assertIsString(sheet:widthProblem(0))
    sheet:set(0, 5, 7, 0)
    lu.assertNil(sheet:widthProblem(0))
end

function TestFontSheet:testRevertPutsOneGlyphBack()
    local sheet = open(makeTim(4, clut16), { widths = { [0] = 5, [1] = 5 } })
    for cell = 0, 1 do
        sheet:set(cell, 0, 0, 14)
        sheet:set(cell, 8, 7, 14)
        sheet:setWidth(cell, 7)
    end
    sheet:revert(0)
    lu.assertEquals({ sheet:get(0, 0, 0), sheet:get(0, 8, 7), sheet:width(0) }, { pixelAt(0, 0), pixelAt(8, 7), 5 })
    lu.assertEquals({ sheet:get(1, 0, 0), sheet:get(1, 8, 7), sheet:width(1) }, { 14, 14, 7 })
    -- Cell 1 starts on the second pixel of a byte, the first one is cell 0's.
    sheet:set(0, 8, 7, 6)
    sheet:revert(1)
    lu.assertEquals(sheet:get(0, 8, 7), 6)
    -- A width that wasn't there goes away again.
    sheet:setWidth(2, 7)
    sheet:revert(2)
    lu.assertNil(sheet:width(2))
end

function TestFontSheet:testRefusesOtherDepths()
    local file = memory(u32(0x10) .. u32(2) .. u32(12 + 4) .. u16(0) .. u16(0) .. u16(2) .. u16(1) .. '\1\2\3\4')
    local sheet, err = PCSX.FileViewers.fontSheet(file, PCSX.FileViewers.parseTim(file), {})
    lu.assertNil(sheet)
    lu.assertIsString(err)
end
