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

#include "support/zip.h"

#include <algorithm>
#include <limits>

#include "support/zfile.h"
#include "support/zip-internal.h"

static constexpr uint32_t c_localHeader = 0x04034b50;
static constexpr uint32_t c_centralHeader = 0x02014b50;
static constexpr uint32_t c_endOfDirectory = 0x06054b50;
static constexpr uint32_t c_endOfDirectory64 = 0x06064b50;
static constexpr uint32_t c_endOfDirectory64Locator = 0x07064b50;

static std::string normalName(const std::filesystem::path& path) {
    const auto name = path.lexically_normal().generic_u8string();
    return {name.begin(), name.end()};
}

PCSX::ZipArchive::ZipArchive(IO<File> file) : m_file(file) {
    m_failed = file->failed();
    if (m_failed) return;
    if (!readCentralDirectory()) {
        // No directory, or a damaged one: the members may still be there.
        m_files.clear();
        m_failed = !readLocalHeaders();
    }
    for (size_t i = 0; i < m_files.size(); i++) m_index.emplace(m_files[i].name, i);
    // "./file" is also "file", when there is no other one with this name.
    for (size_t i = 0; i < m_files.size(); i++) {
        m_index.emplace(normalName(pathFromBytes(m_files[i].name).relative_path()), i);
    }
}

// The directory at the end of the file is what an archive holds. The headers in front of the members can
// lack the sizes, when the archive was written to something that doesn't seek.
bool PCSX::ZipArchive::readCentralDirectory() {
    static constexpr size_t c_endSize = 22;
    static constexpr size_t c_maxComment = 65535;
    const size_t size = m_file->size();
    if (size < c_endSize) return false;
    // Some tools pad their output, so there can be more behind the comment.
    const size_t tailSize = std::min(size, c_endSize + 2 * c_maxComment);
    std::vector<uint8_t> tail(tailSize);
    if (m_file->readAt(tail.data(), tailSize, size - tailSize) != ssize_t(tailSize)) return false;
    size_t pos = tailSize - c_endSize + 1;
    unsigned attempts = 8;
    bool empty = false;
    while (pos--) {
        if ((tail[pos] != 0x50) || (tail[pos + 1] != 0x4b) || (tail[pos + 2] != 5) || (tail[pos + 3] != 6)) continue;
        // The comment comes last and can hold anything, these four bytes included.
        const size_t behind = pos + c_endSize + (tail[pos + 20] | (tail[pos + 21] << 8));
        if (behind > tailSize) continue;
        if (std::any_of(tail.begin() + behind, tail.end(), [](uint8_t byte) { return byte != 0; })) continue;
        if (attempts-- == 0) break;
        m_files.clear();
        if (!readCentralDirectory(size - tailSize + pos)) continue;
        if (!m_files.empty()) return true;
        // Or this is in the comment of the actual one, further ahead.
        empty = true;
    }
    m_files.clear();
    return empty;
}

