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
--   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
-- A program packed with the shell option reboots the kernel, and runs in place of the shell. Uses guest breakpoints,
-- so it's for the interpreter.
local BASE = 0x80010000

-- Stores 5 at 1f802081, which calls the function below, and stays there.
local program = Support.File.buffer()
for _, word in ipairs({ 0x3c091f80, 0x24080005, 0xa1282081, 0x1000ffff, 0 }) do program:writeU32(word) end
local packed = Support.File.buffer()
PCSX.Binary.pack(program, packed, BASE, BASE, 0, 0, { shell = true })

local loaded, vsyncs = false, 0
PCSX.execSlots[5] = function()
    print('The packed program runs')
    PCSX.quit(loaded and 0 or 1)
end

packedShellReached = PCSX.Events.createEventListener('ExecutionFlow::ShellReached', function()
    if loaded then return end
    loaded = true
    local info = PCSX.Binary.load(packed, PCSX.getMemoryAsFile())
    PCSX.invalidateCache()
    PCSX.getRegisters().pc = info.pc
end)

packedVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    vsyncs = vsyncs + 1
    if vsyncs < 2000 then return end
    print('The packed program never ran')
    PCSX.quit(1)
end)
