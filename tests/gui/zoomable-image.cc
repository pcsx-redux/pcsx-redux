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

#include "gui/widgets/zoomable-image.h"

#include <cmath>
#include <limits>

#include "gtest/gtest.h"
#include "imgui.h"

namespace {

class View : public PCSX::Widgets::ZoomableImage {
  public:
    View() : ZoomableImage(m_shown) { resetView(); }
    ImVec2 defaultViewSize() const override { return {512.0f, 256.0f}; }
    ImVec2 size() const { return {m_cornerBR.x - m_cornerTL.x, m_cornerBR.y - m_cornerTL.y}; }
    ImVec2 position() const { return m_cornerTL; }
    bool draw() {
        m_resolution = {400.0f, 300.0f};
        const bool clicked = drawImage("image", ImTextureID(1), {0.0f, 0.0f}, {1.0f, 1.0f});
        handlePanZoom(ImGui::GetIO(), size());
        return clicked;
    }

  private:
    bool m_shown = true;
};

// Frames of a window with nothing but the view in it, without a renderer.
class ZoomableImageMouse : public ::testing::Test {
  protected:
    void SetUp() override {
        m_previous = ImGui::GetCurrentContext();
        m_context = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_context);
        auto &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {800.0f, 600.0f};
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigInputTrickleEventQueue = false;
        frame({200.0f, 150.0f});
        frame({200.0f, 150.0f});
    }
    void TearDown() override {
        ImGui::DestroyContext(m_context);
        ImGui::SetCurrentContext(m_previous);
    }
    bool frame(ImVec2 mouse) {
        auto &io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        io.AddMousePosEvent(mouse.x, mouse.y);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0.0f, 0.0f});
        ImGui::SetNextWindowSize({800.0f, 600.0f});
        ImGui::Begin("view", nullptr, ImGuiWindowFlags_NoMove);
        const bool clicked = m_view.draw();
        ImGui::End();
        ImGui::EndFrame();
        return clicked;
    }
    void button(int which, bool down) { ImGui::GetIO().AddMouseButtonEvent(which, down); }

    View m_view;

  private:
    ImGuiContext *m_context = nullptr;
    ImGuiContext *m_previous = nullptr;
};

}  // namespace

TEST(ZoomableImage, ZoomKeepsThePointUnderTheMouse) {
    View view;
    view.zoom(2.0f, {0.25f, 0.5f});
    EXPECT_FLOAT_EQ(1024.0f, view.size().x);
    EXPECT_FLOAT_EQ(512.0f, view.size().y);
    EXPECT_FLOAT_EQ(-128.0f, view.position().x);
    EXPECT_FLOAT_EQ(-128.0f, view.position().y);
}

TEST(ZoomableImage, ZoomHasLimits) {
    View view;
    for (int i = 0; i < 1000; i++) view.zoom(1.2f, {0.5f, 0.5f});
    EXPECT_NEAR(512.0f * 256.0f, view.size().x, 16.0f);
    for (int i = 0; i < 1000; i++) view.zoom(1.0f / 1.2f, {0.5f, 0.5f});
    EXPECT_NEAR(32.0f, view.size().x, 0.1f);
    EXPECT_NEAR(16.0f, view.size().y, 0.1f);
    view.zoom(std::numeric_limits<float>::infinity(), {0.5f, 0.5f});
    EXPECT_NEAR(512.0f * 256.0f, view.size().x, 16.0f);
    view.zoom(0.0f, {0.5f, 0.5f});
    EXPECT_NEAR(32.0f, view.size().x, 0.1f);
    EXPECT_TRUE(std::isfinite(view.position().x));
    EXPECT_TRUE(std::isfinite(view.position().y));
}

TEST(ZoomableImage, ACentreThatIsNotFiniteResetsTheView) {
    View view;
    view.zoom(4.0f, {0.5f, 0.5f});
    view.zoom(1.2f, {std::numeric_limits<float>::quiet_NaN(), 0.5f});
    EXPECT_FLOAT_EQ(512.0f, view.size().x);
    EXPECT_FLOAT_EQ(0.0f, view.position().x);
}

TEST_F(ZoomableImageMouse, ALeftDragMovesTheView) {
    button(0, true);
    EXPECT_FALSE(frame({200.0f, 150.0f}));
    EXPECT_FALSE(frame({250.0f, 130.0f}));
    EXPECT_FALSE(frame({260.0f, 135.0f}));
    EXPECT_FLOAT_EQ(60.0f, m_view.position().x);
    EXPECT_FLOAT_EQ(-15.0f, m_view.position().y);
    // It goes on past the edge of the image.
    EXPECT_FALSE(frame({700.0f, 135.0f}));
    EXPECT_FLOAT_EQ(500.0f, m_view.position().x);
    EXPECT_FALSE(frame({200.0f, 150.0f}));
    button(0, false);
    EXPECT_FALSE(frame({200.0f, 150.0f}));
    EXPECT_FALSE(frame({210.0f, 150.0f}));
    EXPECT_FLOAT_EQ(0.0f, m_view.position().x);
    EXPECT_FLOAT_EQ(512.0f, m_view.size().x);
}

TEST_F(ZoomableImageMouse, ASlowDragKeepsThePointUnderTheMouse) {
    button(0, true);
    for (int i = 0; i <= 20; i++) frame({200.0f + i, 150.0f});
    EXPECT_FLOAT_EQ(20.0f, m_view.position().x);
}

TEST_F(ZoomableImageMouse, AClickIsAPressAndReleaseInOnePlace) {
    button(0, true);
    EXPECT_FALSE(frame({200.0f, 150.0f}));
    EXPECT_FALSE(frame({202.0f, 151.0f}));
    button(0, false);
    EXPECT_TRUE(frame({202.0f, 151.0f}));
    EXPECT_FALSE(frame({202.0f, 151.0f}));
    EXPECT_FLOAT_EQ(0.0f, m_view.position().x);
    // Pressed on the image, released outside of it.
    button(0, true);
    EXPECT_FALSE(frame({200.0f, 150.0f}));
    button(0, false);
    EXPECT_FALSE(frame({700.0f, 550.0f}));
}

TEST_F(ZoomableImageMouse, TheOtherButtonsMoveItOnce) {
    button(2, true);
    frame({200.0f, 150.0f});
    frame({230.0f, 150.0f});
    button(2, false);
    frame({230.0f, 150.0f});
    EXPECT_FLOAT_EQ(30.0f, m_view.position().x);
    button(0, true);
    button(1, true);
    frame({230.0f, 150.0f});
    frame({260.0f, 150.0f});
    EXPECT_FLOAT_EQ(60.0f, m_view.position().x);
}
