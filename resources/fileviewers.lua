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

-- File viewers for the ISO browser: TIM images, fonts stored as TIM images,
-- raw pixel data with a user-supplied geometry, text, and sounds. The ISO browser calls
-- PCSX.FileViewers.open(file) when the user asks to view a file, then calls
-- draw() on the returned object every frame inside its window, and close()
-- once the window is closed.
--
-- Images decode into an RGBA buffer uploaded as a GL texture, re-uploaded
-- only when a knob changes. Sub-byte pixels are taken low bits first, as the
-- GPU stores them.

PCSX.FileViewers = PCSX.FileViewers or {}

local MAX_DIM = 4096

-- 15-bit colour to 0xAABBGGRR. 0x0000 is transparent, as the GPU treats it
-- when drawing textures.
local function psxColour(c)
    if c == 0 then return 0 end
    local r = c & 0x1f
    local g = (c >> 5) & 0x1f
    local b = (c >> 10) & 0x1f
    r = (r << 3) | (r >> 2)
    g = (g << 3) | (g >> 2)
    b = (b << 3) | (b >> 2)
    return 0xff000000 | (b << 16) | (g << 8) | r
end

local function grey(v, max)
    local g = math.floor(v * 255 / max)
    return 0xff000000 | (g << 16) | (g << 8) | g
end

-- A texture holder: upload(pix, w, h) replaces the content, draw(zoom) shows it.
local function newTexture()
    local t = {}
    function t:upload(pix, w, h)
        if not self.id then
            local id = ffi.new('GLuint[1]')
            gl.glGenTextures(1, id)
            self.id = id[0]
        end
        gl.glBindTexture(gl.GL_TEXTURE_2D, self.id)
        gl.glTexParameteri(gl.GL_TEXTURE_2D, gl.GL_TEXTURE_MIN_FILTER, gl.GL_NEAREST)
        gl.glTexParameteri(gl.GL_TEXTURE_2D, gl.GL_TEXTURE_MAG_FILTER, gl.GL_NEAREST)
        gl.glPixelStorei(gl.GL_UNPACK_ALIGNMENT, 4)
        gl.glTexImage2D(gl.GL_TEXTURE_2D, 0, gl.GL_RGBA, w, h, 0, gl.GL_RGBA, gl.GL_UNSIGNED_BYTE, pix)
        self.w, self.h = w, h
    end
    function t:draw(zoom)
        if self.id and self.w then imgui.Image(tonumber(self.id), self.w * zoom, self.h * zoom) end
    end
    function t:delete()
        if not self.id then return end
        local id = ffi.new('GLuint[1]', self.id)
        gl.glDeleteTextures(1, id)
        self.id = nil
    end
    return t
end

-- Reads `count` pixels of `bpp` bits starting at `byteOffset` into `data`,
-- calling put(index, value).
local function readPixels(data, size, byteOffset, bpp, count, put)
    if bpp >= 8 then
        local step = bpp / 8
        for i = 0, count - 1 do
            local p = byteOffset + i * step
            if p + step > size then return end
            local v
            if bpp == 8 then
                v = data[p]
            elseif bpp == 16 then
                v = data[p] + data[p + 1] * 256
            else
                v = data[p] + data[p + 1] * 256 + data[p + 2] * 65536
            end
            put(i, v)
        end
    else
        local perByte = 8 / bpp
        local mask = (1 << bpp) - 1
        for i = 0, count - 1 do
            local p = byteOffset + math.floor(i / perByte)
            if p >= size then return end
            local shift = (i % perByte) * bpp
            put(i, (data[p] >> shift) & mask)
        end
    end
end

-- Reads the first `limit` bytes of the file, or all of it if it is shorter.
local function readHead(file, limit)
    local size = math.min(file:size(), limit)
    return file:readAt(size, 0), size
end

local timBpp = { [0] = 4, [1] = 8, [2] = 16, [3] = 24 }

-- Returns a description of the TIM in `file`, or nil if it is not structurally
-- one. A TIM whose pixel block claims more bytes than the file holds is
-- returned with truncated = true.
function PCSX.FileViewers.parseTim(file)
    local size = file:size()
    if size < 20 or file:readU32At(0) ~= 0x10 then return nil end
    local flags = file:readU32At(4)
    if (flags & ~0xf) ~= 0 then return nil end
    local tim = { bpp = timBpp[flags & 3], hasClut = (flags & 8) ~= 0, size = size }
    local off = 8
    if tim.hasClut then
        local len = file:readU32At(off)
        local w, h = file:readU16At(off + 8), file:readU16At(off + 10)
        if len ~= 12 + w * h * 2 or off + len > size then return nil end
        tim.clut = { x = file:readU16At(off + 4), y = file:readU16At(off + 6), w = w, h = h, offset = off + 12 }
        off = off + len
    end
    if off + 12 > size then return nil end
    local len = file:readU32At(off)
    local w, h = file:readU16At(off + 8), file:readU16At(off + 10)
    if w == 0 or h == 0 then return nil end
    local expected = 12 + w * h * 2
    if len ~= expected then
        -- Some games ship a pixel block length field larger than the pixels,
        -- with w * h ending exactly at the end of the file. Accept that case
        -- and nothing looser.
        if off + expected ~= size then return nil end
        tim.badLength = len
    end
    tim.pix = { x = file:readU16At(off + 4), y = file:readU16At(off + 6), w = w, h = h, offset = off + 12 }
    tim.truncated = off + expected > size
    tim.width = math.floor(w * 16 / tim.bpp)
    tim.height = h
    tim.tooLarge = tim.width > MAX_DIM or tim.height > MAX_DIM
    if tim.clut and tim.bpp <= 8 then
        tim.paletteSize = tim.bpp == 4 and 16 or 256
        tim.palettes = math.max(1, math.floor(tim.clut.w * tim.clut.h / tim.paletteSize))
    end
    return tim
