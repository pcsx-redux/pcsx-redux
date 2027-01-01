-- Runs inside the browser build, from files.mjs: a button to pick files, which says what is in them, and one to save a
-- file. Each takes half of the emulator's window.
local pick = PCSX.GUI.createFileDialog('Files to read', 'many')
local save = PCSX.GUI.createFileDialog('File to write', 'save')
local size = 20000000
local line = 'What the emulator writes, the browser downloads.\n'
function DrawImguiFrame()
    imgui.SetNextWindowPos(0, 0, imgui.constant.Cond.Always)
    imgui.SetNextWindowSize(1280, 800, imgui.constant.Cond.Always)
    if imgui.Begin('Files', true, imgui.constant.WindowFlags.NoDecoration) then
        if imgui.Button('Pick', 600, 700) then pick:open() end
        imgui.SameLine()
        if imgui.Button('Save', 600, 700) then save:open('written.txt') end
        local picked = pick:draw()
        if picked then
            for _, path in ipairs(picked) do
                print('PICKED ' .. path:match('[^/]*$') .. ' ' .. tostring(Support.File.open(path):read(20)))
            end
            print('PICKED ' .. #picked)
        end
        local saved = save:draw()
        if saved then
            local out = Support.File.open(saved[1], 'TRUNCATE')
            for i = 1, size / #line do out:write(line) end
            out:close()
            print('SAVED')
        end
    end
    imgui.End()
end
print('READY')
