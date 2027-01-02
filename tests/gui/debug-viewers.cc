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

// What the viewers of the debugger show when something else in the GUI sends them there.

#include <memory>
#include <string>
#include <vector>

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "gui/gui.h"
#include "gui/widgets/hwregs.h"
#include "gui/widgets/msan_viewer.h"
#include "gui/widgets/ram-viewer.h"
#include "gui/widgets/vram-viewer.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "tests/test-system.h"

namespace {

template <typename Base>
class Viewer : public Base {
  public:
    Viewer() : Base(m_shown, m_settings) { this->resetView(); }
    // What a frame of this size does before it draws.
    void frame(ImVec2 size) {
        this->m_resolution = size;
        this->applyArea();
    }
    // Where this point of the image is in the window, in texture coordinates.
    ImVec2 at(float u, float v) const {
        return {this->m_cornerTL.x + u * (this->m_cornerBR.x - this->m_cornerTL.x),
                this->m_cornerTL.y + v * (this->m_cornerBR.y - this->m_cornerTL.y)};
    }
    // This area is in the middle of the window, and takes up most of it in one direction.
    void expectShown(ImVec2 topLeft, ImVec2 bottomRight) {
        const ImVec2 size = this->m_resolution;
        const ImVec2 tl = at(topLeft.x, topLeft.y);
        const ImVec2 br = at(bottomRight.x, bottomRight.y);
        EXPECT_GE(tl.x, 0.0f);
        EXPECT_GE(tl.y, 0.0f);
        EXPECT_LE(br.x, size.x);
        EXPECT_LE(br.y, size.y);
        EXPECT_NEAR(size.x, tl.x + br.x, 2.0f);
        EXPECT_NEAR(size.y, tl.y + br.y, 2.0f);
        EXPECT_NEAR(0.9f, std::max((br.x - tl.x) / size.x, (br.y - tl.y) / size.y), 0.01f);
        // And it isn't stretched.
        const ImVec2 natural = this->defaultViewSize();
        const ImVec2 whole = {at(1.0f, 0.0f).x - at(0.0f, 0.0f).x, at(0.0f, 1.0f).y - at(0.0f, 0.0f).y};
        EXPECT_NEAR(natural.x / natural.y, whole.x / whole.y, 0.01f);
    }

    typename Base::ViewSettings m_settings;

  private:
    bool m_shown = true;
};

class DebugViewers : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_oldContext = ImGui::GetCurrentContext();
        m_context = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_context);
    }
    void TearDown() override {
        ImGui::DestroyContext(m_context);
        ImGui::SetCurrentContext(m_oldContext);
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    PCSX::Tests::TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;

  private:
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    ImGuiContext* m_oldContext = nullptr;
    ImGuiContext* m_context = nullptr;
};

using Vram = Viewer<PCSX::Widgets::VRAMViewer>;
using Ram = Viewer<PCSX::Widgets::RAMViewer>;

class Msan : public PCSX::Widgets::MsanViewer {
  public:
    Msan() : MsanViewer(m_shown, m_settings) {}
    // Whether there is a tooltip, with the mouse there in the map.
    bool tooltipAt(PCSX::GUI* gui, PCSX::Memory* memory, ImVec2 offset) {
        auto& io = ImGui::GetIO();
        bool ret = false;
        ImVec2 map = {0.0f, 0.0f};
        for (unsigned i = 0; i < 4; i++) {
            io.DeltaTime = 1.0f / 60.0f;
            io.AddMousePosEvent(map.x + offset.x, map.y + offset.y);
            ImGui::NewFrame();
            ImGui::SetNextWindowPos({0.0f, 0.0f});
            ImGui::SetNextWindowSize({800.0f, 600.0f});
            ImGui::Begin("msan");
            // The map is below the slider.
            map = ImGui::GetCursorScreenPos();
            map.y += ImGui::GetFrameHeightWithSpacing();
            drawBitmapVisualization(gui, memory);
            ImGui::End();
            const auto* tooltip = ImGui::FindWindowByName("##Tooltip_00");
            ret = tooltip && tooltip->Active;
            ImGui::EndFrame();
        }
        return ret;
    }

  private:
    bool m_shown = true;
    ViewSettings m_settings;
};

constexpr ImVec2 c_wide = {1000.0f, 500.0f};
constexpr ImVec2 c_tall = {400.0f, 900.0f};

}  // namespace

