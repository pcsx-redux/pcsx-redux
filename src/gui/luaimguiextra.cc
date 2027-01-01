/***************************************************************************
 *   Copyright (C) 2023 PCSX-Redux authors                                 *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.           *
 ***************************************************************************/

#include "gui/luaimguiextra.h"

#include <string_view>

#include "core/psxemulator.h"
#include "gui/gui.h"
#include "gui/widgets/filedialog.h"
#include "imgui/imgui.h"
#include "imgui_stdlib.h"
#include "lua/luawrapper.h"
#include "lua/register-symbol.h"

namespace {

PCSX::GUI* s_gui = nullptr;

unsigned imguiGetCurrentViewportId() { return ImGui::GetWindowViewport()->ID; }
// A script can hold on to the id of a viewport that is gone since: these then read as 0.
unsigned imguiGetViewportFlags(unsigned id) {
    auto viewport = ImGui::FindViewportByID(id);
    return viewport ? viewport->Flags : 0;
}
void imguiSetViewportFlags(unsigned id, unsigned flags) {
    if (auto viewport = ImGui::FindViewportByID(id)) viewport->Flags = flags;
}
void imguiGetViewportPos(unsigned id, ImVec2* ret) {
    auto viewport = ImGui::FindViewportByID(id);
    *ret = viewport ? viewport->Pos : ImVec2();
}
void imguiGetViewportSize(unsigned id, ImVec2* ret) {
    auto viewport = ImGui::FindViewportByID(id);
    *ret = viewport ? viewport->Size : ImVec2();
}
void imguiGetViewportWorkPos(unsigned id, ImVec2* ret) {
    auto viewport = ImGui::FindViewportByID(id);
    *ret = viewport ? viewport->WorkPos : ImVec2();
}
void imguiGetViewportWorkSize(unsigned id, ImVec2* ret) {
    auto viewport = ImGui::FindViewportByID(id);
    *ret = viewport ? viewport->WorkSize : ImVec2();
}
float imguiGetViewportDpiScale(unsigned id) {
    auto viewport = ImGui::FindViewportByID(id);
    return viewport ? viewport->DpiScale : 0.0f;
}
void imguiLogText(const char* text) { ImGui::LogText("%s", text); }
void guiUseMainFont() { s_gui->useMainFont(); }
void guiUseMonoFont() { s_gui->useMonoFont(); }

// A file dialog of a script's own.
struct LuaFileDialog {
    virtual ~LuaFileDialog() = default;
    virtual void open(const char* name) = 0;
    virtual bool draw() = 0;
    virtual const std::vector<PCSX::u8string>& selected() = 0;
};
template <PCSX::Widgets::FileDialogMode mode>
struct LuaFileDialogOf final : public LuaFileDialog {
    LuaFileDialogOf(const char* title)
        : m_title(title),
          m_dialog([this]() { return m_title.c_str(); },
                   PCSX::g_emulator->settings.get<PCSX::Emulator::SettingOpenDialogFavorites>().value) {}
    void open(const char* name) override { m_dialog.openDialog(name); }
    bool draw() override { return m_dialog.draw(); }
    const std::vector<PCSX::u8string>& selected() override { return m_dialog.selected(); }
    const std::string m_title;
    PCSX::Widgets::FileDialog<mode> m_dialog;
};
LuaFileDialog* guiCreateFileDialog(const char* title, const char* mode) {
    using PCSX::Widgets::FileDialogMode;
    std::string_view wanted = mode;
    if (wanted == "open") return new LuaFileDialogOf<FileDialogMode::Open>(title);
    if (wanted == "many") return new LuaFileDialogOf<FileDialogMode::MultiSelect>(title);
    if (wanted == "save") return new LuaFileDialogOf<FileDialogMode::Save>(title);
    return nullptr;
}
void guiDeleteFileDialog(LuaFileDialog* dialog) { delete dialog; }
bool guiFileDialogsDownload() {
#ifdef __EMSCRIPTEN__
    return true;
#else
    return false;
#endif
}
void guiOpenFileDialog(LuaFileDialog* dialog, const char* name) { dialog->open(name); }
bool guiDrawFileDialog(LuaFileDialog* dialog) { return dialog->draw(); }
uint32_t guiFileDialogCount(LuaFileDialog* dialog) { return dialog->selected().size(); }
const char* guiFileDialogPath(LuaFileDialog* dialog, uint32_t index) {
    return reinterpret_cast<const char*>(dialog->selected()[index].c_str());
}

void registerAllSymbols(PCSX::Lua L) {
    L.getfieldtable("_CLIBS", LUA_REGISTRYINDEX);
    L.push("IMGUIEXTRA");
    L.newtable();

    REGISTER(L, imguiGetCurrentViewportId);
    REGISTER(L, imguiGetViewportFlags);
    REGISTER(L, imguiSetViewportFlags);
    REGISTER(L, imguiGetViewportPos);
    REGISTER(L, imguiGetViewportSize);
    REGISTER(L, imguiGetViewportWorkPos);
    REGISTER(L, imguiGetViewportWorkSize);
    REGISTER(L, imguiGetViewportDpiScale);
    REGISTER(L, imguiLogText);
    REGISTER(L, guiUseMainFont);
    REGISTER(L, guiUseMonoFont);
    REGISTER(L, guiCreateFileDialog);
    REGISTER(L, guiDeleteFileDialog);
    REGISTER(L, guiFileDialogsDownload);
    REGISTER(L, guiOpenFileDialog);
    REGISTER(L, guiDrawFileDialog);
    REGISTER(L, guiFileDialogCount);
    REGISTER(L, guiFileDialogPath);

    L.settable();
    L.pop();
}

bool validateColorArgs(PCSX::Lua L, std::string_view funcName) {
    int n = L.gettop();
    if (n < 2) return L.error("%s: not enough arguments", funcName);
    if (n > 4) return L.error("%s: too many arguments", funcName);
    if (!L.isstring(1)) return L.error("%s: argument 1 must be a string", funcName);
    if (!L.istable(2)) return L.error("%s: argument 2 must be a table", funcName);
    if (n == 3 && !L.isnumber(3)) return L.error("%s: argument 3 must be a number", funcName);
    return true;
}

void extractColorComponents(PCSX::Lua L, float* col, int components) {
    static const char* const fields[] = {"r", "g", "b", "a"};
    for (int i = 0; i < components; i++) {
        L.getfield(fields[i], 2);
        col[i] = L.tonumber(-1);
        L.pop();
    }
}

void createColorTable(PCSX::Lua L, const float* col, int components) {
    static const char* const fields[] = {"r", "g", "b", "a"};
    L.newtable();
    for (int i = 0; i < components; i++) {
        L.push(fields[i]);
        L.push(col[i]);
        L.settable();
    }
}

}  // namespace

