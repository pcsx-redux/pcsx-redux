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

  private:
    bool m_shown = true;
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
