/*

MIT License

Copyright (c) 2022 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "support/file.h"

namespace PCSX {

// A file in an archive can be named with a path which goes into it: "games/game.zip/disc 1/disc.cue".
struct MemberPath {
    std::filesystem::path archive;
    std::string name;
};
// Nothing when no parent of this path is a file, which is the case of all other paths.
std::optional<MemberPath> splitMemberPath(const std::filesystem::path& path);
// Opens a file on disk, or in an archive.
File* openFileOrMember(const std::filesystem::path& path);

class ZipArchive {
  public:
    ZipArchive(IO<File> file);
    bool failed() { return m_failed; }
    void listAllFiles(std::function<void(std::string_view)> walker) {
        listFiles([walker](std::string_view name) -> bool {
            walker(name);
            return true;
        });
    }
    void listAllDirectories(std::function<void(std::string_view)> walker) {
        listDirectories([walker](std::string_view name) -> bool {
            walker(name);
            return true;
        });
    }
    void listFiles(std::function<bool(std::string_view)> walker);
    void listDirectories(std::function<bool(std::string_view)> walker);
    // Where the bytes of a member are in the archive.
    struct Location {
        size_t offset;
        size_t compressedSize;
        size_t size;
        bool deflated;
    };
    // Nothing when there is no member with this name, or it can't be read. A member called "./file" is found as
    // "file" too.
    std::optional<Location> locate(std::string path);
    // The member with this name, a FailedFile when there is none or it can't be read. Its file name is a path as
    // above.
    File* openFile(std::string path);

    // Whether there is anything in this directory, which can go without a member of its own. "" is all of it.
    bool hasDirectory(std::string_view path);

    std::filesystem::path archiveFilename() { return m_file->filename(); }

  private:
    struct CompressedFile;
    bool readCentralDirectory();
    bool readCentralDirectory(size_t endPos);
    static void readZip64Extra(std::string_view extra, CompressedFile& fileInfo);
    bool readLocalHeaders();

    IO<File> m_file;

    struct CompressedFile {
        bool isDirectory() {
            if (size != 0) return false;
            if (compressedSize != 0) return false;
            if (name.empty()) return false;
            auto pos = name.length() - 1;
            if (name[pos] != '/') return false;
            return true;
        }
        uint64_t header;  // offset of the local file header
        uint64_t size;
        uint64_t compressedSize;
        std::string name;
        uint16_t method;
        bool encrypted;
    };

    std::vector<CompressedFile> m_files;
    std::unordered_map<std::string, size_t> m_index;  // by name and by its normal form, the first one of each
    bool m_failed = false;
};

// An archive, or a directory in one, to open files from by their names in there.
class ArchiveDirectory {
  public:
    // Nothing when this path is no file and doesn't go into one.
    static std::optional<ArchiveDirectory> open(const std::filesystem::path& path);
    bool exists() { return !m_archive.failed() && m_archive.hasDirectory(m_directory); }
    // As ZipArchive::openFile() does, but the name can have "." and ".." in it. It can't leave the archive.
    File* openFile(std::string name);

  private:
    ArchiveDirectory(MemberPath path);
    ZipArchive m_archive;
    std::string m_directory;  // "", or with a slash at its end
};

}  // namespace PCSX
