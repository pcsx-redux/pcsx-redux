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

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "lua/luawrapper.h"

namespace PCSX {

// What could follow a piece of Lua code, going by what the interpreter holds right now.
struct LuaCompletion {
    // The end of the code that the candidates replace: the name being typed, or nothing right after a dot.
    std::string word;
    // Whether the word is a field, after a dot or a colon.
    bool isField = false;
    // All start with the word, the ones in the same case first. Sorted otherwise.
    std::vector<std::string> candidates;
};

// code goes up to the cursor. The names in text, typically the whole file, are offered beside the globals.
// Only looks at raw values: no metamethod is called, so none of the user's code runs.
LuaCompletion completeLua(Lua L, std::string_view code, std::string_view text = {});

}  // namespace PCSX