bool PCSX::ZipArchive::readCentralDirectory(size_t endPos) {
    static constexpr size_t c_locatorSize = 20;
    static constexpr size_t c_end64Size = 56;
    m_file->rSeek(endPos);
    EndOfCentralDirectory end;
    end.deserialize(m_file);
    uint64_t entries = end.get<Entries>();
    uint64_t directorySize = end.get<CentralDirectorySize>();
    uint64_t directoryOffset = end.get<CentralDirectoryOffset>();
    size_t directoryEnd = endPos;
    // Zip64 has another record in front of this one, with the same in 64 bits.
    if ((endPos >= c_locatorSize + c_end64Size) &&
        (m_file->readAt<uint32_t>(endPos - c_locatorSize) == c_endOfDirectory64Locator) &&
        (m_file->readAt<uint32_t>(endPos - c_locatorSize - c_end64Size) == c_endOfDirectory64)) {
        directoryEnd -= c_locatorSize + c_end64Size;
        entries = m_file->readAt<uint64_t>(directoryEnd + 32);
        directorySize = m_file->readAt<uint64_t>(directoryEnd + 40);
        directoryOffset = m_file->readAt<uint64_t>(directoryEnd + 48);
    }
    if (directorySize > directoryEnd || directoryOffset > directoryEnd - directorySize) return false;
    // Offsets are from the start of the archive, which can have something in front of it.
    const uint64_t base = directoryEnd - directorySize - directoryOffset;
    m_file->rSeek(base + directoryOffset);
    for (uint64_t i = 0; i < entries; i++) {
        if (m_file->rTell() >= ssize_t(directoryEnd)) return false;
        CentralDirectoryFileHeader header;
        header.deserialize(m_file);
        if (header.get<Signature>() != c_centralHeader) return false;
        CompressedFile fileInfo;
        fileInfo.name = m_file->readString(header.get<FilenameLength>());
        const std::string extra = m_file->readString(header.get<ExtraFieldLength>());
        m_file->skip(header.get<CommentLength>());
        fileInfo.header = header.get<RelativeOffsetOfLocalHeader>();
        fileInfo.size = header.get<UncompressedSize>();
        fileInfo.compressedSize = header.get<CompressedSize>();
        readZip64Extra(extra, fileInfo);
        fileInfo.header += base;
        fileInfo.method = header.get<CompressionMethod>();
        fileInfo.encrypted = header.get<GPFlag>() & 1;
        std::replace(fileInfo.name.begin(), fileInfo.name.end(), '\\', '/');
        m_files.push_back(std::move(fileInfo));
    }
    return true;
}

// Has the values which are 0xffffffff in the header, and only those, in this order.
void PCSX::ZipArchive::readZip64Extra(std::string_view extra, CompressedFile& fileInfo) {
    auto number = [](std::string_view bytes) {
        uint64_t ret = 0;
        for (size_t i = bytes.size(); i--;) ret = (ret << 8) | uint8_t(bytes[i]);
        return ret;
    };
    while (extra.size() >= 4) {
        const auto id = number(extra.substr(0, 2));
        auto data = extra.substr(4, number(extra.substr(2, 2)));
        extra.remove_prefix(4 + data.size());
        if (id != 1) continue;
        for (uint64_t* value : {&fileInfo.size, &fileInfo.compressedSize, &fileInfo.header}) {
            if (*value != 0xffffffff) continue;
            if (data.size() < 8) return;
            *value = number(data.substr(0, 8));
            data.remove_prefix(8);
        }
        return;
    }
}

bool PCSX::ZipArchive::readLocalHeaders() {
    m_file->rSeek(0);
    while (!m_file->eof()) {
        const size_t pos = m_file->rTell();
        switch (m_file->peek<uint32_t>()) {
            case c_localHeader: {
                CompressedFile fileInfo;
                LocalFileHeader header;
                header.deserialize(m_file);
                if (header.get<GPFlag>() & 8) return false;
                fileInfo.name = m_file->readString(header.get<FilenameLength>());
                m_file->skip(header.get<ExtraFieldLength>());
                fileInfo.header = pos;
                m_file->skip(header.get<CompressedSize>());
                fileInfo.size = header.get<UncompressedSize>();
                fileInfo.compressedSize = header.get<CompressedSize>();
                if ((fileInfo.size == 0xffffffff) && (fileInfo.compressedSize == 0xffffffff)) return false;
                fileInfo.method = header.get<CompressionMethod>();
                fileInfo.encrypted = header.get<GPFlag>() & 1;
                m_files.push_back(std::move(fileInfo));
                break;
            }
            case c_centralHeader:
            case c_endOfDirectory:
                return true;
            default:
                return false;
        }
    }
    return true;
}

void PCSX::ZipArchive::listFiles(std::function<bool(std::string_view)> walker) {
    for (auto& file : m_files) {
        if (!file.isDirectory()) {
            if (!walker(file.name)) return;
        }
    }
}

