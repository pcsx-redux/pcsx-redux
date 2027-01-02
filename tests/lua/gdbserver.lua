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

-- The runner sets FREE_PORT to the free port it passed as -gdb-port.
local PORT = FREE_PORT or 3464

TestGdbServer = {}

local function checksum(payload)
    local sum = 0
    for i = 1, #payload do sum = sum + payload:byte(i) end
    return string.format('%02x', bit.band(sum, 0xff))
end

-- One client socket per test: raw RSP, acks left on. The stub echoes a '+' for every '+' it
-- receives, so any run of them can precede a reply.
local client
local buffer = ''
local waiter

-- A handle still open at quit keeps the loop from closing, which leaks it.
local function disconnect()
    if not client then return end
    local co = coroutine.running()
    client:read_stop()
    client:close(function() coroutine.resume(co) end)
    coroutine.yield()
    client = nil
    buffer = ''
end

function TestGdbServer:tearDown() disconnect() end

local function onData(err, data)
    if err or not data then
        if waiter then
            local co = waiter
            waiter = nil
            coroutine.resume(co)
        end
        return
    end
    buffer = buffer .. data
    if waiter then
        local co = waiter
        waiter = nil
        coroutine.resume(co)
    end
end

local function connect()
    if client then return end
    local co = coroutine.running()
    client = luv.new_tcp()
    -- An error raised inside a luv callback exits the process, so the result is checked once
    -- back in the test.
    client:connect('127.0.0.1', PORT, function(err)
        if not err then client:read_start(onData) end
        coroutine.resume(co, err)
    end)
    lu.assertNil(coroutine.yield())
end

-- Waits for a packet, and returns its payload.
local function reply(payload)
    while true do
        local got = buffer:match('^%+*%$([^#]*)#%x%x')
        if got then
            buffer = buffer:gsub('^%+*%$[^#]*#%x%x', '', 1)
            client:write('+')
            return got
        end
        local co = coroutine.running()
        local timer = luv.new_timer()
        local timedOut = false
        timer:start(5000, 0, function()
            timedOut = true
            waiter = nil
            coroutine.resume(co)
        end)
        waiter = co
        coroutine.yield()
        timer:stop()
        timer:close()
        lu.assertFalse(timedOut, 'no reply to ' .. payload)
    end
end

-- Sends one packet and returns the payload of the reply.
local function request(payload)
    connect()
    client:write('$' .. payload .. '#' .. checksum(payload))
    return reply(payload)
end

-- Runs a monitor command, and returns what it printed.
local function monitor(cmd)
    local out = ''
    local got = request('qRcmd,' .. cmd:gsub('.', function(c) return string.format('%02x', c:byte()) end))
    while got ~= 'OK' do
        lu.assertEquals(got:sub(1, 1), 'O')
        out = out .. got:sub(2):gsub('%x%x', function(h) return string.char(tonumber(h, 16)) end)
        got = reply(cmd)
    end
    return out
end

local function le32(value)
    local s = ''
    for i = 0, 3 do s = s .. string.format('%02x', bit.band(bit.rshift(value, i * 8), 0xff)) end
    return s
end

-- Writes raw bytes, then waits until what the stub sent back matches the pattern, and returns all
-- of it. For the framing tests, where request() would hide the acks.
local function rawExchange(bytes, pattern)
    connect()
    client:write(bytes)
    while not buffer:find(pattern) do
        local co = coroutine.running()
        local timer = luv.new_timer()
        local timedOut = false
        timer:start(5000, 0, function()
            timedOut = true
            waiter = nil
            coroutine.resume(co)
        end)
        waiter = co
        coroutine.yield()
        timer:stop()
        timer:close()
        lu.assertFalse(timedOut, 'got ' .. buffer .. ' waiting for ' .. pattern)
    end
    local got = buffer
    buffer = ''
    return got
end

-- gdb sends the register number in hex without padding: an inferior call writes a0 as P4=...
function TestGdbServer:test_single_digit_register_numbers()
    local regs = PCSX.getRegisters()
    lu.assertEquals(request('P4=' .. le32(0x12345678)), 'OK')
    lu.assertEquals(regs.GPR.n.a0, 0x12345678)
    lu.assertEquals(request('p4'), '78563412')
    lu.assertEquals(request('P1d=' .. le32(0x801ffe00)), 'OK')
    lu.assertEquals(regs.GPR.n.sp, 0x801ffe00)
    lu.assertEquals(request('p1d'), '00FE1F80')
end

