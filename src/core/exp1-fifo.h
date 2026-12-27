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

#include <stdint.h>

#include <optional>
#include <string_view>

namespace PCSX {

// The USB FIFO found on PS1 development carts, with a local TCP server as its host side.
class EXP1Fifo {
  public:
    struct Board {
        uint32_t data;  // physical addresses
        uint32_t status;
        bool activeLow = false;
    };

    // Takes a board name from nugget's monitor/hosts/ft232h-boards.mk, or "data,status" with an optional ",low" when
    // the status bits are inverted. Those are two different addresses in the expansion port, 1f000000 to 1f7fffff,
    // in hex, with or without 0x, and in any segment. Returns nothing for anything else.
    static std::optional<Board> parseBoard(std::string_view description);
};

}  // namespace PCSX
