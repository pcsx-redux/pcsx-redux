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
local lu = require 'luaunit'
local ffi = require 'ffi'

TestDemoArchive = {}

local NAME = 'test-demo-archive'
local MARKER = 0x100000
-- In a directory of its own, next to the tests that run at the same time.
local directory = NAME .. '.tmp/'

local function u32(n)
    return string.char(bit.band(n, 0xff), bit.band(bit.rshift(n, 8), 0xff), bit.band(bit.rshift(n, 16), 0xff),
                       bit.rshift(n, 24))
end

-- Puts a number in memory, for as long as it runs.
local function program(number, address)
    address = address or 0x80020000
    local code = u32(0x3c088010) .. u32(0x34090000 + number) .. u32(0xad090000) .. u32(0x08008002) .. u32(0)
    local header = 'PS-X EXE' .. ('\0'):rep(8) .. u32(address) .. u32(0) .. u32(address) .. u32(2048)
    return header .. ('\0'):rep(2048 - #header) .. code .. ('\0'):rep(2048 - #code)
end

local function write(name, data)
    local file = Support.File.open(directory .. name, 'TRUNCATE')
    lu.assertFalse(file:failed())
    file:write(data)
    file:close()
    return directory .. name
end

-- With its program in a deflate block which isn't compressed. The loader doesn't look at the CRC.
local function psf(exe, tags)
    local a, b = 1, 0
    for i = 1, #exe do
        a = (a + exe:byte(i)) % 65521
        b = (b + a) % 65521
    end
    local packed = '\x78\x01\x01' .. u32(#exe):sub(1, 2) .. u32(bit.bnot(#exe)):sub(1, 2) .. exe ..
                       u32(b * 65536 + a):reverse()
    return 'PSF\1' .. u32(0) .. u32(#packed) .. u32(0) .. packed .. '[TAG]' .. tags
end

local function marker() return ffi.cast('uint32_t*', PCSX.getMemPtr() + MARKER)[0] end

local function waitFor(what, condition)
    local co = coroutine.running()
    local timer = luv.new_timer()
    local start, met = luv.hrtime(), false
    timer:start(0, 5, function()
        met = condition()
        if not met and luv.hrtime() - start < 20e9 then return end
        timer:stop()
        timer:close()
        coroutine.resume(co)
    end)
    coroutine.yield()
    if not met then lu.fail('timed out waiting for ' .. what .. ', got ' .. marker()) end
end

function TestDemoArchive:setUp()
    luv.fs_mkdir(directory:sub(1, -2), 493)
    Support.extra.dofile('tools/demo-archive/builder.lua')
end

function TestDemoArchive:tearDown()
    PCSX.pauseEmulator()
    luv.fs_unlink(directory .. 'other/' .. NAME .. '.zip')
    luv.fs_rmdir(directory .. 'other')
    for name in luv.fs_scandir_next, luv.fs_scandir(directory:sub(1, -2)) do luv.fs_unlink(directory .. name) end
    luv.fs_rmdir(directory:sub(1, -2))
end

function TestDemoArchive:test_plays()
    local output = directory .. NAME .. '.zip'
    write('song.psflib', psf(program(2), ''))
    -- Changes the number the library has at 0x80020004.
    local patch = program(3)
    DemoArchive.build(output, {
        write('one.ps-exe', program(1)), write('two.minipsf', psf(patch,
                                                                  '_lib=nope.psflib\n_lib=./song.psflib\n_lib3=ignored\ntitle=Two\ngame=Game\nlength=0:00.2\nfade=0.1')),
        { file = write('three.psf', psf(program(4), 'title=Three')), title = 'Another title' },
    }, { title = 'Test' })
    -- Only what is in the archive is there from now on.
    for _, name in ipairs { 'one.ps-exe', 'two.minipsf', 'song.psflib', 'three.psf' } do
        luv.fs_unlink(directory .. name)
    end

    Support.extra.addArchive(output)
    local player = DemoPlayers[NAME]
    lu.assertEquals(player.current, 1)
    -- The second item is over quickly, so what ran is written down at each vsync.
    local seen = {}
    local listener = PCSX.Events.createEventListener('GPU::Vsync', function() seen[marker()] = true end)
    player.play()
    waitFor('the first item', function() return marker() == 1 end)
    lu.assertTrue(player.playing)
    player.next()
    lu.assertEquals(player.current, 2)
    waitFor('the minipsf', function() return seen[3] end)
    lu.assertNil(seen[2])
    -- It says how long it is, and the next one starts by itself.
    waitFor('the third item', function() return marker() == 4 end)
    lu.assertEquals(player.current, 3)
    listener:remove()
    player.next()
    lu.assertEquals(player.current, 1)
    waitFor('the first item again', function() return marker() == 1 end)
    player.prev()
    lu.assertEquals(player.current, 3)
    player.stop()
    lu.assertFalse(player.playing)
    -- Without playing, this only selects.
    player.prev()
    lu.assertEquals(player.current, 2)
    lu.assertFalse(player.playing)

    -- Someone else's reset is the end of it, even when nothing has been loaded yet.
    player.play()
    PCSX.softResetEmulator()
    lu.assertFalse(player.playing)

    -- Another archive with the same name has its own files, and takes the place of the first one.
    luv.fs_mkdir(directory .. 'other', 493)
    output = directory .. 'other/' .. NAME .. '.zip'
    DemoArchive.build(output, { write('one.ps-exe', program(5)) })
    Support.extra.addArchive(output)
    lu.assertNotIs(DemoPlayers[NAME], player)
    DemoPlayers[NAME].play()
    waitFor('the item of the second archive', function() return marker() == 5 end)
    player.play(1)
    waitFor('the first item, once more', function() return marker() == 1 end)
end

function TestDemoArchive:test_region()
    local output = directory .. 'region.zip'
    local pal = program(6)
    pal = pal:sub(1, 0x71) .. 'E' .. pal:sub(0x73)
    DemoArchive.build(output, { write('pal.exe', pal) })
    Support.extra.addArchive(output)
    PCSX.settings.emulator.AutoVideo = true
    PCSX.settings.emulator.Video = 'PSX_TYPE_NTSC'
    local ntsc = PCSX.settings.emulator.Video
    DemoPlayers.region.play()
    waitFor('the PAL program', function() return marker() == 6 end)
    lu.assertNotEquals(PCSX.settings.emulator.Video, ntsc)
    PCSX.settings.emulator.Video = 'PSX_TYPE_NTSC'
end

function TestDemoArchive:test_descriptions()
    local item =
        DemoArchive.describe(write('a.minipsf', psf(program(1), 'Title = A \ngame=B\nlength=1:02.5\nfade=3\n')))
    lu.assertEquals(item.title, 'B - A')
    lu.assertEquals(item.seconds, 65.5)
    item = DemoArchive.describe(write('some.thing.exe', program(1)))
    lu.assertEquals(item.title, 'some.thing')
    lu.assertNil(item.seconds)
end

-- What was about to come next doesn't, when something else has started since.
function TestDemoArchive:test_lateAdvance()
    local output = directory .. 'late.zip'
    DemoArchive.build(output, {
        write('one.ps-exe', program(7)), { file = write('two.ps-exe', program(8)), seconds = 0.1 },
        write('three.ps-exe', program(9)),
    })
    Support.extra.addArchive(output)
    local player = DemoPlayers.late
    local nextTick, held = PCSX.nextTick, nil
    PCSX.nextTick = function(callback) held = callback end
    player.play(2)
    local success, message = pcall(waitFor, 'the end of the second item', function() return held ~= nil end)
    PCSX.nextTick = nextTick
    if not success then error(message, 0) end
    player.play(1)
    held()
    lu.assertEquals(player.current, 1)
    waitFor('the first item', function() return marker() == 7 end)
end

-- A listener of the reset can have its own idea of what to play.
function TestDemoArchive:test_playDuringTheReset()
    local output = directory .. 'reset.zip'
    DemoArchive.build(output, { write('one.ps-exe', program(10)), write('two.ps-exe', program(11)) })
    Support.extra.addArchive(output)
    local player = DemoPlayers.reset
    local listener
    listener = PCSX.Events.createEventListener('ExecutionFlow::Reset', function()
        listener:remove()
        player.play(2)
    end)
    player.play(1)
    lu.assertEquals(player.current, 2)
    lu.assertTrue(player.playing)
    waitFor('the second item', function() return marker() == 11 end)
end

-- And so can another player.
function TestDemoArchive:test_otherPlayerDuringTheReset()
    local outputs = {}
    for i, name in ipairs { 'a', 'b' } do
        outputs[i] = directory .. name .. '.zip'
        DemoArchive.build(outputs[i], { write(name .. '.ps-exe', program(13 + i)) })
        Support.extra.addArchive(outputs[i])
    end
    local a, b = DemoPlayers.a, DemoPlayers.b
    local function duringTheReset(callback)
        local listener
        listener = PCSX.Events.createEventListener('ExecutionFlow::Reset', function()
            listener:remove()
            callback()
        end)
    end
    duringTheReset(b.play)
    a.stop()
    lu.assertTrue(b.playing)
    waitFor('the item of the other player', function() return marker() == 15 end)
    duringTheReset(b.play)
    a.play()
    lu.assertFalse(a.playing)
    lu.assertTrue(b.playing)
end

-- The last one of this chain is too deep for the first item, and not for the second.
function TestDemoArchive:test_deepLibraries()
    for i = 0, 11 do write('p' .. i .. '.psf', psf(program(1), i < 11 and '_lib=p' .. (i + 1) .. '.psf' or '')) end
    local output = directory .. 'deep.zip'
    DemoArchive.build(output, { directory .. 'p0.psf', directory .. 'p10.psf' })
    local file = Support.File.open(output)
    local zip = tostring(file:read(file:size()))
    file:close()
    lu.assertNotNil(zip:find('p11.psf', 1, true))
    -- Each one is in there once, in front of its data and in the directory.
    local count = 0
    for _ in zip:gmatch('PK\3\4') do count = count + 1 end
    lu.assertEquals(count, 13)
end

-- The same RAM, at two addresses.
function TestDemoArchive:test_twoSegments()
    write('low.psflib', psf(program(12, 0xa0030000), ''))
    local output = directory .. 'segments.zip'
    DemoArchive.build(output, { write('a.minipsf', psf(program(13), '_lib=low.psflib')) })
    lu.assertNotNil(luv.fs_stat(output))
end

-- Everything can be written to this one, and nothing ends up there.
function TestDemoArchive:test_fullDisk()
    if not luv.fs_stat('/dev/full') then return end
    lu.assertErrorMsgContains('Can\'t write', DemoArchive.build, '/dev/full', { write('one.ps-exe', program(1)) })
end

function TestDemoArchive:test_refuses()
    local output = directory .. 'no.zip'
    local function refuse(items, message)
        lu.assertErrorMsgContains(message, DemoArchive.build, output, items)
        lu.assertNil(luv.fs_stat(output))
    end
    refuse({}, 'at least one')
    refuse({ directory .. 'nothing.exe' }, 'nothing.exe')
    refuse({ write('text.exe', 'hello, this is not a program') }, 'not a program')
    refuse({ write('far.exe', program(1, 0x9f000000)) }, 'outside of the RAM')
    refuse({ write('kuseg.exe', program(1, 0x20020000)) }, 'outside of the RAM')
    refuse({ write('a.minipsf', psf(program(1), '_lib=nope.psflib')) }, 'nope.psflib')
    refuse({ write('b.minipsf', psf(program(1), '_lib=../a.minipsf')) }, 'outside')
end
