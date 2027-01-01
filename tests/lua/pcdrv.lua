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

TestPCdrvSaveState = {}

local CODE = 0x80100000
local NAME = 0x80140000
local BUF = 0x80150000
local FILENAME = 'pcdrv-savestate.bin'

-- One stub per PCdrv call: break <code> ; jr ra ; nop. The handler skips the break and leaves
-- its result in v1.
local CALLS = { init = 0x101, creat = 0x102, open = 0x103, close = 0x104, read = 0x105, write = 0x106, lseek = 0x107 }
local STUBS = {}
do
    local i = 0
    for name, code in pairs(CALLS) do
        STUBS[name] = CODE + i * 16
        i = i + 1
    end
end

local function plantStubs()
    for name, addr in pairs(STUBS) do
        PCSX.Assembler.New():parse(string.format([[
            break 0x%x
            jr    $ra
            nop
        ]], CALLS[name])):compileToMemory(PCSX.getMemPtr(), addr, 0x80000000)
    end
end

local function pcdrv(name, args, stage, fetch)
    local r = PCSX.callGuest { pc = STUBS[name], args = args, stage = stage, fetch = fetch }
    lu.assertEquals(r.status, 'returned', name)
    return r
end

local function creat() return pcdrv('creat', { NAME, 0 }, { { addr = NAME, data = FILENAME .. '\0' } }).v1 end
local function open(mode) return pcdrv('open', { NAME, 0, mode }, { { addr = NAME, data = FILENAME .. '\0' } }).v1 end
local function close(fd) return pcdrv('close', { fd }).v1 end
local function write(fd, data) return pcdrv('write', { 0, fd, #data, BUF }, { { addr = BUF, data = data } }).v1 end
local function read(fd, size)
    local r = pcdrv('read', { 0, fd, size, BUF }, nil, { { addr = BUF, size = size } })
    return r.out[1]:sub(1, r.v1)
end
local function seek(fd, offset) return pcdrv('lseek', { fd, 0, offset, 0 }).v1 end

local function hostFile()
    local f = assert(io.open(FILENAME, 'rb'))
    local data = f:read('*a')
    f:close()
    return data
end

local savedPCdrv

function TestPCdrvSaveState:setUp()
    if PCSX.settings.emulator.Dynarec then lu.skip('callGuest needs the interpreter') end
    savedPCdrv = PCSX.settings.emulator.Debug.PCdrv
    PCSX.settings.emulator.Debug.PCdrv = true
    os.remove(FILENAME)
    plantStubs()
    pcdrv('init', {})
end

function TestPCdrvSaveState:tearDown()
    if savedPCdrv == nil then return end
    pcdrv('init', {})
    PCSX.settings.emulator.Debug.PCdrv = savedPCdrv
    savedPCdrv = nil
    os.remove(FILENAME)
end

-- Leaves the read position at 3 and the write position at 4 in "AABBAAAA", so the two differ
-- from each other, from 0 and from the end of the file.
local function prepare()
    local fd = creat()
    lu.assertEquals(fd, 0)
    lu.assertEquals(write(fd, 'AAAAAAAA'), 8)
    lu.assertEquals(seek(fd, 2), 2)
    lu.assertEquals(write(fd, 'BB'), 2)
    lu.assertEquals(read(fd, 1), 'B')
    return fd
end

-- After a load the guest has to see the file where it left it: writes at the saved write
-- position rather than appended, reads from the saved read position, and nothing truncated.
local function checkResumed(fd)
    lu.assertEquals(write(fd, 'DD'), 2)
    lu.assertEquals(read(fd, 1), 'B')
    -- Closing flushes the host side.
    lu.assertEquals(close(fd), 0)
    lu.assertEquals(hostFile(), 'AABBDDAA')
end

function TestPCdrvSaveState:test_load_keeps_positions_of_a_created_file()
    local fd = prepare()
    local state = PCSX.createSaveState()
    lu.assertEquals(write(fd, 'CC'), 2)
    lu.assertEquals(read(fd, 1), 'B')
    lu.assertEquals(hostFile(), 'AABBCCAA')
    PCSX.loadSaveState(state)
    plantStubs()
    checkResumed(fd)
end

function TestPCdrvSaveState:test_restore_keeps_positions_of_a_created_file()
    local fd = prepare()
    PCSX.captureState()
    lu.assertEquals(write(fd, 'CC'), 2)
    lu.assertEquals(read(fd, 1), 'B')
    PCSX.restoreState()
    plantStubs()
    checkResumed(fd)
end

-- A state saved after a load has to name the file just as well as the first one did.
function TestPCdrvSaveState:test_second_generation_state_still_names_the_file()
    local fd = prepare()
    PCSX.loadSaveState(PCSX.createSaveState())
    local state = PCSX.createSaveState()
    lu.assertEquals(write(fd, 'CC'), 2)
    PCSX.loadSaveState(state)
    plantStubs()
    checkResumed(fd)
end

function TestPCdrvSaveState:test_load_keeps_the_read_position_of_a_read_only_file()
    local f = assert(io.open(FILENAME, 'wb'))
    f:write('0123456789')
    f:close()
    local fd = open(0)
    lu.assertEquals(fd, 0)
    lu.assertEquals(read(fd, 4), '0123')
    local state = PCSX.createSaveState()
    lu.assertEquals(read(fd, 4), '4567')
    PCSX.loadSaveState(state)
    plantStubs()
    lu.assertEquals(read(fd, 4), '4567')
    -- Still read-only.
    write(fd, 'X')
    lu.assertEquals(hostFile(), '0123456789')
end

-- What the archive has is written by the C++ side of this test.
TestPCdrvArchive = {}

local savedBase

function TestPCdrvArchive:setUp()
    TestPCdrvSaveState.setUp(self)
    savedBase = PCSX.settings.emulator.Debug.PCdrvBase
    PCSX.settings.emulator.Debug.PCdrvBase = 'pcdrv-archive.zip'
end

function TestPCdrvArchive:tearDown()
    if savedBase then PCSX.settings.emulator.Debug.PCdrvBase = savedBase end
    savedBase = nil
    TestPCdrvSaveState.tearDown(self)
end

local function openNamed(name, mode)
    return pcdrv('open', { NAME, 0, mode or 0 }, { { addr = NAME, data = name .. '\0' } }).v1
end
local function lseek(fd, offset, wheel) return pcdrv('lseek', { fd, 0, offset, wheel }).v1 end

-- 26 lines of 4000 letters each.
local function line(n) return string.char(65 + n):rep(3999) .. '\n' end

function TestPCdrvArchive:test_reads_and_seeks()
    for _, name in ipairs({ 'stored.txt', 'dir/deflated.txt' }) do
        local fd = openNamed(name)
        lu.assertNotEquals(fd, 0xffffffff, name)
        lu.assertEquals(read(fd, 4000), line(0))
        lu.assertEquals(read(fd, 4000), line(1))
        lu.assertEquals(lseek(fd, 0, 2), 26 * 4000)
        lu.assertEquals(read(fd, 10), '')
        lu.assertEquals(lseek(fd, -4000, 2), 25 * 4000)
        -- Cut at the end of the file.
        lu.assertEquals(read(fd, 8000), line(25))
        lu.assertEquals(lseek(fd, 2 * 4000, 0), 2 * 4000)
        lu.assertEquals(read(fd, 4000), line(2))
        lu.assertEquals(lseek(fd, 13 * 4000, 1), 16 * 4000)
        lu.assertEquals(read(fd, 4000), line(16))
        lu.assertEquals(close(fd), 0)
    end
end

function TestPCdrvArchive:test_names()
    local two = { openNamed('stored.txt'), openNamed('dir/../dir/deflated.txt') }
    lu.assertEquals(two, { 0, 1 })
    lu.assertEquals(read(two[1], 1), 'A')
    lu.assertEquals(read(two[2], 1), 'A')
    lu.assertEquals(read(openNamed('dotted.txt'), 6), 'dotted')
    lu.assertEquals(read(openNamed('/dotted.txt'), 6), 'dotted')
    for _, name in ipairs({ 'missing.txt', 'dir', '', '.', '..', '../pcdrv-archive.zip', 'stored.txt/x' }) do
        lu.assertEquals(openNamed(name), 0xffffffff, name)
    end
    PCSX.settings.emulator.Debug.PCdrvBase = 'pcdrv-archive.zip/dir'
    lu.assertEquals(read(openNamed('deflated.txt'), 1), 'A')
end

local function archiveBytes()
    local f = assert(io.open('pcdrv-archive.zip', 'rb'))
    local data = f:read('*a')
    f:close()
    return data
end

function TestPCdrvArchive:test_is_read_only()
    local before = archiveBytes()
    for _, name in ipairs({ 'new.txt', 'stored.txt', 'dir/new.txt', '', '.' }) do
        local r = pcdrv('creat', { NAME, 0 }, { { addr = NAME, data = name .. '\0' } })
        lu.assertEquals({ r.v0, r.v1 }, { 0xffffffff, 0xffffffff }, name)
        lu.assertEquals(openNamed(name, 1), 0xffffffff, name)
    end
    local fd = openNamed('stored.txt')
    lu.assertEquals(write(fd, 'X'), 0xffffffff)
    lu.assertEquals(read(fd, 1), 'A')
    lu.assertEquals(archiveBytes(), before)
end

function TestPCdrvArchive:test_load_keeps_the_read_position()
    local fd = openNamed('dir/deflated.txt')
    lu.assertEquals(lseek(fd, 20 * 4000, 0), 20 * 4000)
    local state = PCSX.createSaveState()
    lu.assertEquals(read(fd, 4000), line(20))
    lu.assertEquals(close(fd), 0)
    PCSX.loadSaveState(state)
    plantStubs()
    lu.assertEquals(read(fd, 4000), line(20))
end

-- A file deleted since the save comes back, with the guest still writing where it was.
function TestPCdrvSaveState:test_load_recreates_a_deleted_file()
    local fd = prepare()
    local state = PCSX.createSaveState()
    lu.assertEquals(close(fd), 0)
    os.remove(FILENAME)
    PCSX.loadSaveState(state)
    plantStubs()
    lu.assertEquals(write(fd, 'DD'), 2)
    lu.assertEquals(close(fd), 0)
    lu.assertEquals(hostFile(), '\0\0\0\0DD')
end
