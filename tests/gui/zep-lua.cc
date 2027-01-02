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

#include "gui/widgets/zep-lua.h"

#include <memory>
#include <string>

#include "gtest/gtest.h"
#include "zep/buffer.h"
#include "zep/display.h"
#include "zep/editor.h"
#include "zep/theme.h"

namespace {

class LuaHighlight : public testing::Test {
  protected:
    LuaHighlight() : m_editor(new Zep::ZepEditor(new Zep::ZepDisplayNull(), "", Zep::ZepEditorFlags::DisableThreads)) {
        PCSX::Widgets::ZepSyntax_Lua::registerSyntax(m_editor);
        m_buffer = m_editor->GetEmptyBuffer("test.lua");
    }

    char colorAt(long i) const {
        auto color = m_buffer->GetSyntax()->GetSyntaxAt(Zep::GlyphIterator(m_buffer, i)).foreground;
        if ((color >= Zep::ThemeColor::UniqueColor0) && (color < Zep::ThemeColor::UniqueColorLast)) {
            return 'a' + (int(color) - int(Zep::ThemeColor::UniqueColor0));
        }
        switch (color) {
            case Zep::ThemeColor::Normal:
                return '.';
            case Zep::ThemeColor::Whitespace:
                return ' ';
            case Zep::ThemeColor::Keyword:
                return 'K';
            case Zep::ThemeColor::Identifier:
                return 'I';
            case Zep::ThemeColor::Number:
                return 'N';
            case Zep::ThemeColor::String:
                return 'S';
            case Zep::ThemeColor::Comment:
                return 'C';
            case Zep::ThemeColor::Text:
                return '!';
            default:
                return '?';
        }
    }

    // One letter per character: its color. Line feeds stay.
    std::string colors() const {
        std::string ret;
        const std::string text = m_buffer->GetBufferText(m_buffer->Begin(), m_buffer->End());
        for (size_t i = 0; i < text.size(); i++) {
            ret += text[i] == '\n' ? '\n' : colorAt(i);
        }
        return ret;
    }

    std::string colors(const std::string& text) {
        m_buffer->SetText(text);
        return colors();
    }

    std::unique_ptr<Zep::ZepEditor> m_editor;
    Zep::ZepBuffer* m_buffer;
};

}  // namespace

TEST_F(LuaHighlight, Words) {
    EXPECT_EQ(colors("local x = print"), "KKKKK . . IIIII");
    EXPECT_EQ(colors("goto x"), "KKKK .");
    EXPECT_EQ(colors("string.format"), "IIIIII.IIIIII");
}

TEST_F(LuaHighlight, LongComments) {
    EXPECT_EQ(colors("--[[ a ]] x"), "CCCCCCCCC .");
    EXPECT_EQ(colors("--[[ a\nb ]]\nx"), "CCCCCC\nCCCC\n.");
    EXPECT_EQ(colors("--[==[ ]] ]=] ]==] x"), "CCCCCCCCCCCCCCCCCC .");
    EXPECT_EQ(colors("--[[ a --]] x"), "CCCCCCCCCCC .");
    EXPECT_EQ(colors("--[=a\nx"), "CCCCC\n.");
}

TEST_F(LuaHighlight, LongStrings) {
    EXPECT_EQ(colors("x = [[a]] y"), ". . SSSSS .");
    EXPECT_EQ(colors("x=[=[a]]]=] y"), "..SSSSSSSSS .");
    EXPECT_EQ(colors("x = [[a]]\n-- b\ny = [[c]]"), ". . SSSSS\nCCCC\n. . SSSSS");
}

TEST_F(LuaHighlight, ShortStrings) {
    EXPECT_EQ(colors("x=\"a\",\"b\",'c' y"), "..SSS.SSS.SSS .");
    EXPECT_EQ(colors("x = \"\\\\\" y"), ". . SSSS .");
    EXPECT_EQ(colors("x = \"\\\"a\" y"), ". . SSSSS .");
    EXPECT_EQ(colors("x = \"a\\\nb\" y"), ". . SSS\nSS .");
    EXPECT_EQ(colors("x = \"a\\z\n  b\" y"), ". . SSSS\nSSSS .");
    // Not ended yet, as while it's being typed.
    EXPECT_EQ(colors("x = 'a\nlocal y = 'b'"), ". . SS\nKKKKK . . SSS");
}

TEST_F(LuaHighlight, CommentsAfterOperators) {
    EXPECT_EQ(colors("x = y,\n  -- print\nz"), ". . ..\n  CCCCCCCC\n.");
    EXPECT_EQ(colors("x,--print"), "..CCCCCCC");
}

TEST_F(LuaHighlight, Numbers) {
    EXPECT_EQ(colors("0 08 12 1.5 .5 1."), "N NN NN NNN NN NN");
    EXPECT_EQ(colors("0x1F 0XffULL 12LL 2i"), "NNNN NNNNNNN NNNN NN");
    EXPECT_EQ(colors("1e5 1e-5 1.5E+10 0x1p-4"), "NNN NNNN NNNNNNN NNNNNN");
    EXPECT_EQ(colors("x..1 1e.5"), "...N ....");
    EXPECT_EQ(colors("1-2 0xe-2 x1 12z 0x"), "N.N NNN.N .. ... ..");
}

TEST_F(LuaHighlight, Brackets) {
    EXPECT_EQ(colors("x((y))"), ".ab.ba");
    EXPECT_EQ(colors("x{[1] = 2}"), ".aaNa . Na");
    EXPECT_EQ(colors("-- 1) a\nx(')')"), "CCCCCCC\n.aSSSa");
    EXPECT_EQ(colors("x() y( z()"), ".aa .! .bb");
    EXPECT_EQ(colors("x) y()"), ".! .aa");
}

TEST_F(LuaHighlight, EditsChangeWhatComesAfter) {
    EXPECT_EQ(colors("-- x = y\nprint"), "CCCCCCCC\nIIIII");
    Zep::ChangeRecord record;
    ASSERT_TRUE(m_buffer->Delete(Zep::GlyphIterator(m_buffer, 0), Zep::GlyphIterator(m_buffer, 3), record));
    EXPECT_EQ(colors(), ". . .\nIIIII");
    ASSERT_TRUE(m_buffer->Insert(Zep::GlyphIterator(m_buffer, 0), "--[[", record));
    EXPECT_EQ(colors(), "CCCCCCCCC\nCCCCC");
}
