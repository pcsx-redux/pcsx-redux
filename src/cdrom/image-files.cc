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

#include "cdrom/image-files.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <string_view>

#include "core/psxemulator.h"
#include "support/uvfile.h"
#include "support/zfile.h"

namespace {

std::string lower(std::string_view s) {
    std::string ret(s);
    std::transform(ret.begin(), ret.end(), ret.begin(), [](unsigned char c) { return std::tolower(c); });
    return ret;
}

// Archives can have names such as "./disc.cue" or "/disc.cue".
std::filesystem::path memberPath(std::string_view name) {
    return PCSX::pathFromBytes(name).relative_path().lexically_normal();
}

PCSX::File* openOnDisk(const std::filesystem::path& path) {
    auto file = new PCSX::UvFile(path);
    if (!file->failed() && PCSX::g_emulator->settings.get<PCSX::Emulator::SettingFullCaching>()) file->startCaching();
    return file;
}

// "Disc 2" goes before "Disc 10".
bool naturalLess(const std::string& a, const std::string& b) {
    size_t i = 0, j = 0;
    auto digit = [](char c) { return (c >= '0') && (c <= '9'); };
    while ((i < a.size()) && (j < b.size())) {
        if (digit(a[i]) && digit(b[j])) {
            const size_t si = i, sj = j;
            while ((i < a.size()) && digit(a[i])) i++;
            while ((j < b.size()) && digit(b[j])) j++;
            auto number = [](std::string_view s) { return s.substr(std::min(s.find_first_not_of('0'), s.size())); };
            const auto na = number(std::string_view(a).substr(si, i - si));
            const auto nb = number(std::string_view(b).substr(sj, j - sj));
            if (na.size() != nb.size()) return na.size() < nb.size();
            if (na != nb) return na < nb;
        } else {
            if (a[i] != b[j]) return a[i] < b[j];
            i++;
            j++;
        }
    }
    return (a.size() - i) < (b.size() - j);
}

bool startsWith(PCSX::IO<PCSX::File>& file, size_t offset, std::string_view wanted) {
    std::string bytes(wanted.size(), '\0');
    return (file->readAt(bytes.data(), bytes.size(), offset) == ssize_t(bytes.size())) && (bytes == wanted);
}

// The same as when an image gets opened: 2048 bytes per sector, or 2352 with the sync pattern in front. As a lot
// of other files are a multiple of 2048 bytes, a BIOS for one, these also need their volume descriptor.
bool looksLikeImage(PCSX::IO<PCSX::File>& file, std::string_view extension) {
    using namespace std::literals;
    if (extension == ".pbp") return startsWith(file, 0, "\0PBP"sv);
    if (extension == ".ecm") return startsWith(file, 0, "ECM\0"sv);
    const size_t size = file->size();
    if (size == 0) return false;
    static constexpr std::string_view sync = "\0\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\0"sv;
    if ((size % 2352) == 0 && startsWith(file, 0, sync)) return true;
    return ((size % 2048) == 0) && startsWith(file, 16 * 2048 + 1, "CD001");
}

// To compare names with: sheets get written on systems where neither the case nor the kind of slash matters.
std::string normalName(std::string name) {
    std::replace(name.begin(), name.end(), '\\', '/');
    const auto normal = memberPath(name).generic_u8string();
    return lower(std::string(normal.begin(), normal.end()));
}

// The files a sheet is for, by their normal names from the root of the archive.
struct Sheet {
    std::set<std::string> files;
    bool hasDatafile = false;
};
Sheet readSheet(PCSX::IO<PCSX::File> sheet, const std::string& sheetName, bool isToc) {
    Sheet ret;
    const std::string text = sheet->readString(std::min<size_t>(sheet->size(), 1024 * 1024));
    const std::string directory = sheetName.substr(0, sheetName.rfind('/') + 1);
    std::string_view rest = text;
    if (rest.starts_with("\xef\xbb\xbf")) rest.remove_prefix(3);
    while (!rest.empty()) {
        auto line = rest.substr(0, rest.find_first_of("\r\n"));
        rest.remove_prefix(std::min(line.size() + 1, rest.size()));
        line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
        const auto command = line.substr(0, line.find_first_of(" \t\""));
        if (isToc) {
            if ((command != "FILE") && (command != "DATAFILE") && (command != "AUDIOFILE")) continue;
            if (command == "DATAFILE") ret.hasDatafile = true;
        } else if (lower(command) != "file") {
            continue;
        }
        line.remove_prefix(command.size());
        std::string_view name;
        if (const auto quote = line.find('"'); quote != std::string_view::npos) {
            name = line.substr(quote + 1);
            name = name.substr(0, name.find('"'));
        } else if (!isToc) {
            line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
            line = line.substr(0, line.find_last_not_of(" \t") + 1);
            // What kind of file it is comes last.
            name = line.substr(0, line.find_last_of(" \t"));
        }
        if (!name.empty()) ret.files.insert(normalName(directory + std::string(name)));
    }
    return ret;
}

// Decompressed from its start to its end, in the background. Jumping around in a deflated file isn't possible.
PCSX::File* preload(const std::filesystem::path& archive, const PCSX::ZipArchive::Location& where,
                    const std::string& name) {
    const auto path = archive / memberPath(name);
#ifdef __EMSCRIPTEN__
    // No thread to do it.
    PCSX::IO<PCSX::File> file(
        new PCSX::ZReader(new PCSX::SubFile(new PCSX::PosixFile(archive), where.offset, where.compressedSize),
                          where.size, PCSX::ZReader::RAW));
    return new PCSX::BufferFile(file->read(where.size));
#else
    return new PCSX::UvFile(archive, {where.offset, where.compressedSize, where.size}, path);
#endif
}

}  // namespace

