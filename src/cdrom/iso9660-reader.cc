/***************************************************************************
 *   Copyright (C) 2022 PCSX-Redux authors                                 *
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

#include "cdrom/iso9660-reader.h"

#include <algorithm>

#include "cdrom/cdriso.h"
#include "cdrom/file.h"
#include "support/strings-helpers.h"
#include "supportpsx/iso9660-lowlevel.h"

// The records say how long a file is, and nothing holds them to what a disc can hold.
static constexpr uint32_t c_maxFileSize = 100 * 60 * 75 * 2048;
static constexpr uint32_t c_maxDirectorySize = 4 * 1024 * 1024;

PCSX::ISO9660Reader::ISO9660Reader(std::shared_ptr<CDRIso> iso) : m_iso(iso) {
    unsigned pvdSector = 16;
    bool foundPVD = false;

    // Scan the full Volume Descriptor Set (LBA 16..terminator) to both find
    // the PVD and record where the set actually ends.
    while (true) {
        IO<File> pvdFile(new CDRIsoFile(iso, pvdSector, 2048));
        if (pvdFile->failed()) {
            m_failed = true;
            return;
        }

        uint8_t vd[7];
        if ((pvdFile->readAt(vd, 7, 0) != 7) || (vd[1] != 'C') || (vd[2] != 'D') || (vd[3] != '0') || (vd[4] != '0') ||
            (vd[5] != '1') || (vd[6] != 1)) {
            // Malformed descriptor set: even if we already have the PVD, the
            // set is broken so we can't trust m_vdEnd.
            m_failed = true;
            return;
        }

        if (vd[0] == 255) {
            // Terminator: the VD set ends at the sector after this one.
            m_vdEnd = pvdSector + 1;
            if (!foundPVD) m_failed = true;
            return;
        }

        if (vd[0] == 1 && !foundPVD) {
            ISO9660LowLevel::PVD pvd;
            pvd.deserialize(pvdFile);
            m_pvd = pvd;
            foundPVD = true;
        }

        pvdSector++;
    }
}

PCSX::File *PCSX::ISO9660Reader::open(const std::string_view &filename) {
    auto entry = findEntry(filename);
    if (!entry.has_value()) return new FailedFile();

    if (entry.value().first.get<ISO9660LowLevel::DirEntry_Size>() > c_maxFileSize) return new FailedFile();

    // The extended attributes are in front of the data.
    const uint32_t lba = entry.value().first.get<ISO9660LowLevel::DirEntry_LBA>();
    return new CDRIsoFile(m_iso, lba + entry.value().first.get<ISO9660LowLevel::DirEntry_ExtLength>().value,
                          entry.value().first.get<ISO9660LowLevel::DirEntry_Size>());
}

std::optional<PCSX::ISO9660Reader::FullDirEntry> PCSX::ISO9660Reader::findEntry(const std::string_view &filename) {
    if (m_failed) return {};
    auto parts = StringsHelpers::split(filename, "/");

    FullDirEntry current;
    current.first = m_pvd.get<ISO9660LowLevel::PVD_RootDir>();

    for (auto &part : parts) {
        bool found = false;
        auto entries = listAllEntriesFrom(current.first);
        for (auto &entry : entries) {
            const auto &entryFilename = entry.first.get<ISO9660LowLevel::DirEntry_Filename>().value;
            if (entryFilename == part) {
                current = entry;
                found = true;
                break;
            }
        }

        if (!found) return {};
    }

    return current;
}

std::vector<PCSX::ISO9660Reader::FullDirEntry> PCSX::ISO9660Reader::listAllEntriesFrom(
    const ISO9660LowLevel::DirEntry &dirEntry) {
    if (m_failed) return {};
    if ((dirEntry.get<ISO9660LowLevel::DirEntry_Flags>().value & 2) == 0) return {};

    // A corrupt size would have this parse gigabytes of nothing: a directory ends with the disc.
    const uint64_t lba = uint64_t(dirEntry.get<ISO9660LowLevel::DirEntry_LBA>().value) +
                         dirEntry.get<ISO9660LowLevel::DirEntry_ExtLength>().value;
    uint64_t size = std::min<uint32_t>(dirEntry.get<ISO9660LowLevel::DirEntry_Size>(), c_maxDirectorySize);
    // 0 until the tracks are known.
    if (const uint64_t discEnd = m_iso->getTD(0).toLBA(); discEnd != 0) {
        if (lba >= discEnd) return {};
        size = std::min(size, (discEnd - lba) * 2048);
    }
    IO<File> dir(new CDRIsoFile(m_iso, lba, size));

    std::vector<FullDirEntry> ret;
    while (!dir->eof()) {
        uint8_t peek;
        if (dir->read(&peek, 1) != 1) break;
        if (peek == 0) continue;
        // shorter than a record without a name
        if (peek < 33) break;
        dir->rSeek(-1, SEEK_CUR);
        ISO9660LowLevel::DirEntry entry;

        auto ptr = dir->rTell();
        entry.deserialize(dir);
        auto len = entry.get<ISO9660LowLevel::DirEntry_Length>().value;
        auto N = entry.get<ISO9660LowLevel::DirEntry_Filename>().value.size();
        ssize_t maybeXA = len - 33 - N;
        if ((N & 1) == 0) {
            dir->byte();
            maybeXA--;
        }
        ISO9660LowLevel::DirEntry_XA entryXA;
        if (maybeXA == 14) entryXA.deserialize(dir);
        dir->rSeek(ptr + len, SEEK_SET);

        ret.push_back({entry, entryXA});
    }

    return ret;
}
