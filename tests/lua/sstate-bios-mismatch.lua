-- A state saved under OpenBIOS is loaded twice: once over the same ROM, which must stay quiet,
-- and once after the in-memory ROM lost its OpenBIOS signature, which must report both BIOSes
-- and still put the state's ROM back. The mismatch is announced once the load is complete: the
-- state's ROM is already in place and SaveStateLoaded has fired.
local rom = PCSX.getRomPtr()
local frames = 0
local loads = 0
local mismatches = {}
local state
local signature
SaveStateLoadedListener = PCSX.Events.createEventListener('ExecutionFlow::SaveStateLoaded',
                                                          function() loads = loads + 1 end)
BiosMismatchListener = PCSX.Events.createEventListener('ExecutionFlow::SaveStateBiosMismatch', function(event)
    mismatches[#mismatches + 1] = {
        stateBios = event.stateBios,
        currentBios = event.currentBios,
        romAtEvent = rom[0x78],
        loadsAtEvent = loads,
    }
end)
local function fail(code, msg)
    print(msg)
    PCSX.quit(code)
end
BiosMismatchVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 60 then
        state = PCSX.createSaveState()
        PCSX.loadSaveState(state)
    elseif frames == 62 then
        if loads ~= 1 then return fail(2, 'the same-BIOS load did not happen: ' .. loads) end
        if #mismatches ~= 0 then
            return fail(3, 'same BIOS reported as a mismatch: ' .. tostring(mismatches[1].stateBios) .. ' / ' ..
                            tostring(mismatches[1].currentBios))
        end
        signature = rom[0x78]
        rom[0x78] = string.byte('X')
        PCSX.loadSaveState(state)
    elseif frames == 64 then
        if loads ~= 2 then return fail(4, 'the swapped-BIOS load did not happen: ' .. loads) end
        if #mismatches ~= 1 then return fail(5, 'expected one mismatch, got ' .. #mismatches) end
        local m = mismatches[1]
        if type(m.stateBios) ~= 'string' or type(m.currentBios) ~= 'string' then
            return fail(9, 'mismatch event without BIOS names: ' .. type(m.stateBios) .. ' / ' .. type(m.currentBios))
        end
        print('state BIOS: ' .. m.stateBios .. ', current BIOS: ' .. m.currentBios)
        if not m.stateBios:match('^OpenBIOS %(%x%x%x%x%x%x%x%x%)$') then
            return fail(6, 'state BIOS misnamed: ' .. m.stateBios)
        end
        if not m.currentBios:match('^unknown BIOS %(%x%x%x%x%x%x%x%x%)$') then
            return fail(7, 'current BIOS misnamed: ' .. m.currentBios)
        end
        if rom[0x78] ~= signature then return fail(8, 'the state did not restore its own BIOS') end
        if m.romAtEvent ~= signature or m.loadsAtEvent ~= 2 then
            return fail(10,
                        'mismatch announced before the load completed: rom byte ' .. tostring(m.romAtEvent) ..
                            ', loads ' .. tostring(m.loadsAtEvent))
        end
        PCSX.quit(0)
    end
end)
