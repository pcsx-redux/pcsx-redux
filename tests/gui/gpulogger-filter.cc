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

// The GPU logger window can list only the commands covering one pixel. Its buttons that act on the
// whole log have to reach the commands that filter hides. These draw the window without a backend
// and press its buttons by ID.

#include <stdint.h>
#include <string.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/gpu.h"
#include "core/gpulogger.h"
#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "gui/widgets/gpulogger.h"
#include "imgui.h"
#include "imgui_internal.h"

namespace {

class TestSystem final : public PCSX::System {
  public:
    void softReset() override {}
    void hardReset() override {}
    void biosPutc(int) override {}
    const PCSX::Arguments& getArgs() const override { throw std::logic_error("unused"); }
    void printf(std::string&&) override {}
    void log(PCSX::LogClass, std::string&&) override {}
    void message(std::string&&) override {}
    void luaMessage(const std::string&, bool) override {}
    void update(bool) override {}
    void close() override {}
    void purgeAllEvents() override {}
    void testQuit(int) override {}
};

constexpr char c_title[] = "GPU Logger";

class GPULoggerFilter : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->m_cpu = PCSX::Cpus::Interpreted();
        ASSERT_NE(m_emulator->m_cpu, nullptr);
        m_emulator->m_gpu = PCSX::GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        logger()->setLogging(true);
        // The filter's pixel is 0,0 by default: it lists the first and third fills only.
        for (uint32_t at : {0u, 0x00640040u, 0u, 0x00640040u}) {
            for (uint32_t word : {0x02ffffffu, at, 0x00100010u}) m_emulator->m_gpu->writeData(word);
        }

        m_oldContext = ImGui::GetCurrentContext();
        m_context = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_context);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(2000, 4000);
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        m_window = std::make_unique<PCSX::Widgets::GPULogger>(m_show, m_favorites);
        frame();
        frame();
    }
    void TearDown() override {
        m_window.reset();
        if (m_context) ImGui::DestroyContext(m_context);
        ImGui::SetCurrentContext(m_oldContext);
        logger()->setLogging(false);
        logger()->clearFrameLog();
        m_emulator->m_gpu->shutdown();
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    PCSX::GPULogger* logger() { return m_emulator->m_gpuLogger.get(); }
    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(1900, 3900));
        m_window->draw(logger(), c_title, false);
        ImGui::EndFrame();
    }
    void press(ImGuiID id) {
        ImGui::ActivateItemByID(id);
        // The press is queued for the next frame, and may take effect in the one after.
        for (unsigned i = 0; i < 3; i++) frame();
    }
    void press(const char* label) { press(ImGui::FindWindowByName(c_title)->GetID(label)); }
    // Presses a button of the nth command listed.
    void press(int n, const char* label) {
        for (auto* window : m_context->Windows) {
            if (strstr(window->Name, "/DrawCalls") == nullptr) continue;
            press(ImHashStr(label, 0, window->GetID(n)));
            return;
        }
        ADD_FAILURE() << "no command list";
    }
    std::vector<bool> enabled() {
        std::vector<bool> r;
        for (auto& node : logger()->frameLog()) r.push_back(node.enabled);
        return r;
    }
    std::vector<bool> highlighted() {
        std::vector<bool> r;
        for (auto& node : logger()->frameLog()) r.push_back(node.highlight);
        return r;
    }

    TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    ImGuiContext* m_oldContext = nullptr;
    ImGuiContext* m_context = nullptr;
    bool m_show = true;
    std::vector<std::string> m_favorites;
    std::unique_ptr<PCSX::Widgets::GPULogger> m_window;
};

using Flags = std::vector<bool>;

}  // namespace

// [T] keeps the commands up to and including its own, and turns off every later one.
TEST_F(GPULoggerFilter, ReplayUntilReachesHiddenCommands) {
    press("Replay frame");
    ASSERT_EQ(enabled(), (Flags{true, true, true, true}));
    press(1, "T");
    EXPECT_EQ(enabled(), (Flags{true, true, false, false})) << "without the filter";
    press(3, "T");
    ASSERT_EQ(enabled(), (Flags{true, true, true, true}));

    press("Filter by pixel");
    press(1, "T");
    EXPECT_EQ(enabled(), (Flags{true, true, true, false})) << "from the second command listed";
    press(0, "T");
    EXPECT_EQ(enabled(), (Flags{true, false, false, false})) << "from the first command listed";
}

TEST_F(GPULoggerFilter, RemoveHighlightsReachesHiddenCommands) {
    for (auto& node : logger()->frameLog()) node.highlight = true;
    press("Filter by pixel");
    ASSERT_EQ(highlighted(), (Flags{true, true, true, true}));
    press("Remove all highlight selections");
    EXPECT_EQ(highlighted(), (Flags{false, false, false, false}));
}

// [B] and [E] replace the selection with a span of the listed commands.
TEST_F(GPULoggerFilter, HighlightSpanReplacesHiddenSelection) {
    for (auto& node : logger()->frameLog()) node.highlight = true;
    press("Filter by pixel");
    press(1, "B");
    EXPECT_EQ(highlighted(), (Flags{false, false, true, false}));
}
