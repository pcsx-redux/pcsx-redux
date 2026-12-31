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

#pragma once
#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "core/r3000a.h"
#include "support/settings.h"

namespace PCSX {
class GUI;

namespace Widgets {

// A copy of the recompiler's code, with where each instruction starts. The text of a line is made when it is asked for:
// the buffer can hold several million instructions.
class HostCodeListing {
  public:
    HostCodeListing() = default;
    ~HostCodeListing();
    HostCodeListing(const HostCodeListing&) = delete;
    HostCodeListing& operator=(const HostCodeListing&) = delete;

    // Returns false when there is no disassembler for this CPU.
    bool load(const std::vector<R3000Acpu::HostCode>& parts);
    void clear();
    // In instructions, and in bytes.
    size_t size() const { return m_starts.size(); }
    size_t codeSize() const;
    std::string line(size_t index) const;

  private:
    struct Part {
        std::vector<uint8_t> code;
        uint64_t offset;
        // Its first instruction in m_starts.
        size_t first;
    };
    std::vector<Part> m_parts;
    // From the start of the part each is in.
    std::vector<uint32_t> m_starts;
    // Capstone's handle, 0 when it isn't open.
    size_t m_handle = 0;
};

class Disassembly {
  public:
    typedef Setting<bool, TYPESTRING("Mono"), true> Mono;
    typedef Settings<Mono> ViewSettings;

    Disassembly(bool& show, ViewSettings& view) : m_show(show), m_view(view) {}
    void draw(GUI*, const char*);
    bool& m_show;

  private:
    HostCodeListing m_listing;
    ViewSettings& m_view;
    bool& m_mono = m_view.get<Mono>().value;
    bool m_showError = false;

    void disassembleBuffer();
    void writeFile();
};

}  // namespace Widgets
}  // namespace PCSX