void PCSX::ZipArchive::listDirectories(std::function<bool(std::string_view)> walker) {
    for (auto& file : m_files) {
        if (file.isDirectory()) {
            if (!walker(std::string_view(file.name.c_str(), file.name.length() - 1))) return;
        }
    }
}

std::optional<PCSX::ZipArchive::Location> PCSX::ZipArchive::locate(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    auto found = m_index.find(path);
    if (found == m_index.end()) return {};
    auto& file = m_files[found->second];
    if (file.isDirectory() || file.encrypted || ((file.method != 0) && (file.method != 8))) return {};
    // Its name and extra field can differ from the ones in the directory.
    if (file.header >= m_file->size()) return {};
    m_file->rSeek(file.header);
    LocalFileHeader header;
    header.deserialize(m_file);
    if (header.get<Signature>() != c_localHeader) return {};
    const uint64_t offset = file.header + 30 + header.get<FilenameLength>() + header.get<ExtraFieldLength>();
    const uint64_t size = m_file->size();
    if ((offset > size) || (file.compressedSize > size - offset)) return {};
    if (file.size > uint64_t(std::numeric_limits<ptrdiff_t>::max())) return {};
    return Location{size_t(offset), size_t(file.compressedSize), size_t(file.size), file.method == 8};
}

PCSX::File* PCSX::ZipArchive::openFile(std::string path) {
    auto location = locate(path);
    if (!location) return new FailedFile();
    std::replace(path.begin(), path.end(), '\\', '/');
    const auto filename = archiveFilename() / pathFromBytes(path).relative_path();
    auto sub = new SubFile(m_file, location->offset, location->compressedSize);
    if (!location->deflated) {
        sub->setFilename(filename);
        return sub;
    }
    auto inflated = new ZReader(sub, location->size, ZReader::RAW);
    inflated->setFilename(filename);
    return inflated;
}

bool PCSX::ZipArchive::hasDirectory(std::string_view path) {
    return path.empty() || std::any_of(m_index.begin(), m_index.end(),
                                       [path](const auto& file) { return file.first.starts_with(path); });
}

std::optional<PCSX::MemberPath> PCSX::splitMemberPath(const std::filesystem::path& path) {
    std::error_code ec;
    for (auto parent = path.parent_path(); !parent.empty() && parent != parent.parent_path();
         parent = parent.parent_path()) {
        const auto status = std::filesystem::status(parent, ec);
        if (std::filesystem::is_directory(status)) return {};
        if (!std::filesystem::is_regular_file(status)) continue;
        return MemberPath{parent, normalName(path.lexically_relative(parent))};
    }
    return {};
}

PCSX::File* PCSX::openFileOrMember(const std::filesystem::path& path) {
    auto member = splitMemberPath(path);
    if (!member) return new PosixFile(path);
    ZipArchive archive(IO<File>(new PosixFile(member->archive)));
    if (archive.failed()) return new FailedFile();
    return archive.openFile(member->name);
}

PCSX::ArchiveDirectory::ArchiveDirectory(MemberPath path)
    : m_archive(IO<File>(new PosixFile(path.archive))), m_directory(std::move(path.name)) {
    if (m_directory == ".") m_directory.clear();
    if (!m_directory.empty() && !m_directory.ends_with('/')) m_directory += '/';
}

std::optional<PCSX::ArchiveDirectory> PCSX::ArchiveDirectory::open(const std::filesystem::path& path) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) return ArchiveDirectory({path, ""});
    if (auto member = splitMemberPath(path)) return ArchiveDirectory(std::move(*member));
    return {};
}

PCSX::File* PCSX::ArchiveDirectory::openFile(std::string name) {
    if (m_archive.failed()) return new FailedFile();
    std::replace(name.begin(), name.end(), '\\', '/');
    name.erase(0, name.find_first_not_of('/'));
    return m_archive.openFile(normalName(pathFromBytes(m_directory + name)));
}
