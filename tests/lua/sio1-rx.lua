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

-- The receive side of SIO1, its handshake inputs and its interrupts, with this script as the peer
-- of the SIO1 server (protobuf mode). The status values are what an SCPH-1001 and an SCPH-5501
-- read in the same situations, except for cases 10 and 19: a cable has no burst, and can't leave.
--
-- Exit codes:
--   2 the test itself got stuck: no connection, or a program that never ended
--  10 a burst of 20 bytes reaches the program whole and in order
--  11 and at the character rate the program has set
--  12 bytes arrive with RTS clear
--  13 the receive interrupt comes back after an ack for as long as enough bytes wait
--  14 enabling it with bytes already waiting raises it
--  15 a byte written with CTS off waits, a second one replaces it, CTS on sends it. STAT.0 is back
--     once its start bit is out, STAT.2 once all of it is
--  20 the transmit interrupt comes when the byte has started, not before, and once
--  16 the DSR interrupt follows DSR
--  17 a program that stops reading gets an overrun: the first seven bytes and the last one
--  18 bytes that come in while RXEN is clear for a moment wait, after a quarter second they are lost
--  21 a change of DSR comes after the bytes sent before it
--  19 a peer that leaves: its last bytes still arrive, and CTS and DSR read as on again. With RTS
--     clear, bytes wait however long the program takes.
--
-- Each case has the peer send something and change DSR after it. The guest program of the case,
-- planted at 0x80100000, waits for that change, so nothing here depends on how fast the socket is.
-- Its results land at 0x80110000, with a flag at the end when it is done.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
-- Has to match the -sio1-port the runner passes.
local PORT = 6817
local RESULTS, DONE = 0x110000, 63

-- 115200 bauds, 8 data bits, no parity, 1 stop bit: 10 bits of 18 * 16 cycles.
local MODE, BAUD, CHARACTER = 0x004e, 18, 2880
local TXEN, DTR, RXEN, ACK, RTS = 0x0001, 0x0002, 0x0004, 0x0010, 0x0020
local TXIEN = 0x0400
local RXIEN, TWO, DSRIEN = 0x0800, 0x0100, 0x1000
local ON = TXEN + DTR + RXEN + RTS

