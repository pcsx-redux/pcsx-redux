local pb = require 'pb'
local protoc = require 'protoc'
local schema = protoc.new()
assert(schema:load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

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
-- then a textured triangle carrying page B is culled by the size limit (dx = 1100). It draws
-- nothing, but GPUSTAT bits 0-8 and the page a later sprite samples follow it.
local setup = {
    0x020000f8, 0x00000200, 0x00100010, -- fill (512,0) 16x16 red
    0x0200f800, 0x00000300, 0x00100010, -- fill (768,0) 16x16 green
    0x02000000, 0x01200120, 0x00200020, -- clear (288,288) 32x32
    0xe3000000, 0xe407ffff, 0xe5000000,
    0xe1000508, -- page A, draw-to-display allowed
    0x25808080, 0x012cfda8, 0x00000000, 0x012c01f4, 0x010c000f, 0x013cfda8, 0x00000f00, -- culled, page B
    0x65000000, 0x00640064, 0x00000000, 0x00100010, -- sprite at (100,100)
}

local function pixel(x, y)
    local vram = tostring(PCSX.GPU.getVRAM())
    local o = (y * 1024 + x) * 2 + 1
    return vram:byte(o) + vram:byte(o + 1) * 256
end

local frames = 0
CulledPolyTPageListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 30 then
        plant(setup)
    elseif frames == 32 then
        local stat = bit.band(pb.decode('SaveState', tostring(PCSX.createSaveState())).gpu.status, 0x7ff)
        local spr, tri = pixel(100, 100), pixel(300, 302)
        if stat ~= 0x50c then
            print(string.format('GPUSTAT bits 0-10 %03x after a culled polygon, expected 50c', stat))
            PCSX.quit(3)
        elseif tri ~= 0 then
            print(string.format('the culled triangle drew: %04x', tri))
            PCSX.quit(1)
        elseif spr ~= 0x03e0 then
            print(string.format('sprite sampled %04x after a culled polygon, expected page B (03e0)', spr))
            PCSX.quit(2)
        else
            PCSX.quit(0)
        end
    end
end)