-- A packet whose checksum doesn't match is refused with '-' and not run; the next one goes through.
function TestGdbServer:test_bad_checksum_is_refused()
    PCSX.getRegisters().GPR.n.a0 = 0x1111
    local bad = 'P4=' .. le32(0x2222)
    local good = 'p4'
    local got = rawExchange('$' .. bad .. '#00' .. '$' .. good .. '#' .. checksum(good), '#%x%x$')
    lu.assertEquals(got, '-+$11110000#' .. checksum('11110000'):upper())
    lu.assertEquals(PCSX.getRegisters().GPR.n.a0, 0x1111)
    client:write('+')
    -- a packet cut off by the next '$' before its checksum, at any point, is dropped too
    for _, cut in ipairs({ '', '#', '#0' }) do
        got = rawExchange('$' .. bad .. cut .. '$' .. good .. '#' .. checksum(good), '#%x%x$')
        lu.assertEquals((got:gsub('^%++', '')), '$11110000#' .. checksum('11110000'):upper())
        lu.assertEquals(PCSX.getRegisters().GPR.n.a0, 0x1111)
        client:write('+')
    end
end

-- A memory write whose data is missing, short or not hex is refused and writes nothing.
function TestGdbServer:test_malformed_memory_write()
    lu.assertEquals(request('M80010000,4:' .. le32(0x11223344)), 'OK')
    lu.assertEquals(request('M80010000,4'), 'E01')
    lu.assertEquals(request('M80010000,0'), 'E01')
    lu.assertEquals(request('M80010000,0:'), 'OK')
    lu.assertEquals(request('M80010000,4:1234'), 'E01')
    lu.assertEquals(request('M80010000,4:zz223344'), 'E01')
    -- the linker-section heuristic does not skip the check
    lu.assertEquals(request('M8000ffea,16:zz'), 'E01')
    lu.assertEquals(request('m80010000,4'), '44332211')
end

-- A bad register packet is an error reply, and the connection stays usable after it.
function TestGdbServer:test_malformed_register_packet_keeps_connection()
    lu.assertEquals(request('P4=1234'), 'E00')
    lu.assertEquals(request('P48=' .. le32(0)), 'E00')
    lu.assertEquals(request('pzz'), 'E00')
    lu.assertEquals(request('P5=' .. le32(0xcafe)), 'OK')
    lu.assertEquals(PCSX.getRegisters().GPR.n.a1, 0xcafe)
end

-- Acks are not acked back, and a '-' gets the last packet sent again.
function TestGdbServer:test_acks()
    PCSX.getRegisters().GPR.n.a0 = 0x3333
    local reply = '$33330000#' .. checksum('33330000'):upper()
    lu.assertEquals(rawExchange('+$p4#' .. checksum('p4'), '#%x%x$'), '+' .. reply)
    lu.assertEquals(rawExchange('-', '#%x%x$'), reply)
    -- a reply in two packets: the second waits for the ack of the first, so a '-' gets the first
    local usage = 'Usage: sharedmem <type>'
    local o = 'O' .. usage:gsub('.', function(c) return string.format('%02X', c:byte()) end)
    local cmd = 'qRcmd,' .. ('sharedmem'):gsub('.', function(c) return string.format('%02x', c:byte()) end)
    local first = '$' .. o .. '#' .. checksum(o):upper()
    lu.assertEquals(rawExchange('+$' .. cmd .. '#' .. checksum(cmd), '#%x%x$'), '+' .. first)
    lu.assertEquals(rawExchange('-', '#%x%x$'), first)
    lu.assertEquals(rawExchange('+', '#%x%x$'), '$OK#9A')
    client:write('+')
end

-- Removing a gdb watchpoint leaves alone the breakpoints gdb did not set.
function TestGdbServer:test_remove_leaves_other_breakpoints()
    local bp = PCSX.addBreakpoint(0x80010000, 'Exec', 4, 'test')
    lu.assertEquals(request('Z2,80010000,4'), 'OK')
    lu.assertEquals(request('z2,80010000,4'), 'OK')
    lu.assertTrue(bp:isEnabled())
    bp:remove()
end

-- A Z or z packet that doesn't parse is an error reply, and the connection stays usable after it.
function TestGdbServer:test_malformed_breakpoint_keeps_connection()
    lu.assertEquals(request('Z0,zz,4'), 'E00')
    lu.assertEquals(request('z1,80010000,q'), 'E00')
    lu.assertEquals(request('p4'):len(), 8)
end

-- With multiprocess negotiated, gdb detaches with D;<pid>.
function TestGdbServer:test_multiprocess_detach()
    lu.assertEquals(request('D;1'), 'OK')
    disconnect()
    lu.assertEquals(request('p4'):len(), 8)
end

-- A memory read asking for more than fits in a packet gets as much as fits, not the whole range.
function TestGdbServer:test_memory_read_is_capped()
    lu.assertEquals(request('m80000000,10'):len(), 32)
    lu.assertEquals(request('m80000000,10000'):len(), 0x47ff - 4 - 1)
end

