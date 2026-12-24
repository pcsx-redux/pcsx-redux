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

#include <string>
#include <unordered_set>
#include <vector>

#include "supportpsx/iso9660-lowlevel.h"

namespace PCSX {

class ISO9660Reader;

// Every file and directory of a disc's ISO9660 filesystem, by position.
class ISO9660Index {
  public:
    struct Entry {
        std::string path;
        uint32_t lba;
        uint32_t size;
        uint32_t sectors;  // Sector span on disc.
        bool isDirectory;
        ISO9660LowLevel::DirEntry dirEntry;
    };

    ISO9660Index() {}
    explicit ISO9660Index(ISO9660Reader& reader);
    explicit ISO9660Index(std::vector<Entry>&& entries);

    const std::vector<Entry>& entries() const { return m_entries; }
    // The entry holding a sector, or nullptr. Where entries overlap, it is the one starting last.
    const Entry* find(uint32_t lba) const;

  private:
    void collect(ISO9660Reader& reader, const ISO9660LowLevel::DirEntry& entry, const std::string& path,
                 std::unordered_set<uint32_t>& visitedDirs);
    void sort();

    std::vector<Entry> m_entries;
    // The furthest end among the entries up to each one, so that find() knows when to give up.
    std::vector<uint64_t> m_ends;
};

}  // namespace PCSX
