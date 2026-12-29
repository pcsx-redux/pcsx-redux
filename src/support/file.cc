/*

MIT License

Copyright (c) 2019 PCSX-Redux authors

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

#include "support/file.h"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>

#include "support/slice.h"
#include "support/windowswrapper.h"

std::filesystem::path PCSX::pathFromBytes(std::string_view bytes) {
#ifdef _WIN32
    if (bytes.empty()) return {};
    auto convert = [&bytes](UINT codePage, DWORD flags) -> std::wstring {
        int needed = MultiByteToWideChar(codePage, flags, bytes.data(), int(bytes.size()), nullptr, 0);
        if (needed <= 0) return {};
        std::wstring ret(needed, L'\0');
        MultiByteToWideChar(codePage, flags, bytes.data(), int(bytes.size()), ret.data(), needed);
        return ret;
    };
    auto wide = convert(CP_UTF8, MB_ERR_INVALID_CHARS);
    if (!wide.empty()) return wide;
    // Not CP_ACP, which our manifest turns into UTF-8.
    DWORD codePage = 0;
    GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                    reinterpret_cast<LPWSTR>(&codePage), sizeof(codePage) / sizeof(wchar_t));
    if ((codePage == 0) || (codePage == CP_UTF8)) codePage = 1252;
    return convert(codePage, 0);
#else
    return bytes;
#endif
}

std::optional<bool> PCSX::File::isEquivalent(PCSX::IO<PCSX::File> other) {
    if (other.holds(this)) return true;
    return std::nullopt;
}
std::optional<bool> PCSX::File::isEquivalent(std::filesystem::path) { return std::nullopt; }

std::optional<bool> PCSX::File::equivalentPaths(const std::filesystem::path &mine, const std::filesystem::path &other) {
    if (mine.empty() || other.empty()) return std::nullopt;
    std::error_code ec;
    auto mineStatus = std::filesystem::status(mine, ec);
    if (ec || !std::filesystem::exists(mineStatus)) return std::nullopt;
    auto otherStatus = std::filesystem::status(other, ec);
    if (otherStatus.type() == std::filesystem::file_type::not_found) return false;
    if (ec) return std::nullopt;
    bool equivalent = std::filesystem::equivalent(mine, other, ec);
    if (ec) return std::nullopt;
    if (equivalent) return true;
    // The open file may have been renamed, and something else put under its old name.
    return std::nullopt;
}

std::optional<bool> PCSX::PosixFile::isEquivalent(PCSX::IO<PCSX::File> other) {
    if (other.holds(this)) return true;
    if (failed() || !other) return std::nullopt;
    auto mine = identity();
    auto theirs = other->identity();
    if (mine && theirs) return *mine == *theirs;
    return other->isEquivalent(m_filename);
}

std::optional<bool> PCSX::PosixFile::isEquivalent(std::filesystem::path path) {
    if (failed()) return std::nullopt;
#if !defined(_WIN32)
    if (auto mine = identity()) {
        if (path.empty()) return std::nullopt;
        struct stat st;
        if (::stat(path.c_str(), &st) == 0) return *mine == Identity{uint64_t(st.st_dev), uint64_t(st.st_ino)};
        if ((errno == ENOENT) || (errno == ENOTDIR)) return false;
        return std::nullopt;
    }
#endif
    return equivalentPaths(m_filename, path);
}

// The CRT's fstat has no file index on Windows, so the path is all there is to compare there.
std::optional<PCSX::File::Identity> PCSX::PosixFile::identity() {
#if defined(_WIN32)
    return std::nullopt;
#else
    if (failed()) return std::nullopt;
    struct stat st;
    if (fstat(fileno(m_handle), &st) != 0) return std::nullopt;
    return Identity{uint64_t(st.st_dev), uint64_t(st.st_ino)};
#endif
}

uint8_t PCSX::BufferFile::m_internalBuffer = 0;

PCSX::BufferFile::BufferFile(void *data, size_t size) : File(RO_SEEKABLE) {
    m_data = reinterpret_cast<uint8_t *>(data);
    m_size = size;
}

PCSX::BufferFile::BufferFile(void *data, size_t size, FileOps::ReadWrite) : File(RW_SEEKABLE) {
    m_data = reinterpret_cast<uint8_t *>(malloc(size));
    if (m_data == nullptr) throw std::runtime_error("Out of memory");
    memcpy(m_data, data, size);
    m_size = m_allocSize = size;
    m_owned = true;
}

PCSX::BufferFile::BufferFile(void *data, size_t size, Acquire) : File(RW_SEEKABLE) {
    m_data = reinterpret_cast<uint8_t *>(data);
    m_size = m_allocSize = size;
    m_owned = true;
}

PCSX::BufferFile::BufferFile(void *data, size_t size, Borrow) : File(RW_SEEKABLE) {
    m_data = reinterpret_cast<uint8_t *>(data);
    m_size = size;
    m_owned = false;
}

PCSX::BufferFile::BufferFile() : File(RO_SEEKABLE) {
    m_data = &m_internalBuffer;
    m_size = 1;
}

PCSX::BufferFile::BufferFile(FileOps::ReadWrite) : File(RW_SEEKABLE) {
    m_data = nullptr;
    m_owned = true;
}

PCSX::BufferFile::BufferFile(Slice &&slice) : File(RO_SEEKABLE), m_slice(std::move(slice)) {
    m_data = const_cast<uint8_t *>(m_slice.data<uint8_t>());
    m_size = m_slice.size();
}

void PCSX::BufferFile::closeInternal() {
    if (m_owned) free(m_data);
    m_owned = true;
    m_data = nullptr;
    m_size = 0;
    m_ptrR = 0;
    m_ptrW = 0;
}

size_t PCSX::File::seekTarget(size_t current, size_t size, ssize_t pos, int wheel, size_t limit) {
    size_t base;
    switch (wheel) {
        case SEEK_SET:
            base = 0;
            break;
        case SEEK_CUR:
            base = current;
            break;
        case SEEK_END:
            base = size;
            break;
        default:
            return current;
    }
    size_t target;
    if (pos < 0) {
        size_t back = size_t(-(pos + 1)) + 1;
        target = back > base ? 0 : base - back;
    } else {
        target = size_t(pos) > limit - std::min(base, limit) ? limit : base + size_t(pos);
    }
    return std::min(target, limit);
}

ssize_t PCSX::BufferFile::rSeek(ssize_t pos, int wheel) {
    m_ptrR = seekTarget(m_ptrR, m_size, pos, wheel, m_size);
    return m_ptrR;
}

ssize_t PCSX::BufferFile::wSeek(ssize_t pos, int wheel) {
    m_ptrW = seekTarget(m_ptrW, m_size, pos, wheel, c_unboundedSeek);
    return m_ptrW;
}

ssize_t PCSX::BufferFile::read(void *dest, size_t size) {
    size = std::min(m_size - m_ptrR, size);
    if (size == 0) return -1;
    memcpy(dest, m_data + m_ptrR, size);
    m_ptrR += size;
    return size;
}

ssize_t PCSX::BufferFile::write(const void *src, size_t size) {
    if (!writable()) return -1;
    size_t newSize = m_ptrW + size;
    if (newSize > m_size) {
        m_size = newSize;
    }
    if (newSize > m_allocSize) {
        static_assert((sizeof(newSize) == 4) || (sizeof(newSize) == 8));
        newSize--;
        newSize |= newSize >> 1;
        newSize |= newSize >> 2;
        newSize |= newSize >> 4;
        newSize |= newSize >> 8;
        newSize |= newSize >> 16;
        if (sizeof(newSize) == 8) newSize |= newSize >> 32;
        newSize++;
        // TODO: maybe cap the power-of-two increase..?
        m_data = reinterpret_cast<uint8_t *>(realloc(m_data, newSize));
        if (m_data == nullptr) throw std::runtime_error("Out of memory");
        m_allocSize = newSize;
    }

    memcpy(m_data + m_ptrW, src, size);
    m_ptrW += size;
    return size;
}

bool PCSX::BufferFile::eof() { return m_size == m_ptrR; }

PCSX::File *PCSX::BufferFile::dup() {
    if (m_owned && !writable()) {
        return new BufferFile(m_data, m_size);
    } else {
        return new BufferFile(m_data, m_size, FileOps::READWRITE);
    }
}

PCSX::Slice PCSX::BufferFile::borrow(size_t offset) {
    Slice ret;
    ret.borrow(m_data + offset, m_size - offset);
    return ret;
}

void PCSX::PosixFile::closeInternal() {
    if (m_handle) {
        fclose(m_handle);
        m_handle = nullptr;
    }
}

#if defined(_WIN32) && defined(UNICODE)
static FILE *openwrapper(const char *filename, const wchar_t *mode) {
    int needed = MultiByteToWideChar(CP_UTF8, 0, filename, -1, NULL, 0);
    if (needed <= 0) return nullptr;
    LPWSTR str = (LPWSTR)_malloca(needed * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, filename, -1, str, needed);
    FILE *ret = _wfopen(str, mode);
    _freea(str);
    return ret;
}

PCSX::PosixFile::PosixFile(const char *filename) : File(RO_SEEKABLE), m_filename(filename) {
    m_handle = openwrapper(filename, L"rb");
}

PCSX::PosixFile::PosixFile(const char *filename, FileOps::Create) : File(RW_SEEKABLE), m_filename(filename) {
    m_handle = openwrapper(filename, L"ab+");
}

PCSX::PosixFile::PosixFile(const char *filename, FileOps::Truncate) : File(RW_SEEKABLE), m_filename(filename) {
    m_handle = openwrapper(filename, L"wb+");
}

PCSX::PosixFile::PosixFile(const char *filename, FileOps::ReadWrite) : File(RW_SEEKABLE), m_filename(filename) {
    m_handle = openwrapper(filename, L"rb+");
}
#else  // !Windows || !UNICODE
PCSX::PosixFile::PosixFile(const char *filename) : File(RO_SEEKABLE), m_filename(filename) {
    m_handle = fopen(filename, "rb");
}
PCSX::PosixFile::PosixFile(const char *filename, FileOps::Create) : File(RW_SEEKABLE), m_filename(filename) {
    m_handle = fopen(filename, "ab+");
}
PCSX::PosixFile::PosixFile(const char *filename, FileOps::Truncate) : File(RW_SEEKABLE), m_filename(filename) {
    m_handle = fopen(filename, "wb+");
}
PCSX::PosixFile::PosixFile(const char *filename, FileOps::ReadWrite) : File(RW_SEEKABLE), m_filename(filename) {
    m_handle = fopen(filename, "rb+");
}
#endif

// A long is 32 bits on Windows, so fseek and ftell stop at 2GB there.
int PCSX::PosixFile::seekHandle(int64_t pos, int wheel) {
#ifdef _WIN32
    return _fseeki64(m_handle, pos, wheel);
#else
    return fseek(m_handle, pos, wheel);
#endif
}

int64_t PCSX::PosixFile::tellHandle() {
#ifdef _WIN32
    return _ftelli64(m_handle);
#else
    return ftell(m_handle);
#endif
}

ssize_t PCSX::PosixFile::rSeek(ssize_t pos, int wheel) {
    if (failed()) throw std::runtime_error("Invalid file");
    ssize_t ret = 0;
    switch (wheel) {
        case SEEK_SET:
        case SEEK_END:
            ret = seekHandle(pos, wheel);
            break;
        case SEEK_CUR:
            ret = seekHandle(pos + m_ptrR, SEEK_SET);
            break;
    }
    if (ret < 0) throw std::runtime_error("Error seeking file...");
    m_ptrR = tellHandle();
    m_atReadPtr = true;
    return m_ptrR;
}

ssize_t PCSX::PosixFile::wSeek(ssize_t pos, int wheel) {
    if (failed()) throw std::runtime_error("Invalid file");
    ssize_t ret = 0;
    switch (wheel) {
        case SEEK_SET:
        case SEEK_END:
            ret = seekHandle(pos, wheel);
            break;
        case SEEK_CUR:
            ret = seekHandle(pos + m_ptrW, SEEK_SET);
            break;
    }
    if (ret < 0) throw std::runtime_error("Error seeking file...");
    m_ptrW = tellHandle();
    m_atReadPtr = false;
    return m_ptrW;
}

size_t PCSX::PosixFile::size() {
    if (failed()) throw std::runtime_error("Invalid file");
    ssize_t ret = seekHandle(0, SEEK_END);
    if (ret < 0) throw std::runtime_error("Can't seek file...");
    m_atReadPtr = false;
    return tellHandle();
}

ssize_t PCSX::PosixFile::read(void *dest, size_t size) {
    if (failed()) throw std::runtime_error("Invalid file");
    if (feof(m_handle)) return -1;
    ssize_t ret = seekHandle(m_ptrR, SEEK_SET);
    if (ret < 0) throw std::runtime_error("Error seeking file...");
    ret = fread(dest, 1, size, m_handle);
    if (ret < 0) throw std::runtime_error("Error reading file...");
    m_ptrR += ret;
    m_atReadPtr = true;
    return ret;
}

ssize_t PCSX::PosixFile::write(const void *src, size_t size) {
    if (failed()) throw std::runtime_error("Invalid file");
    ssize_t ret = seekHandle(m_ptrW, SEEK_SET);
    if (ret < 0) throw std::runtime_error("Error seeking file...");
    ret = fwrite(src, 1, size, m_handle);
    m_atReadPtr = false;
    if (ret < 0) throw std::runtime_error("Error writing file...");
    if (size_t(ret) != size) m_writeFailed = true;
    m_ptrW += ret;
    return ret;
}

int PCSX::PosixFile::closeChecked() {
    if (!m_handle) {
        close();
        return -1;
    }
    bool bad = m_writeFailed || ferror(m_handle);
    if (fclose(m_handle) != 0) bad = true;
    m_handle = nullptr;
    close();
    return bad ? -1 : 0;
}

ssize_t PCSX::SubFile::rSeek(ssize_t pos, int wheel) {
    m_ptrR = seekTarget(m_ptrR, m_size, pos, wheel, m_size);
    return m_ptrR;
}

ssize_t PCSX::SubFile::read(void *dest, size_t size) {
    ssize_t ret = readAt(dest, size, m_ptrR);
    if (ret < 0) return ret;
    m_ptrR += ret;
    if ((m_ptrR < 0) || (m_ptrR > m_size)) {
        throw std::runtime_error("SubFile pointer got out of bound - shouldn't happen");
    }
    return ret;
}

ssize_t PCSX::SubFile::readAt(void *dest, size_t size, size_t ptr) {
    ssize_t excess = size + ptr - m_size;
    if (excess > 0) {
        if (excess > size) {
            return -1;
        }
        size -= excess;
    }
    return m_file->readAt(dest, size, ptr + m_start);
}

ssize_t PCSX::SubFile::wSeek(ssize_t pos, int wheel) {
    m_ptrW = seekTarget(m_ptrW, m_size, pos, wheel, m_size);
    return m_ptrW;
}

ssize_t PCSX::SubFile::write(const void *src, size_t size) {
    ssize_t ret = writeAt(src, size, m_ptrW);
    if (ret < 0) return ret;
    m_ptrW += ret;
    if ((m_ptrW < 0) || (m_ptrW > m_size)) {
        throw std::runtime_error("SubFile write pointer got out of bound - shouldn't happen");
    }
    return ret;
}

ssize_t PCSX::SubFile::writeAt(const void *src, size_t size, size_t ptr) {
    ssize_t excess = size + ptr - m_size;
    if (excess > 0) {
        if (excess > size) {
            return -1;
        }
        size -= excess;
    }
    return m_file->writeAt(src, size, ptr + m_start);
}

ssize_t PCSX::Fifo::read(void *dest_, size_t size) {
    if (size == 0) return 0;
    uint8_t *dest = static_cast<uint8_t *>(dest_);
    ssize_t ret = 0;
    while (size != 0) {
        if (m_slices.empty()) {
            return ret == 0 ? -1 : ret;
        }
        Slice &slice = m_slices.front();
        auto tocopy = std::min(size, slice.size() - m_ptrR);
        memcpy(dest + ret, slice.data<uint8_t>() + m_ptrR, tocopy);
        size -= tocopy;
        ret += tocopy;
        m_size -= tocopy;
        m_ptrR += tocopy;
        if (slice.size() == m_ptrR) {
            m_slices.pop_front();
            m_ptrR = 0;
        }
    }

    return ret;
}
