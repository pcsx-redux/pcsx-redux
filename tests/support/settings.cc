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

#include "support/settings.h"

#include <array>

#include "gtest/gtest.h"
#include "lua/luawrapper.h"
#include "support/json-text.h"

using namespace PCSX;

namespace {

typedef Setting<bool, TYPESTRING("Grid"), true> Grid;
typedef SettingColor<TYPESTRING("GridColor"), 0x336699cc> GridColor;
typedef Settings<Grid, GridColor> View;
typedef Setting<bool, TYPESTRING("Show")> Show;
typedef SettingNested<TYPESTRING("Viewer"), View> Viewer;
typedef Settings<Show, Viewer> All;

}  // namespace

TEST(Settings, ColorDefault) {
    All settings;
    const auto& color = settings.get<Viewer>().get<GridColor>().value;
    EXPECT_FLOAT_EQ(color[0], 0.2f);
    EXPECT_FLOAT_EQ(color[1], 0.4f);
    EXPECT_FLOAT_EQ(color[2], 0.6f);
    EXPECT_FLOAT_EQ(color[3], 0.8f);
    EXPECT_EQ(settings.serialize()["Viewer"]["GridColor"], "#336699cc");
}

TEST(Settings, ColorRoundTrip) {
    All settings;
    settings.get<Viewer>().get<GridColor>() = std::array<float, 4>{1.0f, 0.0f, 0.5f, 2.0f};
    const auto saved = settings.serialize();
    EXPECT_EQ(saved["Viewer"]["GridColor"], "#ff0080ff");
    All loaded;
    loaded.deserialize(saved);
    EXPECT_EQ(loaded.serialize(), saved);
}

TEST(Settings, BadColorFallsBackToTheDefault) {
    for (const char* bad : {"", "#", "336699cc", "#336699", "#336699cg", "#336699cc0", "#-36699cc", "#+36699cc"}) {
        All settings;
        settings.get<Viewer>().get<GridColor>() = std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f};
        settings.deserialize({{"Viewer", {{"GridColor", bad}}}});
        EXPECT_EQ(settings.serialize()["Viewer"]["GridColor"], "#336699cc") << bad;
    }
    All settings;
    settings.get<Viewer>().get<GridColor>() = std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f};
    settings.deserialize({{"Viewer", {{"GridColor", 12}}}});
    EXPECT_EQ(settings.serialize()["Viewer"]["GridColor"], "#336699cc");
}

// A pcsx.json from before a widget had saved options has no such group.
TEST(Settings, MissingGroupResetsToDefaults) {
    All settings;
    settings.get<Viewer>().get<Grid>().value = false;
    settings.deserialize({{"Show", true}});
    EXPECT_TRUE(settings.get<Show>().value);
    EXPECT_TRUE(settings.get<Viewer>().get<Grid>().value);
}

TEST(Settings, ColorFromLua) {
    All settings;
    Lua L;
    L.openlibs();
    L.push("settings");
    settings.pushValue(L);
    L.settable(LUA_GLOBALSINDEX);
    L.load("before = settings.Viewer.GridColor; settings.Viewer.GridColor = '#01020304'", "test");
    L.push("before");
    L.gettable(LUA_GLOBALSINDEX);
    EXPECT_EQ(L.tostring(), "#336699cc");
    EXPECT_EQ(settings.serialize()["Viewer"]["GridColor"], "#01020304");
    L.close();
}

// A path holds whatever bytes the file system has: this one is in Shift JIS. Windows has UTF-16 there.
#ifndef _WIN32
TEST(Settings, PathThatIsNotUtf8IsSaved) {
    typedef SettingPath<TYPESTRING("Path")> Path;
    Settings<Show, Path> settings;
    settings.get<Path>().value = "/games/\x83\x51\x81\x5b\x83\x80";
    std::string text;
    ASSERT_NO_THROW(text = jsonText(settings.serialize(), 2));
    const auto loaded = nlohmann::json::parse(text, nullptr, false);
    ASSERT_FALSE(loaded.is_discarded());
    EXPECT_EQ(loaded["Show"], false);
    EXPECT_EQ(loaded["Path"].get<std::string>().substr(0, 7), "/games/");
}
#endif
