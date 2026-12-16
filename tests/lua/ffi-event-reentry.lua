-- Pausing and resuming from Lua runs the ExecutionFlow listeners from inside the FFI call that
-- signalled them. With the hot thresholds at 1 every path below gets compiled, so if one of those
-- calls ends up inside a trace, the Lua run by the listeners clobbers the VM state the trace
-- relies on and its next exit crashes.
jit.opt.start('hotloop=1', 'hotexit=1')
local frames = 0
local pauses = 0
local runs = 0
FfiReentryPause = PCSX.Events.createEventListener('ExecutionFlow::Pause', function()
    pauses = pauses + 1
    PCSX.resumeEmulator()
end)
FfiReentryRun = PCSX.Events.createEventListener('ExecutionFlow::Run', function() runs = runs + 1 end)
FfiReentryVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames <= 200 then
        PCSX.pauseEmulator()
    elseif frames == 201 then
        print(string.format('pauses %d, runs %d', pauses, runs))
        PCSX.quit((pauses == 200 and runs == 200) and 0 or 1)
    end
end)
