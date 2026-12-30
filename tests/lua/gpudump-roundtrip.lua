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
-- Records the OpenBIOS shell with the GPU dump recorder, replays the dump into
-- the dump player, and checks that the replayed VRAM matches the live VRAM.
-- A replay stopped one frame short must not match, or the comparison proves
-- nothing. Exits with 0 on success, 1 on a mismatch, 2 on a timeout.
local ffi = require('ffi')

local function countDiffs(a, b)
    if a.size ~= b.size then return -1 end
    local pa = ffi.cast('const uint16_t*', a.data)
    local pb = ffi.cast('const uint16_t*', b.data)
    local n = 0
    for i = 0, a.size / 2 - 1 do if pa[i] ~= pb[i] then n = n + 1 end end
    return n
end

local function check(path)
    local live = PCSX.GPU.getVRAM()
    if not PCSX.GPU.DumpPlayer.load(path) then
        print('unable to load ' .. path)
        return false
    end
    local steps = 0
    while PCSX.GPU.DumpPlayer.step() do steps = steps + 1 end
    local diffs = countDiffs(live, PCSX.GPU.DumpPlayer.getVRAM())
    PCSX.GPU.DumpPlayer.rewind()
    for i = 1, steps - 1 do PCSX.GPU.DumpPlayer.step() end
    local control = countDiffs(live, PCSX.GPU.DumpPlayer.getVRAM())
    print(string.format('%s: %d frames, %d pixels differ, %d when one frame short', path, steps, diffs, control))
    return steps > 0 and diffs == 0 and control > 0
end

-- The player's logger keeps one dump frame: the second frame's list must not hold the first one's
-- commands, whatever the emulator is doing meanwhile, and a rewind replays to the same counts.
local function checkLogger(path)
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    PCSX.GPU.DumpPlayer.setLogging(true)
    PCSX.GPU.DumpPlayer.rewind()
    PCSX.GPU.DumpPlayer.step()
    local first = PCSX.GPU.DumpPlayer.getLoggedCount()
    PCSX.GPU.DumpPlayer.step()
    local second = PCSX.GPU.DumpPlayer.getLoggedCount()
    PCSX.GPU.DumpPlayer.rewind()
    PCSX.GPU.DumpPlayer.step()
    PCSX.GPU.DumpPlayer.step()
    local again = PCSX.GPU.DumpPlayer.getLoggedCount()
    -- The second frame logged on its own.
    PCSX.GPU.DumpPlayer.setLogging(false)
    PCSX.GPU.DumpPlayer.rewind()
    PCSX.GPU.DumpPlayer.step()
    PCSX.GPU.DumpPlayer.setLogging(true)
    PCSX.GPU.DumpPlayer.step()
    local alone = PCSX.GPU.DumpPlayer.getLoggedCount()
    PCSX.GPU.DumpPlayer.setLogging(false)
    print(string.format('%s: player logger %d then %d commands, %d after a rewind, %d alone', path, first, second,
                        again, alone))
    return first > 0 and second > 0 and second == alone and second == again
end

-- A frame that sends no commands shows an empty list, not the previous frame's commands. Two VSync
-- packets appended to the dump end it on a frame with nothing in it.
local function checkEmptyFrame(path)
    local src = io.open(path, 'rb')
    if not src then return false end
    local data = src:read('*a')
    src:close()
    local padded = path .. '-empty.gpd'
    local dst = io.open(padded, 'wb')
    local vsync = string.char(0, 0, 0, 2)
    dst:write(data .. vsync .. vsync)
    dst:close()
    local loaded = PCSX.GPU.DumpPlayer.load(padded)
    os.remove(padded)
    if not loaded then return false end
    PCSX.GPU.DumpPlayer.setLogging(true)
    PCSX.GPU.DumpPlayer.rewind()
    local busiest, last = 0, -1
    while PCSX.GPU.DumpPlayer.step() do
        last = PCSX.GPU.DumpPlayer.getLoggedCount()
        if last > busiest then busiest = last end
    end
    PCSX.GPU.DumpPlayer.setLogging(false)
    print(string.format('%s: busiest frame %d commands, empty last frame %d', path, busiest, last))
    return busiest > 0 and last == 0
end

-- seek(k) lands where rewind() and k steps land, both from a snapshot (after a full play has cached
-- them) and going forward from the current frame. The dump ends on a frame that changed VRAM, so
-- seeking to the frame before the last one must not match the last one.
local function checkSeek(path)
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    local player = PCSX.GPU.DumpPlayer
    player.setLogging(true)
    local total = player.getFrameCount()
    while player.step() do end
    local final = player.getVRAM()
    local finalLogged = player.getLoggedCount()
    local bad = 0
    local targets = { total - 1, 1, total, 31, 61, 45, 2 }
    for _, k in ipairs(targets) do
        if k >= 0 and k <= total then
            local sought = player.seek(k) and player.getFrame() == k
            local vram, logged = player.getVRAM(), player.getLoggedCount()
            player.rewind()
            for i = 1, k do player.step() end
            local diffs = countDiffs(vram, player.getVRAM())
            if not sought or diffs ~= 0 or logged ~= player.getLoggedCount() then
                print(string.format('%s: seek(%d) differs: %d pixels, %d vs %d commands', path, k, diffs, logged,
                                    player.getLoggedCount()))
                bad = bad + 1
            end
        end
    end
    player.seek(total - 1)
    local control = countDiffs(final, player.getVRAM())
    player.seek(total)
    local back = countDiffs(final, player.getVRAM())
    local logged = player.getLoggedCount()
    local past = player.seek(total + 1)
    player.setLogging(false)
    print(string.format(
              '%s: seek over %d frames, %d mismatches, last frame %d pixels from the one before, %d after a seek back',
              path, total, bad, control, back))
    return total > 0 and bad == 0 and control > 0 and back == 0 and logged == finalLogged and not past
