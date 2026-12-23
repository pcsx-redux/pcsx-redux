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

#include "cdrom/iso9660-index.h"

#include <algorithm>

#include "cdrom/iso9660-reader.h"

PCSX::ISO9660Index::ISO9660Index(ISO9660Reader& reader) {
    if (reader.failed()) return;
    const auto& root = reader.getRootDirEntry();
    std::unordered_set<uint32_t> visitedDirs;
    visitedDirs.insert(root.get<ISO9660LowLevel::DirEntry_LBA>());
    collect(reader, root, "", visitedDirs);
    sort();
}

PCSX::ISO9660Index::ISO9660Index(std::vector<Entry>&& entries) : m_entries(std::move(entries)) { sort(); }

void PCSX::ISO9660Index::collect(ISO9660Reader& reader, const ISO9660LowLevel::DirEntry& entry, const std::string& path,
                                 std::unordered_set<uint32_t>& visitedDirs) {
    auto entries = reader.listAllEntriesFrom(entry);
    for (auto& [dirEntry, xa] : entries) {
        const auto& filename = dirEntry.get<ISO9660LowLevel::DirEntry_Filename>().value;
        if (filename.size() == 1 && (filename[0] == '\0' || filename[0] == '\1')) continue;

        const bool isDir = (dirEntry.get<ISO9660LowLevel::DirEntry_Flags>().value & 2) != 0;
        const uint32_t lba = dirEntry.get<ISO9660LowLevel::DirEntry_LBA>();
        const uint32_t size = dirEntry.get<ISO9660LowLevel::DirEntry_Size>();
        const auto fullPath = path.empty() ? filename : path + "/" + filename;

        // Sizes count 2048 bytes for every sector, Form 2 files included, on the discs looked at. A Form 2
        // size that isn't a multiple of it is taken as counting the 2324 bytes such a sector really holds.
        const uint16_t xaAttribs = xa.get<ISO9660LowLevel::DirEntry_XA_Attribs>();
        const uint32_t sectorSize = ((xaAttribs & 0x1000) && (size % 2048)) ? 2324 : 2048;
        const uint32_t sectors = size / sectorSize + ((size % sectorSize) ? 1 : 0);
        m_entries.push_back({fullPath, lba, size, sectors, isDir, dirEntry});
        // Guard against malformed ISOs with directory cycles.
        if (isDir && visitedDirs.insert(lba).second) collect(reader, dirEntry, fullPath, visitedDirs);
    }
}

void PCSX::ISO9660Index::sort() {
    std::stable_sort(m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) { return a.lba < b.lba; });
    m_ends.clear();
    m_ends.reserve(m_entries.size());
    uint64_t end = 0;
    for (const auto& entry : m_entries) {
        end = std::max(end, uint64_t(entry.lba) + entry.sectors);
        m_ends.push_back(end);
    }
}

const PCSX::ISO9660Index::Entry* PCSX::ISO9660Index::find(uint32_t lba) const {
    auto after = std::upper_bound(m_entries.begin(), m_entries.end(), lba,
                                  [](uint32_t value, const Entry& entry) { return value < entry.lba; });
    for (size_t i = after - m_entries.begin(); i > 0; i--) {
        if (m_ends[i - 1] <= lba) return nullptr;
        const auto& entry = m_entries[i - 1];
        if (lba - entry.lba < entry.sectors) return &entry;
    }
    return nullptr;
}
