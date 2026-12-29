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

#include "lua/completion.h"

#include <algorithm>
#include <cctype>
#include <set>

namespace {

// A chain of __index tables longer than this is a loop.
constexpr int c_maxIndexDepth = 16;

constexpr std::string_view c_keywords[] = {"and",      "break",  "do",   "else", "elseif", "end",  "false", "for",
                                           "function", "goto",   "if",   "in",   "local",  "nil",  "not",   "or",
                                           "repeat",   "return", "then", "true", "until",  "while"};

bool isNameChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

bool isSpace(char c) { return std::isspace(static_cast<unsigned char>(c)); }

bool isName(std::string_view s) {
    return !s.empty() && !std::isdigit(static_cast<unsigned char>(s[0])) && std::all_of(s.begin(), s.end(), isNameChar);
}

// The size of a long bracket opening ([[ or [==[) at pos, or 0.
size_t longBracket(std::string_view s, size_t pos) {
    if (pos >= s.size() || s[pos] != '[') return 0;
    auto end = pos + 1;
    while (end < s.size() && s[end] == '=') end++;
    return (end < s.size() && s[end] == '[') ? end - pos + 1 : 0;
}

// Whether the end of the code is inside a comment or a string.
bool endsInText(std::string_view s) {
    size_t i = 0;
    auto skipLong = [&](size_t size) {
        const auto close = "]" + std::string(size - 2, '=') + "]";
        const auto end = s.find(close, i + size);
        i = end == std::string_view::npos ? end : end + close.size();
    };
    while (i < s.size()) {
        const char c = s[i];
        if (c == '-' && s.substr(i, 2) == "--") {
            i += 2;
            if (const auto size = longBracket(s, i)) {
                skipLong(size);
            } else {
                i = s.find_first_of("\r\n", i);
            }
            if (i == std::string_view::npos) return true;
        } else if (c == '"' || c == '\'') {
            for (i++;; i++) {
                if (i >= s.size()) return true;
                if (s[i] == '\\') {
                    i++;
                    // A line end of two characters is escaped as one.
                    const auto lineEnd = s.substr(i, 2);
                    if (lineEnd == "\r\n" || lineEnd == "\n\r") i++;
                    // \z skips the spaces after it, line ends included.
                    if (s.substr(i, 1) == "z") {
                        while (i + 1 < s.size() && isSpace(s[i + 1])) i++;
                    }
                } else if (s[i] == c || s[i] == '\n' || s[i] == '\r') {
                    break;
                }
            }
            i++;
        } else if (const auto size = longBracket(s, i)) {
            skipLong(size);
            if (i == std::string_view::npos) return true;
        } else {
            i++;
        }
    }
    return false;
}

// Replaces the value on the top of the stack with the table its missing fields come from.
bool pushIndexTable(lua_State* L) {
    if (!lua_getmetatable(L, -1)) return false;
    lua_pushliteral(L, "__index");
    lua_rawget(L, -2);
    lua_replace(L, -3);
    lua_pop(L, 1);
    return lua_istable(L, -1);
}

// Replaces the value on the top of the stack with one of its fields.
bool pushField(lua_State* L, std::string_view name) {
    for (int depth = 0; depth < c_maxIndexDepth; depth++) {
        if (lua_istable(L, -1)) {
            lua_pushlstring(L, name.data(), name.size());
            lua_rawget(L, -2);
            if (!lua_isnil(L, -1)) {
                lua_replace(L, -2);
                return true;
            }
            lua_pop(L, 1);
        }
        if (!pushIndexTable(L)) return false;
    }
    return false;
}

class Candidates {
  public:
    Candidates(std::string_view word) : m_word(word) {}
    void add(std::string_view name) {
        if (!isName(name) || name.size() < m_word.size()) return;
        // Names starting with an underscore are internals, for who knows to ask.
        if (name[0] == '_' && m_word.empty()) return;
        for (size_t i = 0; i < m_word.size(); i++) {
            if (std::tolower(static_cast<unsigned char>(name[i])) !=
                std::tolower(static_cast<unsigned char>(m_word[i]))) {
                return;
            }
        }
        m_names.emplace(name);
    }
    // Adds the fields of the table on the top of the stack.
    void addTable(lua_State* L, bool onlyFunctions) {
        lua_pushnil(L);
        while (lua_next(L, -2)) {
            if (lua_type(L, -2) == LUA_TSTRING) {
                size_t size;
                const char* data = lua_tolstring(L, -2, &size);
                const std::string_view name(data, size);
                // A field hides the inherited one of the same name, and a keyword can't come after a dot.
                const bool isNew = m_seen.emplace(name).second;
                const bool isKeyword =
                    std::find(std::begin(c_keywords), std::end(c_keywords), name) != std::end(c_keywords);
                if (isNew && !isKeyword && (!onlyFunctions || lua_isfunction(L, -1))) add(name);
            }
            lua_pop(L, 1);
        }
    }
    // Same for any value, with what it inherits. Leaves something else on the top of the stack.
    void addValue(lua_State* L, bool onlyFunctions) {
        for (int depth = 0; depth < c_maxIndexDepth; depth++) {
            if (lua_istable(L, -1)) addTable(L, onlyFunctions);
            // The settings are empty tables, with their names listed in the metatable.
            if (!onlyFunctions && lua_getmetatable(L, -1)) {
                lua_pushliteral(L, "keys");
                lua_rawget(L, -2);
                if (lua_istable(L, -1)) addTable(L, false);
                lua_pop(L, 2);
            }
            if (!pushIndexTable(L)) return;
        }
    }
    std::vector<std::string> take() { return {m_names.begin(), m_names.end()}; }

