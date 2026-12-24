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

-- narrowArea(path, primitive, x1, y1, x2, y2) draws one primitive that covers
-- or crosses the pixel at 40, 25 with the drawing area set to x1, y1 to x2, y2,
-- both ends included. It writes the VRAM from 16, 8 to 79, 63 to path, one line
-- per row, and quits with 0.
local bit = require('bit')
local gpu = dofile('tests/lua/gpu-send.lua')
local xy = gpu.xy

local PRIMITIVES = {
    { 0x600000ff, xy(30, 15), xy(21, 21) }, -- rectangle
    { 0x200000ff, xy(30, 15), xy(70, 15), xy(30, 55) }, -- triangle
    { 0x300000ff, xy(30, 15), 0x0000ff00, xy(70, 15), 0x00ff0000, xy(30, 55) }, -- gouraud triangle
    { 0x280000ff, xy(30, 15), xy(51, 15), xy(30, 36), xy(51, 36) }, -- quad
    { 0x400000ff, xy(30, 25), xy(50, 25) }, -- horizontal line
    { 0x400000ff, xy(40, 15), xy(40, 35) }, -- vertical line
    { 0x400000ff, xy(30, 15), xy(50, 35) }, -- diagonal line
}

local function corner(x, y) return bit.bor(bit.lshift(y, 10), x) end

function narrowArea(path, primitive, x1, y1, x2, y2)
    gpu.start()
    gpu.send(gpu.GP0, { 0xe3000000 + corner(x1, y1), 0xe4000000 + corner(x2, y2), 0xe5000000 })
    gpu.send(gpu.GP0, PRIMITIVES[primitive])
    gpu.dump(path, 16, 8, 64, 56)
    PCSX.quit(0)
end
