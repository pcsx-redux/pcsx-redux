-- Runs inside the browser build, from boot.mjs, while OpenBIOS boots. Exercises what the browser's
-- Lua and its ffi have broken on before, then waits for the emulation to have moved.
local vsyncs, frames, done = 0, 0, false
local viewer

local function finish(ok, why)
    if done then return end
    done = true
    print(ok and 'WASM_BOOT_OK' or 'WASM_BOOT_FAIL ' .. tostring(why))
end

local function check(what, f)
    local ok, err = xpcall(f, debug.traceback)
    if not ok then finish(false, what .. ': ' .. tostring(err)) end
end

check('breakpoint', function()
    local bp = PCSX.addBreakpoint(0x80010000, 'Exec', 4, 'test', function() end)
    assert(bp:isEnabled())
    bp:remove()
end)

check('adpcm', function()
    local block = Support.NewLuaBuffer(16)
    ffi.fill(block.data, 16, 0)
    block:resize(16)
    local samples = PCSX.Adpcm.NewDecoder():decodeSPUBlock(block)
    assert(#samples == 56, 'decoded ' .. #samples .. ' bytes')
end)

-- A 16x16 15bpp image.
check('file viewer', function()
    local tim = Support.File.buffer()
    tim:writeU32(0x10)
    tim:writeU32(2)
    tim:writeU32(12 + 512)
    tim:writeU16(0)
    tim:writeU16(0)
    tim:writeU16(16)
    tim:writeU16(16)
    for i = 1, 256 do tim:writeU16(i * 97 % 0x8000) end
    -- The viewer owns the file from here on, and deletes it.
    viewer = PCSX.FileViewers.open(ffi.gc(tim._wrapper, nil))
end)

-- The viewers catch their own decoding and upload errors, and draw them as text.
local viewerError
local textUnformatted = imgui.TextUnformatted
imgui.TextUnformatted = function(text, ...)
    if tostring(text):match('^Error: ') then viewerError = text end
    return textUnformatted(text, ...)
end

wasmBootVsync = PCSX.Events.createEventListener('GPU::Vsync', function() vsyncs = vsyncs + 1 end)

function DrawImguiFrame()
    if done then return end
    check('drawing', function()
        while gl.glGetError() ~= 0 do end -- whatever the frame left behind so far
        imgui.safe.Begin('wasm boot test', true, viewer.draw)
        frames = frames + 1
        local err = gl.glGetError()
        assert(err == 0, 'GL error ' .. tostring(err))
        assert(not viewerError, viewerError)
    end)
    if frames > 10 and vsyncs > 60 then finish(true) end
end