TEST_F(DebugViewers, AGoToShowsAllOfAPrimitive) {
    for (const auto mode : {Vram::VRAM_4BITS, Vram::VRAM_8BITS, Vram::VRAM_16BITS, Vram::VRAM_24BITS}) {
        for (const auto window : {c_wide, c_tall}) {
            // Wide, square and tall ones.
            for (const auto size : {ImVec2{200.0f, 10.0f}, ImVec2{64.0f, 64.0f}, ImVec2{16.0f, 64.0f}}) {
                SCOPED_TRACE(testing::Message() << "mode " << int(mode) << ", window " << window.x << "x" << window.y
                                                << ", area " << size.x << "x" << size.y);
                Vram viewer;
                viewer.m_settings.get<Vram::Mode>().value = mode;
                viewer.frame(window);
                const ImVec2 tl = {640.0f, 256.0f};
                const ImVec2 br = {tl.x + size.x - 1.0f, tl.y + size.y - 1.0f};
                viewer.focusOn(tl, br);
                viewer.frame(window);
                viewer.expectShown({tl.x / 1024.0f, tl.y / 1024.0f},
                                   {(br.x + 1.0f) / 1024.0f, (br.y + 1.0f) / 1024.0f});
            }
        }
    }
}

TEST_F(DebugViewers, AGoToOpensAViewerThatWasNeverShown) {
    Vram viewer;
    viewer.focusOn({640.0f, 256.0f}, {703.0f, 319.0f});
    // The first frame starts from the whole image.
    viewer.resetView();
    viewer.frame(c_wide);
    viewer.expectShown({640.0f / 1024.0f, 256.0f / 1024.0f}, {704.0f / 1024.0f, 320.0f / 1024.0f});
    // And the view moves freely from there.
    viewer.resetView();
    viewer.frame(c_wide);
    EXPECT_FLOAT_EQ(0.0f, viewer.at(0.0f, 0.0f).x);
}

TEST_F(DebugViewers, AGoToInTheRAM) {
    Ram viewer;
    // 16 bytes in row 32, then the 4096 bytes of rows 32 to 34.
    viewer.focusOn(0x80010010, 16);
    viewer.frame(c_wide);
    viewer.expectShown({16.0f / 2048.0f, 32.0f / 1024.0f}, {32.0f / 2048.0f, 33.0f / 1024.0f});
    viewer.focusOn(0x80010010, 4096);
    viewer.frame(c_wide);
    viewer.expectShown({0.0f, 32.0f / 1024.0f}, {1.0f, 35.0f / 1024.0f});
}

TEST_F(DebugViewers, TheClockOfATimer) {
    const auto name = [](unsigned timer, unsigned source) {
        return std::string(PCSX::Widgets::HWRegs::timerClockSource(timer, source));
    };
    EXPECT_EQ("System clock", name(0, 0));
    EXPECT_EQ("Dot clock", name(0, 1));
    EXPECT_EQ("System clock", name(0, 2));
    EXPECT_EQ("Dot clock", name(0, 3));
    EXPECT_EQ("System clock", name(1, 2));
    EXPECT_EQ("HBlank", name(1, 3));
    // The third timer divides with the other bit.
    EXPECT_EQ("System clock", name(2, 0));
    EXPECT_EQ("System clock", name(2, 1));
    EXPECT_EQ("System clock / 8", name(2, 2));
    EXPECT_EQ("System clock / 8", name(2, 3));
}

TEST_F(DebugViewers, TheMapOfTheSanitizerSaysWhatIsUnderTheMouse) {
    ASSERT_EQ(m_emulator->m_mem->init(), 0);
    m_emulator->m_mem->initMsan(false);
    // At 64 bytes for 2 pixels, this is a few rows of the map.
    m_emulator->m_mem->msanAlloc(256 * 1024);
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {800.0f, 600.0f};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    std::vector<std::string> favorites;
    {
        PCSX::GUI gui(favorites);
        Msan viewer;
        EXPECT_TRUE(viewer.tooltipAt(&gui, m_emulator->m_mem.get(), {100.0f, 5.0f}));
        EXPECT_FALSE(viewer.tooltipAt(&gui, m_emulator->m_mem.get(), {100.0f, 400.0f}));
    }
    m_emulator->m_mem->shutdown();
}
