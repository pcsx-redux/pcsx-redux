-- Runs inside the browser build, from size.mjs: keeps writing down where ImGui thinks the pointer is.
function DrawImguiFrame()
    local x, y = imgui.GetMousePos()
    local f = io.open('/pointer.txt', 'w')
    f:write(string.format('%f %f', x, y))
    f:close()
end
