-- Runs inside the browser build, from links.mjs: a text box, for pasting into. Also says how wide the
-- changeset is and where the Help menu ends when it is open, for finding what to click on.
local text = ''
local changeset = io.open('/version.json', 'r'):read('*a'):match('"changeset": *"([^"]*)"')
local measured, found = false, false
function DrawImguiFrame()
    if not measured then print('WIDTH ' .. imgui.CalcTextSize(changeset)) end
    measured = true
    if not found and imgui.BeginMainMenuBar() then
        if imgui.BeginMenu('Help') then
            print(string.format('MENU %d %d', imgui.GetCursorScreenPos()))
            found = true
            imgui.EndMenu()
        end
        imgui.EndMainMenuBar()
    end
    imgui.SetNextWindowPos(700, 40, imgui.constant.Cond.Always)
    imgui.SetNextWindowSize(500, 50, imgui.constant.Cond.Always)
    if imgui.Begin('Box', true, imgui.constant.WindowFlags.NoDecoration) then
        imgui.SetNextItemWidth(-1)
        local changed, now = imgui.extra.InputText('##text', text)
        if changed then
            text = now
            print('BOX ' .. text)
        end
    end
    imgui.End()
end
