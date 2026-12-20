local pb = require 'pb'
local protoc = require 'protoc'
local schema = protoc.new()
assert(schema:load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

local function gpustat(s) return pb.decode('SaveState', s).gpu.status end

local function toSlice(s)
    local slice = Support.File.createEmptySlice()
    slice:resize(#s)
    ffi.copy(slice.mutable, s, #s)
    return slice
end

local function plant(words)
    local lines = { 'lui $t0, 0x1f80' }
    for _, w in ipairs(words) do
        lines[#lines + 1] = string.format('lui $t1, 0x%04x', bit.rshift(w, 16))
        lines[#lines + 1] = string.format('ori $t1, $t1, 0x%04x', bit.band(w, 0xffff))
        lines[#lines + 1] = 'sw $t1, 0x1810($t0)' -- GP0
    end
    lines[#lines + 1] = 'b -1'
    lines[#lines + 1] = 'nop'
    PCSX.Assembler.New():parse(table.concat(lines, '\n')):compileToMemory(PCSX.getMemPtr(), 0x80100000, 0x80000000)
    PCSX.invalidateCache()
    PCSX.pauseEmulator()
    local timer = luv.new_timer()
    timer:start(1, 0, function()
        timer:close()
        PCSX.getRegisters().pc = 0x80100000
        PCSX.resumeEmulator()
    end)
end

-- Page A (15bpp, x=512) holds red texels, page B (15bpp, x=768) green. GP0(E1h) selects page A,
-- then a textured triangle carries page B. The triangle's page is the one a later sprite samples.
local setup = {
    0x020000f8, 0x00000200, 0x00100010, -- fill (512,0) 16x16 red
    0x0200f800, 0x00000300, 0x00100010, -- fill (768,0) 16x16 green
    0xe3000000, 0xe407ffff, 0xe5000000,
    0xe1000508, -- page A, draw-to-display allowed
    0x25808080, 0x012c012c, 0x00000000, 0x012c013c, 0x010c000f, 0x013c012c, 0x00000f00, -- triangle, page B
}
local sprite = { 0x65000000, 0x00640064, 0x00000000, 0x00100010 }

local function pixel(x, y)
    local vram = tostring(PCSX.GPU.getVRAM())
    local o = (y * 1024 + x) * 2 + 1
    return vram:byte(o) + vram:byte(o + 1) * 256
end

local frames = 0
local first
PolyTPageSaveStateListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 30 then
        plant(setup)
    elseif frames == 32 then
        first = tostring(PCSX.createSaveState())
        local stat = bit.band(gpustat(first), 0x7ff)
        if stat ~= 0x50c then
            print(string.format('GP0 writes did not land: GPUSTAT bits 0-10 %03x', stat))
            PCSX.quit(1)
            return
        end
        plant(sprite)
    elseif frames == 34 then
        local control = pixel(100, 100)
        if control ~= 0x03e0 then
            print(string.format('control sprite did not sample the triangle page: %04x', control))
            PCSX.quit(2)
            return
        end
        PCSX.loadSaveState(toSlice(first))
    elseif frames == 36 then
        if pixel(100, 100) == 0x03e0 then
            print('the save state did not restore VRAM under the sprite')
            PCSX.quit(3)
            return
        end
        plant(sprite)
    elseif frames == 38 then
        local after = pixel(100, 100)
        if after ~= 0x03e0 then
            print(string.format('texture page lost across save/load: sprite sampled %04x, expected 03e0', after))
            PCSX.quit(4)
            return
        end
        PCSX.quit(0)
    end
end)
