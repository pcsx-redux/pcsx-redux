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

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

#include "gtest/gtest.h"
#include "support/file.h"
#include "support/uvfile.h"
#include "support/zfile.h"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

using namespace PCSX;

namespace {

class IsEquivalent : public ::testing::Test {
  protected:
    void SetUp() override {
        m_dir = std::filesystem::temp_directory_path() / ("pcsx-redux-isequivalent-" + std::to_string(::getpid()));
        std::filesystem::remove_all(m_dir);
        std::filesystem::create_directories(m_dir);
        m_source = m_dir / "source.bin";
        m_other = m_dir / "other.bin";
        writeFile(m_source, "source");
        writeFile(m_other, "other");
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
    }
    static void writeFile(const std::filesystem::path& path, const std::string& contents) {
        IO<File> file(new PosixFile(path, FileOps::TRUNCATE));
        file->write(contents.data(), contents.size());
        file->close();
    }
    std::filesystem::path m_dir, m_source, m_other;
};

// Without a file index, a PosixFile on Windows can only tell a different name apart by
// declining to answer.
#if defined(_WIN32)
const std::optional<bool> c_posixElsewhere = std::nullopt;
#else
const std::optional<bool> c_posixElsewhere = false;
#endif

}  // namespace

TEST_F(IsEquivalent, SamePath) {
    IO<File> posix(new PosixFile(m_source));
    EXPECT_EQ(posix->isEquivalent(m_source), std::optional<bool>(true));
    UvThreadOp::UvThread uvThread;
    IO<File> uv(new UvFile(m_source));
    EXPECT_EQ(uv->isEquivalent(m_source), std::optional<bool>(true));
    EXPECT_EQ(posix->isEquivalent(uv), std::optional<bool>(true));
    EXPECT_EQ(uv->isEquivalent(posix), std::optional<bool>(true));
}

TEST_F(IsEquivalent, HardLink) {
    auto link = m_dir / "hardlink.bin";
    std::error_code ec;
    std::filesystem::create_hard_link(m_source, link, ec);
    if (ec) GTEST_SKIP() << "cannot create a hard link here: " << ec.message();
    IO<File> posix(new PosixFile(m_source));
    EXPECT_EQ(posix->isEquivalent(link), std::optional<bool>(true));
    IO<File> linked(new PosixFile(link));
    EXPECT_EQ(posix->isEquivalent(linked), std::optional<bool>(true));
}

TEST_F(IsEquivalent, Symlink) {
    auto link = m_dir / "symlink.bin";
    std::error_code ec;
    std::filesystem::create_symlink(m_source, link, ec);
    if (ec) GTEST_SKIP() << "cannot create a symlink here: " << ec.message();
    IO<File> posix(new PosixFile(m_source));
    EXPECT_EQ(posix->isEquivalent(link), std::optional<bool>(true));
    IO<File> viaLink(new PosixFile(link));
    EXPECT_EQ(viaLink->isEquivalent(m_source), std::optional<bool>(true));
}

TEST_F(IsEquivalent, DifferentFiles) {
    IO<File> posix(new PosixFile(m_source));
    EXPECT_EQ(posix->isEquivalent(m_other), c_posixElsewhere);
    IO<File> other(new PosixFile(m_other));
    EXPECT_EQ(posix->isEquivalent(other), c_posixElsewhere);
    UvThreadOp::UvThread uvThread;
    IO<File> uv(new UvFile(m_source));
    EXPECT_EQ(uv->isEquivalent(m_other), std::optional<bool>(false));
}

TEST_F(IsEquivalent, MissingDestinationIsNotTheSource) {
    IO<File> posix(new PosixFile(m_source));
    EXPECT_EQ(posix->isEquivalent(m_dir / "does-not-exist.bin"), std::optional<bool>(false));
}

TEST_F(IsEquivalent, FollowsTheOpenFileThroughARename) {
    UvThreadOp::UvThread uvThread;
    IO<File> uv(new UvFile(m_source));
    IO<File> posix(new PosixFile(m_source));
    auto renamed = m_dir / "renamed.bin";
    std::error_code ec;
    std::filesystem::rename(m_source, renamed, ec);
    if (ec) GTEST_SKIP() << "cannot rename an open file here: " << ec.message();
    EXPECT_EQ(uv->isEquivalent(renamed), std::optional<bool>(true));
    EXPECT_EQ(uv->isEquivalent(m_source), std::optional<bool>(false));
    writeFile(m_source, "a new file under the old name");
    EXPECT_EQ(uv->isEquivalent(m_source), std::optional<bool>(false));
    EXPECT_EQ(uv->isEquivalent(posix), std::optional<bool>(true));
#if !defined(_WIN32)
    EXPECT_EQ(posix->isEquivalent(renamed), std::optional<bool>(true));
    EXPECT_EQ(posix->isEquivalent(m_source), std::optional<bool>(false));
#endif
}

TEST_F(IsEquivalent, SubFileOverSource) {
    IO<File> source(new PosixFile(m_source));
    IO<File> sub(new SubFile(source, 1, 2));
    EXPECT_EQ(sub->isEquivalent(m_source), std::optional<bool>(true));
    EXPECT_EQ(sub->isEquivalent(m_other), c_posixElsewhere);
    EXPECT_EQ(sub->isEquivalent(source), std::optional<bool>(true));
    EXPECT_EQ(source->isEquivalent(sub), std::optional<bool>(true));
    IO<File> other(new PosixFile(m_other));
    EXPECT_EQ(sub->isEquivalent(other), c_posixElsewhere);
}

TEST_F(IsEquivalent, ZReaderOverSource) {
    IO<File> source(new PosixFile(m_source));
    IO<File> z(new ZReader(source));
    EXPECT_EQ(z->isEquivalent(m_source), std::optional<bool>(true));
    EXPECT_EQ(z->isEquivalent(m_other), c_posixElsewhere);
}

TEST_F(IsEquivalent, OwnedBufferIsNoPath) {
    IO<File> buffer(new BufferFile(FileOps::READWRITE));
    EXPECT_EQ(buffer->isEquivalent(m_source), std::optional<bool>(false));
    EXPECT_EQ(buffer->isEquivalent(buffer), std::optional<bool>(true));
    IO<File> sub(new SubFile(buffer, 0, 0));
    EXPECT_EQ(sub->isEquivalent(buffer), std::optional<bool>(true));
}

TEST_F(IsEquivalent, UnknownStaysUnknown) {
    IO<File> failed(new FailedFile());
    EXPECT_EQ(failed->isEquivalent(m_source), std::nullopt);
    IO<File> notOpened(new PosixFile(m_dir / "does-not-exist.bin"));
    EXPECT_EQ(notOpened->isEquivalent(m_source), std::nullopt);
    IO<File> buffer(new BufferFile(FileOps::READWRITE));
    IO<File> other(new BufferFile(FileOps::READWRITE));
    EXPECT_EQ(buffer->isEquivalent(other), std::nullopt);
}
