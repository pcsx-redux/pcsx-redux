-- lualoader, R"EOF(--
--   Copyright (C) 2023 PCSX-Redux authors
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
ffi.cdef [[
typedef struct { float x, y; } ImVec2;

unsigned imguiGetCurrentViewportId();
unsigned imguiGetViewportFlags(unsigned id);
void imguiSetViewportFlags(unsigned id, unsigned flags);
void imguiGetViewportPos(unsigned id, ImVec2*);
void imguiGetViewportSize(unsigned id, ImVec2*);
void imguiGetViewportWorkPos(unsigned id, ImVec2*);
void imguiGetViewportWorkSize(unsigned id, ImVec2*);
float imguiGetViewportDpiScale(unsigned id);
void imguiLogText(const char* text);
void guiUseMainFont();
void guiUseMonoFont();

typedef struct { char opaque[?]; } LuaFileDialog;
LuaFileDialog* guiCreateFileDialog(const char* title, const char* mode);
void guiDeleteFileDialog(LuaFileDialog*);
bool guiFileDialogsDownload();
void guiOpenFileDialog(LuaFileDialog*, const char* name);
bool guiDrawFileDialog(LuaFileDialog*);
uint32_t guiFileDialogCount(LuaFileDialog*);
const char* guiFileDialogPath(LuaFileDialog*, uint32_t index);
]]

local C = ffi.load 'IMGUIEXTRA'

imgui.extra = {
    ImVec2 = {
        New = function(x, y)
            local ret = ffi.new('ImVec2')
            ret.x = x or 0
            ret.y = y or 0
            return ret
        end,
    },
    getCurrentViewportId = C.imguiGetCurrentViewportId,
    getViewportFlags = C.imguiGetViewportFlags,
    setViewportFlags = C.imguiSetViewportFlags,
    getViewportPos = function(id)
        local ret = ffi.new('ImVec2[1]')
        C.imguiGetViewportPos(id, ret)
        return ret[0]
    end,
    getViewportSize = function(id)
        local ret = ffi.new('ImVec2[1]')
        C.imguiGetViewportSize(id, ret)
        return ret[0]
    end,
    getViewportWorkPos = function(id)
        local ret = ffi.new('ImVec2[1]')
        C.imguiGetViewportWorkPos(id, ret)
        return ret[0]
    end,
    getViewportWorkSize = function(id)
        local ret = ffi.new('ImVec2[1]')
        C.imguiGetViewportWorkSize(id, ret)
        return ret[0]
    end,
    getViewportDpiScale = C.imguiGetViewportDpiScale,
    logText = C.imguiLogText,
}

PCSX.GUI.useMainFont = C.guiUseMainFont
PCSX.GUI.useMonoFont = C.guiUseMonoFont

-- A file dialog. The mode is 'open', which is the default, 'many' for several files, or 'save'. Once open() was
-- called, draw() belongs in each frame, inside of the script's window. It returns nothing until the user is done, and
-- then the paths, none if nothing was picked. In a browser, that shows its own dialogs, and files are downloaded when
-- they are closed. There, open() takes the name to save as, and asks for one without it, and each file needs a dialog:
-- another one written next to it isn't downloaded. PCSX.GUI.fileDialogsDownload says whether it is like that.
PCSX.GUI.fileDialogsDownload = C.guiFileDialogsDownload()
PCSX.GUI.createFileDialog = function(title, mode)
    if type(title) ~= 'string' then error 'PCSX.GUI.createFileDialog requires a title' end
    local dialog = C.guiCreateFileDialog(title, mode or 'open')
    if dialog == nil then error('PCSX.GUI.createFileDialog: the mode is \'open\', \'many\' or \'save\'') end
    return {
        _wrapper = ffi.gc(dialog, C.guiDeleteFileDialog),
        open = function(self, name) C.guiOpenFileDialog(self._wrapper, name or '') end,
        draw = function(self)
            if not C.guiDrawFileDialog(self._wrapper) then return end
            local paths = {}
            for i = 1, C.guiFileDialogCount(self._wrapper) do
                paths[i] = ffi.string(C.guiFileDialogPath(self._wrapper, i - 1))
            end
            return paths
        end,
    }
end

-- )EOF"
