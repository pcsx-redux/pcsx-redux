local pb = require 'pb'
local protoc = require 'protoc'
local schema = protoc.new()
assert(schema:load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

local ERROR = 0

local function check(what, got, expected)
    if got == expected then return end
    print(string.format('%s: got %s, expected %s', what, tostring(got), tostring(expected)))
    ERROR = ERROR + 1
end

local function toFile(s)
    local file = Support.File.buffer()
    file:write(s)
    return file
end

-- Draws the display area in two halves, with the display in the given mode, then parks.
local function draw(mode, left, right)
    local words = {}
    local function emit(port, value)
        words[#words + 1] = string.format('lui $t1, 0x%04x\nori $t1, $t1, 0x%04x\nsw $t1, 0x%04x($t0)\n',
                                          bit.rshift(value, 16), bit.band(value, 0xffff), port)
    end
    emit(0x1814, bit.bor(0x08000000, mode))
    emit(0x1814, 0x05000000) -- display start at 0, 0
    emit(0x1814, 0x06c60260) -- the usual NTSC ranges
    emit(0x1814, 0x07040010)
    emit(0x1814, 0x03000000) -- display on
    -- In 24bpp, 320 pixels take 480 halfwords.
    local half = mode == 0x11 and 240 or 160
    emit(0x1810, bit.bor(0x02000000, left))
    emit(0x1810, 0)
    emit(0x1810, bit.bor(0x01000000, half)) -- 256 lines
    emit(0x1810, bit.bor(0x02000000, right))
    emit(0x1810, half)
    emit(0x1810, bit.bor(0x01000000, half))
    PCSX.Assembler.New():parse('lui $t0, 0x1f80\n' .. table.concat(words) .. 'b -1\nnop\n'):compileToMemory(
        PCSX.getMemPtr(), 0x80100000, 0x80000000)
    PCSX.invalidateCache()
    PCSX.pauseEmulator()
    local timer = luv.new_timer()
    timer:start(1, 0, function()
        timer:close()
        PCSX.getRegisters().pc = 0x80100000
        PCSX.resumeEmulator()
    end)
end

local function pixel(picture, x, y)
    local offset = (y * picture.width + x) * 3
    local rgb = tostring(picture.data)
    return string.format('%02x%02x%02x', rgb:byte(offset + 1, offset + 3))
end

local function verify(what, left, right)
    local state = tostring(PCSX.createSaveState())
    local picture = PCSX.readSaveStateThumbnail(toFile(state))
    if not picture then
        check(what .. ' thumbnail', picture, 'a picture')
        return state
    end
    check(what .. ' width', picture.width, 160)
    check(what .. ' height', picture.height, 120)
    for _, y in ipairs({ 1, 60, 118 }) do
        check(what .. ' left', pixel(picture, 40, y), left)
        check(what .. ' right', pixel(picture, 120, y), right)
    end
    return state
end

local frames = 0
ThumbnailSaveStateListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 30 then
        draw(0x01, 0x0000f8, 0xf80000) -- 320x240, 15bpp: red, then blue
    elseif frames == 34 then
        local state = verify('15bpp', 'ff0000', '0000ff')

        -- A state from before the thumbnail was filled in, one cut short, and something else entirely.
        local decoded = pb.decode('SaveState', state)
        decoded.thumbnail = {}
        check('empty thumbnail', PCSX.readSaveStateThumbnail(toFile(pb.encode('SaveState', decoded))), nil)
        check('truncated state', PCSX.readSaveStateThumbnail(toFile(state:sub(1, 5000))), nil)
        check('not a state', PCSX.readSaveStateThumbnail(toFile(string.rep('x', 5000))), nil)

        -- Halfwords 5252h and 2121h are the same byte over and over when read as 24bpp.
        draw(0x11, 0xa09090, 0x404808)
    elseif frames == 38 then
        verify('24bpp', '525252', '212121')
        PCSX.quit(ERROR)
    end
end)
