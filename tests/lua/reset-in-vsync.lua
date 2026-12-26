-- A reset from a listener writes the recompiler's dispatcher again while the guest's code runs, and then goes back
-- into it. On arm64 this crashed after some resets, when the new dispatcher wasn't the same as the old one.
local frames = 0
local resets = 0
-- The BIOS writes a jump there early in its boot.
local vector = ffi.cast('uint32_t*', PCSX.getMemPtr() + 0xa0)
ResetInVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if resets < 100 then
        if frames % 3 == 0 then
            resets = resets + 1
            -- The RAM keeps what it has.
            vector[0] = 0
            PCSX.softResetEmulator()
        end
        return
    end
    -- The last boot goes on.
    local booted = vector[0] ~= 0
    if booted or frames == 1000 then
        print(string.format('resets %d, booted %s', resets, booted))
        PCSX.quit(booted and 0 or 1)
    end
end)
