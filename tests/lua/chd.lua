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

TestChd = {}

local CD_FRAME_SIZE = 2448
local CD_FRAMES_PER_HUNK = 8
local CD_HUNK_BYTES = CD_FRAME_SIZE * CD_FRAMES_PER_HUNK
local CD_TRACK_PADDING = 4

local content = string.rep('0123456789ABCDEF', 256)

local function be32(v)
    return string.char(math.floor(v / 16777216) % 256, math.floor(v / 65536) % 256, math.floor(v / 256) % 256, v % 256)
end

local function be64(v)
    local hi = math.floor(v / 4294967296)
    local lo = v % 4294967296
    return be32(hi) .. be32(lo)
end

local function swap16(s)
    local out = {}
    for i = 1, #s, 2 do
        out[#out + 1] = s:sub(i + 1, i + 1)
        out[#out + 1] = s:sub(i, i)
    end
    return table.concat(out)
end

-- Build a valid uncompressed CHD v5 image in memory.
-- metaEntries = { { tag = 'CHT2', data = '...' }, ... }
-- frames = array of 2448-byte strings (or nil for zero-filled frame)
-- opts = optional { unitbytes = 2448, hunkbytes = 19584, parentsha1 = string(20) }
local function buildChdV5(metaEntries, frames, opts)
    opts = opts or {}
    local unitbytes = opts.unitbytes or CD_FRAME_SIZE
    local hunkbytes = opts.hunkbytes or CD_HUNK_BYTES
    local framesPerHunk = math.floor(hunkbytes / unitbytes)
    local numFrames = math.max(#frames, 1)
    local totalHunks = math.ceil(numFrames / framesPerHunk)
    local logicalBytes = numFrames * unitbytes

    local headerSize = 124
    local mapOffset = headerSize
    local mapSize = totalHunks * 4
    local metaOffset = (#metaEntries > 0) and (mapOffset + mapSize) or 0

    local metaChunks = {}
    local curMetaPos = mapOffset + mapSize
    for i, entry in ipairs(metaEntries) do
        local payload = entry.data
        local entrySize = 16 + #payload
        local nextOff = (i < #metaEntries) and (curMetaPos + entrySize) or 0
        metaChunks[#metaChunks + 1] = entry.tag .. be32(#payload) .. be64(nextOff) .. payload
        curMetaPos = curMetaPos + entrySize
    end
    local metaBlob = table.concat(metaChunks)

    local firstHunkBlock = math.max(1, math.ceil(curMetaPos / hunkbytes))
    local dataStartOffset = firstHunkBlock * hunkbytes
    local preDataPad = string.rep('\0', dataStartOffset - curMetaPos)

    local mapEntries = {}
    for h = 0, totalHunks - 1 do mapEntries[#mapEntries + 1] = be32(firstHunkBlock + h) end
    local mapBlob = table.concat(mapEntries)

    local zeroFrame = string.rep('\0', unitbytes)
    local hunkChunks = {}
    for h = 0, totalHunks - 1 do
        for f = 0, framesPerHunk - 1 do
            local idx = h * framesPerHunk + f + 1
            hunkChunks[#hunkChunks + 1] = frames[idx] or zeroFrame
        end
    end

    local zero20 = string.rep('\0', 20)
    local parentSha1 = opts.parentsha1 or zero20
    local header = 'MComprHD' .. be32(headerSize) .. be32(5) .. string.rep('\0', 16) .. be64(logicalBytes) ..
                       be64(mapOffset) .. be64(metaOffset) .. be32(hunkbytes) .. be32(unitbytes) .. zero20 .. zero20 ..
                       parentSha1

    return header .. mapBlob .. metaBlob .. preDataPad .. table.concat(hunkChunks)
end

local function buildIsoSectors()
    local out = Support.File.buffer()
    local builder = PCSX.isoBuilder(out)
    builder:writeLicense()
    local root = builder:createRoot(1)
    local data = Support.File.buffer()
    data:write(content)
    data:rSeek(0)
    builder:createFile(root, 'TEST.DAT', data)
    builder:close()

    local size = out:size()
    lu.assertEquals(size % 2352, 0)
    local count = size / 2352
    out:rSeek(0)
    local sectors = {}
    for i = 1, count do sectors[i] = tostring(out:read(2352)) end
    return sectors
end

local function writeFile(path, bytes)
    local f = io.open(path, 'wb')
    lu.assertNotNil(f)
    f:write(bytes)
    f:close()
end

function TestChd:setUp()
    self.base = os.tmpname()
    self.cleanup = { self.base }
end

function TestChd:tearDown()
    for _, p in ipairs(self.cleanup) do os.remove(p) end
end

function TestChd:addTemp(path, bytes)
    self.cleanup[#self.cleanup + 1] = path
    writeFile(path, bytes)
    return path
end

function TestChd:test_singleTrackIsoAndBufferFile()
    local sectors = buildIsoSectors()
    local frames = {}
    local zeroSub = string.rep('\0', 96)
    for i, s in ipairs(sectors) do frames[i] = s .. zeroSub end
    local meta = {
        {
            tag = 'CHT2',
            data = string.format(
                'TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:%d PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0', #sectors),
        },
    }
    local chdBytes = buildChdV5(meta, frames)

    -- Open from disk
    local chdPath = self:addTemp(self.base .. '.chd', chdBytes)
    local iso = PCSX.openIso(chdPath)
    lu.assertFalse(iso:failed())
    lu.assertEquals(iso:getTN(), 1)
    local file = iso:createReader():open('TEST.DAT;1')
    lu.assertFalse(file:failed())
    lu.assertEquals(file:size(), #content)
    lu.assertEquals(tostring(file:read(#content)), content)

    -- Open directly from an in-memory BufferFile (no path / extension)
    local buf = Support.File.buffer()
    buf:write(chdBytes)
    buf:rSeek(0)
    local memIso = PCSX.openIso(buf)
    lu.assertFalse(memIso:failed())
    lu.assertEquals(memIso:getTN(), 1)
    local memFile = memIso:createReader():open('TEST.DAT;1')
    lu.assertFalse(memFile:failed())
    lu.assertEquals(tostring(memFile:read(#content)), content)
end

function TestChd:test_chdPriorityOverSiblingCue()
    local sectors = buildIsoSectors()
    local frames = {}
    local zeroSub = string.rep('\0', 96)
    for i, s in ipairs(sectors) do frames[i] = s .. zeroSub end
    local chdBytes = buildChdV5({
        {
            tag = 'CHT2',
            data = string.format(
                'TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:%d PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0', #sectors),
        },
    }, frames)

    local chdPath = self:addTemp(self.base .. '.chd', chdBytes)
    -- Put a dummy .cue next to the .chd pointing at a nonexistent bin; opening .chd must still load the CHD.
    self:addTemp(self.base .. '.cue', 'FILE "nonexistent.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n')

    local iso = PCSX.openIso(chdPath)
    lu.assertFalse(iso:failed())
    local file = iso:createReader():open('TEST.DAT;1')
    lu.assertFalse(file:failed())
    lu.assertEquals(tostring(file:read(#content)), content)
end

function TestChd:test_multiTrackPaddingPregapAndCddaSwap()
    local zeroSub = string.rep('\0', 96)
    local zeroData = string.rep('\0', 2352)
    -- Little-endian marker expected by PS1 SPU; stored big-endian inside CHD audio frames.
    local function markerLE(n) return string.rep(string.char(n, 0xa5, 0x5a, 0xc3), 588) end
    local function pad4(n) return math.floor((n + CD_TRACK_PADDING - 1) / CD_TRACK_PADDING) * CD_TRACK_PADDING end

    local frames = {}
    local function appendTrack(trackFrames)
        for _, f in ipairs(trackFrames) do frames[#frames + 1] = f end
        local padded = pad4(#trackFrames)
        for _ = #trackFrames + 1, padded do frames[#frames + 1] = zeroData .. zeroSub end
    end

    -- Track 1: DATA, 10 frames (padded to 12 in CHD). Disc LBA 0..9.
    local t1 = {}
    for i = 1, 10 do t1[i] = zeroData .. zeroSub end
    appendTrack(t1)

    -- Track 2: AUDIO, 10 frames (padded to 12 in CHD). Disc LBA 10..19.
    local t2 = {}
    for i = 0, 9 do t2[i + 1] = swap16(markerLE(10 + i)) .. zeroSub end
    appendTrack(t2)

    -- Track 3: AUDIO, 15 frames with 5 in-file pregap frames (PGTYPE:VAUDIO). Disc LBA 20..34 (INDEX 01 = 25).
    local t3 = {}
    for i = 0, 14 do t3[i + 1] = swap16(markerLE(20 + i)) .. zeroSub end
    appendTrack(t3)

    -- Track 4: AUDIO, 10 frames with 5 virtual pregap frames (PGTYPE:AUDIO).
    -- Disc LBA 35..39 = silence, 40..49 = audio (INDEX 01 = 40).
    local t4 = {}
    for i = 0, 9 do t4[i + 1] = swap16(markerLE(40 + i)) .. zeroSub end
    appendTrack(t4)

    local chdBytes = buildChdV5({
        {
            tag = 'CHT2',
            data = 'TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:10 PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0',
        },
        {
            tag = 'CHT2',
            data = 'TRACK:2 TYPE:AUDIO SUBTYPE:NONE FRAMES:10 PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0',
        },
        {
            tag = 'CHT2',
            data = 'TRACK:3 TYPE:AUDIO SUBTYPE:NONE FRAMES:15 PREGAP:5 PGTYPE:VAUDIO PGSUB:NONE POSTGAP:0',
        },
        {
            tag = 'CHT2',
            data = 'TRACK:4 TYPE:AUDIO SUBTYPE:NONE FRAMES:10 PREGAP:5 PGTYPE:AUDIO PGSUB:NONE POSTGAP:0',
        },
    }, frames)

    local buf = Support.File.buffer()
    buf:write(chdBytes)
    buf:rSeek(0)
    local iso = PCSX.openIso(buf)
    lu.assertFalse(iso:failed())
    lu.assertEquals(iso:getTN(), 4)

    local function readAudioSector(lba)
        local f = iso:open(lba + 150, 2352, 'RAW')
        local data = tostring(f:read(2352))
        f:close()
        return data
    end

    -- Track 2 audio (verifies 4-frame padding after Track 1 + big-endian to little-endian swap)
    for lba = 10, 19 do lu.assertEquals(readAudioSector(lba), markerLE(lba)) end
    -- Track 3 in-file pregap (20..24) + audio (25..34)
    for lba = 20, 34 do lu.assertEquals(readAudioSector(lba), markerLE(lba)) end
    -- Track 4 virtual pregap (35..39): silence
    for lba = 35, 39 do lu.assertEquals(readAudioSector(lba), zeroData) end
    -- Track 4 audio (40..49)
    for lba = 40, 49 do lu.assertEquals(readAudioSector(lba), markerLE(lba)) end
end

function TestChd:test_mode1SynthesisAndChtrFallback()
    local sectors = buildIsoSectors()
    local frames = {}
    local padTail = string.rep('\0', CD_FRAME_SIZE - 2048)
    for i, s in ipairs(sectors) do
        -- Extract 2048-byte Mode 2 Form 1 user payload (offset 24) and store as TYPE:MODE1.
        frames[i] = s:sub(25, 24 + 2048) .. padTail
    end

    -- Also exercises legacy CHTR (v1 track metadata) fallback.
    local chdBytes = buildChdV5({
        { tag = 'CHTR', data = string.format('TRACK:1 TYPE:MODE1 SUBTYPE:NONE FRAMES:%d', #sectors) },
    }, frames)

    local buf = Support.File.buffer()
    buf:write(chdBytes)
    buf:rSeek(0)
    local iso = PCSX.openIso(buf)
    lu.assertFalse(iso:failed())
    local file = iso:createReader():open('TEST.DAT;1')
    lu.assertFalse(file:failed())
    lu.assertEquals(file:size(), #content)
    lu.assertEquals(tostring(file:read(#content)), content)
end

function TestChd:test_rejectInvalidNonCdAndDeltaChds()
    local zeroFrame = string.rep('\0', CD_FRAME_SIZE)

    -- 1. Hard disk CHD (non-CD unit size + GDDD metadata)
    local hddBytes = buildChdV5({ { tag = 'GDDD', data = 'CYLS:1,HEADS:1,SECS:1,BPS:512' } },
                                { string.rep('\0', 512) }, { unitbytes = 512, hunkbytes = 4096 })
    local hddBuf = Support.File.buffer()
    hddBuf:write(hddBytes)
    hddBuf:rSeek(0)
    lu.assertTrue(PCSX.openIso(hddBuf):failed())

    -- 2. GD-ROM CHD (2448-byte frames, but CHGD metadata rather than CHT2/CHTR)
    local gdBytes = buildChdV5({
        {
            tag = 'CHGD',
            data = 'TRACK:1 TYPE:MODE1_RAW SUBTYPE:NONE FRAMES:8 PAD:0 PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0',
        },
    }, { zeroFrame })
    local gdBuf = Support.File.buffer()
    gdBuf:write(gdBytes)
    gdBuf:rSeek(0)
    lu.assertTrue(PCSX.openIso(gdBuf):failed())

    -- 3. Parent/differencing (delta) CHD (non-zero parentsha1)
    local deltaBytes = buildChdV5({
        {
            tag = 'CHT2',
            data = 'TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:8 PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0',
        },
    }, { zeroFrame }, { parentsha1 = string.rep('\x11', 20) })
    local deltaBuf = Support.File.buffer()
    deltaBuf:write(deltaBytes)
    deltaBuf:rSeek(0)
    lu.assertTrue(PCSX.openIso(deltaBuf):failed())

    -- 4. Truncated/corrupt CHD with valid magic (must NOT fall back to raw ISO)
    local badBuf = Support.File.buffer()
    badBuf:write('MComprHD' .. string.rep('\0', 64))
    badBuf:rSeek(0)
    lu.assertTrue(PCSX.openIso(badBuf):failed())

    -- 5. Truncated 7-byte signature on a .chd file on disk (must NOT mount as raw ISO)
    local shortChdPath = self:addTemp(self.base .. '.short.chd', 'MComprH')
    lu.assertTrue(PCSX.openIso(shortChdPath):failed())

    -- 6. Track declaring more frames than logicalbytes (within final hunk padding)
    local overLogicalBytes = buildChdV5({
        {
            tag = 'CHT2',
            data = 'TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:8 PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0',
        },
    }, { zeroFrame, zeroFrame })
    local overLogicalBuf = Support.File.buffer()
    overLogicalBuf:write(overLogicalBytes)
    overLogicalBuf:rSeek(0)
    lu.assertTrue(PCSX.openIso(overLogicalBuf):failed())

    -- 7. 32-bit LBA wraparound and 8-bit MSF minute wraparound from extreme POSTGAP
    for _, postgap in ipairs({ 1151999, 4294967295 }) do
        local wrapBytes = buildChdV5({
            {
                tag = 'CHT2',
                data = string.format(
                    'TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:1 PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:%u',
                    postgap),
            },
        }, { zeroFrame })
        local wrapBuf = Support.File.buffer()
        wrapBuf:write(wrapBytes)
        wrapBuf:rSeek(0)
        lu.assertTrue(PCSX.openIso(wrapBuf):failed())
    end
end

function TestChd:test_subchannelAndPpfSidecar()
    local sectors = buildIsoSectors()
    local zeroSub = string.rep('\0', 96)
    local frames = {}
    for i, s in ipairs(sectors) do frames[i] = s .. zeroSub end

    -- Verify both RW (cooked) and RW_RAW subchannel track metadata parse and read cleanly.
    for _, subType in ipairs({ 'RW', 'RW_RAW' }) do
        local chdBytes = buildChdV5({
            {
                tag = 'CHT2',
                data = string.format(
                    'TRACK:1 TYPE:MODE2_RAW SUBTYPE:%s FRAMES:%d PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0', subType,
                    #sectors),
            },
        }, frames)
        local buf = Support.File.buffer()
        buf:write(chdBytes)
        buf:rSeek(0)
        local iso = PCSX.openIso(buf)
        lu.assertFalse(iso:failed())
        local file = iso:createReader():open('TEST.DAT;1')
        lu.assertFalse(file:failed())
        lu.assertEquals(tostring(file:read(#content)), content)
    end

    -- Verify sibling .ppf patching applies on top of a .chd image.
    local chdBytes = buildChdV5({
        {
            tag = 'CHT2',
            data = string.format(
                'TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:%d PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0', #sectors),
        },
    }, frames)
    local chdPath = self:addTemp(self.base .. '.ppf_test.chd', chdBytes)
    -- Patch first 4 bytes of sector 0 (offset 0) to 'PATCH' prefix ('PATC') via PPF1.
    local ppf1 = 'PPF10' .. '\0' .. string.rep(' ', 50) .. '\0\0\0\0' .. '\4' .. 'PATC'
    self:addTemp(self.base .. '.ppf_test.ppf', ppf1)

    local iso = PCSX.openIso(chdPath)
    lu.assertFalse(iso:failed())
    local raw = iso:open(0, 2352, 'RAW')
    lu.assertEquals(tostring(raw:read(4)), 'PATC')
    raw:close()
end