end

local function timInfo(tim)
    local lines = {
        string.format('%d bpp, %dx%d pixels, VRAM %d,%d', tim.bpp, tim.width, tim.height, tim.pix.x, tim.pix.y),
    }
    if tim.clut then
        lines[#lines + 1] = string.format('CLUT block %dx%d at VRAM %d,%d', tim.clut.w, tim.clut.h, tim.clut.x, tim.clut.y)
    end
    if tim.badLength then
        lines[#lines + 1] = string.format('Pixel block length field says %d, the pixels take %d.',
            tim.badLength, tim.pix.w * tim.pix.h * 2 + 12)
    end
    if tim.truncated then
        lines[#lines + 1] = string.format('Pixel block needs %d bytes, the file has %d.',
            tim.pix.w * tim.pix.h * 2 + 12, tim.size - tim.pix.offset + 12)
    end
    if tim.tooLarge then
        lines[#lines + 1] = string.format('Larger than %dx%d, not displayed.', MAX_DIM, MAX_DIM)
    end
    return table.concat(lines, '\n')
end

-- The colours of one of the TIM's palettes, indexed by pixel value, or nil if
-- it has no palette.
local function timPalette(data, size, tim, palette)
    if not tim.paletteSize then return nil end
    local lut = {}
    local base = tim.clut.offset + palette * tim.paletteSize * 2
    for i = 0, tim.paletteSize - 1 do
        local p = base + i * 2
        lut[i] = p + 1 < size and psxColour(data[p] + data[p + 1] * 256) or 0
    end
    return lut
end

local function decodeTim(file, tim, palette)
    local data, size = readHead(file, tim.pix.offset + tim.pix.w * tim.pix.h * 2)
    local w, h = tim.width, tim.height
    local pix = ffi.new('uint32_t[?]', w * h)
    local lut = timPalette(data, size, tim, palette)
    readPixels(data, size, tim.pix.offset, tim.bpp, w * h, function(i, v)
        if lut then
            pix[i] = lut[v] or 0
        elseif tim.bpp == 16 then
            pix[i] = psxColour(v)
        elseif tim.bpp == 24 then
            pix[i] = 0xff000000 | v
        else
            pix[i] = grey(v, (1 << tim.bpp) - 1)
        end
    end)
    return pix, w, h
end

-- Viewer for a structurally valid TIM. openFile() returns the file to decode.
function PCSX.FileViewers.timViewer(openFile, tim)
    local v = { name = 'TIM', palette = 0, zoom = 2, texture = newTexture() }
    function v.draw()
        imgui.TextUnformatted(timInfo(tim))
        if tim.truncated or tim.tooLarge then return end
        local dirty = not v.uploaded
        if tim.palettes and tim.palettes > 1 then
            local changed, n = imgui.SliderInt('palette', v.palette, 0, tim.palettes - 1)
            if changed then v.palette, dirty = n, true end
        end
        local zc, z = imgui.SliderInt('zoom', v.zoom, 1, 8)
        if zc then v.zoom = z end
        if dirty then
            local ok, err = pcall(function() v.texture:upload(decodeTim(openFile(), tim, v.palette)) end)
            v.err = not ok and tostring(err) or nil
            v.uploaded = true
        end
        if v.err then imgui.TextUnformatted('Error: ' .. v.err) end
        v.texture:draw(v.zoom)
    end
    function v.close() v.texture:delete() end
    return v
end

local rawBpps = { 1, 2, 4, 8, 16, 24 }

-- Viewer for arbitrary data with a user-supplied geometry.
function PCSX.FileViewers.rawViewer(openFile)
    local v = { name = 'Raw image', bppIndex = 4, width = 256, height = 0, header = 0, zoom = 2, texture = newTexture() }
    function v.draw()
        local dirty = not v.uploaded
        for i, b in ipairs(rawBpps) do
            if i > 1 then imgui.SameLine() end
            if imgui.RadioButton(b .. ' bpp', v.bppIndex == i) then
                if v.bppIndex ~= i then v.bppIndex, dirty = i, true end
            end
        end
        imgui.PushItemWidth(200)
        local c, n
        c, n = imgui.InputInt('width', v.width, 1, 16)
        if c then v.width, dirty = math.max(1, math.min(MAX_DIM, n)), true end
        c, n = imgui.InputInt('height (0 = fit)', v.height, 1, 16)
        if c then v.height, dirty = math.max(0, math.min(MAX_DIM, n)), true end
        c, n = imgui.InputInt('header bytes', v.header, 1, 16)
        if c then v.header, dirty = math.max(0, n), true end
        c, n = imgui.SliderInt('zoom', v.zoom, 1, 8)
        if c then v.zoom = n end
        imgui.PopItemWidth()
        if dirty then
            local ok, err = pcall(function()
                local file = openFile()
                local bpp = rawBpps[v.bppIndex]
                local w = v.width
                local available = math.max(0, file:size() - v.header)
                local h = v.height
                if h == 0 then h = math.ceil(available * 8 / bpp / w) end
                h = math.max(1, math.min(MAX_DIM, h))
                local data, size = readHead(file, v.header + math.ceil(w * h * bpp / 8))
                local pix = ffi.new('uint32_t[?]', w * h)
                local max = bpp <= 8 and ((1 << bpp) - 1) or nil
                readPixels(data, size, v.header, bpp, w * h, function(i, val)
                    if bpp == 16 then
                        pix[i] = 0xff000000 | psxColour(val)
                    elseif bpp == 24 then
                        pix[i] = 0xff000000 | val
                    else
                        pix[i] = grey(val, max)
                    end
                end)
                v.texture:upload(pix, w, h)
                v.info = string.format('%dx%d, %d bytes after the header', w, h, available)
            end)
            v.err = not ok and tostring(err) or nil
            v.uploaded = true
        end
        if v.info then imgui.TextUnformatted(v.info) end
        if v.err then imgui.TextUnformatted('Error: ' .. v.err) end
        v.texture:draw(v.zoom)
    end
    function v.close() v.texture:delete() end
    return v
end

local soundFormats = { 'SPU ADPCM', 'PCM 16 bits', 'PCM 8 bits' }
local MAX_SOUND_BYTES = 16 * 1024 * 1024
local MAX_PLOT_POINTS = 200000

-- Decodes the sound described by the viewer's knobs into one int16_t array
-- per channel. Returns the arrays, the number of samples per channel, the
-- bytes to hand to PCSX.SPU.playAudio, and an info string.
local function decodeSound(file, v)
    local available = math.max(0, file:size() - v.offset)
    local length = v.length == 0 and available or math.min(v.length, available)
    local capped = length > MAX_SOUND_BYTES
    if capped then length = MAX_SOUND_BYTES end
    local suffix = capped and ', first 16 MB only' or ''
    if v.format == 1 then
        local blocks = math.floor(length / 16)
        local data = file:readAt(blocks * 16, v.offset)
        local endBlock
        for i = 0, blocks - 1 do
            if (data.data[i * 16 + 1] & 1) ~= 0 then
                endBlock = i
                break
            end
        end
        if v.stopAtEnd and endBlock then blocks = endBlock + 1 end
        local samples = ffi.new('int16_t[?]', blocks * 28 + 1)
        local decoder = PCSX.Adpcm.NewDecoder()
        for i = 0, blocks - 1 do decoder:decodeSPUBlock(data.data + i * 16, samples + i * 28) end
        local loops = endBlock and (data.data[endBlock * 16 + 1] & 2) ~= 0
        local info = string.format('%d blocks, end flag %s%s%s', blocks,
            endBlock and ('on block ' .. endBlock) or 'not found', loops and ' (repeat)' or '', suffix)
        -- Play exactly what is plotted, once: drop the end and repeat flags,
        -- then end on the last block.
        for i = 0, blocks - 1 do
            local p = data.data + i * 16 + 1
            p[0] = p[0] & ~3
        end
        if blocks > 0 then data.data[(blocks - 1) * 16 + 1] = data.data[(blocks - 1) * 16 + 1] | 1 end
        data.size = blocks * 16
        return { samples }, blocks * 28, data, info
    end
    local bytes = v.format == 2 and 2 or 1
    local frame = bytes * v.channels
    local count = math.floor(length / frame)
    local data = file:readAt(count * frame, v.offset)
    local src = data.data
    local chans = {}
    for c = 1, v.channels do chans[c] = ffi.new('int16_t[?]', count + 1) end
    for i = 0, count - 1 do
        for c = 1, v.channels do
            local p = i * frame + (c - 1) * bytes
            local s
            if bytes == 2 then
                s = src[p] + src[p + 1] * 256
                if s >= 32768 then s = s - 65536 end
            elseif v.signed then
                s = src[p]
                if s >= 128 then s = s - 256 end
                s = s * 256
            else
                s = (src[p] - 128) * 256
            end
            chans[c][i] = s
        end
    end
    return chans, count, data, string.format('%d bytes%s', count * frame, suffix)
end

-- Returns the samples to plot and the number of samples each point covers.
-- Long sounds are reduced to a min / max envelope.
local function plotPoints(samples, count)
    if count <= MAX_PLOT_POINTS then return samples, count, 1 end
    local bucket = math.ceil(count * 2 / MAX_PLOT_POINTS)
    local buckets = math.ceil(count / bucket)
    local out = ffi.new('int16_t[?]', buckets * 2)
    for b = 0, buckets - 1 do
        local lo, hi = 32767, -32768
        for i = b * bucket, math.min(count, (b + 1) * bucket) - 1 do
            local s = samples[i]
            if s < lo then lo = s end
            if s > hi then hi = s end
        end
        out[b * 2], out[b * 2 + 1] = lo, hi
    end
    return out, buckets * 2, bucket / 2
end

-- Viewer for audio data: SPU ADPCM, or raw PCM, from a user-supplied offset.
-- `opts` may preset format ('spu', 'pcm16' or 'pcm8'), offset, length and
-- rate.
function PCSX.FileViewers.soundViewer(openFile, opts)
    opts = opts or {}
    local formatIndex = { spu = 1, pcm16 = 2, pcm8 = 3 }
    local v = {
        name = 'Sound',
        format = formatIndex[opts.format] or 1,
        channels = 1,
        signed = false,
        offset = opts.offset or 0,
        length = opts.length or 0,
        rate = opts.rate or 22050,
        stopAtEnd = true,
        generation = 0,
    }
    local function stop()
        if v.sound then v.sound:stop() end
        v.sound = nil
    end
    function v.draw()
        local dirty = not v.decoded
        for i, name in ipairs(soundFormats) do
            if i > 1 then imgui.SameLine() end
            if imgui.RadioButton(name, v.format == i) and v.format ~= i then v.format, dirty = i, true end
        end
        if v.format == 1 then
            local c, b = imgui.Checkbox('stop at the end flag', v.stopAtEnd)
            if c then v.stopAtEnd, dirty = b, true end
        else
            if imgui.RadioButton('mono', v.channels == 1) and v.channels ~= 1 then v.channels, dirty = 1, true end
            imgui.SameLine()
            if imgui.RadioButton('stereo', v.channels == 2) and v.channels ~= 2 then v.channels, dirty = 2, true end
            if v.format == 3 then
                imgui.SameLine()
                local c, b = imgui.Checkbox('signed', v.signed)
                if c then v.signed, dirty = b, true end
            end
        end
        imgui.PushItemWidth(200)
        local c, n
        c, n = imgui.InputInt('data offset', v.offset, 1, 16)
        if c then v.offset, dirty = math.max(0, n), true end
        c, n = imgui.InputInt('length (0 = to the end)', v.length, 1, 16)
        if c then v.length, dirty = math.max(0, n), true end
        c, n = imgui.InputInt('sample rate', v.rate, 100, 1000)
        if c then
            stop()
            v.rate = math.max(1, math.min(v.format == 1 and 176400 or 384000, n))
            v.generation = v.generation + 1
        end
        imgui.PopItemWidth()
        if dirty then
            stop()
            local ok, chans, count, bytes, info = pcall(decodeSound, openFile(), v)
            if ok then
                v.chans, v.count, v.bytes, v.info, v.err = chans, count, bytes, info, nil
                v.plots = {}
                for i, samples in ipairs(chans) do v.plots[i] = { plotPoints(samples, count) } end
            else
                v.chans, v.err = nil, tostring(chans)
            end
            v.decoded = true
            v.generation = v.generation + 1
        end
        if v.err then
            imgui.TextUnformatted('Error: ' .. v.err)
            return
        end
        if imgui.Button('Play') and v.count > 0 then
            stop()
            local ok, err = pcall(function()
                local desc
                if v.format == 1 then
                    desc = { format = 'spu', rate = v.rate }
                else
                    desc = { format = 'pcm', bits = v.format == 2 and 16 or 8, channels = v.channels, rate = v.rate }
                    if v.format == 3 then desc.signed = v.signed end
                end
                v.sound = PCSX.SPU.playAudio(v.bytes, desc)
            end)
            v.playErr = not ok and tostring(err) or nil
        end
        imgui.SameLine()
        if imgui.Button('Stop') then stop() end
        if v.sound and v.sound:isPlaying() then
            imgui.SameLine()
            imgui.TextUnformatted('playing')
        end
        if v.playErr then imgui.TextUnformatted('Error: ' .. v.playErr) end
        imgui.TextUnformatted(string.format('%s, %d samples, %.3f seconds', v.info, v.count, v.count / v.rate))
        if v.count == 0 then return end
        if not implot then return end
        -- The generation is part of the id, so a change of data or rate
        -- refits the axes while leaving the user free to zoom otherwise.
        implot.safe.BeginPlot('##waveform' .. v.generation, -1, 250, function()
            implot.SetupAxes('seconds', '')
            implot.SetupAxesLimits(0, v.count / v.rate, -32768, 32767)
            for i, p in ipairs(v.plots) do
                implot.PlotLine(#v.plots == 1 and 'samples' or (i == 1 and 'left' or 'right'), p[1], p[2],
                    p[3] / v.rate, 0)
            end
        end)
    end
    function v.close() stop() end
    return v
end

local MAX_TEXT_BYTES = 4 * 1024 * 1024

-- Writes data to a temporary file next to path, then moves it over path, so a
-- failed save leaves the existing file alone.
local function writeReplacing(path, data)
    local tmp = path .. '.tmp'
    local f, err = io.open(tmp, 'wb')
    if not f then return nil, err end
    local ok
    ok, err = f:write(data)
    local closed, closeErr = f:close()
    if ok and not closed then ok, err = nil, closeErr end
    if not ok then
        os.remove(tmp)
        return nil, err
    end
    ok, err = os.rename(tmp, path)
    if ok then return true end
    -- Windows refuses to rename over an existing file: move the old one aside,
    -- and put it back if the new one cannot take its place.
    local bak = path .. '.bak'
    os.remove(bak)
    if not os.rename(path, bak) then
        os.remove(tmp)
        return nil, err
    end
    ok, err = os.rename(tmp, path)
    if ok then
        os.remove(bak)
        return true
    end
    if os.rename(bak, path) then
        os.remove(tmp)
        return nil, err
    end
    return nil, string.format('%s; the old file is in %s and the new one in %s', tostring(err), bak, tmp)
end

local function readWholeFile(path)
    local f = Support.File.open(path)
    if f:failed() then
        f:close()
        return nil, 'cannot open ' .. path
    end
    local data = tostring(f:readWhole())
    f:close()
    return data
end

-- The table file field of the viewers which use a PCSX.TextTable. Returns true
-- when a table was just loaded into v.tbl.
local function tableLoader(v)
    local c, n = imgui.extra.InputText('table file', v.tablePath)
    if c then v.tablePath = n end
    imgui.SameLine()
    local loaded = false
    if imgui.Button('Load table') then
        local src, err = readWholeFile(v.tablePath)
        local tbl
        if src then tbl, err = PCSX.TextTable.parse(src) end
        v.tableErr = err
        if tbl then
            v.tbl = tbl
            loaded = true
        end
    end
    if v.tableErr then imgui.TextUnformatted('Error: ' .. v.tableErr) end
    return loaded
end

-- The "save to" path and Save button of the viewers which were given no onSave.
-- getData() returns the bytes to write.
local function saveField(v, getData)
    imgui.PushItemWidth(300)
    local c, n = imgui.extra.InputText('save to', v.savePath)
    imgui.PopItemWidth()
    if c then v.savePath = n end
    imgui.SameLine()
    if imgui.Button('Save') and v.savePath ~= '' then
        local data = getData()
        local ok, err = writeReplacing(v.savePath, data)
        if ok then
            v.saveInfo = string.format('wrote %d bytes to %s', #data, v.savePath)
        else
            v.saveInfo = 'cannot write: ' .. tostring(err)
        end
    end
    if v.saveInfo then imgui.TextUnformatted(v.saveInfo) end
end

-- Viewer that decodes the file's bytes to text through a PCSX.TextTable and
-- lets the text be edited and encoded back. opts, all optional:
--   table   a PCSX.TextTable to use instead of asking for a table file
--   offset, length   the byte range to decode, length 0 meaning to the end
--   onSave(bytes)    called with the encoded bytes; without it the viewer
--                    offers to write them to a file
function PCSX.FileViewers.textViewer(openFile, opts)
    opts = opts or {}
    local v = { name = 'Text', tbl = opts.table, tablePath = '', offset = opts.offset or 0,
                length = opts.length or 0, savePath = '', text = '' }
    local function encode()
        v.encoded, v.encodeErr = v.tbl:encode(v.text)
    end
    local function decode()
        local file = openFile()
        local available = math.max(0, file:size() - v.offset)
        local length = v.length == 0 and available or math.min(v.length, available)
        if length > MAX_TEXT_BYTES then
            v.decodeErr = string.format('%d bytes is more than the %d this viewer decodes', length, MAX_TEXT_BYTES)
            return
        end
        v.original = tostring(file:readAt(length, v.offset))
        v.text = v.tbl:decode(v.original)
        v.decodeErr = nil
        encode()
    end
    function v.draw()
        local c, n
        if not opts.table and tableLoader(v) then v.dirty = true end
        if not v.tbl then
            imgui.TextUnformatted('Load a table file to decode this file as text.')
            return
        end
        imgui.PushItemWidth(200)
        c, n = imgui.InputInt('offset', v.offset, 1, 16)
        if c then v.offset, v.dirty = math.max(0, n), true end
        imgui.SameLine()
        c, n = imgui.InputInt('length (0 = to the end)', v.length, 1, 16)
        if c then v.length, v.dirty = math.max(0, n), true end
        imgui.PopItemWidth()
        if v.dirty or not v.original then
            local ok, err = pcall(decode)
            if not ok then v.decodeErr = tostring(err) end
            v.dirty = false
        end
        if v.decodeErr then
            imgui.TextUnformatted('Error: ' .. v.decodeErr)
            return
        end
        if v.encodeErr then
            imgui.TextUnformatted('Cannot encode: ' .. v.encodeErr)
        elseif v.encoded == v.original then
            imgui.TextUnformatted(string.format('%d bytes, unchanged', #v.encoded))
        else
            imgui.TextUnformatted(string.format('%d bytes, was %d', #v.encoded, #v.original))
        end
        if v.encoded and not v.encodeErr then
            if opts.onSave then
                imgui.SameLine()
                if imgui.Button('Apply') then opts.onSave(v.encoded) end
            else
                saveField(v, function() return v.encoded end)
            end
        end
        c, n = imgui.extra.InputTextMultiline('##text', v.text, -1, -1)
        if c then
            v.text = n
            encode()
        end
    end
    function v.close() end
    return v
end

local sheetMethods = {}

local function checkRange(name, v, max)
    if type(v) ~= 'number' or v % 1 ~= 0 or v < 0 or v > max then
        error(string.format('%s %s is not between 0 and %d', name, tostring(v), max), 3)
    end
end

local function locatePixel(sheet, x, y)
    local tim = sheet.tim
    local row = tim.pix.offset + y * tim.pix.w * 2
    if tim.bpp == 8 then return row + x, 0, 0xff end
    return row + math.floor(x / 2), (x % 2) * 4, 0x0f
end

local function readPixel(sheet, buffer, x, y)
    local p, shift, mask = locatePixel(sheet, x, y)
    return (buffer.data[p] >> shift) & mask
end

local function writePixel(sheet, x, y, value)
    local p, shift, mask = locatePixel(sheet, x, y)
    local data = sheet._current.data
    data[p] = (data[p] & ~(mask << shift)) | (value << shift)
end

local function cellPixel(sheet, cell, x, y)
    checkRange('cell', cell, sheet:count() - 1)
    checkRange('x', x, sheet.cellWidth - 1)
    checkRange('y', y, sheet.cellHeight - 1)
    return (cell % sheet.columns) * sheet.cellWidth + x, math.floor(cell / sheet.columns) * sheet.cellHeight + y
end

function sheetMethods:setLayout(cellWidth, cellHeight, firstCode)
    self.cellWidth = math.max(1, math.floor(cellWidth))
    self.cellHeight = math.max(1, math.floor(cellHeight))
    self.firstCode = math.max(0, math.floor(firstCode))
    self.columns = math.floor(self.tim.width / self.cellWidth)
    self.rows = math.floor(self.tim.height / self.cellHeight)
end

function sheetMethods:setTable(tbl)
    self._texts = {}
    for _, e in ipairs(tbl and tbl.entries or {}) do
        local text = e.pieces[1]
        for k, kind in ipairs(e.params) do text = text .. '%' .. kind .. e.pieces[k] end
        self._texts[e.bytes] = text
    end
end

function sheetMethods:count() return self.columns * self.rows end

function sheetMethods:get(cell, x, y)
    local px, py = cellPixel(self, cell, x, y)
    return readPixel(self, self._current, px, py)
end

function sheetMethods:set(cell, x, y, value)
    local px, py = cellPixel(self, cell, x, y)
    checkRange('value', value, self.tim.bpp == 4 and 15 or 255)
    writePixel(self, px, py, value)
    self._encoded = nil
end

function sheetMethods:code(cell)
    checkRange('cell', cell, self:count() - 1)
    return self.firstCode + cell
end

function sheetMethods:text(cell)
    local code = self:code(cell)
    local bytes = code > 0xff and string.char(code >> 8, code & 0xff) or string.char(code)
    local text = self._texts[bytes]
    if text or #bytes == 1 then return text end
    local high, low = self._texts[bytes:sub(1, 1)], self._texts[bytes:sub(2)]
    return high and low and high .. low
end

function sheetMethods:width(cell) return self._widths[self:code(cell)] end

function sheetMethods:setWidth(cell, width) self._widths[self:code(cell)] = math.max(0, math.floor(width)) end

function sheetMethods:widths()
    return self._widths
end

local function isVisible(sheet, value)
    local tim = sheet.tim
    if not tim.paletteSize then return value ~= 0 end
    local p = tim.clut.offset + value * 2
    return sheet._current.data[p] ~= 0 or sheet._current.data[p + 1] ~= 0
end

function sheetMethods:widthProblem(cell)
    local width = self:width(cell)
    if not width then return nil end
    local drawn = 0
    for y = 0, self.cellHeight - 1 do
        for x = self.cellWidth - 1, drawn, -1 do
            if isVisible(self, self:get(cell, x, y)) then
                drawn = x + 1
                break
            end
        end
    end
    if drawn == 0 then return nil end
    if width == 0 then return 'the glyph has pixels but its width is 0' end
    if drawn > width + 1 then
        return string.format('the glyph is drawn %d pixels wide, wider than its width of %d', drawn, width)
    end
end

function sheetMethods:revert(cell)
    local left, top = cellPixel(self, cell, 0, 0)
    local first = self.tim.bpp == 4 and left - left % 2 or left
    for py = top, top + self.cellHeight - 1 do
        for px = first, left + self.cellWidth - 1 do
            writePixel(self, px, py, readPixel(self, self._original, px, py))
        end
    end
    self._encoded = nil
    local code = self:code(cell)
    self._widths[code] = self._originalWidths[code] or self._widths[code]
end

function sheetMethods:bytes()
    self._encoded = self._encoded or tostring(self._current)
    return self._encoded
end

local sheetMeta = { __index = sheetMethods }

-- A font stored in a 4 or 8 bpp TIM, as a grid of glyph cells which can be read
-- and edited a pixel at a time, by palette value. Cells are numbered from 0,
-- left to right then down, and cell n has the character code firstCode + n.
-- `tim` is what parseTim returned for `file`. opts, all optional:
--   cellWidth, cellHeight   in pixels, 8 by default
--   firstCode               code of cell 0, 0 by default
--   table                   a PCSX.TextTable, for the text of each code
--   widths                  glyph widths by code; edits go to a copy
-- Returns nil and a message if the TIM cannot be used.
function PCSX.FileViewers.fontSheet(file, tim, opts)
    opts = opts or {}
    if tim.bpp ~= 4 and tim.bpp ~= 8 then
        return nil, string.format('a font needs a 4 or 8 bpp TIM, this one is %d bpp', tim.bpp)
    end
    if tim.truncated then return nil, 'the TIM is truncated' end
    local size = file:size()
    local sheet = setmetatable({
        tim = tim,
        _original = file:readAt(size, 0),
        _current = file:readAt(size, 0),
        _originalWidths = opts.widths or {},
        _widths = {},
    }, sheetMeta)
    for code, width in pairs(opts.widths or {}) do
        sheet._widths[code] = width
    end
    sheet:setLayout(opts.cellWidth or 8, opts.cellHeight or 8, opts.firstCode or 0)
    sheet:setTable(opts.table)
    return sheet
end

local MAX_CELL = 64

local GRID_COLOUR = 0x80808080
local SELECT_COLOUR = 0xff00ffff
local WIDTH_COLOUR = 0xff0080ff
local BACK_COLOUR = 0xff302020

local function drawSheet(v)
    local sheet, zoom = v.sheet, v.zoom
    local w, h = sheet.tim.width * zoom, sheet.tim.height * zoom
    local x0, y0 = imgui.GetCursorScreenPos()
    imgui.InvisibleButton('##sheet', w, h)
    if imgui.IsItemClicked(0) then
        local mx, my = imgui.GetMousePos()
        local col = math.floor((mx - x0) / (sheet.cellWidth * zoom))
        local row = math.floor((my - y0) / (sheet.cellHeight * zoom))
        if col >= 0 and col <= sheet.columns and row >= 0 and row < sheet.rows then
            v.cell = row * sheet.columns + col
        end
    end
    imgui.DrawList_AddRectFilled(x0, y0, x0 + w, y0 + h, BACK_COLOUR)
    imgui.DrawList_AddImage(tonumber(v.texture.id), x0, y0, x0 + w, y0 + h)
    local cw, ch = sheet.cellWidth * zoom, sheet.cellHeight * zoom
    local right, bottom = x0 + sheet.columns * cw, y0 + sheet.rows * ch
    for i = 0, sheet.columns do imgui.DrawList_AddLine(x0 + i * cw, y0, x0 + i * cw, bottom, GRID_COLOUR) end
    for i = 0, sheet.rows do imgui.DrawList_AddLine(x0, y0 + i * ch, right, y0 + i * ch, GRID_COLOUR) end
    if sheet:count() > 0 then
        local x = x0 + (v.cell % sheet.columns) * cw
        local y = y0 + math.floor(v.cell / sheet.columns) * ch
        imgui.DrawList_AddRect(x, y, x + cw, y + ch, SELECT_COLOUR, 0, 2)
    end
end

local function drawSwatch(x, y, size, colour)
    if colour ~= 0 then
        imgui.DrawList_AddRectFilled(x, y, x + size, y + size, colour)
        return
    end
    imgui.DrawList_AddRectFilled(x, y, x + size, y + size, BACK_COLOUR)
    imgui.DrawList_AddLine(x, y, x + size, y + size, GRID_COLOUR)
    imgui.DrawList_AddLine(x + size, y, x, y + size, GRID_COLOUR)
end

local function drawStrip(v)
    local count = v.sheet.tim.bpp == 4 and 16 or 256
    local size = count == 16 and 18 or 14
    imgui.TextUnformatted(string.format('Painting with value %d', v.value))
    for i = 0, count - 1 do
        if i % 16 ~= 0 then imgui.SameLine(0, 1) end
        local x, y = imgui.GetCursorScreenPos()
        if imgui.InvisibleButton('##value' .. i, size, size) then v.value = i end
        drawSwatch(x, y, size, v.colours[i])
        if v.value == i then imgui.DrawList_AddRect(x, y, x + size, y + size, SELECT_COLOUR, 0, 2) end
    end
end

local function paint(v, x, y)
    local sheet = v.sheet
    local fromX, fromY = x, y
    if v.last then fromX, fromY = v.last[1], v.last[2] end
    local steps = math.max(math.abs(x - fromX), math.abs(y - fromY), 1)
    local changed = false
    for i = 0, steps do
        local px = math.floor(fromX + (x - fromX) * i / steps + 0.5)
        local py = math.floor(fromY + (y - fromY) * i / steps + 0.5)
        if sheet:get(v.cell, px, py) ~= v.value then
            local ix, iy = cellPixel(sheet, v.cell, px, py)
            writePixel(sheet, ix, iy, v.value)
            changed = true
        end
    end
    v.last = { x, y }
    return changed
end

local function drawGlyph(v)
    local sheet = v.sheet
    local cw, ch = sheet.cellWidth, sheet.cellHeight
    local s = math.max(4, math.min(24, math.floor(320 / math.max(cw, ch))))
    local x0, y0 = imgui.GetCursorScreenPos()
    imgui.InvisibleButton('##glyph', cw * s, ch * s)
    if imgui.IsItemActive() then
        local mx, my = imgui.GetMousePos()
        local x, y = math.floor((mx - x0) / s), math.floor((my - y0) / s)
        if x >= 0 and x < cw and y >= 0 and y < ch then
            if paint(v, x, y) then v.dirty = true end
        else
            v.last = nil
        end
    end
    imgui.DrawList_AddRectFilled(x0, y0, x0 + cw * s, y0 + ch * s, BACK_COLOUR)
    for y = 0, ch - 1 do
        for x = 0, cw - 1 do
            local colour = v.colours[sheet:get(v.cell, x, y)]
            if colour ~= 0 then
                imgui.DrawList_AddRectFilled(x0 + x * s, y0 + y * s, x0 + (x + 1) * s, y0 + (y + 1) * s, colour)
            end
        end
    end
    for x = 0, cw do imgui.DrawList_AddLine(x0 + x * s, y0, x0 + x * s, y0 + ch * s, GRID_COLOUR) end
    for y = 0, ch do imgui.DrawList_AddLine(x0, y0 + y * s, x0 + cw * s, y0 + y * s, GRID_COLOUR) end
    local width = sheet:width(v.cell)
    if width and width <= cw then
        imgui.DrawList_AddLine(x0 + width * s, y0, x0 + width * s, y0 + ch * s, WIDTH_COLOUR, 2)
    end
end

local function drawCell(v, editableWidth)
    local sheet = v.sheet
    local code = sheet:code(v.cell)
    imgui.TextUnformatted(string.format(code > 0xff and 'cell %d, code %04X' or 'cell %d, code %02X', v.cell, code))
    if v.tbl then
        imgui.TextUnformatted('text: ' .. (sheet:text(v.cell) or '(not in the table)'))
    else
        imgui.TextUnformatted('text: (no table loaded)')
    end
    drawGlyph(v)
    drawStrip(v)
    local width = sheet:width(v.cell)
    if editableWidth then
        imgui.PushItemWidth(120)
        local c, n = imgui.InputInt(width and 'width' or 'width (not set)', width or 0, 1, 4)
        imgui.PopItemWidth()
        if c then sheet:setWidth(v.cell, n) end
    else
        imgui.TextUnformatted('width: ' .. (width or 'not set'))
    end
    local problem = sheet:widthProblem(v.cell)
    if problem then imgui.TextUnformatted('Warning: ' .. problem) end
    if imgui.Button('Revert glyph') then
        sheet:revert(v.cell)
    end
end

-- Editor for a font stored in a 4 or 8 bpp TIM. openFile() returns the file.
-- opts are those of fontSheet, and:
--   onSave(bytes, widths)   called with the whole file and the widths by code;
--                           without it the viewer offers to write the file,
--                           and the widths cannot be changed
function PCSX.FileViewers.fontViewer(openFile, tim, opts)
    opts = opts or {}
    local function clampCell(n, max) return math.max(1, math.min(MAX_CELL, max, n)) end
    local v = {
        name = 'Font',
        tbl = opts.table,
        tablePath = '',
        savePath = '',
        cellWidth = clampCell(opts.cellWidth or 8, tim.width),
        cellHeight = clampCell(opts.cellHeight or 8, tim.height),
        firstCode = opts.firstCode or 0,
        cell = 0,
        value = 1,
        palette = 0,
        zoom = 2,
        texture = newTexture(),
    }
    local function load()
        local file = openFile()
        local sheet, err = PCSX.FileViewers.fontSheet(file, tim, {
            cellWidth = v.cellWidth,
            cellHeight = v.cellHeight,
            firstCode = v.firstCode,
            table = v.tbl,
            widths = opts.widths,
        })
        if not sheet then
            v.err = err
            return
        end
        v.sheet = sheet
    end
    local function loadColours()
        local data = v.sheet._current.data
        v.colours = timPalette(data, v.sheet._current.size, tim, v.palette)
        if not v.colours then
            v.colours = {}
            local max = tim.bpp == 4 and 15 or 255
            for i = 0, max do v.colours[i] = grey(i, max) end
        end
    end
    local function upload()
        local w, h = tim.width, tim.height
        local pix = ffi.new('uint32_t[?]', w * h)
        for y = 0, h - 1 do
            for x = 0, w - 1 do pix[y * w + x] = v.colours[readPixel(v.sheet, v.sheet._current, x, y)] end
        end
        v.texture:upload(pix, w, h)
    end
    function v.draw()
        if tim.truncated or tim.tooLarge then
            imgui.TextUnformatted(timInfo(tim))
            return
        end
        if not v.sheet and not v.err then
            local ok, err = pcall(load)
            if not ok then v.err = tostring(err) end
            if v.sheet then
                loadColours()
                v.dirty = true
            end
        end
        if v.err then
            imgui.TextUnformatted('Error: ' .. v.err)
            return
        end
        local sheet = v.sheet
        if not opts.table and PCSX.TextTable and tableLoader(v) then sheet:setTable(v.tbl) end
        imgui.PushItemWidth(120)
        local cw, w = imgui.InputInt('cell width', v.cellWidth, 1, 8)
        imgui.SameLine()
        local ch, h = imgui.InputInt('cell height', v.cellHeight, 1, 8)
        imgui.SameLine()
        local hex = imgui.constant.InputTextFlags.CharsHexadecimal
        local cf, f = imgui.InputInt('first code (hex)', v.firstCode, 1, 16, hex)
        if cw then v.cellWidth = clampCell(w, tim.height) end
        if ch then v.cellHeight = clampCell(h, tim.width) end
        if cf then v.firstCode = math.max(0, math.min(0xffff, f)) end
        if cw or ch or cf then sheet:setLayout(v.cellWidth, v.cellHeight, v.firstCode) end
        if tim.palettes and tim.palettes > 1 then
            local c, n = imgui.SliderInt('palette', v.palette, 0, tim.palettes - 1)
            if c then
                v.palette, v.dirty = n, true
                loadColours()
            end
            imgui.SameLine()
        end
        local zc, z = imgui.SliderInt('zoom', v.zoom, 1, 8)
        if zc then v.zoom = z end
        imgui.PopItemWidth()
        v.cell = math.max(0, math.min(v.cell, sheet:count() - 1))

        imgui.TextUnformatted(string.format('%d bytes', #sheet:bytes()))
        if opts.onSave then
            if imgui.Button('Apply') then opts.onSave(sheet:bytes(), sheet:widths()) end
        else
            saveField(v, function() return sheet:bytes() end)
        end

        if v.dirty then
            upload()
            v.dirty = false
        end
        local availW, availH = imgui.GetContentRegionAvail()
        local childW = math.min(tim.width * v.zoom + 20, math.max(200, availW * 0.6))
        local childH = math.max(200, availH)
        local scroll = imgui.constant.WindowFlags.HorizontalScrollbar
        imgui.safe.BeginChild('sheet', childW, childH, 0, scroll, function() drawSheet(v) end)
        imgui.SameLine()
        imgui.safe.BeginChild('glyph', 0, childH, 0, scroll, function()
            if sheet:count() == 0 then
                imgui.TextUnformatted('The cells are larger than the image.')
            else
                drawCell(v, opts.onSave ~= nil)
            end
        end)
    end
    function v.close() v.texture:delete() end
    return v
end

-- Entry point for the ISO browser. `file` is the LuaFile pointer it hands
-- over. Returns an object with draw() and close().
function PCSX.FileViewers.open(file)
    file = Support.File._createFileWrapper(ffi.cast('LuaFile*', file))
    local function openFile() return file end
    local viewers = {}
    local tim = PCSX.FileViewers.parseTim(file)
    if tim then viewers[#viewers + 1] = PCSX.FileViewers.timViewer(openFile, tim) end
    if tim and tim.bpp <= 8 then viewers[#viewers + 1] = PCSX.FileViewers.fontViewer(openFile, tim) end
    viewers[#viewers + 1] = PCSX.FileViewers.rawViewer(openFile)
    if PCSX.TextTable then viewers[#viewers + 1] = PCSX.FileViewers.textViewer(openFile) end
    if PCSX.Adpcm and PCSX.SPU and PCSX.SPU.playAudio then
        viewers[#viewers + 1] = PCSX.FileViewers.soundViewer(openFile)
    end
    local ret = {}
    function ret.draw()
        imgui.safe.BeginTabBar('viewers', function()
            for _, v in ipairs(viewers) do
                imgui.safe.BeginTabItem(v.name, function()
                    imgui.safe.BeginChild('view', 0, 0, 0, imgui.constant.WindowFlags.HorizontalScrollbar, v.draw)
                end)
            end
        end)
    end
    function ret.close()
        for _, v in ipairs(viewers) do v.close() end
        file:close()
    end
    return ret
end
