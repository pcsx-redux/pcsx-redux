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

-- Writes to GP0 and GP1 from the guest, for tests that need the GPU and no
-- program: local gpu = dofile('tests/lua/gpu-send.lua')
local bit = require('bit')

local CODE = 0x80100000

local gpu = { GP0 = 0x1810, GP1 = 0x1814 }

function gpu.xy(x, y) return bit.bor(bit.lshift(y, 16), x) end

function gpu.fail(code, msg)
    print(msg)
    PCSX.quit(code)
    error(msg)
end

local function call(code)
    PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), CODE, 0x80000000)
    local r = PCSX.callGuest { pc = CODE, cycles = 1000000 }
    if r.status ~= 'returned' then gpu.fail(2, 'guest call ended with ' .. tostring(r.status)) end
end

-- Writes the words to port. Each word becomes a lui/ori/sw triple, so no
-- branches have to be counted.
function gpu.send(port, words)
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

-- Call this first. It also resets the GPU.
function gpu.start()
    -- A cold machine boots with the caches isolated; this BIU write is what makes stores land.
    call([[
    lui   $t0, 0x0001
    ori   $t0, $t0, 0xe988
    lui   $at, 0xfffe
    sw    $t0, 0x130($at)
    jr    $ra
    nop
]])
    gpu.send(gpu.GP1, { 0x00000000 })
end

-- Writes the VRAM values of a rectangle to path, one line per row.
function gpu.dump(path, x, y, width, height)
    local ffi = require('ffi')
    local vram = PCSX.GPU.getVRAM()
    local px = ffi.cast('const uint16_t*', vram.data)
    local file = io.open(path, 'w')
    if not file then gpu.fail(3, 'unable to open ' .. tostring(path)) end
    for row = 0, height - 1 do
        local line = {}
        for column = 0, width - 1 do
            line[#line + 1] = tostring(px[(y + row) * 1024 + bit.band(x + column, 1023)])
        end
        file:write(table.concat(line, ' ') .. '\n')
    end
    file:close()
end

return gpu
