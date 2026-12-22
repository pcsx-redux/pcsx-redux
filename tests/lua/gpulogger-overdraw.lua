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
-- Overdraw counts of the GPU logger, through the dump player's logger. The counts come from the
-- heatmaps, so this needs the OpenGL context of the GUI.
--
-- A hand written dump draws one frame of each kind of command into its own VRAM column, with no
-- overlap, then a frame drawing a rectangle twice, then half a frame with no vsync at its end.
-- Checks, on the first frame, that every kind counts exactly the pixels the soft GPU changed in its
-- column, and the known pixel counts of each kind. Then that rewinding after the half frame starts
-- over clean: no counts right after the rewind, and the first frame counts the same as before.
-- Exits with 0 on success, 1 on a failure.
local ffi = require('ffi')

local words = {}
local function packet(type, ...)
    local args = { ... }
    words[#words + 1] = type * 0x1000000 + #args
    for _, w in ipairs(args) do words[#words + 1] = w end
end
local function gp0(...) packet(0, ...) end
local function vsync() packet(2) end
local function xy(x, y) return y * 0x10000 + x end

local white = 0xffffff
-- State restoration: reset, drawing area over the first 512 rows, no offset.
packet(1, 0)
gp0(0xe1000400)
gp0(0xe3000000)
gp0(0xe4000000 + 1023 + 511 * 1024)
gp0(0xe5000000)
packet(5)
-- Frame 0. Polygons in x 0..199, rectangles in 200..299, lines in 300..399, fills and transfers past 400.
gp0(0x20000000 + white, xy(0, 0), xy(64, 0), xy(0, 64))
gp0(0x28000000 + white, xy(100, 0), xy(140, 0), xy(100, 30), xy(140, 30))
gp0(0x60000000 + white, xy(200, 0), xy(50, 20))
gp0(0x68000000 + white, xy(260, 0))
gp0(0x78000000 + white, xy(270, 0))
gp0(0x40000000 + white, xy(300, 0), xy(363, 0))
gp0(0x40000000 + white, xy(300, 10), xy(339, 49))
gp0(0x02000000 + white, xy(400, 0), xy(32, 16))
gp0(0xa0000000, xy(500, 0), xy(4, 2), 0x7fff7fff, 0x7fff7fff, 0x7fff7fff, 0x7fff7fff)
gp0(0x80000000, xy(400, 0), xy(600, 0), xy(16, 4))
vsync()
-- Frame 1: the same rectangle drawn twice.
gp0(0x60000000 + white, xy(200, 100), xy(50, 20))
gp0(0x60000000 + white, xy(200, 100), xy(50, 20))
vsync()
-- Half a frame: drawn, but never ended by a vsync.
gp0(0x60000000 + white, xy(0, 256), xy(256, 256))

-- The known pixel counts of frame 0, as kind = { written, read }.
local expected = {
    polygons = { 2080 + 1200, 0 },
    rectangles = { 1000 + 1 + 256, 0 },
    lines = { 64 + 40, 0 },
    transfers = { 512 + 8 + 64, 64 },
}
local columns = {
    polygons = { 0, 200 },
    rectangles = { 200, 300 },
    lines = { 300, 400 },
    transfers = { 400, 1024 },
}

local function writeDump(path)
    local buf = ffi.new('uint32_t[?]', #words)
    for i, w in ipairs(words) do buf[i - 1] = w end
    local f = io.open(path, 'wb')
    f:write('PSXGPUDUMPv1r1\0\0')
    f:write(ffi.string(buf, #words * 4))
    f:close()
end

local failures = 0
local function expect(what, got, want)
    local ok = got == want
    local line = string.format('%s %s: %s, expected %s', ok and 'ok' or 'FAIL', what, tostring(got), tostring(want))
    print(line)
    -- print goes to the GUI log, which the test run turns off, so the results also go to stderr.
    io.stderr:write(line, '\n')
    if not ok then failures = failures + 1 end
end

-- Pixels that differ from zero, the content of the player's VRAM after a rewind, in x0 <= x < x1.
local function changed(x0, x1)
    local vram = PCSX.GPU.DumpPlayer.getVRAM()
    local p = ffi.cast('const uint16_t*', vram.data)
    local n = 0
    for y = 0, 511 do
        for x = x0, x1 - 1 do
            if p[y * 1024 + x] ~= 0 then n = n + 1 end
        end
    end
    return n
end

local function checkFrame0(when)
    local Player = PCSX.GPU.DumpPlayer
    local written = Player.getOverdrawStats(false)
    local read = Player.getOverdrawStats(true)
    if not written or not read then
        expect(when .. ' frame 0 has statistics', false, true)
        return
    end
    expect(when .. ' frame 0 written total vs VRAM changes', written.total, changed(0, 1024))
    expect(when .. ' frame 0 max', written.max, 1)
    for kind, want in pairs(expected) do
        local c = columns[kind]
        local s = written.byKind[kind]
        expect(when .. ' ' .. kind .. ' written', s.total, want[1])
        expect(when .. ' ' .. kind .. ' written vs VRAM changes', s.total, changed(c[1], c[2]))
        expect(when .. ' ' .. kind .. ' in its column', Player.getOverdrawSum(false, c[1], 0, c[2] - c[1], 512, kind),
               s.total)
        expect(when .. ' ' .. kind .. ' read', read.byKind[kind].total, want[2])
    end
end

local function run()
    local path = 'gpulogger-overdraw.gpd'
    writeDump(path)
    local Player = PCSX.GPU.DumpPlayer
    if not Player.load(path) then
        print('unable to load ' .. path)
        return 1
    end
    Player.setLogging(true, true)
    Player.rewind()
    Player.step()
    checkFrame0('first pass')
    Player.step()
    local s = Player.getOverdrawStats(false)
    expect('frame 1 rectangles written', s and s.byKind.rectangles.total, 2000)
    expect('frame 1 rectangles pixels', s and s.byKind.rectangles.pixels, 1000)
    expect('frame 1 max', s and s.max, 2)
    expect('frame 1 polygons written', s and s.byKind.polygons.total, 0)
    -- Asking for the statistics again keeps the frame that is logged.
    local logged = Player.getLoggedCount()
    Player.setLogging(true, true)
    expect('commands logged after asking for the statistics again', Player.getLoggedCount(), logged)
    expect('commands were logged', logged > 0, true)
    -- Plays the half frame, then stops.
    expect('the dump ends mid-frame', Player.step(), false)
    Player.rewind()
    s = Player.getOverdrawStats(false)
    expect('counts right after the rewind', s and s.total, 0)
    Player.step()
    checkFrame0('after the rewind')
    Player.setLogging(false)
    Player.unload()
    os.remove(path)
    return failures == 0 and 0 or 1
end

local done = false
GPULoggerOverdrawListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    if done then return end
    done = true
    local ok, ret = pcall(run)
    if not ok then
        print(ret)
        io.stderr:write(tostring(ret), '\n')
        ret = 1
    end
    PCSX.quit(ret)
end)
