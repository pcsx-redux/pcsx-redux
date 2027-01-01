/***************************************************************************
 *   Copyright (C) 2021 PCSX-Redux authors                                 *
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

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

static std::unordered_set<std::string> lua_keywords = {
    "and", "break", "do",  "else", "elseif", "end",    "false",  "for",  "function", "goto",  "if",
    "in",  "local", "nil", "not",  "or",     "repeat", "return", "then", "true",     "until", "while",
};

static std::unordered_set<std::string> lua_identifiers = {
    "assert",       "collectgarbage",
    "dofile",       "error",
    "getmetatable", "ipairs",
    "loadfile",     "load",
    "loadstring",   "next",
    "pairs",        "pcall",
    "print",        "rawequal",
    "rawlen",       "rawget",
    "rawset",       "select",
    "setmetatable", "tonumber",
    "tostring",     "type",
    "xpcall",       "_G",
    "_VERSION",     "arshift",
    "band",         "bnot",
    "bor",          "bxor",
    "btest",        "extract",
    "lrotate",      "lshift",
    "replace",      "rrotate",
    "rshift",       "create",
    "resume",       "running",
    "status",       "wrap",
    "yield",        "isyieldable",
    "debug",        "getuservalue",
    "gethook",      "getinfo",
    "getlocal",     "getregistry",
    "getmetatable", "getupvalue",
    "upvaluejoin",  "upvalueid",
    "setuservalue", "sethook",
    "setlocal",     "setmetatable",
    "setupvalue",   "traceback",
    "close",        "flush",
    "input",        "lines",
    "open",         "output",
    "popen",        "read",
    "tmpfile",      "type",
    "write",        "close",
    "flush",        "lines",
    "read",         "seek",
    "setvbuf",      "write",
    "__gc",         "__tostring",
    "abs",          "acos",
    "asin",         "atan",
    "ceil",         "cos",
    "deg",          "exp",
    "tointeger",    "floor",
    "fmod",         "ult",
    "log",          "max",
    "min",          "modf",
    "rad",          "random",
    "randomseed",   "sin",
    "sqrt",         "string",
    "tan",          "type",
    "atan2",        "cosh",
    "sinh",         "tanh",
    "pow",          "frexp",
    "ldexp",        "log10",
    "pi",           "huge",
    "maxinteger",   "mininteger",
    "loadlib",      "searchpath",
    "seeall",       "preload",
    "cpath",        "path",
    "searchers",    "loaded",
    "module",       "require",
    "clock",        "date",
    "difftime",     "execute",
    "exit",         "getenv",
    "remove",       "rename",
    "setlocale",    "time",
    "tmpname",      "byte",
    "char",         "dump",
    "find",         "format",
    "gmatch",       "gsub",
    "len",          "lower",
    "match",        "rep",
    "reverse",      "sub",
    "upper",        "pack",
    "packsize",     "unpack",
    "concat",       "maxn",
    "insert",       "pack",
    "unpack",       "remove",
    "move",         "sort",
    "offset",       "codepoint",
    "char",         "len",
    "codes",        "charpattern",
    "coroutine",    "table",
    "io",           "os",
    "string",       "uint8_t",
    "bit32",        "math",
    "debug",        "package",
};

PCSX::Widgets::ZepSyntax_Lua::ZepSyntax_Lua(Zep::ZepBuffer& buffer) : ZepSyntax(buffer, lua_keywords, lua_identifiers) {
    // The editor's own bracket colors also count the brackets in strings and comments.
    m_adornments.clear();
}

namespace {

bool isDigit(uint8_t c) { return (c >= '0') && (c <= '9'); }
bool isHexDigit(uint8_t c) { return isDigit(c) || ((c >= 'a') && (c <= 'f')) || ((c >= 'A') && (c <= 'F')); }
bool isWord(uint8_t c) {
    return isDigit(c) || ((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || (c == '_') || (c >= 0x80);
}

// What LuaJIT takes as a number, out of what its lexer reads as one.
bool isNumber(std::string_view s) {
    const bool hexa = (s.size() >= 2) && (s[0] == '0') && ((s[1] | 0x20) == 'x');
    size_t i = hexa ? 2 : 0;
    unsigned digits = 0;
    bool gotDot = false;
    for (; i < s.size(); i++) {
        if (hexa ? isHexDigit(s[i]) : isDigit(s[i])) {
            digits++;
        } else if ((s[i] == '.') && !gotDot) {
            gotDot = true;
        } else {
            break;
        }
    }
    if (digits == 0) return false;
    bool gotExponent = false;
    if ((i < s.size()) && ((s[i] | 0x20) == (hexa ? 'p' : 'e'))) {
        gotExponent = true;
        i++;
        if ((i < s.size()) && ((s[i] == '+') || (s[i] == '-'))) i++;
        const size_t start = i;
        while ((i < s.size()) && isDigit(s[i])) i++;
        if (i == start) return false;
    }
    std::string suffix(s.substr(i));
    for (auto& c : suffix) c |= 0x20;
    if (suffix.empty() || (suffix == "i")) return true;
    return !gotDot && !gotExponent && ((suffix == "ll") || (suffix == "ull"));
}

}  // namespace

void PCSX::Widgets::ZepSyntax_Lua::UpdateSyntax() {
    auto& buffer = m_buffer.GetWorkingBuffer();
    // All of it, each time: a long comment or a bracket changes what comes after the edited line.
    const std::string text(buffer.begin(), buffer.end());
    const size_t size = text.size();
    std::fill(m_syntax.begin(), m_syntax.end(), Zep::SyntaxData{});

    auto at = [&](size_t i) -> uint8_t { return i < size ? text[i] : 0; };
    auto mark = [&](size_t from, size_t to, Zep::ThemeColor color) {
        std::fill(m_syntax.begin() + from, m_syntax.begin() + to, Zep::SyntaxData{color, Zep::ThemeColor::None});
    };
    // The end of the long string or comment whose brackets start here, or 0 when there are none.
    auto longEnd = [&](size_t i) -> size_t {
        if (at(i) != '[') return 0;
        size_t level = 0;
        while (at(i + 1 + level) == '=') level++;
        if (at(i + 1 + level) != '[') return 0;
        const std::string close = "]" + std::string(level, '=') + "]";
        const size_t end = text.find(close, i + 2 + level);
        return end == std::string::npos ? size : end + close.size();
    };

    std::vector<size_t> opened[3];
    auto bracket = [&](size_t i, unsigned type, bool isOpen) {
        auto& stack = opened[type];
        if (!isOpen) {
            if (stack.empty()) {
                m_syntax[i] = Zep::SyntaxData{Zep::ThemeColor::Text, Zep::ThemeColor::Error};
                return;
            }
            stack.pop_back();
        }
        constexpr unsigned first = unsigned(Zep::ThemeColor::UniqueColor0);
        constexpr unsigned count = unsigned(Zep::ThemeColor::UniqueColorLast) - first;
        mark(i, i + 1, Zep::ThemeColor(first + stack.size() % count));
        if (isOpen) stack.push_back(i);
    };

    for (size_t i = 0; i < size;) {
        const uint8_t ch = at(i);
        size_t end = i + 1;
        if ((ch == ' ') || (ch == '\t')) {
            mark(i, end, Zep::ThemeColor::Whitespace);
        } else if ((ch == '-') && (at(i + 1) == '-')) {
            end = longEnd(i + 2);
            if (end == 0) end = std::min(text.find('\n', i), size);
            mark(i, end, Zep::ThemeColor::Comment);
        } else if (const size_t stringEnd = longEnd(i)) {
            end = stringEnd;
            mark(i, end, Zep::ThemeColor::String);
        } else if ((ch == '"') || (ch == '\'')) {
            while ((end < size) && (at(end) != '\n')) {
                const uint8_t c = at(end++);
                if (c == ch) break;
                if ((c != '\\') || (end >= size)) continue;
                if (at(end++) != 'z') continue;
                while ((at(end) == ' ') || ((at(end) >= '\t') && (at(end) <= '\r'))) end++;
            }
            mark(i, end, Zep::ThemeColor::String);
        } else if (isDigit(ch) || ((ch == '.') && isDigit(at(i + 1)))) {
            const bool hexa = (ch == '0') && ((at(i + 1) | 0x20) == 'x');
            while (isWord(at(end)) || (at(end) == '.') ||
                   (((at(end) == '+') || (at(end) == '-')) && ((at(end - 1) | 0x20) == (hexa ? 'p' : 'e')))) {
                end++;
            }
            if (isNumber(std::string_view(text).substr(i, end - i))) mark(i, end, Zep::ThemeColor::Number);
        } else if (ch == '.') {
            while (at(end) == '.') end++;
        } else if (isWord(ch)) {
            while (isWord(at(end))) end++;
            const auto word = text.substr(i, end - i);
            if (m_keywords.find(word) != m_keywords.end()) {
                mark(i, end, Zep::ThemeColor::Keyword);
            } else if (m_identifiers.find(word) != m_identifiers.end()) {
                mark(i, end, Zep::ThemeColor::Identifier);
            }
        } else if ((ch == '(') || (ch == ')')) {
            bracket(i, 0, ch == '(');
        } else if ((ch == '[') || (ch == ']')) {
            bracket(i, 1, ch == '[');
        } else if ((ch == '{') || (ch == '}')) {
            bracket(i, 2, ch == '{');
        }
        i = end;
    }
    for (auto& stack : opened) {
        for (auto i : stack) m_syntax[i] = Zep::SyntaxData{Zep::ThemeColor::Text, Zep::ThemeColor::Error};
    }

    m_targetChar = long(0);
    m_processedChar = long(size) - 1;
}

void PCSX::Widgets::ZepSyntax_Lua::registerSyntax(std::unique_ptr<Zep::ZepEditor>& editor) {
    editor->RegisterSyntaxFactory({".lua"}, Zep::SyntaxProvider{"Lua", tSyntaxFactory([](Zep::ZepBuffer* pBuffer) {
                                                                    return std::make_shared<ZepSyntax_Lua>(*pBuffer);
                                                                })});
}
