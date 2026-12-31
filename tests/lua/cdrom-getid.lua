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
-- GetID (1Ah), straight at the registers: what the drive says about no disc, about a disc with
-- nothing but music on it, and about one with a game. The program is poked into RAM once the BIOS has
-- set the machine up, and before it uses the drive.
local CODE = 0x80100000
local ram = ffi.cast('uint8_t*', PCSX.getMemPtr())
local OUT = 0x110000

-- Sends the command, then stores the cause, the length and the bytes of each answer, 16 bytes apart,
-- until one that is not an acknowledge.
local program = [[
    mtc0  $zero, $sr
    lui   $t0, 0xbf80
    lui   $t4, 0x8011
    lui   $t3, 0x8011
    li    $t1, 1
    sb    $t1, 0x1800($t0)
    li    $t1, 0x1f
    sb    $t1, 0x1802($t0)
    sb    $t1, 0x1803($t0)
    sb    $zero, 0x1800($t0)
    li    $t1, 0x1a
    sb    $t1, 0x1801($t0)
    li    $t1, 1
    sb    $t1, 0x1800($t0)
wait:
    lbu   $t2, 0x1803($t0)
    nop
    andi  $t2, $t2, 7
    beq   $t2, $zero, wait
    nop
    sb    $t2, 0($t3)
    li    $t5, 0
bytes:
    lbu   $t6, 0x1800($t0)
    nop
    andi  $t6, $t6, 0x20
    beq   $t6, $zero, done
    nop
    lbu   $t7, 0x1801($t0)
    addu  $t8, $t3, $t5
    sb    $t7, 2($t8)
    addiu $t5, $t5, 1
    sltiu $t9, $t5, 14
    bne   $t9, $zero, bytes
    nop
done:
    sb    $t5, 1($t3)
    li    $t1, 0x1f
    sb    $t1, 0x1803($t0)
    addiu $t3, $t3, 16
    li    $t1, 3
    beq   $t2, $t1, wait
    nop
    sb    $t1, 0x0fff($t4)
halt:
    b     halt
    nop
]]

-- The assembler takes no local labels: every line is one word here, so resolve them up front.
local function resolveLabels(src, base)
    local labels, lines, pc = {}, {}, base
    for line in src:gmatch('[^\n]+') do
        local label = line:match('^(%w+):$')
        if label then
            labels[label] = pc
        else
            lines[#lines + 1] = line
            pc = pc + 4
        end
    end
    for i, line in ipairs(lines) do
        lines[i] = line:gsub('(%w+)$', function(w)
            if labels[w] then return string.format('@0x%08x', labels[w]) end
        end)
    end
    return table.concat(lines, '\n')
end

local failures = 0

local function check(name, cause, pattern)
    for i = 0, 0xfff do ram[OUT + i] = 0 end
    PCSX.Assembler.New():parse(resolveLabels(program, CODE)):compileToMemory(PCSX.getMemPtr(), CODE, 0x80000000)
    PCSX.invalidateCache()
    PCSX.getRegisters().pc = CODE
    local frames = 0
    while ram[OUT + 0xfff] == 0 and frames < 60 do
        frames = frames + 1
        coroutine.yield()
    end
    local bytes = {}
    for i = 1, ram[OUT + 17] do bytes[i] = string.format('%02x', ram[OUT + 17 + i]) end
    local answer = table.concat(bytes, ' ')
    local ok = ram[OUT] == 3 and ram[OUT + 16] == cause and answer:match('^' .. pattern .. '$')
    print(string.format('GetID, %s: causes %d and %d, %s, %s', name, ram[OUT], ram[OUT + 16], answer,
                        ok and 'ok' or 'WRONG'))
    if not ok then failures = failures + 1 end
end

local function insert(kind)
    local base = os.tmpname()
    local bin = assert(io.open(base .. '.bin', 'wb'))
    bin:write(string.rep('\0', 2352 * 300))
    bin:close()
    local cue = assert(io.open(base .. '.cue', 'wb'))
    cue:write('FILE "' .. (base .. '.bin'):match('[^/\\]+$') .. '" BINARY\n', '  TRACK 01 ' .. kind .. '\n',
              '    INDEX 01 00:00:00\n', '  TRACK 02 AUDIO\n', '    INDEX 01 00:02:00\n')
    cue:close()
    PCSX.CDRom.setIso(PCSX.openIso(base .. '.cue'))
    return function()
        os.remove(base)
        os.remove(base .. '.bin')
        os.remove(base .. '.cue')
    end
end

-- Nothing has turned the motor on yet, so the status is 00, or 08 with an error.
local script = coroutine.create(function()
    for _ = 1, 5 do coroutine.yield() end
    check('no disc', 5, '08 40 00 00 00 00 00 00')
    local cleanup = insert('AUDIO')
    check('music', 5, '08 90 00 00 00 00 00 00')
    cleanup()
    cleanup = insert('MODE2/2352')
    check('game, with music', 2, '00 00 20 00 50 43 53 58')
    cleanup()
    PCSX.quit(failures)
end)

GetIDListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    local ok, err = coroutine.resume(script)
    if not ok then
        print('GetID: ' .. tostring(err))
        PCSX.quit(100)
    end
end)
