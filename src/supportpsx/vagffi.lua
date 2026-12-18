-- lualoader, R"EOF(--
-- MIT License
--
-- Copyright (c) 2026 PCSX-Redux authors
--
-- Permission is hereby granted, free of charge, to any person obtaining a copy
-- of this software and associated documentation files (the "Software"), to deal
-- in the Software without restriction, including without limitation the rights
-- to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
-- copies of the Software, and to permit persons to whom the Software is
-- furnished to do so, subject to the following conditions:
--
-- The above copyright notice and this permission notice shall be included in all
-- copies or substantial portions of the Software.
--
-- THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
-- IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
-- FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
-- AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
-- LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
-- OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
-- SOFTWARE.
ffi.cdef [[

struct LuaVagOptions {
    uint32_t sampleRate;
    const char* name;
    bool hasLoop;
    uint32_t loopStart;
    uint32_t loopEnd;
    bool fileLoop;
    bool header;
    bool unrollLoop;
};

struct LuaVagResult {
    uint32_t size;
    uint32_t sampleRate;
    uint32_t pad;
    uint32_t unroll;
    bool exact;
    bool hasLoop;
    uint32_t loopStart;
    uint32_t loopEnd;
    uint32_t loopOffset;
};

bool vagEncodeSamples(const int16_t* samples, uint32_t count, const struct LuaVagOptions* options, LuaFile* dest,
                      struct LuaVagResult* result, char* error, uint32_t errorSize);
bool vagEncodeFile(LuaFile* src, const struct LuaVagOptions* options, LuaFile* dest, struct LuaVagResult* result,
                   char* error, uint32_t errorSize);

]]

local C = ffi.load 'SUPPORTPSX_VAG'

local function isFile(obj) return type(obj) == 'table' and obj._type == 'File' end

-- Encodes mono 16-bit samples into a .VAG file, or bare SPU-ADPCM data with options.raw.
--   input: a File, a LuaBuffer, a Lua string, or an int16_t pointer with options.count samples.
--          A File holding a RIFF WAVE is read with its own sample rate, and the loop of its smpl
--          chunk; any other File, buffer or string is raw 16-bit little endian mono samples.
--   dest: optional File to write to; a new buffer File by default.
--   options: optional table of
--     sampleRate (44100 by default, or the WAV's own; a WAV with another rate is refused),
--     name (up to 16 bytes), loopStart and loopEnd (in samples, end excluded), noFileLoop (ignore
--     a WAV's loop), raw (no header), noUnroll (round a loop to whole blocks instead of repeating it
--     until it ends on one), count (number of samples behind a pointer).
-- Returns dest, and a table describing the result.
local function encodeVAG(input, dest, options)
    if options == nil and type(dest) == 'table' and not isFile(dest) then
        options = dest
        dest = nil
    end
    if options == nil then options = {} end
    if dest == nil then dest = Support.File.buffer() end
    if not isFile(dest) then error('EncodeVAG: dest must be a File') end

    local name = options.name or ''
    local opts = ffi.new('struct LuaVagOptions')
    opts.sampleRate = options.sampleRate or 0
    opts.name = name
    if options.loopStart ~= nil or options.loopEnd ~= nil then
        if options.loopStart == nil or options.loopEnd == nil then
            error('EncodeVAG: loopStart and loopEnd go together')
        end
        opts.hasLoop = true
        opts.loopStart = options.loopStart
        opts.loopEnd = options.loopEnd
    end
    opts.fileLoop = not options.noFileLoop
    opts.header = not options.raw
    opts.unrollLoop = not options.noUnroll

    local result = ffi.new('struct LuaVagResult')
    local err = ffi.new('char[256]')
    local ok
    if isFile(input) then
        ok = C.vagEncodeFile(input._wrapper, opts, dest._wrapper, result, err, 256)
    else
        local ptr, count
        if Support.isLuaBuffer(input) then
            ptr, count = ffi.cast('const int16_t*', input.data), math.floor(#input / 2)
        elseif type(input) == 'string' then
            ptr, count = ffi.cast('const int16_t*', input), math.floor(#input / 2)
        elseif type(input) == 'cdata' then
            if options.count == nil then error('EncodeVAG: a pointer needs options.count') end
            ptr, count = ffi.cast('const int16_t*', input), options.count
        else
            error('EncodeVAG: input must be a File, a LuaBuffer, a string, or a pointer')
        end
        ok = C.vagEncodeSamples(ptr, count, opts, dest._wrapper, result, err, 256)
    end
    if not ok then error('EncodeVAG: ' .. ffi.string(err)) end
    return dest, {
        size = result.size,
        sampleRate = result.sampleRate,
        pad = result.pad,
        unroll = result.unroll,
        exact = result.exact,
        loop = result.hasLoop and { start = result.loopStart, ['end'] = result.loopEnd } or nil,
        loopOffset = result.loopOffset,
    }
end

if type(PCSX.Adpcm) ~= 'table' then PCSX.Adpcm = {} end
PCSX.Adpcm.EncodeVAG = encodeVAG

-- )EOF"
