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
-- A state taken between the write of a byte to SIO0 and the read of its answer keeps the answer, and
-- one taken before the transmitter is enabled keeps the byte to send. In the middle of a memory card
-- transfer, it keeps the byte the card answers with next.
local lu = require 'luaunit'
local ffi = require 'ffi'
local pb = require 'pb'
local protoc = require 'protoc'

local schema = protoc.new()
assert(schema:load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

TestSStateSIOFifo = {}

local CODE = 0x80100000
local DATA, STAT, MODE, CTRL, BAUD = 0x1f801040, 0x1f801044, 0x1f801048, 0x1f80104a, 0x1f80104e
local SELECT, TX_ENABLE, RESET = 2, 1, 0x40

local PARK = CODE + 0x100

local function assemble(address, code)
    PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), address, 0x80000000)
end

local function resumeFromMainLoop(co)
    local timer = luv.new_timer()
    local ticks = 0
    timer:start(0, 1, function()
        ticks = ticks + 1
        if ticks < 2 then return end
        timer:stop()
        timer:close()
        coroutine.resume(co)
    end)
end

-- Runs the code with interrupts off, for as long as it takes. PCSX.callGuest doesn't let time pass for the
-- hardware, and a byte needs some to go out.
local function run(code, a0, a1)
    assemble(CODE, code .. '\n jr $ra\n nop\n')
    assemble(PARK, 'b -1\n nop\n')
    PCSX.invalidateCache()
    local co = coroutine.running()
    local hit = false
    local bp = PCSX.addBreakpoint(PARK, 'Exec', 4, 'sio fifo park', function()
        if hit then return false end
        hit = true
        PCSX.pauseEmulator()
        resumeFromMainLoop(co)
        return false
    end)
    local regs = PCSX.getRegisters()
    regs.GPR.n.a0 = a0
    regs.GPR.n.a1 = a1 or 0
    regs.GPR.n.ra = PARK
    regs.CP0.r[12] = bit.band(regs.CP0.r[12], bit.bnot(1))
    regs.pc = CODE
    PCSX.resumeEmulator()
    coroutine.yield()
    bp:remove()
    lu.assertTrue(hit)
    return PCSX.getRegisters().GPR.n.v0
end

local function control(value) run('sh $a1, 0($a0)', CTRL, value) end
local function write(value) run('sb $a1, 0($a0)', DATA, value) end
local function status() return run('lhu $v0, 0($a0)', STAT) end
-- Until no byte waits and none is on the line, STAT bits 0 and 2.
local function waitSent()
    run([[
        lhu $v0, 0($a0)
        nop
        andi $v0, $v0, 5
        xori $v0, $v0, 5
        bne $v0, $zero, -5
        nop
    ]], STAT)
end
local function send(value)
    write(value)
    waitSent()
end
local function receive() return run('lbu $v0, 0($a0)', DATA) end
local function ready() return bit.band(status(), 2) ~= 0 end

local function exchange(value)
    send(value)
    return receive()
end

-- Bytes of 8 bits: a reset leaves them at 5.
local function reset()
    control(RESET)
    run('sh $a1, 0($a0)', MODE, 0x000d)
end

-- A digital pad with nothing pressed answers 41h 5Ah FFh FFh. Stops with 41h received and not read.
local function startPoll()
    reset()
    control(SELECT + TX_ENABLE)
    exchange(0x01)
    send(0x42)
end

local function assertRestOfPoll()
    lu.assertEquals(receive(), 0x41)
    lu.assertEquals(exchange(0), 0x5a)
    lu.assertEquals(exchange(0), 0xff)
    lu.assertEquals(exchange(0), 0xff)
end

local function decode(slice) return pb.decode('SaveState', tostring(slice)) end

