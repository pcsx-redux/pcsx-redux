--   Copyright (C) 2027 PCSX-Redux authors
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
-- A GunCon in port 1, read through SIO0. Where it points comes from the shared display block: run it with
-- -shmdisplay. Word offsets are the byte offsets from the static_asserts in src/core/shmdisplay.h, divided by 4.
ffi.cdef [[
int getpid(void);
int shm_open(const char* name, int oflag, int mode);
void* mmap(void* addr, size_t length, int prot, int flags, int fd, long offset);
]]
local fd = ffi.C.shm_open('pcsx-redux-display-' .. ffi.C.getpid(), 2, 0) -- O_RDWR
assert(fd >= 0, 'no shared display block, is -shmdisplay missing?')
local block = ffi.cast('volatile int32_t*', ffi.C.mmap(nil, 4096, 3, 1, fd, 0)) -- RW, MAP_SHARED
assert(block[1] >= 3, 'need a version 3 shared display block')
local HOSTINPUT, HOSTPADS, DEVICE, AIMX, AIMY = 12, 13, 25, 33, 35

local sio = dofile('tests/lua/sio-send.lua')
local bytes = ffi.cast('uint8_t*', PCSX.getMemPtr())
local BASE = 0x80110000

-- 320 pixels from clock 608 to 3168 of each line, lines 16 to 256.
local ntsc = { 0x03000000, 0x06c60260, 0x07040010, 0x08000001 }
local pal = { 0x03000000, 0x06c60260, 0x07040010, 0x08000009 }
local off = { 0x03000001, 0x06c60260, 0x07040010, 0x08000001 }
-- What a step sends, the aim, the host's buttons, and the reply. X is clock * 8 MHz / the GPU's clock.
local steps = {
    { 'the centre', ntsc, 0x42, 32768, 32768, 0xffff, 'ff 63 5a ff ff 19 01 88 00' },
    { 'the top left corner', ntsc, 0x42, 0, 0, 0xffff, 'ff 63 5a ff ff 5a 00 10 00' },
    { 'the bottom right corner', ntsc, 0x42, 65535, 65535, 0xffff, 'ff 63 5a ff ff d8 01 ff 00' },
    { 'the centre, PAL', pal, 0x42, 32768, 32768, 0xffff, 'ff 63 5a ff ff 1b 01 88 00' },
    { 'beside the screen', ntsc, 0x42, 65536, 32768, 0xffff, 'ff 63 5a ff ff 01 00 0a 00' },
    { 'a screen that is off', off, 0x42, 32768, 32768, 0xffff, 'ff 63 5a ff ff 01 00 0a 00' },
    { 'the trigger', ntsc, 0x42, 0, 0, 0xdfff, 'ff 63 5a ff df 5a 00 10 00' },
    { 'A, B and every button of a pad', ntsc, 0x42, 0, 0, 0x0000, 'ff 63 5a f7 9f 5a 00 10 00' },
    { 'another command', ntsc, 0x43, 0, 0, 0xffff, 'ff 63 ff ff ff ff ff ff ff' },
}

local frames = 0
local current = 0
local failed = false
GunconListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames < 30 or frames % 2 == 1 then return end
    if current > 0 then
        local step = steps[current]
        local got = sio.replies(BASE, 9)
        if got ~= step[7] then
            print(step[1] .. ': the gun answered [' .. got .. '], expected [' .. step[7] .. ']')
            failed = true
        end
    end
    current = current + 1
    local step = steps[current]
    if not step then
        PCSX.quit(failed and 1 or 0)
        return
    end
    block[AIMX], block[AIMY] = step[4], step[5]
    block[HOSTPADS] = step[6]
    block[DEVICE] = 1 + 5
    block[HOSTINPUT] = 1
    ffi.fill(bytes + 0x110000, 9)
    sio.plant({ -1, 0x01, step[3], 0, 0, 0, 0, 0, 0, 0 }, BASE, true, step[2])
end)