end

-- An edited node replays with its edit, the logged list is left alone, and dropping the edit replays
-- the frame as logged.
local function checkOverlay(path)
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    local player = PCSX.GPU.DumpPlayer
    player.setLogging(true)
    -- The first frame draws the background of the shell, which shows every edit.
    local frame = 1
    player.seek(frame)
    local count = player.getLoggedCount()
    player.replay()
    local a = player.getVRAM()
    local names, drawn = {}, {}
    for i = 0, count - 1 do
        local name = player.getNodeName(i)
        names[name] = (names[name] or 0) + 1
        if name == 'Polygon' or name == 'Rectangle' then drawn[#drawn + 1] = i end
    end
    local seen = {}
    for name, n in pairs(names) do seen[#seen + 1] = string.format('%s x%d', name, n) end
    table.sort(seen)
    print(string.format('%s: overlay frame %d nodes: %s', path, frame, table.concat(seen, ', ')))
    local found, edited, b, c = nil, 0, -1, -1
    -- The first node that shows: one behind others, or outside of the drawing area, changes no pixel.
    for _, i in ipairs(drawn) do
        found, edited = i, 0
        -- Pure blue, against the shell's white-on-grey drawing.
        for v = 0, 3 do if player.setNodeColor(i, v, 0xff0000) then edited = edited + 1 end end
        player.replay()
        b = countDiffs(a, player.getVRAM())
        player.clearNodeOverlay(i)
        if b > 0 then break end
    end
    if found then
        player.replay()
        c = countDiffs(a, player.getVRAM())
        -- Every colour slot the node accepts has to change what replay draws.
        for v = 0, 3 do
            if player.setNodeColor(found, v, 0xff0000) then
                player.replay()
                local d = countDiffs(a, player.getVRAM())
                if d == 0 then
                    print(string.format('%s: colour slot %d accepted but ignored by replay', path, v))
                    edited = 0
                end
            end
            player.clearNodeOverlay(found)
        end
        player.replay()
    end
    local after = player.getLoggedCount()
    local name = found and player.getNodeName(found) or 'none'
    player.setLogging(false)
    print(string.format(
              '%s: overlay logger node %s (%s) %d vertices edited, %d pixels changed, %d after revert, %d then %d commands',
              path, tostring(found), name, edited, b, c, count, after))
    return found ~= nil and edited > 0 and b > 0 and c == 0 and after == count
end

-- A type edit draws a node as its sibling with the same fields, and setting the logged type back
-- replays the frame as logged.
local function checkRetype(path, everyNode)
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    local player = PCSX.GPU.DumpPlayer
    player.setLogging(true)
    -- The first frame of the shell draws its background, which shows every edit. The written dump's last frame
    -- holds the primitives.
    local frame = everyNode and player.getFrameCount() or 1
    player.seek(frame)
    local count = player.getLoggedCount()
    player.replay()
    local a = player.getVRAM()
    local function diff()
        player.replay()
        return countDiffs(a, player.getVRAM())
    end
    local ok = true
    local semiNodes, semiChanged = 0, 0
    local flatNodes, flatChanged, gouraudNodes = 0, 0, 0
    local rawNodes, rawChanged, rawUnmodulated = 0, 0, 0
    for i = 0, count - 1 do
        local name = player.getNodeName(i)
        if name == 'Polygon' or name == 'Line' or name == 'Rectangle' then
            -- Semi-transparency: exactly one of the two settings is the logged one and draws nothing new.
            if player.setNodeSemiTransparent(i, true) then
                semiNodes = semiNodes + 1
                local on = diff()
                player.setNodeSemiTransparent(i, false)
                local off = diff()
                if math.min(on, off) ~= 0 then
                    print(string.format('%s: node %d semi-transparency on %d, off %d pixels', path, i, on, off))
                    ok = false
                end
                if math.max(on, off) > 0 then
                    semiChanged = semiChanged + 1
                else
                    print(string.format('%s: node %d (%s) draws the same either way', path, i, name))
                end
            end
            player.clearNodeOverlay(i)
            -- Shading: a flat node made Gouraud reads every vertex colour, and the reverse reads one.
            if name ~= 'Rectangle' then
                if player.setNodeColor(i, 1, 0xff0000) then
                    gouraudNodes = gouraudNodes + 1
                    player.clearNodeOverlay(i)
                    if not player.setNodeGouraud(i, false) or player.setNodeColor(i, 1, 0xff0000) then
                        print(string.format('%s: node %d made flat still takes a colour on vertex 1', path, i))
                        ok = false
                    end
                elseif player.setNodeGouraud(i, true) then
                    flatNodes = flatNodes + 1
                    if not player.setNodeColor(i, 1, 0xff0000) then
                        print(string.format('%s: node %d made Gouraud refuses a colour on vertex 1', path, i))
                        ok = false
                    elseif diff() > 0 then
                        flatChanged = flatChanged + 1
                    end
                end
                player.clearNodeOverlay(i)
            end
            -- Raw texture: the node stops reading its colour, so a colour edit stops drawing.
            if player.setNodeRawTexture(i, false) then
                rawNodes = rawNodes + 1
                player.clearNodeOverlay(i)
                if player.setNodeColor(i, 0, 0xff0000) then
                    local tinted = diff()
                    player.setNodeRawTexture(i, true)
                    if player.setNodeColor(i, 0, 0xff0000) then
                        print(string.format('%s: node %d made raw still takes a colour', path, i))
                        ok = false
                    end
                    player.replay()
                    local tintedRaw = player.getVRAM()
                    player.clearNodeOverlay(i)
                    player.setNodeRawTexture(i, true)
                    player.replay()
                    local raw = player.getVRAM()
                    -- A raw texture is drawn with neutral colours, the logged ones and any edit alike.
                    if countDiffs(tintedRaw, raw) ~= 0 then
                        print(string.format('%s: node %d made raw still draws its colour edit', path, i))
                        ok = false
                    end
                    local rawDiff = countDiffs(a, raw)
                    if tinted > 0 and rawDiff ~= tinted then rawChanged = rawChanged + 1 end
                    if rawDiff > 0 then rawUnmodulated = rawUnmodulated + 1 end
                end
                player.clearNodeOverlay(i)
            end
        end
    end
    local reverted = diff()
    local after = player.getLoggedCount()
    player.setLogging(false)
    print(string.format(
              '%s: retype frame %d: semi %d/%d nodes changed, Gouraud %d/%d flat nodes changed (%d already Gouraud), raw texture %d/%d changed (%d from logged), %d pixels after revert',
              path, frame, semiChanged, semiNodes, flatChanged, flatNodes, gouraudNodes, rawChanged, rawNodes,
              rawUnmodulated, reverted))
    if everyNode and
        (semiChanged ~= semiNodes or flatChanged ~= flatNodes or rawChanged ~= rawNodes or rawUnmodulated == 0) then
        ok = false
    end
    return ok and semiChanged > 0 and (flatNodes == 0 or flatChanged > 0) and (rawNodes == 0 or rawChanged > 0) and
               reverted == 0 and after == count
end

local function xy(x, y) return y * 0x10000 + x end

-- Returns a function adding a packet to a dump, and one writing the dump to path.
local function dumpWriter(path)
    local words = {}
    local function packet(kind, data)
        words[#words + 1] = kind * 0x1000000 + #data
        for _, w in ipairs(data) do words[#words + 1] = w end
    end
    local function save()
        local bytes = {}
        for _, w in ipairs(words) do
            bytes[#bytes + 1] = string.char(w % 256, math.floor(w / 256) % 256, math.floor(w / 65536) % 256,
                                            math.floor(w / 16777216) % 256)
        end
        local f = io.open(path, 'wb')
        f:write('PSXGPUDUMPv1r1\0\0')
        f:write(table.concat(bytes))
        f:close()
    end
    return packet, save
end

-- The shell draws one flat polygon, so the type edits also run on a hand-written dump holding a
-- modulated textured quad, a Gouraud textured triangle, a Gouraud triangle, two lines, a rectangle, two
-- raw textured rectangles and a quad on a second texture page.
local function writeSyntheticDump(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    -- 15-bit texture page at x 512; dither off.
    packet(0x00, { 0xe1000108, 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023, 0xe5000000 })
    packet(0x00, { 0x02404040, xy(0, 0), xy(256, 256) })
    local texels = { 0xa0000000, xy(512, 0), xy(16, 16) }
    -- Textured semi-transparency only blends texels with bit 15 set, so half of them carry it.
    for i = 0, 127 do texels[#texels + 1] = ((i % 2 == 0) and 0xfc1f or 0x03ff) * 0x10001 end
    packet(0x00, texels)
    -- A second page at x 576, so the frame ends on another page than it starts from.
    texels = { 0xa0000000, xy(576, 0), xy(16, 16) }
    for i = 0, 127 do texels[#texels + 1] = ((i % 2 == 0) and 0x83e0 or 0x7c00) * 0x10001 end
    packet(0x00, texels)
    packet(0x05, {})
    -- An empty first frame, so the frame under test does not hold the state restoration.
    packet(0x02, {})
    -- A sprite before any polygon draws from the page the frame starts with.
    packet(0x00, { 0x65000000, xy(230, 80), 0x00000000, xy(16, 16) })
    packet(0x00, {
        0x2c808080, xy(10, 10), 0x00000000, xy(60, 10), 0x0108000f, xy(10, 60), 0x00000f00, xy(60, 60), 0x00000f0f,
    })
    packet(0x00, { 0x300000ff, xy(80, 10), 0x0000ff00, xy(130, 10), 0x00ff0000, xy(80, 60) })
    packet(0x00, {
        -- Unsaturated colours, so doubling them changes the drawing.
        0x34000060, xy(140, 10), 0x00000000, 0x00006000, xy(200, 10), 0x0108000f, 0x00600000, xy(140, 60), 0x00000f00,
    })
    packet(0x00, { 0x4000ffff, xy(10, 80), xy(120, 90) })
    packet(0x00, { 0x50ff00ff, xy(10, 100), 0x0000ffff, xy(120, 110) })
    packet(0x00, { 0x60ff8000, xy(140, 80), xy(40, 30) })
    packet(0x00, { 0x65000000, xy(200, 80), 0x00000000, xy(16, 16) })
    packet(0x00, {
        0x2c808080, xy(10, 130), 0x00000000, xy(60, 130), 0x0109000f, xy(10, 180), 0x00000f00, xy(60, 180), 0x00000f0f,
    })
    packet(0x02, {})
    save()
end

-- A textured node drawn without its texture draws something else, doubling its colours changes it
-- again, and its colour becomes editable.
local function checkTextureOff(path)
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    local player = PCSX.GPU.DumpPlayer
    player.setLogging(true)
    player.rewind()
    local busiest, busiestFrame = 0, 0
    while player.step() do
        local logged = player.getLoggedCount()
        if logged > busiest then busiest, busiestFrame = logged, player.getFrame() end
    end
    -- The written dump's last frame holds the primitives; the one before it, the state restoration.
    busiestFrame = player.getFrame()
    player.seek(busiestFrame)
    local count = player.getLoggedCount()
    local played = player.getVRAM()
    player.replay()
    local a = player.getVRAM()
    -- The frame ends on another texture page than it starts from, and replay starts from the first.
    local replayed = countDiffs(played, a)
    local nodes, changed, doubled, undoubled, tinted, refused, inherited = 0, 0, 0, 0, 0, 0, 0
    for i = 0, count - 1 do
        if player.setNodeTextured(i, false) then
            nodes = nodes + 1
            player.replay()
            local off = player.getVRAM()
            if countDiffs(a, off) > 0 then changed = changed + 1 end
            player.setNodeDoubleColors(i, true)
            player.replay()
            if countDiffs(off, player.getVRAM()) > 0 then doubled = doubled + 1 end
            -- Turning the texture on drops the doubling, as in the editor.
            player.setNodeTextured(i, true)
            player.setNodeTextured(i, false)
            player.replay()
            if countDiffs(off, player.getVRAM()) == 0 then undoubled = undoubled + 1 end
            player.setNodeDoubleColors(i, false)
            if player.setNodeColor(i, 0, 0xff0000) then
                player.replay()
                local flatTinted = player.getVRAM()
                if countDiffs(off, flatTinted) > 0 then tinted = tinted + 1 end
                -- A flat node made Gouraud starts every vertex at its flat colour, raw or not. A flat node
                -- refuses a colour on vertex 1.
                if not player.setNodeColor(i, 1, 0xff0000) and player.setNodeRawTexture(i, true) and
                    player.setNodeGouraud(i, true) then
                    player.replay()
                    if countDiffs(flatTinted, player.getVRAM()) == 0 then
                        inherited = inherited + 1
                    else
                        print(string.format('%s: node %d made raw and Gouraud lost its flat colour', path, i))
                    end
                end
            end
            player.clearNodeOverlay(i)
        elseif player.getNodeName(i) == 'Polygon' or player.getNodeName(i) == 'Rectangle' then
            refused = refused + 1
        end
    end
    player.replay()
    local reverted = countDiffs(a, player.getVRAM())
    player.setLogging(false)
    print(string.format(
              '%s: texture off frame %d: %d textured nodes, %d changed, %d changed again doubled, %d back after texture on and off, %d took a colour, %d untextured refused, %d flat made raw and Gouraud kept its colour, %d pixels after revert, %d pixels between the frame played and replayed',
              path, busiestFrame, nodes, changed, doubled, undoubled, tinted, refused, inherited, reverted, replayed))
    return replayed == 0 and nodes > 0 and changed == nodes and doubled == nodes and undoubled == nodes and tinted ==
               nodes and refused > 0 and inherited > 0 and reverted == 0
end

-- Replay starts a frame from the drawing state at its boundary, before its first command, so a disabled
-- GP0(E1h) at the start of a frame leaves the page the frame started with.
local function checkDisabledFirstCommand(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    packet(0x00, { 0xe1000108, 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023, 0xe5000000 })
    for page = 0, 1 do
        local texels = { 0xa0000000, xy(512 + page * 64, 0), xy(16, 16) }
        for i = 0, 127 do texels[#texels + 1] = (page == 0 and 0x7c1f or 0x03e0) * 0x10001 end
        packet(0x00, texels)
    end
    packet(0x05, {})
    packet(0x02, {})
    packet(0x00, { 0xe1000109 })
    packet(0x00, { 0x65000000, xy(20, 20), 0x00000000, xy(16, 16) })
    packet(0x02, {})
    save()
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    local player = PCSX.GPU.DumpPlayer
    player.setLogging(true)
    player.seek(2)
    local played = player.getVRAM()
    local name = player.getNodeName(0)
    player.replay()
    local replayed = countDiffs(played, player.getVRAM())
    player.setNodeEnabled(0, false)
    player.replay()
    local disabled = countDiffs(played, player.getVRAM())
    player.setNodeEnabled(0, true)
    player.replay()
    local enabled = countDiffs(played, player.getVRAM())
    -- Commands run while logging is off are not logged, so turning it back on starts an empty log.
    local logged = player.getLoggedCount()
    player.setLogging(false)
    player.setLogging(true)
    local relogged = player.getLoggedCount()
    player.setLogging(false)
    os.remove(path)
    print(string.format(
              '%s: first node %s, %d pixels replayed, %d with it disabled, %d enabled again, %d then %d commands logged',
              path, name, replayed, disabled, enabled, logged, relogged))
    return name == 'Texture Page' and replayed == 0 and disabled == 256 and enabled == 0 and logged == 2 and relogged ==
               0
end

-- One of every GP0 command the logger keeps, and a few GP1 ones, in a frame that starts from a display
-- setup of its own.
local displaySetup = { 0x03000000, 0x08000001, 0x06c60260, 0x07040010, 0x05002810, 0x04000002 }
local function writeCommandsDump(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    packet(0x00, { 0xe1000108, 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023, 0xe5000000 })
    local texels = { 0xa0000000, xy(512, 0), xy(16, 16) }
    for i = 0, 127 do texels[#texels + 1] = (0x8000 + i * 57) * 0x10001 end
    packet(0x00, texels)
    packet(0x01, displaySetup)
    packet(0x05, {})
    packet(0x02, {})
    packet(0x00, { 0x02302010, xy(0, 0), xy(320, 240) })
    packet(0x00, { 0x00000000, 0x01000000, 0xe1000128, 0xe2000421 })
    -- An odd pixel count, so the last word is half used, and a copy and a read of it.
    packet(0x00, {
        0xa0000000, xy(10, 10), xy(5, 3), 0x12345678, 0x9abcdef0, 0x0fedcba9, 0x87654321, 0x13572468, 0x24681357,
        0x7fff7fff, 0x00001111,
    })
    packet(0x00, { 0x80000000, xy(10, 10), xy(1020, 20), xy(8, 6) })
    packet(0x00, { 0xc0000000, xy(10, 10), xy(5, 3) })
    packet(0x03, { 8 })
    -- An offset and coordinates below zero.
    packet(0x00, { 0xe5000000 + 10 * 0x800 + 0x7f6 })
    packet(0x00, { 0x32000080, 0xfffa0000 + 40, 0x00008000, xy(120, 20), 0x00800000, xy(60, 70) })
    packet(0x00, { 0x48ffffff, xy(20, 90), xy(60, 100), xy(100, 90), xy(140, 110), xy(150, 80), 0x55555555 })
    packet(0x00, { 0x5a0000ff, xy(20, 120), 0x0000ff00, xy(60, 130), 0x00ff0000, xy(100, 120), 0x50005000 })
    packet(0x00, { 0x42404040, xy(20, 140), xy(100, 150) })
    packet(0x00, { 0x6800ffff, xy(200, 20) })
    packet(0x00, { 0x72204060, xy(200, 30) })
    packet(0x00, { 0x7c406080, xy(200, 50), 0x00000000 })
    packet(0x00, { 0x76808080, xy(220, 50), 0x00000204 })
    packet(0x00, { 0x67000000, xy(200, 80), 0x00000301, xy(13, 9) })
    packet(0x00, {
        0x3e602040, xy(20, 160), 0x00000000, 0x00206040, xy(80, 160), 0x0148000f, 0x00402060, xy(20, 200), 0x00000f00,
        0x00806020, xy(80, 200), 0x00000f0f,
    })
    -- The mask setting makes the second rectangle keep the first one's pixels.
    packet(0x00, { 0xe6000003, 0x600000ff, xy(240, 100), xy(20, 20), 0x6000ff00, xy(230, 110), xy(20, 20) })
    packet(0x00, { 0xe6000000, 0xe3000000 + 130 * 0x400 + 200, 0xe4000000 + 160 * 0x400 + 260 })
    packet(0x00, { 0x60ffffff, xy(180, 120), xy(120, 60) })
    packet(0x01, { 0x05000000 })
    packet(0x02, {})
    save()
end

-- The GP1 words of a dump, up to its trace begin marker.
local function readDisplaySetup(path)
    local f = io.open(path, 'rb')
    local data = f:read('*a')
    f:close()
    local function word(i) return ffi.cast('const uint32_t*', data)[i] end
    local setup, i = {}, 4
    while i * 4 < #data do
        local kind, length = math.floor(word(i) / 0x1000000), word(i) % 0x1000000
        if kind == 5 then break end
        if kind == 1 then for j = 1, length do setup[#setup + 1] = word(i + j) end end
        i = i + 1 + length
    end
    return setup
end

-- A frame saved from the logger plays as the frame's replay, for the frame as logged and for every kind of
-- edit.
local function checkSaveFrame(path, setup)
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    local player = PCSX.GPU.DumpPlayer
    player.setLogging(true)
    player.rewind()
    local busiest, busiestFrame = 0, 0
    while player.step() do
        local logged = player.getLoggedCount()
        if logged > busiest then busiest, busiestFrame = logged, player.getFrame() end
    end
    -- The hand-written dumps end on the frame that holds the primitives.
    if setup then busiestFrame = player.getFrame() end
    player.seek(busiestFrame)
    local count = player.getLoggedCount()
    local names = {}
    for i = 0, count - 1 do names[#names + 1] = player.getNodeName(i) end
    player.replay()
    local plain = player.getVRAM()
    local saves = {}
    local function save(label, disabled)
        player.replay()
        local vram = player.getVRAM()
        local file = string.format('%s-save-%d.gpd', path, #saves)
        saves[#saves + 1] = {
            label = label,
            file = file,
            vram = vram,
            disabled = disabled,
            edited = countDiffs(plain, vram) > 0,
            saved = player.saveFrame(file),
        }
    end
    save('as logged')
    -- One dump per kind of edit, with every node that takes it edited.
    local function edit(label, set)
        local any = false
        for i = 0, count - 1 do any = set(i) or any end
        if any then save(label) end
        for i = 0, count - 1 do player.clearNodeOverlay(i) end
    end
    edit('coloured', function(i) return player.setNodeColor(i, 0, 0x30a050) end)
    for _, on in ipairs({ true, false }) do
        edit('semi ' .. tostring(on), function(i) return player.setNodeSemiTransparent(i, on) end)
        edit('raw ' .. tostring(on), function(i) return player.setNodeRawTexture(i, on) end)
        edit('Gouraud ' .. tostring(on), function(i)
            if not player.setNodeGouraud(i, on) then return false end
            if on then player.setNodeColor(i, 1, 0x20ff80) end
            return true
        end)
    end
    edit('untextured', function(i) return player.setNodeTextured(i, false) end)
    edit('untextured, doubled',
         function(i) return player.setNodeTextured(i, false) and player.setNodeDoubleColors(i, true) end)
    for parity = 0, 1 do
        local disabled = {}
        for i = parity, count - 1, 2 do
            player.setNodeEnabled(i, false)
            disabled[i] = true
        end
        save(string.format('every other node disabled from %d', parity), disabled)
        for i in pairs(disabled) do player.setNodeEnabled(i, true) end
    end
    local bad, edited, first = 0, 0, nil
    for n, s in ipairs(saves) do
        local diffs, same = -1, true
        if s.saved and player.load(s.file) then
            if n == 1 then first = readDisplaySetup(s.file) end
            player.step()
            diffs = countDiffs(s.vram, player.getVRAM())
            local expected = {}
            for i, name in ipairs(names) do
                if not (s.disabled and s.disabled[i - 1]) then expected[#expected + 1] = name end
            end
            same = player.getLoggedCount() == #expected
            for i, name in ipairs(expected) do same = same and player.getNodeName(i - 1) == name end
            same = same and not player.step()
        end
        if diffs ~= 0 or not same then
            print(string.format('%s: saved frame, %s: %d pixels differ, commands %s', path, s.label, diffs,
                                same and 'match' or 'differ'))
            bad = bad + 1
        end
        if s.edited then edited = edited + 1 end
        os.remove(s.file)
    end
    player.setLogging(false)
    local display = first ~= nil and first[1] == 0
    if display and setup then
        for i, w in ipairs(setup) do
            if first[i + 1] ~= w then
                print(string.format('%s: saved display word %08x, expected %08x', path, first[i + 1] or 0, w))
                display = false
            end
        end
    end
    print(string.format('%s: saved frame %d, %d commands: %d dumps, %d unlike the logged frame, %d mismatches', path,
                        busiestFrame, count, #saves, edited, bad))
    return bad == 0 and edited > 0 and display
end

-- Saves the logged frame to file and plays it. Returns how many pixels differ from vram, or -1 if it wasn't saved.
local function savedDiffs(file, vram)
    local player = PCSX.GPU.DumpPlayer
    local diffs = -1
    if player.saveFrame(file) and player.load(file) then
        player.step()
        diffs = countDiffs(vram, player.getVRAM())
    end
    os.remove(file)
    return diffs
end

-- After a rewind, the first frame starts from the VRAM the dump sets up, not from the last frame played.
local function checkFirstFrame(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    packet(0x00, { 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023 })
    packet(0x05, {})
    packet(0x00, { 0x600000ff, xy(10, 10), xy(20, 20) })
    packet(0x02, {})
    packet(0x00, { 0x6000ff00, xy(200, 200), xy(20, 20) })
    packet(0x02, {})
    save()
    local player = PCSX.GPU.DumpPlayer
    if not player.load(path) then return false end
    player.setLogging(true)
    player.seek(2)
    local last = player.getVRAM()
    player.rewind()
    player.step()
    local played = player.getVRAM()
    player.replay()
    local replayed = countDiffs(played, player.getVRAM())
    local saved = savedDiffs(path .. '-saved', played)
    player.setLogging(false)
    os.remove(path)
    print(string.format('%s: first frame, %d pixels differ in the replay, %d in the saved frame', path, replayed, saved))
    return countDiffs(played, last) > 0 and replayed == 0 and saved == 0
end

-- A frame can end in the middle of an upload, whose finished rows are in VRAM but not in the log yet. The mask
-- setting of the disabled command still holds for them.
local function checkUnfinishedUpload(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    packet(0x00, { 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023 })
    packet(0x05, {})
    packet(0x00, { 0xe6000001, 0x600000ff, xy(10, 10), xy(20, 20) })
    packet(0x00, { 0xa0000000, xy(200, 20), xy(3, 4), 0x11111111, 0x22221111, 0x22222222, 0x33333333 })
    packet(0x02, {})
    save()
    local player = PCSX.GPU.DumpPlayer
    if not player.load(path) then return false end
    player.setLogging(true)
    player.seek(1)
    player.setNodeEnabled(0, false)
    player.replay()
    local replayed = player.getVRAM()
    local saved = savedDiffs(path .. '-saved', replayed)
    player.setLogging(false)
    os.remove(path)
    local pixels = ffi.cast('const uint16_t*', replayed.data)
    local rows = pixels[20 * 1024 + 200] == 0x9111 and pixels[21 * 1024 + 202] == 0xa222 and pixels[22 * 1024 + 200] ==
                     0
    print(string.format('%s: unfinished upload, finished rows %s, %d pixels differ in the saved frame', path,
                        rows and 'drawn' or 'missing', saved))
    return rows and saved == 0
end

-- GP1(00h) and GP1(01h) end an upload in the middle, and what it wrote stays in VRAM. The frame that has the end of
-- it draws the same in the replay and when saved, whether it has the start of the upload or not.
local function checkCutUpload(path, control, held)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    packet(0x00, { 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023 })
    packet(0x05, {})
    local function part(y)
        packet(0x00, { 0xa0000000, xy(200, y), xy(3, 4), 0x11111111, 0x22221111, 0x22222222, 0x33333333 })
    end
    packet(0x00, { 0x600000ff, xy(200, 20), xy(20, 20) })
    part(20)
    packet(0x01, { control })
    packet(0x00, { 0x80000000, xy(200, 20), xy(300, 20), xy(16, 16) })
    packet(0x02, {})
    part(40)
    packet(0x02, {})
    packet(0x01, { control })
    packet(0x00, { 0x80000000, xy(200, 40), xy(300, 40), xy(16, 16) })
    packet(0x02, {})
    save()
    local player = PCSX.GPU.DumpPlayer
    local ok = true
    for frame, y in pairs({ [1] = 20, [3] = 40 }) do
        if not player.load(path) then return false end
        player.setLogging(true)
        player.seek(frame)
        local played = player.getVRAM()
        player.replay()
        local replayed = countDiffs(played, player.getVRAM())
        local saved = savedDiffs(path .. '-saved', played)
        player.setLogging(false)
        local pixels = ffi.cast('const uint16_t*', played.data)
        local function pixel(x, row) return pixels[(y + row) * 1024 + x] end
        local rows = pixel(200, 0) == 0x1111 and pixel(202, 1) == 0x2222 and (pixel(201, 2) == 0x3333) == held and
                         pixel(300, 0) == 0x1111
        print(string.format('%s: upload cut by %08x, frame %d, rows %s, %d pixels differ in the replay, %d in the ' ..
                            'saved frame', path, control, frame, rows and 'as expected' or 'wrong', replayed, saved))
        ok = ok and rows and replayed == 0 and saved == 0
    end
    os.remove(path)
    return ok
end

-- In 480i a command skips the rows of the field it was sent in, and the field can change inside a frame.
local function checkFields(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    packet(0x00, { 0xe1000000, 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023 })
    packet(0x01, { 0x08000024 })
    packet(0x05, {})
    packet(0x07, { 0 })
    packet(0x02, {})
    packet(0x00, { 0x600000ff, xy(10, 10), xy(20, 20) })
    packet(0x07, { 1 })
    packet(0x00, { 0x6000ff00, xy(40, 10), xy(20, 20) })
    packet(0x02, {})
    save()
    local player = PCSX.GPU.DumpPlayer
    if not player.load(path) then return false end
    player.setLogging(true)
    player.seek(2)
    local played = player.getVRAM()
    player.replay()
    local replayed = countDiffs(played, player.getVRAM())
    local saved = savedDiffs(path .. '-saved', played)
    player.setLogging(false)
    os.remove(path)
    local function drawn(x, y) return ffi.cast('const uint16_t*', played.data)[y * 1024 + x] ~= 0 end
    -- Each rectangle has only one of these two rows, and not the same one.
    local first, second = drawn(10, 10), drawn(40, 10)
    local fields = first ~= second and first ~= drawn(10, 11) and second ~= drawn(40, 11)
    print(string.format('%s: fields %s, %d pixels differ in the replay, %d in the saved frame', path,
                        fields and 'seen' or 'not seen', replayed, saved))
    return fields and replayed == 0 and saved == 0
end

-- A frame that cannot be saved is refused without touching the file: one that had the second 1MB of VRAM
-- open, even if it closed it again, or that has it open during an unfinished upload, and an empty log. So is a file
-- that takes no bytes.
local function checkSaveRefused(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    packet(0x05, {})
    packet(0x02, {})
    packet(0x00, { 0x600000ff, xy(10, 10), xy(20, 20) })
    packet(0x02, {})
    packet(0x01, { 0x09000001 })
    packet(0x00, { 0x600000ff, xy(10, 10), xy(20, 20) })
    packet(0x01, { 0x09000000 })
    packet(0x00, { 0x6000ff00, xy(40, 10), xy(20, 20) })
    packet(0x02, {})
    packet(0x01, { 0x09000001 })
    packet(0x00, { 0xa0000000, xy(200, 520), xy(2, 3), 0x11111111, 0x22222222 })
    packet(0x02, {})
    save()
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    local player = PCSX.GPU.DumpPlayer
    local file = path .. '-kept'
    local function attempt()
        local f = io.open(file, 'wb')
        f:write('kept')
        f:close()
        local saved = player.saveFrame(file)
        f = io.open(file, 'rb')
        local kept = f:read('*a') == 'kept'
        f:close()
        return saved, kept
    end
    player.setLogging(true)
    player.seek(1)
    player.seek(2)
    local plain = attempt()
    local full = true
    local probe = io.open('/dev/full', 'rb')
    if probe then
        probe:close()
        full = player.saveFrame('/dev/full') == false
    end
    player.seek(3)
    local bank, bankKept = attempt()
    player.seek(4)
    local upload, uploadKept = attempt()
    player.setLogging(false)
    player.setLogging(true)
    local empty, emptyKept = attempt()
    local noName = pcall(player.saveFrame, nil)
    player.setLogging(false)
    os.remove(file)
    os.remove(path)
    print(string.format('%s: saved %s, second bank %s (kept %s), upload to it %s (kept %s), empty log %s (kept %s), full disk refused %s, no name %s',
                        path, tostring(plain), tostring(bank), tostring(bankKept), tostring(upload), tostring(uploadKept),
                        tostring(empty), tostring(emptyKept), tostring(full), noName and 'accepted' or 'refused'))
    return plain and full and not noName and not bank and bankKept and not upload and uploadKept and not empty and
               emptyKept
end

-- GP1(00h) clears the texture page the command decoder keeps, so the replay of a frame that follows one starts
-- from page 0, as its sprites were drawn, and not from the page set before the reset.
local function checkReset(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    local area = { 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023 }
    packet(0x00, area)
    for _, page in ipairs({ { 0, 0x7c1f }, { 512, 0x03e0 } }) do
        local texels = { 0xa0000000, xy(page[1], 0), xy(16, 16) }
        for i = 0, 127 do texels[#texels + 1] = page[2] * 0x10001 end
        packet(0x00, texels)
    end
    packet(0x05, {})
    -- A 15-bit page at x 512, then the reset at the end of the frame.
    packet(0x00, { 0xe1000108 })
    packet(0x00, { 0x65000000, xy(20, 100), 0x00000000, xy(8, 8) })
    packet(0x01, { 0x00000000 })
    packet(0x00, area)
    packet(0x02, {})
    -- 4-bit texels through the palette at the top left of page 0: 0x7c1f holds 15, 1, 12 and 7, so the first
    -- pixel of the sprite is palette entry 15.
    packet(0x00, { 0x65000000, xy(200, 200), 0x00000000, xy(8, 8) })
    packet(0x02, {})
    save()
    if not PCSX.GPU.DumpPlayer.load(path) then return false end
    local player = PCSX.GPU.DumpPlayer
    player.setLogging(true)
    player.seek(2)
    local played = player.getVRAM()
    player.replay()
    local replayed = countDiffs(played, player.getVRAM())
    player.setLogging(false)
    os.remove(path)
    local function pixel(x, y) return ffi.cast('const uint16_t*', played.data)[y * 1024 + x] % 0x8000 end
    local before, after = pixel(20, 100), pixel(200, 200)
    print(string.format('%s: sprite before the reset %04x, after it %04x, %d pixels differ in the replay', path, before,
                        after, replayed))
    return before == 0x03e0 and after == 0x7c1f and replayed == 0
end

-- The sprite flips and the dither bit come from GP0(E1h) alone. With that command disabled, the replay draws
-- without them, as the saved frame does.
local function checkDisabledDrawMode(path)
    local packet, save = dumpWriter(path)
    packet(0x01, { 0x00000000 })
    -- A 15-bit page at x 512, no flips, no dither.
    packet(0x00, { 0xe1000108, 0xe3000000, 0xe4000000 + 511 * 0x400 + 1023 })
    -- Texels that all differ at u 0, one grey at u 16.
    local texels = { 0xa0000000, xy(512, 0), xy(16, 16) }
    for i = 0, 127 do texels[#texels + 1] = 0x84218001 + i * 0x00020002 end
    packet(0x00, texels)
    texels = { 0xa0000000, xy(528, 0), xy(16, 16) }
    for _ = 0, 127 do texels[#texels + 1] = 0x52945294 end
    packet(0x00, texels)
    packet(0x05, {})
    packet(0x02, {})
    packet(0x00, { 0xe1003308 })
    packet(0x00, { 0x65000000, xy(20, 20), 0x00000f0f, xy(16, 16) })
    packet(0x00, {
        0x3c404040, xy(100, 20), 0x00000010, 0x00606060, xy(115, 20), 0x0108001f, 0x00808080, xy(100, 35), 0x00000f10,
        0x00a0a0a0, xy(115, 35), 0x00000f1f,
    })
    packet(0x02, {})
    save()
    local player = PCSX.GPU.DumpPlayer
    if not player.load(path) then return false end
    player.setLogging(true)
    player.seek(2)
    local played = player.getVRAM()
    player.replay()
    local plain = countDiffs(played, player.getVRAM())
    player.setNodeEnabled(0, false)
    player.replay()
    local replayed = player.getVRAM()
    local saved = savedDiffs(path .. '-saved', replayed)
    player.setLogging(false)
    os.remove(path)
    local function changed(x0, y0)
        local a, b = ffi.cast('const uint16_t*', played.data), ffi.cast('const uint16_t*', replayed.data)
        local n = 0
        for y = y0, y0 + 15 do
            for x = x0, x0 + 15 do if a[y * 1024 + x] ~= b[y * 1024 + x] then n = n + 1 end end
        end
        return n
    end
    local sprite, polygon = changed(20, 20), changed(100, 20)
    print(string.format(
              '%s: draw mode disabled, %d sprite and %d polygon pixels change, %d differ in the replay as ' ..
                  'logged, %d in the saved frame', path, sprite, polygon, plain, saved))
    return plain == 0 and sprite > 0 and polygon > 0 and saved == 0
end

local tmp = os.tmpname()
os.remove(tmp)
local first, second = tmp .. '-1.gpd', tmp .. '-2.gpd'

-- A dump has to end on a frame that changed VRAM, or the one-frame-short
-- control matches by construction. The shell does not redraw on every vsync,
-- so each stop waits for the first vsync at or past its mark that did.
local vsyncs = 0
local ok = true
local previous
local stage = 0
Listener = PCSX.Events.createEventListener('GPU::Vsync', function()
    vsyncs = vsyncs + 1
    local vram = PCSX.GPU.getVRAM()
    local current = ffi.string(vram.data, vram.size)
    local changed = previous ~= nil and current ~= previous
    previous = current
    if stage == 0 and vsyncs >= 60 then
        PCSX.GPU.startDump(first)
        stage = 1
    elseif stage == 1 and vsyncs >= 120 and changed then
        PCSX.GPU.stopDump()
        ok = check(first) and ok
        ok = checkLogger(first) and ok
        ok = checkEmptyFrame(first) and ok
        ok = checkSeek(first) and ok
        ok = checkOverlay(first) and ok
        ok = checkRetype(first) and ok
        local synthetic = tmp .. '-3.gpd'
        writeSyntheticDump(synthetic)
        ok = checkRetype(synthetic, true) and ok
        ok = checkTextureOff(synthetic) and ok
        ok = checkDisabledFirstCommand(tmp .. '-4.gpd') and ok
        ok = checkReset(tmp .. '-6.gpd') and ok
        ok = checkFields(tmp .. '-7.gpd') and ok
        ok = checkFirstFrame(tmp .. '-8.gpd') and ok
        ok = checkSaveRefused(tmp .. '-5.gpd') and ok
        ok = checkDisabledDrawMode(tmp .. '-9.gpd') and ok
        ok = checkUnfinishedUpload(tmp .. '-10.gpd') and ok
        ok = checkCutUpload(tmp .. '-11.gpd', 0x01000000, true) and ok
        ok = checkCutUpload(tmp .. '-12.gpd', 0x00000000, false) and ok
        ok = checkSaveFrame(first) and ok
        ok = checkSaveFrame(synthetic, {}) and ok
        writeCommandsDump(synthetic)
        ok = checkSaveFrame(synthetic, displaySetup) and ok
        os.remove(synthetic)
        stage = 2
    elseif stage == 2 and vsyncs >= 150 then
        -- The player keeps its GPU while the emulated one runs on.
        PCSX.GPU.startDump(second)
        stage = 3
    elseif stage == 3 and vsyncs >= 240 and changed then
        PCSX.GPU.stopDump()
        ok = check(second) and ok
        os.remove(first)
        os.remove(second)
        PCSX.quit(ok and 0 or 1)
    elseif vsyncs > 1000 then
        PCSX.quit(2)
    end
end)
