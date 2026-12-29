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

-- Switches the CPU core under a running guest, 16 times, through PCSX.applyBackendSettings(). The
-- guest is a loop that
--  - keeps a xorshift32 in $t0, published at 0x80100200 before a count at 0x80100204, which the
--    script replays;
--  - loads $t6 in the delay slot of a jump. The instruction at the target must still see the old
--    value and the next ones the new one, anything else ends up in 0x80100208. Execute() often
--    unwinds right there, with the load in flight;
--  - reads 4 more bytes of a PCdrv args:// buffer into 0x80100220 when 0x8010020c is set. Save
--    states do not carry that file, so it has to outlive the switch some other way.

local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local value, count, bad, mailbox, bytes = 0x100200 / 4, 0x100204 / 4, 0x100208 / 4, 0x10020c / 4, 0x100220
local code = [[
    lui   $s0, 0x8010
    sw    $zero, 0x204($s0)
    sw    $zero, 0x208($s0)
    sw    $zero, 0x20c($s0)
    addiu $t1, $zero, 2
    sw    $t1, 0x210($s0)
    lui   $t0, 0x1234
    ori   $t0, $t0, 0x5678
    addiu $a0, $s0, 0x240
    break 0x103
    addu  $s1, $v1, $zero

    # loop, at 0x8010002c
    sll   $t1, $t0, 13
    xor   $t0, $t0, $t1
    srl   $t1, $t0, 17
    xor   $t0, $t0, $t1
    sll   $t1, $t0, 5
    xor   $t0, $t0, $t1
    sw    $t0, 0x200($s0)
    lw    $t2, 0x204($s0)
    nop
    addiu $t2, $t2, 1
    sw    $t2, 0x204($s0)

    addiu $t6, $zero, 1
    j     0x100064
    lw    $t6, 0x210($s0)
    # target, at 0x80100064
    addu  $t7, $t6, $zero
    nop
    sll   $t7, $t7, 4
    or    $t7, $t7, $t6
    xori  $t7, $t7, 0x12
    lw    $t3, 0x208($s0)
    nop
    or    $t3, $t3, $t7
    sw    $t3, 0x208($s0)

    lw    $t3, 0x20c($s0)
    nop
    beq   $t3, $zero, -26    # loop
    nop
    addu  $a1, $s1, $zero
    addiu $a2, $zero, 4
    addiu $a3, $s0, 0x220
    break 0x105
    sw    $zero, 0x20c($s0)
    j     0x10002c
    nop
]]

local function step(x)
    x = bit.bxor(x, bit.lshift(x, 13))
    x = bit.bxor(x, bit.rshift(x, 17))
    return bit.bxor(x, bit.lshift(x, 5))
end

local function fail(exitCode, msg)
    print(msg)
    PCSX.quit(exitCode)
end

local function later(f)
    PCSX.pauseEmulator()
    local t = luv.new_timer()
    t:start(1, 0, function()
        t:close()
        f()
    end)
end

-- A timer can fire from the update() that vsync runs inside Execute(), where the switch is only
-- queued. The emulator is paused, so nothing runs before the main loop applies it.
local function whenSwitched(want, k, tries)
    tries = tries or 0
    if PCSX.CPU.isDynarec() == want then return k() end
    if tries == 100 then return fail(5, 'the core did not change') end
    local t = luv.new_timer()
    t:start(1, 0, function()
        t:close()
        whenSwitched(want, k, tries + 1)
    end)
end

local regs = PCSX.getRegisters()
local n, x, last, swaps, frames = 0, bit.tobit(0x12345678), -1, 0, 0
local expectedBytes = { [4] = 'PSX.', [12] = 'EXE\0' }

local pb = require 'pb'
local protoc = require 'protoc'
local schema = protoc.new()
assert(schema:load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

-- A load in flight lives in different places in the two cores, and what is left in these fields
-- otherwise is stale. The $t6 check covers it. Only the interpreter records call stacks, and they
-- start over when it takes the guest back.
local ignored = {
    ['.registers.delay_slot_info_1'] = true,
    ['.registers.delay_slot_info_2'] = true,
    ['.registers.current_delayed_load'] = true,
    ['.registers.next_slot_branch_pc'] = true,
    ['.callstacks'] = true,
}

-- Lists the fields that differ between two decoded save states.
local function differences(a, b, path, out)
    if ignored[path] then return out end
    if type(a) ~= 'table' or type(b) ~= 'table' then
        if a ~= b then
            local function show(v) return type(v) == 'string' and #v > 32 and #v .. ' bytes' or tostring(v) end
            out[#out + 1] = string.format('%s: %s -> %s', path, show(a), show(b))
        end
        return out
    end
    for k, v in pairs(a) do differences(v, b[k], path .. '.' .. k, out) end
    for k, v in pairs(b) do if a[k] == nil then differences(nil, v, path .. '.' .. k, out) end end
    return out
end

local function swap()
    local c, v = tonumber(ram[count]), bit.tobit(ram[value])
    if c <= last then return fail(2, 'the guest stopped at ' .. c) end
    last = c
    while n < c do
        x = step(x)
        n = n + 1
    end
    -- The value is stored before the count, so either step matches.
    if v ~= x and v ~= step(x) then return fail(3, string.format('wrong guest value %08x at %d', v, c)) end
    if ram[bad] ~= 0 then return fail(4, string.format('load delay lost, %02x', tonumber(ram[bad]))) end
    if expectedBytes[swaps] then
        local got = ffi.string(PCSX.getMemPtr() + bytes, 4)
        if got ~= expectedBytes[swaps] then return fail(7, 'PCdrv read ' .. string.format('%q', got)) end
    end
    if swaps == 2 or swaps == 10 then ram[mailbox] = 1 end

    local want = not PCSX.CPU.isDynarec()
    -- The switch drops the i-cache, so drop it in the state to compare against too.
    PCSX.invalidateCache()
    local before, again = tostring(PCSX.createSaveState()), tostring(PCSX.createSaveState())
    if before ~= again then return fail(8, 'two saves in a row differ') end
    PCSX.settings.emulator.Dynarec = want
    if not PCSX.applyBackendSettings() then return fail(5, 'switch refused') end
    whenSwitched(want, function()
        local diff = differences(pb.decode('SaveState', before),
                                 pb.decode('SaveState', tostring(PCSX.createSaveState())), '', {})
        if #diff ~= 0 then
            return fail(6, 'the state changed across switch ' .. swaps .. ':\n' .. table.concat(diff, '\n'))
        end
        if regs ~= PCSX.getRegisters() then return fail(9, 'the registers moved') end
        local symbol
        for address, name in PCSX.iterateSymbols() do
            if address == 0x8010002c then symbol = name end
        end
        if symbol ~= 'live_swap_loop' then return fail(10, 'the symbol was lost') end
        swaps = swaps + 1
        if swaps == 16 then return PCSX.quit(0) end
        PCSX.resumeEmulator()
    end)
end

LiveCPUSwapListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 30 then
        later(function()
            PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), 0x80100000, 0x80000000)
            ffi.copy(PCSX.getMemPtr() + 0x100240, 'args://')
            PCSX.invalidateCache()
            regs.pc = 0x80100000
            PCSX.insertSymbol(0x8010002c, 'live_swap_loop')
            PCSX.resumeEmulator()
        end)
    elseif frames > 30 and frames % 4 == 0 then
        later(swap)
    end
end)
