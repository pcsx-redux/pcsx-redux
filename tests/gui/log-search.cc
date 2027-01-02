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

// The search of the log window, drawn without a backend.

#include <memory>
#include <string>

#include "core/logger.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "gui/widgets/log.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "magic_enum/magic_enum_all.hpp"
#include "tests/test-system.h"

namespace {

constexpr char c_title[] = "Logs";

class LogWindow : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        PCSX::g_system = &m_system;
        m_oldContext = ImGui::GetCurrentContext();
        m_context = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_context);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(1000, 1000);
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigInputTrickleEventQueue = false;
        auto& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = this;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
            static_cast<LogWindow*>(ImGui::GetPlatformIO().Platform_ClipboardUserData)->m_clipboard = text;
        };
        // The font would come from the GUI, which isn't there.
        m_view.get<PCSX::Widgets::Log::Mono>() = false;
        m_window = std::make_unique<PCSX::Widgets::Log>(m_show, m_view);
        const auto system = magic_enum::enum_integer(PCSX::LogClass::SYSTEM);
        m_window->addLog(system, "first\nsecond\nthird\n");
        frame();
        frame();
    }
    void TearDown() override {
        m_window.reset();
        ImGui::DestroyContext(m_context);
        ImGui::SetCurrentContext(m_oldContext);
        PCSX::g_system = m_oldSystem;
    }
    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(900, 900));
        m_window->draw(nullptr, c_title);
        ImGui::EndFrame();
    }
    void activate(const char* label) {
        ImGui::ActivateItemByID(ImGui::FindWindowByName(c_title)->GetID(label));
        m_context->NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
        // The press is queued for the next frame, and may take effect in the one after.
        for (unsigned i = 0; i < 3; i++) frame();
    }
    // Lines listed, by way of the Copy button
    std::string copy() {
        activate("Copy");
        return m_clipboard;
    }

    PCSX::Tests::TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    ImGuiContext* m_oldContext = nullptr;
    ImGuiContext* m_context = nullptr;
    std::string m_clipboard;
    bool m_show = true;
    PCSX::Widgets::Log::ViewSettings m_view;
    std::unique_ptr<PCSX::Widgets::Log> m_window;
};

}  // namespace

TEST_F(LogWindow, SearchStaysWhenItLosesTheFocus) {
    EXPECT_NE(copy().find("first"), std::string::npos);
    activate("##FilterBox");
    ImGui::GetIO().AddInputCharactersUTF8("second");
    frame();
    frame();
    ImGui::ClearActiveID();
    for (unsigned i = 0; i < 3; i++) frame();
    const auto got = copy();
    EXPECT_NE(got.find("second"), std::string::npos) << got;
    EXPECT_EQ(got.find("first"), std::string::npos) << got;
    EXPECT_EQ(got.find("third"), std::string::npos) << got;
}