local program, slots
local function asm(fmt, ...) program[#program + 1] = string.format(fmt, ...) end
local function keep()
    asm('sw $t1, %d($t3)', slots * 4)
    slots = slots + 1
end
local function ctrl(v)
    asm('li $t1, 0x%x', v)
    asm('sh $t1, 0x105a($t0)')
end
local function data(v)
    asm('li $t1, 0x%x', v)
    asm('sb $t1, 0x1050($t0)')
end
-- STAT without the baud timer, and without DSR unless asked: the peer uses it as its signal.
local function stat(mask)
    asm('lhu $t1, 0x1054($t0)')
    asm('nop')
    asm('andi $t1, $t1, 0x%x', mask or 0x77f)
    keep()
end
-- I_STAT bit 8, cleared after the read
local function irq()
    asm('lw $t1, 0x1070($t0)')
    asm('li $t2, 0xfffffeff')
    asm('sw $t2, 0x1070($t0)')
    asm('andi $t1, $t1, 0x100')
    keep()
end
local function pop()
    asm('lbu $t1, 0x1050($t0)')
    asm('nop')
    keep()
end
-- At least this many characters
local function delay(characters)
    asm('li $t2, 0x%x', characters * CHARACTER / 3)
    asm('addiu $t2, $t2, -1')
    asm('bne $t2, $zero, -2')
    asm('nop')
end
-- Wait for STAT.1, at most about 100 characters, then keep root counter 2 and the byte.
local function receive()
    asm('li $t2, 0x4000')
    asm('lhu $t1, 0x1054($t0)')
    asm('addiu $t2, $t2, -1')
    asm('andi $t1, $t1, 2')
    asm('bne $t1, $zero, 3')
    asm('nop')
    asm('bne $t2, $zero, -6')
    asm('nop')
    asm('lhu $t1, 0x1120($t0)')
    asm('nop')
    keep()
    pop()
end
local dsr = 1
local function waitForDsr(value)
    asm('lhu $t1, 0x1054($t0)')
    asm('nop')
    asm('andi $t1, $t1, 0x80')
    asm(value == 1 and 'beq $t1, $zero, -4' or 'bne $t1, $zero, -4')
    asm('nop')
end

local client, done
local received = ''
local function finish(code)
    if done then return end
    done = true
    if client then
        local c = client
        client = nil
        c:close(function() PCSX.quit(code) end)
    else
        PCSX.quit(code)
    end
end
local function fail(code, fmt, ...)
    print(string.format('sio1-rx FAIL %d: ', code) .. string.format(fmt, ...))
    finish(code)
end
local function result(n) return ram[RESULTS / 4 + n] end
local function expect(code, first, want)
    for i, v in ipairs(want) do
        if result(first + i - 1) ~= v then
            return fail(code, 'value %d is %x, expected %x', i, result(first + i - 1), v)
        end
    end
end

-- Framed SIOPayload messages: a data transfer, or the DTR and RTS of the peer.
local function send(str)
    for i = 1, #str do client:write('\x05\x0a\x03\x0a\x01' .. str:sub(i, i)) end
end
local function signal(rts)
    dsr = 1 - dsr
    client:write(string.char(6, 0x12, 4, 8, dsr, 0x10, rts or 1))
end

local BURST = 'The quick brown fox.'
local DIGITS = '0123456789'
local cases = {
    {
        guest = function()
            ctrl(0x40)
            asm('li $t1, 0x%x', MODE)
            asm('sh $t1, 0x1058($t0)')
            asm('li $t1, 0x%x', BAUD)
            asm('sh $t1, 0x105e($t0)')
            asm('sh $zero, 0x1124($t0)') -- root counter 2 counts cycles
            ctrl(ON + RXIEN)
        end,
    },
    {
        peer = function()
            send(BURST)
            signal()
        end,
        guest = function()
            delay(10)
            for _ = 1, #BURST do receive() end
            ctrl(TXEN + DTR + RXEN + ACK)
        end,
        check = function()
            local got = ''
            for i = 1, #BURST do got = got .. string.char(bit.band(result(i * 2 - 1), 0xff)) end
            if got ~= BURST then return fail(10, 'the burst reads %q', got) end
            -- The first eight were waiting in the FIFO.
            for i = 10, #BURST do
                local cycles = bit.band(result(i * 2 - 2) - result(i * 2 - 4), 0xffff)
                if cycles < CHARACTER * 0.9 or cycles > CHARACTER * 1.1 then
                    return fail(11, 'byte %d came after %d cycles, a character takes %d', i, cycles, CHARACTER)
                end
            end
        end,
    },
    {
        peer = function()
            send('abc')
            signal()
        end,
        guest = function()
            delay(4)
            stat()
            for _ = 1, 3 do pop() end
            stat()
            ctrl(ON + RXIEN + ACK)
            irq()
        end,
        check = function() expect(12, 0, { 0x107, 0x61, 0x62, 0x63, 0x105 }) end,
    },
    {
        peer = function()
            send('abc')
            signal()
        end,
        guest = function()
            delay(4)
            stat()
            irq()
            irq()
            ctrl(ON + RXIEN + ACK)
            stat()
            irq()
            pop()
            ctrl(ON + RXIEN + TWO + ACK)
            stat()
            irq()
            pop()
            ctrl(ON + RXIEN + TWO + ACK)
            stat()
            irq()
            pop()
            stat()
            ctrl(ON + ACK)
        end,
        check = function()
            expect(13, 0, { 0x307, 0x100, 0, 0x307, 0x100, 0x61, 0x307, 0x100, 0x62, 0x107, 0, 0x63, 0x105 })
        end,
    },
    {
        peer = function()
            send('d')
            signal()
        end,
        guest = function()
            delay(2)
            stat()
            irq()
            ctrl(ON + RXIEN)
            stat()
            irq()
            pop()
            ctrl(ON + ACK)
            stat()
        end,
        check = function() expect(14, 0, { 0x107, 0, 0x307, 0x100, 0x64, 0x105 }) end,
    },
    {
        peer = function()
            send('12345678')
            signal()
        end,
        guest = function()
            for _ = 1, 8 do pop() end
            stat()
        end,
        check = function() expect(21, 0, { 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x105 }) end,
    },
    {
        -- The change waits as long as two of the bytes have no room.
        peer = function()
            local signals = {}
            local real = client
            client = { write = function(_, bytes) signals[#signals + 1] = bytes end }
            signal()
            send(DIGITS)
            signals[#signals + 1] = string.char(6, 0x12, 4, 8, 1 - dsr, 0x10, 1)
            client = real
            client:write(table.concat(signals))
        end,
        guest = function()
            delay(20)
            stat(0x80)
            pop()
            pop()
            delay(4)
            stat(0x80)
            for _ = 1, 8 do pop() end
            stat()
            dsr = 1 - dsr
        end,
        check = function()
            local before = (1 - dsr) * 0x80
            expect(21, 0, { before, 0x30, 0x31, 0x80 - before })
            expect(21, 4, { 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x105 })
        end,
    },
    {
        peer = function() signal() end,
        guest = function() end,
    },
    {
        peer = function() signal(0) end,
        guest = function()
            stat()
            data(0x78)
            stat()
            data(0x79)
            stat()
        end,
        check = function() expect(15, 0, { 0x005, 0x004, 0x004 }) end,
    },
    {
        peer = function() signal() end,
        guest = function()
            stat()
            delay(0.2)
            stat()
            delay(2)
            stat()
        end,
        ready = function() return received:find('\x0a\x01', 1, true) end,
        check = function() expect(15, 0, { 0x100, 0x101, 0x105 }) end,
    },
    {
        guest = function()
            irq()
            data(0x7a)
            ctrl(ON + TXIEN + ACK)
            stat()
            irq()
            delay(0.2)
            stat()
            irq()
            delay(2)
            stat()
            irq()
            ctrl(ON + ACK)
        end,
        check = function() expect(20, 1, { 0x100, 0, 0x301, 0x100, 0x305, 0 }) end,
    },
    {
        guest = function()
            irq()
            stat(0x7ff)
            ctrl(ON + DSRIEN)
            stat(0x7ff)
            irq()
            ctrl(ON + DSRIEN + ACK)
            stat(0x7ff)
            irq()
        end,
        check = function() expect(16, 1, { 0x185, 0x385, 0x100, 0x385, 0x100 }) end,
    },
    {
        peer = function() signal() end,
        guest = function()
            stat(0x7ff)
            ctrl(ON + DSRIEN + ACK)
            stat(0x7ff)
            irq()
        end,
        check = function() expect(16, 0, { 0x305, 0x105, 0 }) end,
    },
    {
        peer = function() signal() end,
        guest = function()
            stat(0x7ff)
            irq()
            ctrl(ON + ACK)
        end,
        check = function() expect(16, 0, { 0x385, 0x100 }) end,
    },
    {
        peer = function()
            send(DIGITS)
            signal()
        end,
        guest = function()
            delay(3200) -- more than a quarter of a second
            stat()
            for _ = 1, 8 do pop() end
            stat()
            ctrl(ON + ACK)
            stat()
            ctrl(ON - RXEN)
        end,
        check = function()
            expect(17, 0, { 0x117, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x39, 0x115, 0x105 })
        end,
    },
    {
        peer = function()
            send(DIGITS)
            signal()
        end,
        guest = function()
            delay(20)
            stat()
            ctrl(ON)
            for _ = 1, #DIGITS do receive() end
            ctrl(ON - RXEN)
        end,
        check = function()
            expect(18, 0, { 0x105 })
            for i = 1, #DIGITS do
                if result(i * 2) ~= DIGITS:byte(i) then
                    return fail(18, 'byte %d after RXEN is %x', i, result(i * 2))
                end
            end
        end,
    },
    {
        peer = function()
            send(DIGITS)
            signal()
        end,
        guest = function()
            delay(3200)
            ctrl(ON)
            delay(20)
            stat()
        end,
        check = function() expect(18, 0, { 0x105 }) end,
    },
    {
        peer = function() signal() end,
        guest = function() end,
    },
    {
        peer = function()
            send(DIGITS)
            signal(0)
        end,
        guest = function()
            ctrl(ON - RTS)
            delay(3200)
            data(0x7a)
            stat()
        end,
        check = function()
            expect(19, 0, { 0x006 })
            local sent = ''
            for c in received:gmatch('\x0a\x01(.)') do sent = sent .. c end
            if sent ~= 'yz' then return fail(15, 'CTS on sent %q', sent) end
        end,
    },
    {
        peer = function()
            send('ab')
            dsr = 1
            local c = client
            client = nil
            c:shutdown(function() c:close() end)
        end,
        guest = function()
            for _ = 1, #DIGITS + 2 do receive() end
            stat()
            data(0x7a)
            stat()
        end,
        check = function()
            local sent = DIGITS .. 'ab'
            for i = 1, #sent do
                if result(i * 2 - 1) ~= sent:byte(i) then
                    return fail(19, 'byte %d after the peer left is %x', i, result(i * 2 - 1))
                end
            end
            expect(19, #sent * 2, { 0x105, 0x100 })
        end,
    },
}

local current = 0
local function start(case)
    program, slots = {}, 0
    asm('lui $t0, 0x1f80')
    asm('li $t3, 0x%x', 0x80000000 + RESULTS)
    -- Nothing of the program that runs behind this may answer an SIO1 interrupt.
    asm('lw $t1, 0x1074($t0)')
    asm('nop')
    asm('andi $t1, $t1, 0xfeff')
    asm('sw $t1, 0x1074($t0)')
    if case.peer then
        case.peer()
        waitForDsr(dsr)
    end
    case.guest()
    asm('sw $zero, %d($t3)', DONE * 4)
    asm('b -1')
    asm('nop')
    for i = 0, DONE do ram[RESULTS / 4 + i] = 0xffffffff end
    PCSX.Assembler.New():parse(table.concat(program, '\n')):compileToMemory(PCSX.getMemPtr(), 0x80100000, 0x80000000)
    PCSX.invalidateCache()
    PCSX.pauseEmulator()
    local timer = luv.new_timer()
    timer:start(1, 0, function()
        timer:close()
        PCSX.getRegisters().pc = 0x80100000
        PCSX.resumeEmulator()
    end)
end

local frames, deadline, connected = 0, nil, false
SIO1RxListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    if done then return end
    frames = frames + 1
    if frames < 20 then return end
    if frames == 20 then
        deadline = luv.now() + 60000
        client = luv.new_tcp()
        client:connect('127.0.0.1', PORT, function(err)
            if err then
                print('sio1-rx: cannot connect to the SIO1 server: ' .. err)
                return finish(2)
            end
            connected = true
            client:read_start(function(_, chunk) received = received .. (chunk or '') end)
        end)
    end
    if luv.now() > deadline then return fail(2, 'stuck in step %d', current) end
    if not connected then return end
    local case = cases[current]
    if case then
        if result(DONE) ~= 0 or (case.ready and not case.ready()) then return end
        if case.check then case.check() end
        if done then return end
    end
    current = current + 1
    if cases[current] then
        start(cases[current])
    else
        print('sio1-rx PASS')
        finish(0)
    end
end)
