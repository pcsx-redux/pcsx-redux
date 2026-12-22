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
local ffi = require 'ffi'

TestVag = {}

local function sine(count, frequency, rate)
    local samples = ffi.new('int16_t[?]', count)
    for i = 0, count - 1 do samples[i] = math.floor(12000 * math.sin(2 * math.pi * frequency * i / rate) + 0.5) end
    return samples
end

local function be32(s, offset)
    local a, b, c, d = string.byte(s, offset + 1, offset + 4)
    return ((a * 256 + b) * 256 + c) * 256 + d
end

local function wholeFile(file)
    file:rSeek(0)
    return tostring(file:read(file:size()))
end

local function le16(v) return string.char(bit.band(v, 0xff), bit.band(bit.rshift(v, 8), 0xff)) end
local function le32(v) return le16(bit.band(v, 0xffff)) .. le16(bit.rshift(v, 16)) end
local function chunk(id, body)
    local pad = (#body % 2 == 1) and '\0' or ''
    return id .. le32(#body) .. body .. pad
end

-- Decodes `blocks` SPU blocks starting at byte `offset`, returns the samples and each block's flags.
local function decode(s, offset, blocks)
    local d = PCSX.Adpcm.NewDecoder()
    local out = ffi.new('int16_t[?]', blocks * 28)
    local flags = {}
    for b = 0, blocks - 1 do
        local _, f = d:decodeSPUBlock(string.sub(s, offset + b * 16 + 1, offset + b * 16 + 16), out + b * 28)
        flags[b + 1] = f
    end
    return out, flags
end

function TestVag:test_oneShotFromPointer()
    local samples = sine(1000, 440, 22050)
    local file, info = PCSX.Adpcm.EncodeVAG(samples, { count = 1000, sampleRate = 22050, name = 'sine' })
    local s = wholeFile(file)
    lu.assertEquals(info.size, 48 + 38 * 16)
    lu.assertEquals(#s, info.size)
    lu.assertEquals(string.sub(s, 1, 4), 'VAGp')
    lu.assertEquals(be32(s, 4), 3)
    lu.assertEquals(be32(s, 12), 38 * 16)
    lu.assertEquals(be32(s, 16), 22050)
    lu.assertEquals(string.sub(s, 33, 36), 'sine')
    lu.assertEquals(string.byte(s, 37), 0)
    local out, flags = decode(s, 48 + 16, 36)
    lu.assertEquals(flags[1], 4)
    lu.assertEquals(flags[2], 0)
    lu.assertEquals(flags[36], 1)
    lu.assertEquals(string.sub(s, 48 + 37 * 16 + 1), '\0\7' .. string.rep('\x77', 14))
    local signal, noise = 0, 0
    for i = 0, 999 do
        signal = signal + samples[i] * samples[i]
        noise = noise + (samples[i] - out[i]) ^ 2
    end
    lu.assertTrue(10 * math.log10(signal / noise) > 30)
end

function TestVag:test_loopedWavFileWithPadByte()
    local data = {}
    for i = 0, 279 do data[#data + 1] = le16(bit.band(i * 97, 0x7fff)) end
    local smpl =
        string.rep(le32(0), 7) .. le32(1) .. le32(0) .. le32(0) .. le32(0) .. le32(56) .. le32(167) .. le32(0) ..
            le32(0)
    local body = 'WAVE' .. chunk('fmt ', le16(1) .. le16(1) .. le32(32000) .. le32(64000) .. le16(2) .. le16(16)) ..
                     chunk('LIST', 'INFOx') .. chunk('smpl', smpl) .. chunk('data', table.concat(data))
    local wav = Support.File.buffer()
    wav:write('RIFF' .. le32(#body) .. body)

    local file, info = PCSX.Adpcm.EncodeVAG(wav, { name = 'loop' })
    local s = wholeFile(file)
    lu.assertEquals(info.sampleRate, 32000)
    lu.assertEquals(be32(s, 16), 32000)
    lu.assertNotNil(info.loop)
    lu.assertEquals(info.loop.start, 56)
    lu.assertEquals(info.loop['end'], 168)
    lu.assertEquals(info.loopOffset, 3 * 16)
    -- Silent block, two blocks before the loop, four blocks of loop; the rest is dropped.
    lu.assertEquals(be32(s, 12), 7 * 16)
    local _, flags = decode(s, 48, 7)
    lu.assertEquals(flags, { 0, 2, 2, 6, 2, 2, 3 })

    local raw = wholeFile(PCSX.Adpcm.EncodeVAG(wav, { raw = true, noFileLoop = true }))
    lu.assertEquals(#raw, (1 + 10 + 1) * 16)
    lu.assertEquals(string.byte(raw, 16 + 2), 4)
end

function TestVag:test_rawSamplesFileAndErrors()
    local samples = sine(56, 1000, 44100)
    local file = Support.File.buffer()
    file:write(ffi.string(samples, 112))
    local _, info = PCSX.Adpcm.EncodeVAG(file)
    lu.assertEquals(info.sampleRate, 44100)
    lu.assertEquals(info.size, 48 + 4 * 16)
    -- An empty input still gets one silent audio block to end on.
    local _, empty = PCSX.Adpcm.EncodeVAG(Support.File.buffer())
    lu.assertEquals(empty.size, 48 + 3 * 16)
    lu.assertErrorMsgContains('loop', function()
        PCSX.Adpcm.EncodeVAG(ffi.string(samples, 112), { loopStart = 10, loopEnd = 60 })
    end)
    lu.assertErrorMsgContains('16 bytes', function()
        PCSX.Adpcm.EncodeVAG(ffi.string(samples, 112), { name = string.rep('x', 17) })
    end)
end
