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

#include "gui/widgets/shader-editor.h"

#include "gtest/gtest.h"

// The CRT shaders keep their configuration window open with a variable next to their settings. Saved
// with them, it would open the window at every start.
TEST(ShaderEditor, SettingsDoNotKeepTheWindowOpen) {
    json settings = {{"configureme", true}, {"shaderProgramID", 12}, {"warp", 1.5}};
    PCSX::Widgets::ShaderEditor::dropState(settings);
    EXPECT_EQ(settings, json({{"warp", 1.5}}));
    json none;
    PCSX::Widgets::ShaderEditor::dropState(none);
    EXPECT_TRUE(none.is_null());
}
