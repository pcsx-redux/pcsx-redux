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
-- The clocks of two linked emulators. The program sends the same packet over and over until the peer answers. The
-- peer, a thread of its own, answers every clock of the emulator with one of its own that is a little further, and
-- stops for 50 ms of real time when the first packet comes. An emulator that doesn't wait for the peer's clock sends
-- hundreds of packets by then, two consoles would have seen a few. The guest program is planted at 0x80100000 and
-- counts its packets.
--
-- With the answer the peer turns DTR off, and right after that RTS. The program writes a byte as soon as it sees the
-- first. That byte has to wait until RTS is back. A second byte is written while the first is being sent, and the
-- peer's clock stays behind. When the emulator stops to wait for it, with that byte about to start, the peer turns DTR
-- on, and 5 ms later RTS off: that byte has to wait too.
--
-- Exit codes: 2 stuck, 10 the answer never came, 11 too many packets, 12 the first byte didn't wait for RTS, 13 the second
-- one didn't
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
-- The runner sets FREE_PORT to the free port it passed as -sio1-port, but only after this file has run.
local function port() return FREE_PORT or 6819 end
local RESULTS = 0x110000

local function peer(port)
    local luv = require('luv')
    local client = luv.new_tcp()
    -- The emulator ends the connection, but not while it waits for this thread.
    local timer, stalled, behind = luv.new_timer(), luv.new_timer(), nil
    local function close()
        if not timer:is_closing() then timer:close() end
        if not stalled:is_closing() then stalled:close() end
        if not client:is_closing() then client:close() end
    end
    timer:start(30000, 0, close)
    local received, answered, clocks, ready, answer = '', false, 0, false, 'g'
    -- SIOPayload.peer_clock, value and only
    local function clock(value)
        local digits = ''
        repeat
            local low = value % 128
            value = (value - low) / 128
            digits = digits .. string.char(value > 0 and low + 128 or low)
        until value == 0
        local message = '\x08' .. digits .. '\x18\x01'
        return string.char(#message + 2, 0x1a, #message) .. message
    end
    local function handle(message)
        if message:byte() == 0x1a and message:byte(2) == #message - 2 then
            local value, scale, at = 0, 1, 4
            repeat
                local digit = message:byte(at)
                value = value + digit % 128 * scale
                scale, at = scale * 128, at + 1
            until digit < 128
            if behind then
                behind = value
                client:write(clock(value - 1))
                stalled:start(20, 0, function()
                    client:write('\x06\x12\x04\x08\x01\x10\x01')
                    luv.sleep(5)
                    client:write('\x04\x12\x02\x08\x01')
                    client:write(clock(behind + 6774))
                    behind = nil
                end)
                return
            end
            -- 0.2 ms
            client:write(clock(value + 6774))
            if answered then
                clocks = clocks + 1
                if clocks == 40 then
                    ready = true
                    client:write('\x04\x12\x02\x10\x01')
                elseif clocks == 80 then
                    ready = true
                    client:write('\x06\x12\x04\x08\x01\x10\x01')
                end
            end
        elseif message == '\x0a\x03\x0a\x01\x04' and not answered then
            answered = true
            luv.sleep(50)
            client:write('\x05\x0a\x03\x0a\x01b\x04\x12\x02\x10\x01\x00')
        elseif message == '\x0a\x03\x0a\x01x' then
            if not ready then answer = 'f' end
            clocks, ready, behind = 40, false, 0
        elseif message == '\x0a\x03\x0a\x01y' then
            if not ready and answer == 'g' then answer = 'h' end
            client:write('\x05\x0a\x03\x0a\x01' .. answer, function() client:shutdown() end)
            timer:start(3000, 0, close)
        end
    end
    client:connect('127.0.0.1', port, function(err)
        if err then return close() end
        client:read_start(function(_, chunk)
            if not chunk then return close() end
            received = received .. chunk
            while #received > 0 and #received > received:byte() do
                local size = received:byte()
                local message = received:sub(2, size + 1)
                received = received:sub(size + 2)
                handle(message)
            end
        end)
        -- DTR and RTS on with the first clock, and a byte that starts the program
        client:write('\x0a\x12\x04\x08\x01\x10\x01\x1a\x02\x08\x01\x05\x0a\x03\x0a\x01a')
    end)
    luv.run()
end

-- 115200 bauds, 19200 for the last two bytes, 8 data bits, no parity, 1 stop bit
local source = string.format([[
    lui $t0, 0x1f80
    li $t3, 0x%x
    li $t1, 0x40
    sh $t1, 0x105a($t0)
    li $t1, 0x4e
    sh $t1, 0x1058($t0)
    li $t1, 18
    sh $t1, 0x105e($t0)
    li $t1, 0x27
    sh $t1, 0x105a($t0)
    lhu $t1, 0x1054($t0)
    nop
    andi $t1, $t1, 2
    beq $t1, $zero, -4
    nop
    lbu $t1, 0x1050($t0)
    li $t4, 0
    li $t5, 20000
    li $t2, 1
    sb $t2, 0x1050($t0)
    lhu $t1, 0x1054($t0)
    nop
    andi $t6, $t1, 2
    bne $t6, $zero, 12
    andi $t1, $t1, 1
    beq $t1, $zero, -6
    nop
    addiu $t2, $t2, 1
    addiu $t6, $t2, -5
    bne $t6, $zero, -11
    nop
    addiu $t4, $t4, 1
    bne $t4, $t5, -15
    nop
    b 3
    li $t1, 0
    lbu $t1, 0x1050($t0)
    nop
    sw $t1, 0($t3)
    sw $t4, 4($t3)
    lhu $t1, 0x1054($t0)
    nop
    andi $t1, $t1, 0x80
    bne $t1, $zero, -4
    li $t1, 108
    sh $t1, 0x105e($t0)
    li $t2, 0x78
    sb $t2, 0x1050($t0)
    lhu $t1, 0x1054($t0)
    nop
    andi $t1, $t1, 1
    beq $t1, $zero, -4
    li $t2, 0x79
    sb $t2, 0x1050($t0)
    lhu $t1, 0x1054($t0)
    nop
    andi $t1, $t1, 2
    beq $t1, $zero, -4
    nop
    lbu $t1, 0x1050($t0)
    nop
    sw $t1, 12($t3)
    li $t1, 1
    sw $t1, 8($t3)
    b -1
    nop
]], 0x80000000 + RESULTS)

local frames, deadline, thread = 0, nil, nil
local function finish(code, text)
    SIO1ClockListener:remove()
    print('sio1-clock ' .. text)
    PCSX.quit(code)
end
SIO1ClockListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames < 20 then return end
    if frames == 20 then
        deadline = luv.now() + 60000
        ram[RESULTS / 4 + 2] = 0
        thread = luv.new_thread(peer, port())
        PCSX.Assembler.New():parse(source):compileToMemory(PCSX.getMemPtr(), 0x80100000, 0x80000000)
        PCSX.invalidateCache()
        PCSX.pauseEmulator()
        local timer = luv.new_timer()
        timer:start(1, 0, function()
            timer:close()
            PCSX.getRegisters().pc = 0x80100000
            PCSX.resumeEmulator()
        end)
        return
    end
    luv.update_time()
    if luv.now() > deadline then return finish(2, 'FAIL stuck') end
    if ram[RESULTS / 4 + 2] ~= 1 then return end
    local answer, packets = ram[RESULTS / 4], ram[RESULTS / 4 + 1]
    thread:join()
    if answer ~= 0x62 then return finish(10, string.format('FAIL no answer after %d packets', packets)) end
    if packets > 20 then return finish(11, string.format('FAIL answered after %d packets', packets)) end
    local waited = ram[RESULTS / 4 + 3]
    if waited == 0x68 then return finish(13, 'FAIL the second byte went out before RTS off was known') end
    if waited ~= 0x67 then return finish(12, 'FAIL a byte went out with RTS off') end
    finish(0, string.format('PASS, answered after %d packets', packets))
end)
