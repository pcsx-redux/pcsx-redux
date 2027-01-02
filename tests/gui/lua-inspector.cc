/***************************************************************************
 *   Copyright (C) 2027 PCSX-Redux authors                                 *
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

#include <string>

#include "gtest/gtest.h"
#include "gui/widgets/luainspector.h"
#include "imgui.h"
#include "lua/luawrapper.h"

namespace {

class LuaInspector : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldContext = ImGui::GetCurrentContext();
        m_context = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_context);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {1000.0f, 1000.0f};
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ImGui::GetPlatformIO().Platform_ClipboardUserData = &m_text;
        ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
            *reinterpret_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) = text;
        };
        L.openlibs();
    }
    void TearDown() override {
        L.close();
        ImGui::DestroyContext(m_context);
        ImGui::SetCurrentContext(m_oldContext);
    }
    // The text of the tree, opened this many levels deep.
    std::string shown(PCSX::Widgets::LuaInspector::Display display, int depth) {
        m_view.get<PCSX::Widgets::LuaInspector::DisplayMode>().value = display;
        PCSX::Widgets::LuaInspector inspector(m_show, m_view);
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowSize({1000.0f, 1000.0f});
        ImGui::Begin("inspector");
        ImGui::LogToClipboard(depth);
        inspector.drawTree(L);
        ImGui::LogFinish();
        ImGui::End();
        ImGui::EndFrame();
        return m_text;
    }

    PCSX::Lua L;

  private:
    bool m_show = true;
    PCSX::Widgets::LuaInspector::ViewSettings m_view;
    std::string m_text;
    ImGuiContext* m_oldContext = nullptr;
    ImGuiContext* m_context = nullptr;
};

unsigned count(const std::string& text, const std::string& what) {
    unsigned ret = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ret++;
    return ret;
}

}  // namespace

TEST_F(LuaInspector, TheWholeStack) {
    L.push("the first");
    L.push("the last");
    const auto text = shown(PCSX::Widgets::LuaInspector::Display::STACK, 1);
    EXPECT_EQ(count(text, "(string)"), 2) << text;
    EXPECT_EQ(count(text, "the first"), 1) << text;
    EXPECT_EQ(count(text, "the last"), 1) << text;
    EXPECT_EQ(L.gettop(), 2);
}

TEST_F(LuaInspector, TablesAsKeys) {
    ASSERT_EQ(luaL_dostring(L.getState(), "return {[{}] = {'one'}, [{}] = {'two'}, [print] = {'three'}}"), 0);
    const auto text = shown(PCSX::Widgets::LuaInspector::Display::STACK, 1);
    EXPECT_EQ(count(text, "table: 0x"), 2) << text;
    // They are closed until somebody opens them.
    EXPECT_EQ(count(text, "one"), 0) << text;
}

TEST_F(LuaInspector, Functions) {
    ASSERT_EQ(luaL_dostring(L.getState(), "return function() end"), 0);
    const auto text = shown(PCSX::Widgets::LuaInspector::Display::STACK, 1);
    EXPECT_EQ(count(text, "function: 0x"), 1) << text;
}