PCSX::ImageFiles::ImageFiles(const std::filesystem::path& image) {
    auto member = splitMemberPath(image);
    if (!member) return;
    auto archive = std::make_shared<ZipArchive>(IO<File>(openOnDisk(member->archive)));
    if (archive->failed()) return;
    m_archive = std::move(archive);
    m_archivePath = member->archive;
    // When there also is a "./disc.bin", "disc.bin" is the one with exactly this name.
    for (bool exact : {true, false}) {
        m_archive->listAllFiles([this, exact](std::string_view name) {
            const auto key = memberPath(name).generic_u8string();
            const std::string bytes(key.begin(), key.end());
            if (exact != (bytes == name)) return;
            m_members.emplace(bytes, name);
            m_lowerMembers.emplace(lower(bytes), name);
        });
    }
}

PCSX::File* PCSX::ImageFiles::open(const std::filesystem::path& path) const {
    if (!m_archive) return openOnDisk(path);
    const auto key = path.lexically_relative(m_archivePath).generic_u8string();
    std::string bytes(key.begin(), key.end());
    // Sheets written on Windows have these.
    std::replace(bytes.begin(), bytes.end(), '\\', '/');
    const auto normal = std::filesystem::path(MAKEU8(bytes.c_str())).lexically_normal().generic_u8string();
    bytes.assign(normal.begin(), normal.end());
    auto found = m_members.find(bytes);
    if (found == m_members.end()) {
        // Cue sheets get written on systems where the case of a file name doesn't matter.
        found = m_lowerMembers.find(lower(bytes));
        // Nothing can be there on disk, so this one fails to open.
        if (found == m_lowerMembers.end()) return new UvFile(m_archivePath / path.filename());
    }
    auto where = m_archive->locate(found->second);
    // Encrypted, for one. Same as when it's not there.
    if (!where) return new UvFile(m_archivePath / path.filename());
    if (where->deflated) return preload(m_archivePath, *where, found->second);
    return m_archive->openFile(found->second);
}

std::filesystem::path PCSX::ImageFiles::sidecarPath(const std::filesystem::path& path) const {
    if (!m_archive) return path;
    return m_archivePath.parent_path() / path.filename();
}

PCSX::File* PCSX::ImageFiles::openSidecar(const std::filesystem::path& path) const {
    File* file = new PosixFile(sidecarPath(path));
    if (!file->failed() || !m_archive) return file;
    delete file;
    return open(path);
}

