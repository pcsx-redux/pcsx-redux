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

// Switching themes: what one of them sets must not show in the next.

#include <string.h>

#include "gtest/gtest.h"
#include "gui/gui.h"
#include "imgui.h"

namespace {

constexpr int c_themes = 7;

class Themes : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldContext = ImGui::GetCurrentContext();
        m_context = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_context);
    }
    void TearDown() override {
        ImGui::DestroyContext(m_context);
        ImGui::SetCurrentContext(m_oldContext);
    }
    // The style a start of the emulator with this theme gives.
    static ImGuiStyle fresh(int theme) {
        ImGui::GetStyle() = ImGuiStyle();
        PCSX::GUI::applyTheme(theme);
        return ImGui::GetStyle();
    }
    static void expectSame(const ImGuiStyle& a, const ImGuiStyle& b) {
        EXPECT_EQ(a.WindowPadding.x, b.WindowPadding.x);
        EXPECT_EQ(a.WindowPadding.y, b.WindowPadding.y);
        EXPECT_EQ(a.FramePadding.x, b.FramePadding.x);
        EXPECT_EQ(a.ItemSpacing.x, b.ItemSpacing.x);
        EXPECT_EQ(a.ItemSpacing.y, b.ItemSpacing.y);
        EXPECT_EQ(a.IndentSpacing, b.IndentSpacing);
        EXPECT_EQ(a.ScrollbarSize, b.ScrollbarSize);
        EXPECT_EQ(a.WindowRounding, b.WindowRounding);
        EXPECT_EQ(a.FrameRounding, b.FrameRounding);
        EXPECT_EQ(a.FrameBorderSize, b.FrameBorderSize);
        EXPECT_EQ(a.TabRounding, b.TabRounding);
        EXPECT_EQ(memcmp(a.Colors, b.Colors, sizeof(a.Colors)), 0);
    }

  private:
    ImGuiContext* m_context = nullptr;
    ImGuiContext* m_oldContext = nullptr;
};

}  // namespace

TEST_F(Themes, LookTheSameAfterAnotherOne) {
    for (int to = 0; to < c_themes; to++) {
        const auto expected = fresh(to);
        for (int from = 0; from < c_themes; from++) {
            SCOPED_TRACE(testing::Message() << "from theme " << from << " to " << to);
            fresh(from);
            PCSX::GUI::applyTheme(to);
            expectSame(ImGui::GetStyle(), expected);
        }
    }
}

TEST_F(Themes, KeepTheFontSize) {
    auto& style = ImGui::GetStyle();
    style.FontSizeBase = 21.0f;
    style.FontScaleMain = 1.25f;
    style.FontScaleDpi = 1.5f;
    for (int theme = 0; theme < c_themes; theme++) {
        PCSX::GUI::applyTheme(theme);
        EXPECT_EQ(style.FontSizeBase, 21.0f);
        EXPECT_EQ(style.FontScaleMain, 1.25f);
        EXPECT_EQ(style.FontScaleDpi, 1.5f);
    }
}