void PCSX::LuaFFI::open_imguiextra(GUI* gui, Lua L) {
    s_gui = gui;
    registerAllSymbols(L);
    static int lualoader = 2;
    static const char* imguiextra = (
#include "gui/imguiextraffi.lua"
    );
    L.load(imguiextra, "src:gui/imguiextraffi.lua");
    static const char* imguisafe = (
#include "gui/imguisafe.lua"
    );
    L.load(imguisafe, "src:gui/imguisafe.lua");

    L.getfieldtable("imgui", LUA_GLOBALSINDEX);
    L.getfieldtable("extra");
    L.declareFunc(
        "InputText",
        [](lua_State* L_) -> int {
            Lua L(L_);
            int n = L.gettop();
            if (n < 2) {
                return L.error("InputText: not enough arguments");
            }
            if (n > 3) {
                return L.error("InputText: too many arguments");
            }
            if (!L.isstring(1)) {
                return L.error("InputText: argument 1 must be a string");
            }
            if (!L.isstring(2)) {
                return L.error("InputText: argument 2 must be a string");
            }
            std::string label = L.tostring(1);
            std::string str = L.tostring(2);
            ImGuiInputTextFlags flags = 0;
            if (n == 3) {
                if (!L.isnumber(3)) {
                    return L.error("InputText: argument 3 must be a number");
                }
                flags = L.tonumber(3);
            }
            bool ret = ImGui::InputText(label.c_str(), &str, flags);
            L.push(ret);
            L.push(str);
            return 2;
        },
        -1);
    L.declareFunc(
        "InputTextWithHint",
        [](lua_State* L_) -> int {
            Lua L(L_);
            int n = L.gettop();
            if (n < 3) {
                return L.error("InputTextWithHint: not enough arguments");
            }
            if (n > 4) {
                return L.error("InputTextWithHint: too many arguments");
            }
            if (!L.isstring(1)) {
                return L.error("InputTextWithHint: argument 1 must be a string");
            }
            if (!L.isstring(2)) {
                return L.error("InputTextWithHint: argument 2 must be a string");
            }
            if (!L.isstring(3)) {
                return L.error("InputTextWithHint: argument 3 must be a string");
            }
            std::string label = L.tostring(1);
            std::string hint = L.tostring(2);
            std::string str = L.tostring(3);
            ImGuiInputTextFlags flags = 0;
            if (n == 4) {
                if (!L.isnumber(4)) {
                    return L.error("InputTextWithHint: argument 4 must be a number");
                }
                flags = L.tonumber(4);
            }
            bool ret = ImGui::InputTextWithHint(label.c_str(), hint.c_str(), &str, flags);
            L.push(ret);
            L.push(str);
            return 2;
        },
        -1);
    L.declareFunc(
        "InputTextMultiline",
        [](lua_State* L_) -> int {
            Lua L(L_);
            int n = L.gettop();
            if (n < 2) {
                return L.error("InputTextMultiline: not enough arguments");
            }
            if (n > 5) {
                return L.error("InputTextMultiline: too many arguments");
            }
            if (!L.isstring(1)) {
                return L.error("InputTextMultiline: argument 1 must be a string");
            }
            if (!L.isstring(2)) {
                return L.error("InputTextMultiline: argument 2 must be a string");
            }
            for (int i = 3; i <= n; i++) {
                if (!L.isnumber(i)) {
                    return L.error("InputTextMultiline: arguments 3 to 5 must be numbers");
                }
            }
            std::string label = L.tostring(1);
            std::string str = L.tostring(2);
            ImVec2 size(n >= 3 ? L.tonumber(3) : 0.0f, n >= 4 ? L.tonumber(4) : 0.0f);
            ImGuiInputTextFlags flags = n == 5 ? L.tonumber(5) : 0;
            bool ret = ImGui::InputTextMultiline(label.c_str(), &str, size, flags);
            L.push(ret);
            L.push(str);
            return 2;
        },
        -1);
    L.declareFunc(
        "ColorEdit3",
        [](lua_State* L_) -> int {
            Lua L(L_);
            if (!validateColorArgs(L, "ColorEdit3")) return 0;
            std::string label = L.tostring(1);
            float col[3];
            extractColorComponents(L, col, 3);
            ImGuiColorEditFlags flags = L.gettop() == 3 ? L.tonumber(3) : 0;
            L.push(ImGui::ColorEdit3(label.c_str(), col, flags));
            createColorTable(L, col, 3);
            return 2;
        },
        -1);
    L.declareFunc(
        "ColorEdit4",
        [](lua_State* L_) -> int {
            Lua L(L_);
            if (!validateColorArgs(L, "ColorEdit4")) return 0;
            std::string label = L.tostring(1);
            float col[4];
            extractColorComponents(L, col, 4);
            ImGuiColorEditFlags flags = L.gettop() == 3 ? L.tonumber(3) : 0;
            L.push(ImGui::ColorEdit4(label.c_str(), col, flags));
            createColorTable(L, col, 4);
            return 2;
        },
        -1);
    L.declareFunc(
        "ColorPicker3",
        [](lua_State* L_) -> int {
            Lua L(L_);
            if (!validateColorArgs(L, "ColorPicker3")) return 0;
            std::string label = L.tostring(1);
            float col[3];
            extractColorComponents(L, col, 3);
            ImGuiColorEditFlags flags = L.gettop() == 3 ? L.tonumber(3) : 0;
            L.push(ImGui::ColorPicker3(label.c_str(), col, flags));
            createColorTable(L, col, 3);
            return 2;
        },
        -1);
    L.declareFunc(
        "ColorPicker4",
        [](lua_State* L_) -> int {
            Lua L(L_);
            if (!validateColorArgs(L, "ColorPicker4")) return 0;
            std::string label = L.tostring(1);
            float col[4];
            extractColorComponents(L, col, 4);
            ImGuiColorEditFlags flags = L.gettop() == 3 ? L.tonumber(3) : 0;
            L.push(ImGui::ColorPicker4(label.c_str(), col, flags));
            createColorTable(L, col, 4);
            return 2;
        },
        -1);
    L.pop(2);
    assert(L.gettop() == 0);
}