-- gdb's `thread 1` checks the thread is alive with T; the only thread always is.
function TestGdbServer:test_thread_alive()
    lu.assertEquals(request('T1'), 'OK')
    lu.assertEquals(request('Tp1.1'), 'OK')
    lu.assertEquals(request('Hgp1.1'), 'OK')
    lu.assertEquals(request('Hcp1.0'), 'OK')
    lu.assertEquals(request('Hc-1'), 'OK')
    lu.assertStrContains(request('T2'), 'E')
end

-- An empty monitor command is answered like an unknown one, and a hex payload that does not
-- decode is an error.
function TestGdbServer:test_empty_monitor_command()
    lu.assertEquals(request('qRcmd,'), 'OK')
    lu.assertEquals(request('qRcmd,20'), 'OK')
    lu.assertEquals(request('qRcmd,7'), 'E01')
    lu.assertEquals(request('qRcmd,7z'), 'E01')
    lu.assertEquals(request('p4'):len(), 8)
end

-- Runs one word store: lui $t0, <segment> / sw $0, 0x200($t0) / b . / nop, then waits for the stop.
-- Each call gets its own code address, since writing memory over gdb leaves the interpreter's
-- cached copy of code it already ran.
local codeAddress = 0x80010000
local function storeAndStop(segment)
    local code = le32(0x3c080000 + segment) .. le32(0xad000200) .. le32(0x1000ffff) .. le32(0)
    lu.assertEquals(request(string.format('M%08x,10:', codeAddress) .. code), 'OK')
    lu.assertEquals(request('P25=' .. le32(codeAddress)), 'OK')
    codeAddress = codeAddress + 0x10
    return request('c')
end

-- A stop on a gdb watchpoint names the watched address, so gdb reports a watchpoint hit.
function TestGdbServer:test_watchpoint_stop_reason()
    lu.assertEquals(request('Z2,80000200,4'), 'OK')
    lu.assertEquals(storeAndStop(0x8000), 'T05watch:80000200;')
    lu.assertEquals(request('z2,80000200,4'), 'OK')
end

-- The reported address is inside the watched range and in the segment gdb used, even when the
-- store starts below it and goes through another segment.
function TestGdbServer:test_watchpoint_stop_address()
    lu.assertEquals(request('Z2,80000201,1'), 'OK')
    lu.assertEquals(storeAndStop(0xa000), 'T05watch:80000201;')
    -- 0xa0200200 is a mirror of the same word with the 2MB of RAM
    lu.assertEquals(storeAndStop(0xa020), 'T05watch:80000201;')
    lu.assertEquals(request('z2,80000201,1'), 'OK')
end

-- Reading a qXfer document from past its end is an empty last chunk.
function TestGdbServer:test_qxfer_offset_past_end()
    local doc = request('qXfer:threads:read::0,1000')
    lu.assertEquals(doc:sub(1, 1), 'l')
    lu.assertEquals(request('qXfer:threads:read::' .. string.format('%x', #doc - 1) .. ',1000'), 'l')
    lu.assertEquals(request('qXfer:threads:read::1000,100'), 'l')
end

-- Removing a watchpoint leaves the others on the same address alone.
function TestGdbServer:test_remove_leaves_overlapping_watchpoints()
    lu.assertEquals(request('Z2,80000200,10'), 'OK')
    lu.assertEquals(request('Z2,80000200,4'), 'OK')
    lu.assertEquals(request('z2,80000200,4'), 'OK')
    lu.assertEquals(storeAndStop(0x8000), 'T05watch:80000200;')
    lu.assertEquals(request('z2,80000200,10'), 'OK')
end

-- The path given to mountcd goes to the end of the line.
function TestGdbServer:test_mountcd_path_with_spaces()
    local path = os.tmpname()
    os.remove(path)
    path = path .. ' a disc.bin'
    local file = assert(io.open(path, 'wb'))
    file:write(string.rep('\0', 2352 * 32))
    file:close()
    lu.assertEquals(monitor('mountcd ' .. path), 'Mounting CD image\n')
    lu.assertFalse(PCSX.getCurrentIso():failed())
    lu.assertEquals(monitor('mountcd'), 'Usage: mountcd <path>\n')
    os.remove(path)
end

-- This one runs with a log file, which gets the same lines.
function TestGdbServer:test_log_lines_reach_the_client()
    local debug = PCSX.settings.emulator.Debug
    local saved = debug.GdbLog
    debug.GdbLog = 'All'
    -- They start with the first continue.
    rawExchange('$c#63', '%+')
    PCSX.log('a line for gdb')
    local hex = ('LUA>a line for gdb'):gsub('.', function(c) return string.format('%02X', c:byte()) end)
    rawExchange('+', hex)
    PCSX.pauseEmulator()
    debug.GdbLog = saved
end
