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

-- copyOverlap(path, x, dx, dy, mask) uploads WIDTH x HEIGHT pixels with a value
-- of their own to (x, Y), copies the rectangle to (x + dx, Y + dy) with
-- GP0(80h), writes the copy to path, one line per row, and quits with 0. mask
-- is the parameter of GP0(E6h).
local bit = require('bit')
local gpu = dofile('tests/lua/gpu-send.lua')
local xy = gpu.xy

local WIDTH, HEIGHT, Y = 300, 6, 40

function copyOverlap(path, x, dx, dy, mask)
    gpu.start()
    local words = { 0xa0000000, xy(x, Y), xy(WIDTH, HEIGHT) }
    for row = 0, HEIGHT - 1 do
        for column = 1, WIDTH, 2 do words[#words + 1] = xy(row * 1000 + column, row * 1000 + column + 1) end
    end
    gpu.send(gpu.GP0, words)
    gpu.send(gpu.GP0,
        { 0xe6000000 + mask, 0x80000000, xy(x, Y), xy(bit.band(x + dx, 1023), Y + dy), xy(WIDTH, HEIGHT) })
    gpu.dump(path, x + dx, Y + dy, WIDTH, HEIGHT)
    PCSX.quit(0)
end

-- textureFromCopy(path) draws a sprite from the texture page at 640, 0, copies
-- 16x16 pixels with the values 1 to 256 into that page and draws the sprite
-- again. It writes the second sprite to path and quits with 0.
function textureFromCopy(path)
    gpu.start()
    local words = { 0xa0000000, xy(0, 256), xy(16, 16) }
    for i = 1, 256, 2 do words[#words + 1] = xy(i, i + 1) end
    gpu.send(gpu.GP0, words)
    gpu.send(gpu.GP0, { 0xe100050a, 0xe3000000, 0xe407ffff, 0xe5000000 })
    gpu.send(gpu.GP0, { 0x65000000, xy(0, 0), 0, xy(16, 16) })
    gpu.send(gpu.GP0, { 0x80000000, xy(0, 256), xy(640, 0), xy(16, 16) })
    gpu.send(gpu.GP0, { 0x65000000, xy(100, 0), 0, xy(16, 16) })
    gpu.dump(path, 100, 0, 16, 16)
    PCSX.quit(0)
end
