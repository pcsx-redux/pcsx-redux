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

#include "gtest/gtest.h"
#include "lua/completion.h"

namespace {

using Names = std::vector<std::string>;

class LuaCompletionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        L.openlibs();
        L.load(R"lua(
            zoo = { count = 3, feed = function() end, Fence = {}, ['not a name'] = 1, _hidden = 1, [1] = 'one' }
            zoo.Fence.gate = zoo
            zookeeper = setmetatable({ own = 1 }, { __index = { walk = function() end, age = 40 } })
            trap = setmetatable({}, { __index = function() touched = true end })
            words = { ['repeat'] = 1, reply = 2 }
            shadow = setmetatable({ run = false }, { __index = { run = function() end, rest = function() end } })
            loop = {}
            setmetatable(loop, { __index = loop })
            settings = setmetatable({}, { keys = { Volume = {}, Vsync = {} }, __index = function() touched = true end })
        )lua",
               "test");
    }
    void TearDown() override { L.close(); }
    PCSX::LuaCompletion complete(std::string_view code, std::string_view text = {}) {
        const int top = L.gettop();
        auto ret = PCSX::completeLua(L, code, text);
        EXPECT_EQ(L.gettop(), top);
        return ret;
    }
    PCSX::Lua L;
};

}  // namespace

TEST_F(LuaCompletionTest, Globals) {
    const auto completion = complete("local a = zo");
    EXPECT_EQ(completion.word, "zo");
    EXPECT_FALSE(completion.isField);
    EXPECT_EQ(completion.candidates, (Names{"zoo", "zookeeper"}));
    EXPECT_EQ(complete("whi").candidates, Names{"while"});
    // A concatenation is no field.
    EXPECT_EQ(complete("a..zook").candidates, Names{"zookeeper"});
    EXPECT_EQ(complete("a..zoo.cou").candidates, Names{"count"});
    EXPECT_TRUE(complete("12").candidates.empty());
}

TEST_F(LuaCompletionTest, Fields) {
    const auto completion = complete("print(zoo.");
    EXPECT_EQ(completion.word, "");
    EXPECT_TRUE(completion.isField);
    EXPECT_EQ(completion.candidates, (Names{"Fence", "count", "feed"}));
    // The case typed comes first.
    EXPECT_EQ(complete("zoo.fe").candidates, (Names{"feed", "Fence"}));
    EXPECT_EQ(complete("zoo._").candidates, Names{"_hidden"});
    EXPECT_EQ(complete("zoo.Fence.gate.cou").candidates, Names{"count"});
    EXPECT_TRUE(complete("zoo.nothing.").candidates.empty());
    EXPECT_TRUE(complete("zoo.count.").candidates.empty());
    EXPECT_TRUE(complete("zoo.feed().co").candidates.empty());
    EXPECT_TRUE(complete("zoo[1].co").candidates.empty());
    // A keyword is no field name after a dot.
    EXPECT_EQ(complete("words.re").candidates, Names{"reply"});
    for (const auto* code : {"zoo. cou", "zoo .cou", "zoo\n    .Fence . gate.cou"}) {
        const auto spaced = complete(code);
        EXPECT_EQ(spaced.word, "cou") << code;
        EXPECT_EQ(spaced.candidates, Names{"count"}) << code;
    }
}

TEST_F(LuaCompletionTest, Methods) {
    EXPECT_EQ(complete("zoo:").candidates, Names{"feed"});
    EXPECT_EQ(complete("zookeeper:").candidates, Names{"walk"});
    EXPECT_EQ(complete("shadow:r").candidates, Names{"rest"});
    EXPECT_EQ(complete("zookeeper.").candidates, (Names{"age", "own", "walk"}));
}

TEST_F(LuaCompletionTest, RunsNoneOfTheUsersCode) {
    EXPECT_TRUE(complete("trap.").candidates.empty());
    EXPECT_TRUE(complete("trap.deep.").candidates.empty());
    EXPECT_TRUE(complete("loop.").candidates.empty());
    EXPECT_TRUE(complete("loop.deep.").candidates.empty());
    EXPECT_EQ(complete("settings.").candidates, (Names{"Volume", "Vsync"}));
    L.getfield("touched", LUA_GLOBALSINDEX);
    EXPECT_TRUE(L.isnil());
    L.pop();
}

TEST_F(LuaCompletionTest, NothingInCommentsAndStrings) {
    for (const auto* code : {"-- zo", "x = 1 --[[ a\n zo", "s = 'zo", "s = \"a\\\" zo", "s = [==[ ]] zo", "s = [[\nzo",
                             "s = 'a\\z\n  zo", "s = 'a\\\r\nzo", "s = 'a\\\n\rzo"}) {
        EXPECT_TRUE(complete(code).candidates.empty()) << code;
    }
    for (const auto* code : {"-- a\nzo", "--[[ a ]] zo", "s = 'a' .. zo", "s = [==[ ]] ]==] zo", "s = 'unfinished\nzo",
                             "t[zo", "a - zo", "-- a\rzo", "s = 'unfinished\rzo"}) {
        EXPECT_EQ(complete(code).candidates.size(), 2) << code;
    }
}

TEST_F(LuaCompletionTest, NamesOfTheText) {
    const std::string_view text = "local zoology, zo2 = 1\nzoo";
    EXPECT_EQ(complete(text, text).candidates, (Names{"zoo", "zookeeper", "zoology"}));
    EXPECT_EQ(complete("zoo.", text).candidates, (Names{"Fence", "count", "feed"}));
}
