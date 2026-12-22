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
-- Quads with one triangle over the size limit. The GPU culls each triangle on its own, so the other one
-- still draws, whatever the shading (SCPH-1000, SCPH-1001, SCPH-5501 and SCPH-7001, nugget gpu-tpage-cull).
-- The gtests run this under both renderers. Quits with 0 if every pixel matches, 1 if not.
local ffi = require('ffi')
local bit = require('bit')

local CODE = 0x80100000
local GP0 = 0x1810
local GP1 = 0x1814

local GREEN = 0x03e0
local X = 300
local TPAGE = 12 + bit.lshift(2, 7) -- x=768, 15bpp

local function xy(x, y) return bit.bor(bit.lshift(bit.band(y, 0xffff), 16), bit.band(x, 0xffff)) end

local function call(code)
    PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), CODE, 0x80000000)
    local r = PCSX.callGuest { pc = CODE, cycles = 1000000 }
    if r.status ~= 'returned' then
        print('gpu-half-culled-quad: guest call ended with ' .. tostring(r.status))
        PCSX.quit(2)
        error('guest call failed')
    end
end

-- Each word becomes a lui/ori/sw triple, so no branches have to be counted.
local function send(port, words)
    local lines = { '    lui   $t0, 0x1f80' }
    for _, w in ipairs(words) do
        lines[#lines + 1] = string.format('    lui   $t1, 0x%04x', bit.rshift(w, 16))
        lines[#lines + 1] = string.format('    ori   $t1, $t1, 0x%04x', bit.band(w, 0xffff))
        lines[#lines + 1] = string.format('    sw    $t1, 0x%04x($t0)', port)
    end
    lines[#lines + 1] = '    jr    $ra'
    lines[#lines + 1] = '    nop\n'
    call(table.concat(lines, '\n'))
end

-- A 16x16 quad at (X, y). far is the vertex to move out of range: v0 puts only the first triangle over the
-- limit, v3 only the second.
local function quad(cmd, y, far)
    local vertices = { [0] = { X, y }, { X + 16, y }, { X, y + 16 }, { X + 16, y + 16 } }
    if far then vertices[far][1] = X + 16 - 1040 end
    local textured, gouraud = bit.band(cmd, 4) ~= 0, bit.band(cmd, 0x10) ~= 0
    local color = textured and 0x808080 or 0x00f800
    local uv = { [0] = 0, bit.lshift(TPAGE, 16) + 0x000f, 0x0f00, 0x0f0f }
    local words = { bit.bor(bit.lshift(cmd, 24), color) }
    for i = 0, 3 do
        if gouraud and i > 0 then words[#words + 1] = color end
        words[#words + 1] = xy(vertices[i][1], vertices[i][2])
        if textured then words[#words + 1] = uv[i] end
    end
    return words
end

local SHADINGS = {
    { 0x28, 'flat' }, { 0x38, 'gouraud' }, { 0x2c, 'textured' }, { 0x2d, 'raw textured' }, { 0x3c, 'gouraud textured' },
}

-- Offsets of the three pixels read back. The first is in the first triangle, and in the second one too when
-- v3 is far; the next is only in the second; the last is only in the second, and only when v3 is far.
local PROBES = { { 2, 2 }, { 13, 13 }, { -2, 2 } }
local CASES = {
    { name = 'whole', expected = { GREEN, GREEN, 0 } },
    { name = 'v3 far', far = 3, expected = { GREEN, 0, 0 } },
    { name = 'v0 far', far = 0, expected = { 0, GREEN, 0 } },
}

local function run()
    local failures = 0
    for _, case in ipairs(CASES) do
        send(GP0, {
            0xe1000400, 0xe2000000, 0xe3000000, 0xe4000000 + bit.lshift(511, 10) + 1023, 0xe5000000, 0xe6000000,
            0x02000000, xy(0, 0), xy(0x3f0, 511), 0x0200f800, xy(768, 0), xy(16, 16),
        })
        for i, shading in ipairs(SHADINGS) do send(GP0, quad(shading[1], 32 + i * 32, case.far)) end
        local vram = PCSX.GPU.getVRAM()
        local px = ffi.cast('const uint16_t*', vram.data)
        for i, shading in ipairs(SHADINGS) do
            for p, at in ipairs(PROBES) do
                local x, y = X + at[1], 32 + i * 32 + at[2]
                local got = px[y * 1024 + x]
                if got ~= case.expected[p] then
                    print(string.format('%s quad, %s: (%d,%d) is %04x, expected %04x', shading[2], case.name, x, y, got,
                                        case.expected[p]))
                    failures = failures + 1
                end
            end
        end
    end
    return failures
end

-- A cold machine boots with the caches isolated; this BIU write is what makes stores land.
call([[
    lui   $t0, 0x0001
    ori   $t0, $t0, 0xe988
    lui   $at, 0xfffe
    sw    $t0, 0x130($at)
    jr    $ra
    nop
]])
send(GP1, { 0x00000000 })
PCSX.quit(run() == 0 and 0 or 1)