  private:
    const std::string_view m_word;
    std::set<std::string> m_names;
    std::set<std::string> m_seen;
};

}  // namespace

PCSX::LuaCompletion PCSX::completeLua(Lua L_, std::string_view code, std::string_view text) {
    LuaCompletion ret;
    lua_State* const L = L_.getState();

    // Reads the names before the cursor backwards: a.b:c gives c, then b, then a.
    size_t pos = code.size();
    auto previousName = [&]() {
        const auto end = pos;
        while (pos > 0 && isNameChar(code[pos - 1])) pos--;
        return code.substr(pos, end - pos);
    };
    // There can be spaces around a dot or a colon.
    auto skipSpaces = [&]() {
        while (pos > 0 && isSpace(code[pos - 1])) pos--;
    };
    const auto word = previousName();
    ret.word = word;
    if (!word.empty() && !isName(word)) return ret;
    if (endsInText(code)) return ret;

    std::vector<std::string_view> path;
    skipSpaces();
    const bool isMethod = pos > 0 && code[pos - 1] == ':';
    while (pos > 0 && (code[pos - 1] == '.' || code[pos - 1] == ':')) {
        // A concatenation: what is before it has nothing to do with the name.
        if (pos > 1 && code.substr(pos - 2, 2) == "..") break;
        ret.isField = true;
        pos--;
        skipSpaces();
        const auto name = previousName();
        // The result of a call, an element of an array: there is no telling what these are.
        if (!isName(name)) return ret;
        path.insert(path.begin(), name);
        skipSpaces();
    }

    Candidates candidates(word);
    const int top = lua_gettop(L);
    if (!lua_checkstack(L, 8)) return ret;
#if LUA_VERSION_NUM >= 502
    lua_pushglobaltable(L);
#else
    lua_pushvalue(L, LUA_GLOBALSINDEX);
#endif
    bool found = true;
    for (const auto& name : path) {
        found = pushField(L, name);
        if (!found) break;
    }
    if (found) candidates.addValue(L, isMethod);
    lua_settop(L, top);

    if (path.empty()) {
        for (const auto& keyword : c_keywords) candidates.add(keyword);
        for (size_t i = 0; i < text.size();) {
            const auto start = i;
            while (i < text.size() && isNameChar(text[i])) i++;
            // Short names are quicker to type than to pick.
            if (i - start >= 3 && text.substr(start, i - start) != word) candidates.add(text.substr(start, i - start));
            if (i == start) i++;
        }
    }
    ret.candidates = candidates.take();
    std::stable_partition(ret.candidates.begin(), ret.candidates.end(),
                          [&](const std::string& name) { return name.starts_with(word); });
    return ret;
}
