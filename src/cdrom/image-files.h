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

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "support/file.h"
#include "support/zip.h"

namespace PCSX {

// Where the files of a disc image are: next to each other on disk, or in a zip archive. A file in an
// archive has the path of the archive in front of its own, "games/game.zip/disc 1.cue".
class ImageFiles {
  public:
    ImageFiles() = default;
    explicit ImageFiles(const std::filesystem::path& image);

    // A FailedFile, or a UvFile which failed, when it's not there.
    File* open(const std::filesystem::path& path) const;
    // For what goes with an image without being part of it, such as a patch. One next to the
    // archive the image is in comes first, as this is where a patch gets saved.
    File* openSidecar(const std::filesystem::path& path) const;
    // Where to write such a file, as nothing gets written into an archive.
    std::filesystem::path sidecarPath(const std::filesystem::path& path) const;
    bool inArchive() const { return !!m_archive; }
    const std::filesystem::path& archivePath() const { return m_archivePath; }

    static bool looksLikeArchive(const std::filesystem::path& path);
    // The discs in this archive, in the order of their names. Not a zip archive, or one without any disc,
    // is an empty list.
    static std::vector<std::filesystem::path> findDiscs(const std::filesystem::path& archive);

  private:
    std::shared_ptr<ZipArchive> m_archive;
    std::filesystem::path m_archivePath;
    // The names in the archive, by their normal form, and by that in lower case.
    std::map<std::string, std::string> m_members, m_lowerMembers;
};

}  // namespace PCSX