local function load(state)
    local s = pb.encode('SaveState', state)
    local slice = Support.File.createEmptySlice()
    slice:resize(#s)
    ffi.copy(slice.mutable, s, #s)
    lu.assertTrue(PCSX.loadSaveState(slice))
end

local saved

function TestSStateSIOFifo:setUp()
    if PCSX.settings.emulator.Dynarec then lu.skip('breakpoints need the interpreter') end
    local pad = PCSX.settings.pads[1]
    saved = {
        type = pad.DeviceType,
        connected = pad.Connected,
        debug = PCSX.settings.emulator.Debug.Debug,
        sr = PCSX.getRegisters().CP0.r[12],
    }
    PCSX.settings.emulator.Debug.Debug = true
    pad.DeviceType = 'Digital'
    pad.Connected = true
    PCSX.SIO0.slots[1].pads[1].map()
end

function TestSStateSIOFifo:tearDown()
    if not saved then return end
    control(RESET)
    PCSX.getRegisters().CP0.r[12] = saved.sr
    PCSX.settings.emulator.Debug.Debug = saved.debug
    PCSX.settings.pads[1].DeviceType = saved.type
    PCSX.settings.pads[1].Connected = saved.connected
    PCSX.SIO0.slots[1].pads[1].map()
    saved = nil
end

function TestSStateSIOFifo:test_save_state()
    startPoll()
    local state = PCSX.createSaveState()
    assertRestOfPoll()
    lu.assertTrue(PCSX.loadSaveState(state))
    assertRestOfPoll()
end

-- A load from an empty FIFO shows the last byte again, and after seven more zeros.
function TestSStateSIOFifo:test_bytes_already_read()
    startPoll()
    lu.assertEquals(receive(), 0x41)
    local state = PCSX.createSaveState()
    lu.assertEquals(exchange(0), 0x5a)
    lu.assertTrue(PCSX.loadSaveState(state))
    lu.assertFalse(ready())
    for i = 1, 7 do lu.assertEquals(receive(), 0x41) end
    lu.assertEquals(receive(), 0)
end

-- What is in the FIFO when the snapshot comes back has to go.
function TestSStateSIOFifo:test_rewind()
    while PCSX.getRewindStateCount() > 0 do PCSX.rewindState() end
    startPoll()
    PCSX.createRewindState()
    assertRestOfPoll()
    send(0)
    send(0)
    lu.assertTrue(PCSX.rewindState())
    assertRestOfPoll()
end

function TestSStateSIOFifo:test_order()
    reset()
    control(SELECT + TX_ENABLE)
    exchange(0x01)
    send(0x42)
    send(0)
    send(0)
    local state = PCSX.createSaveState()
    control(RESET)
    lu.assertTrue(PCSX.loadSaveState(state))
    lu.assertEquals({ receive(), receive(), receive() }, { 0x41, 0x5a, 0xff })
    lu.assertEquals(exchange(0), 0xff)
end

function TestSStateSIOFifo:test_state_without_the_fields()
    startPoll()
    local state = decode(PCSX.createSaveState())
    state.sio.rx_fifo = nil
    state.sio.rx_fifo_count = nil
    state.sio.data_reg = nil
    lu.assertTrue(ready())
    load(state)
    lu.assertFalse(ready())
    lu.assertEquals(receive(), 0)
    lu.assertEquals(exchange(0), 0x5a)
end

function TestSStateSIOFifo:test_count_out_of_range()
    startPoll()
    local state = decode(PCSX.createSaveState())
    state.sio.rx_fifo = '\1\2\3\4\5\6\7\8'
    state.sio.rx_fifo_count = 200
    load(state)
    for i = 1, 8 do lu.assertEquals(receive(), i) end
    lu.assertEquals(receive(), 0)
end

function TestSStateSIOFifo:test_byte_waiting_to_be_sent()
    reset()
    control(SELECT + TX_ENABLE)
    exchange(0x01)
    control(SELECT)
    write(0x42)
    local state = PCSX.createSaveState()
    write(0x99)
    lu.assertTrue(PCSX.loadSaveState(state))
    control(SELECT + TX_ENABLE)
    waitSent()
    assertRestOfPoll()
end

-- A byte which goes out without /SEL is nobody's address byte.
function TestSStateSIOFifo:test_deselect_before_the_byte()
    reset()
    run('sh $a1, 0($a0)', BAUD, 0xffff)
    control(SELECT + TX_ENABLE)
    write(0x01)
    control(0)
    run('sh $a1, 0($a0)', BAUD, 0x0088)
    waitSent()
    control(SELECT + TX_ENABLE)
    lu.assertFalse(ready())
    exchange(0x01)
    send(0x42)
    assertRestOfPoll()
end

-- The byte on the line goes on after a load, and so does the one that waits behind it.
function TestSStateSIOFifo:test_byte_on_the_line()
    reset()
    run('sh $a1, 0($a0)', BAUD, 0x0088)
    control(SELECT + TX_ENABLE)
    exchange(0x01)
    write(0x42)
    while bit.band(status(), 1) == 0 do end
    write(0)
    lu.assertEquals(bit.band(status(), 7), 0)
    local state = PCSX.createSaveState()
    for i = 1, 2 do
        waitSent()
        lu.assertEquals({ receive(), receive() }, { 0x41, 0x5a })
        lu.assertEquals(exchange(0), 0xff)
        lu.assertEquals(exchange(0), 0xff)
        if i == 1 then lu.assertTrue(PCSX.loadSaveState(state)) end
    end
end

local PORT2 = 0x2000

-- Stops a read of sector 0 after its command byte. The card answers the next exchange with 5Ah.
local function startCardRead(port)
    reset()
    control(SELECT + TX_ENABLE + port)
    exchange(0x81)
    exchange(0x52)
end

local function assertRestOfCardRead()
    local bytes = {}
    for i = 1, 10 do bytes[i] = exchange(0) end
    lu.assertEquals(bytes, { 0x5a, 0x5d, 0, 0, 0x5c, 0x5d, 0, 0, 0x4d, 0x43 })
end

function TestSStateSIOFifo:test_memory_card()
    for _, port in ipairs { 0, PORT2 } do
        startCardRead(port)
        local state = PCSX.createSaveState()
        assertRestOfCardRead()
        lu.assertTrue(PCSX.loadSaveState(state))
        assertRestOfCardRead()
    end
end

-- A card nobody has selected yet answers FFh, and an older state doesn't say so.
function TestSStateSIOFifo:test_memory_card_without_the_field()
    reset()
    local state = decode(PCSX.createSaveState())
    lu.assertEquals(#state.sio.mcd_replies, 8)
    state.sio.mcd_replies = nil
    startCardRead(0)
    load(state)
    control(SELECT + TX_ENABLE)
    lu.assertEquals(exchange(0x81), 0xff)
end