bool PCSX::ImageFiles::looksLikeArchive(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    IO<File> file(new PosixFile(path));
    if (file->failed() || (file->size() < 22)) return false;
    const auto signature = file->read<uint32_t>();
    return (signature == 0x04034b50) || (signature == 0x06054b50);
}

std::vector<std::filesystem::path> PCSX::ImageFiles::findDiscs(const std::filesystem::path& path) {
    if (!looksLikeArchive(path)) return {};
    ZipArchive archive(IO<File>(new PosixFile(path)));
    if (archive.failed()) return {};
    std::vector<std::string> cues, tocs, images;
    std::map<std::string, std::string> names;
    archive.listAllFiles([&](std::string_view name) {
        const auto slash = name.rfind('/');
        const auto filename = slash == std::string_view::npos ? name : name.substr(slash + 1);
        // A path out of the archive would be the one of another file.
        if (const auto inside = memberPath(name); inside.empty() || (*inside.begin() == "..")) return;
        // What macOS adds to the archives it makes.
        if (name.starts_with("__MACOSX/") || filename.starts_with("._")) return;
        names.emplace(normalName(std::string(name)), name);
        const auto dot = filename.rfind('.');
        if (dot == std::string_view::npos) return;
        const auto extension = lower(filename.substr(dot));
        if (extension == ".cue") cues.emplace_back(name);
        if (extension == ".toc") tocs.emplace_back(name);
        for (std::string_view known : {".iso", ".img", ".bin", ".mdf", ".pbp", ".ecm"}) {
            if (extension == known) images.emplace_back(name);
        }
    });
    std::vector<std::string> discs;
    auto stemOf = [](const std::string& name) { return name.substr(0, name.rfind('.') + 1); };
    // An image which belongs to a sheet isn't another disc. One which doesn't has to look like a disc: programs come
    // with .bin files too.
    std::set<std::string> cueStems, tocStems, used;
    for (auto& cue : cues) {
        // Encrypted, for one.
        if (!archive.locate(cue)) continue;
        auto files = readSheet(archive.openFile(cue), cue, false).files;
        // Or the image is what can't be read.
        if (std::any_of(files.begin(), files.end(), [&](const std::string& file) {
                const auto found = names.find(file);
                return (found != names.end()) && !archive.locate(found->second);
            })) {
            continue;
        }
        used.merge(files);
        cueStems.insert(stemOf(normalName(cue)));
        discs.push_back(cue);
    }
    for (auto& toc : tocs) {
        const auto stem = stemOf(normalName(toc));
        if (cueStems.contains(stem) || !archive.locate(toc)) continue;
        auto [files, hasDatafile] = readSheet(archive.openFile(toc), toc, true);
        // Other programs write .toc files too, and this can be the sheet of a disc which has a cue.
        if (std::includes(used.begin(), used.end(), files.begin(), files.end())) continue;
        // Through its image when that one has the same name, as audio tracks are only read from there.
        const auto image = std::find_if(images.begin(), images.end(), [&](const std::string& name) {
            return (stemOf(normalName(name)) == stem) && archive.locate(name);
        });
        if (image != images.end()) {
            files.erase(normalName(*image));
            tocStems.insert(stem);
        } else if (hasDatafile) {
            discs.push_back(toc);
        }
        used.merge(files);
    }
    for (auto& image : images) {
        const auto name = normalName(image);
        const auto stem = stemOf(name);
        const auto extension = name.substr(name.rfind('.'));
        if (cueStems.contains(stem) || used.contains(name)) continue;
        // "disc.bin.ecm", for a sheet with "disc.bin" in it.
        if ((extension == ".ecm") && used.contains(name.substr(0, name.size() - 4))) continue;
        // These sheets are found through their image.
        const bool hasSheet = names.contains(stem + "ccd") || names.contains(stem + "mds") || tocStems.contains(stem);
        IO<File> file(archive.openFile(image));
        if (!file->failed() && (hasSheet || looksLikeImage(file, extension))) discs.push_back(image);
    }
    std::sort(discs.begin(), discs.end(), naturalLess);
    std::vector<std::filesystem::path> ret;
    for (auto& name : discs) ret.push_back(path / memberPath(name));
    return ret;
}
