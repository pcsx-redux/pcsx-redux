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
-- The guest's COP0 breakpoints on either CPU core. The recompilers leave them to the interpreter: a
-- write to DCIC that turns them on switches to it, until they have been off for a while. With the dynarec the
-- script also looks at which core runs, at the setting, which has to stay as it was, and at a save
-- state and a reset from while they were on. At the end the user changes the setting, with the guest
-- running the whole time.
local ram = ffi.cast('uint32_t*', PCSX.getMemPtr())
local regs = PCSX.getRegisters()
local wasDynarec = PCSX.settings.emulator.Dynarec
local hits, go, done, dcic, epc = 0x100200 / 4, 0x100204 / 4, 0x100208 / 4, 0x10020c / 4, 0x100210 / 4

local function fail(exitCode, msg)
    print(msg)
    PCSX.quit(exitCode)
    coroutine.yield()
end

local function assemble(code, address)
    PCSX.Assembler.New():parse(code):compileToMemory(PCSX.getMemPtr(), address, 0x80000000)
end

-- Counts the breaks, keeps the address of the last one, and goes on after that instruction.
local function installHandler()
    assemble([[
        j     0x100300
        nop
    ]], 0x80000040)
    assemble([[
        lui   $k1, 0x8010
        lw    $t8, 0x200($k1)
        mfc0  $k0, $epc
        addiu $t8, $t8, 1
        sw    $t8, 0x200($k1)
        sw    $k0, 0x210($k1)
        addiu $k0, $k0, 4
        jr    $k0
        rfe
    ]], 0x80100300)
end

-- Both are three instructions, which leave the value for DCIC in $t0. The recompilers know the first one
-- when they compile the move.
local function constant(value) return string.format('lui $t0, 0x%x\nnop\nnop\n', value) end
local function variable() return 'lw $t0, 0x20c($s0)\nnop\nnop\n' end

local function start(load, value, body)
    ram[hits], ram[go], ram[done], ram[epc] = 0, 0, 0, 0
    ram[dcic] = bit.lshift(value, 16)
    assemble('mtc0 $zero, $sr\nlui $s0, 0x8010\n' .. load(value) .. body .. [[
        mtc0  $zero, $dcic
        addiu $t0, $zero, 1
        sw    $t0, 0x208($s0)
        beq   $zero, $zero, -1
        nop
    ]], 0x80100000)
    PCSX.invalidateCache()
    regs.pc = 0x80100000
end

local function frames(n) for _ = 1, n do coroutine.yield() end end

local function waitFor(condition, exitCode, msg)
    for _ = 1, 40 do
        if condition() then return end
        frames(1)
    end
    fail(exitCode, msg)
end

local function isOn(dynarec) return function() return PCSX.CPU.isDynarec() == dynarec end end

-- The move, and then the access, or the instruction itself, to break on.
local places = {
    { name = 'straight', at = 0x8010001c, code = 'mtc0 $t0, $dcic\nnop\n%s\nnop\n' },
    { name = 'in a delay slot', at = 0x80100024, code = 'j 0x100020\nmtc0 $t0, $dcic\nnop\nnop\n%s\nnop\n' },
}
local kinds = {
    { name = 'write', value = 0xea80, code = 'sw $zero, 0x100($s0)' },
    { name = 'read', value = 0xe680, code = 'lw $t2, 0x100($s0)' },
    { name = 'execution', value = 0xe180, code = 'nop' },
}

local function breaks()
    for _, load in ipairs { constant, variable } do
        for _, place in ipairs(places) do
            for _, kind in ipairs(kinds) do
                local name = string.format('%s, %s, %s', kind.name, place.name, load == constant and 'constant' or 'variable')
                regs.CP0.r[3], regs.CP0.r[11] = place.at, 0xffffffff
                regs.CP0.r[5], regs.CP0.r[9] = 0x80100100, 0xffffffff
                start(load, kind.value, string.format(place.code, kind.code))
                waitFor(function() return ram[done] == 1 end, 2, name .. ': the guest is lost')
                if ram[hits] ~= 1 then fail(3, string.format('%s: %d breaks', name, tonumber(ram[hits]))) end
                if ram[epc] ~= place.at then fail(4, string.format('%s: EPC %08x', name, tonumber(ram[epc]))) end
                waitFor(isOn(wasDynarec), 5, name .. ': the CPU core from before did not come back')
            end
        end
    end
end

local function whileOn(name)
    frames(3)
    if ram[done] ~= 0 then fail(6, name .. ': the guest did not wait') end
    if PCSX.CPU.isDynarec() then fail(7, name .. ': not on the interpreter') end
    if PCSX.settings.emulator.Dynarec ~= wasDynarec then fail(8, name .. ': the setting changed') end
end

local function stays()
    -- The breakpoints are on, with nothing to hit, until the script says so.
    regs.CP0.r[5], regs.CP0.r[9] = 0x80100100, 0xffffffff
    start(constant, 0xea80, 'mtc0 $t0, $dcic\nlw $t3, 0x204($s0)\nnop\nbeq $t3, $zero, -3\nnop\n')
    whileOn('guest')
    local state = PCSX.createSaveState()
    ram[go] = 1
    waitFor(function() return ram[done] == 1 end, 9, 'the guest did not go on')
    frames(3)
    if PCSX.CPU.isDynarec() then fail(14, 'the interpreter was gone too soon') end
    waitFor(isOn(wasDynarec), 10, 'the CPU core from before did not come back')

    PCSX.loadSaveState(state)
    whileOn('save state')
    PCSX.softResetEmulator()
    waitFor(isOn(wasDynarec), 11, 'the CPU core from before did not come back after a reset')
end

local function setting()
    for _, dynarec in ipairs { not wasDynarec, wasDynarec } do
        PCSX.settings.emulator.Dynarec = dynarec
        if not PCSX.applyBackendSettings() then fail(12, 'switch refused') end
        waitFor(isOn(dynarec), 13, 'the setting did not reach the running guest')
    end
end

local script = coroutine.create(function()
    frames(30)
    installHandler()
    breaks()
    stays()
    setting()
    PCSX.quit(0)
end)

Cop0GuestBreakpointsListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    if coroutine.status(script) == 'dead' then return end
    local ok, err = coroutine.resume(script)
    if not ok then
        print(err)
        PCSX.quit(1)
    end
end)
