/***************************************************************************
 *   Copyright (C) 2026 PCSX-Redux authors                                 *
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

// The symbol maps the assembly window loads, and the window listing the symbols.

#include <stdint.h>

#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "fmt/format.h"
#include "gtest/gtest.h"
#include "gui/widgets/assembly.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "support/eventbus.h"
#include "support/file.h"
#include "tests/test-system.h"

namespace {

using Symbols = std::map<uint32_t, std::string>;

Symbols load(const std::string& text) {
    Symbols symbols;
    PCSX::Slice data;
    data.copy(text);
    PCSX::IO<PCSX::File> file = new PCSX::BufferFile(std::move(data));
    PCSX::R3000Acpu::loadSymbols(file, symbols);
    return symbols;
}

class SymbolsWindow : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->settings.get<PCSX::Emulator::SettingDynarec>().value = false;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        ASSERT_TRUE(PCSX::R3000Acpu::psxInit());
        m_oldContext = ImGui::GetCurrentContext();
        m_context = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_context);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(1000, 1000);
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigInputTrickleEventQueue = false;
        m_view.get<PCSX::Widgets::Assembly::Symbols>() = true;
        m_window = std::make_unique<PCSX::Widgets::Assembly>(m_show, m_view, m_favorites);
        m_listener = std::make_unique<PCSX::EventBus::Listener>(m_system.m_eventBus);
        m_listener->listen<PCSX::Events::GUI::JumpToMemory>([this](const auto& event) { m_shown = event.address; });
    }
    void TearDown() override {
        m_listener.reset();
        m_window.reset();
        if (m_context) ImGui::DestroyContext(m_context);
        ImGui::SetCurrentContext(m_oldContext);
        if (m_emulator->m_cpu) m_emulator->m_cpu->psxShutdown();
        m_emulator->m_mem->shutdown();
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }
    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(900, 900));
        m_window->drawSymbols();
        ImGui::EndFrame();
    }
    // Whether the list has the symbol: presses its Data button, which shows the address in the memory editor.
    bool listed(uint32_t address, const char* name) {
        m_shown = 0;
        for (auto window : m_context->Windows) {
            if (!strstr(window->Name, "symbolsList")) continue;
            ImGui::ActivateItemByID(window->GetID(fmt::format("Data##{}{:08x}", name, address).c_str()));
        }
        for (unsigned i = 0; i < 3; i++) frame();
        return m_shown == address;
    }
    Symbols& symbols() { return m_emulator->m_cpu->m_symbols; }

    PCSX::Tests::TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    ImGuiContext* m_oldContext = nullptr;
    ImGuiContext* m_context = nullptr;
    bool m_show = true;
    PCSX::Widgets::Assembly::ViewSettings m_view;
    std::vector<std::string> m_favorites;
    std::unique_ptr<PCSX::Widgets::Assembly> m_window;
    std::unique_ptr<PCSX::EventBus::Listener> m_listener;
    uint32_t m_shown = 0;
};

}  // namespace

TEST(SymbolMap, AddressAndName) {
    const Symbols expected = {{0x80010000, "main"}, {0x80010010, "loop"}, {0x80010020, "end"}};
    EXPECT_EQ(load("80010000 main\n0x80010010\tloop\n\n80010020   end"), expected);
    EXPECT_EQ(load("80010000 main\r\n0x80010010 loop\r\n80010020 end\r\n"), expected);
}

TEST(SymbolMap, OneLineDoesNotUpsetTheNext) {
    const Symbols expected = {{0x80010000, "main"}, {0x80010010, "loop"}};
    EXPECT_EQ(load("; made by hand\n80010000 main\n80010010 loop\n"), expected);
    EXPECT_EQ(load("80010008\n80010000 main\n80010010 loop\n"), expected);
    EXPECT_EQ(load("80010000 main\nfffffffff toolong\n80010010 loop\n"), expected);
}

// What nm prints
TEST(SymbolMap, SymbolTypes) {
    const Symbols expected = {{0x80010000, "main"}, {0x80010010, "buffer"}};
    EXPECT_EQ(load("         U printf\n80010000 T main\n80010010 b buffer\n"), expected);
}

TEST_F(SymbolsWindow, ListsTheSymbolsWhenItOpens) {
    symbols()[0x80010000] = "main";
    frame();
    frame();
    EXPECT_TRUE(listed(0x80010000, "main"));
}

TEST_F(SymbolsWindow, ListsEverySymbolOfAName) {
    symbols()[0x80010000] = "init";
    symbols()[0x80020000] = "init";
    frame();
    for (auto window : m_context->Windows) {
        if (strcmp(window->Name, "Symbols") == 0) ImGui::ActivateItemByID(window->GetID("Refresh"));
    }
    for (unsigned i = 0; i < 3; i++) frame();
    EXPECT_TRUE(listed(0x80010000, "init"));
    EXPECT_TRUE(listed(0x80020000, "init"));
}
