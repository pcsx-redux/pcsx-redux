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

#include "support/zip.h"

#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"
#include "support/file.h"
#include "support/zfile.h"
#include "tests/core/make-zip.h"

namespace {

using namespace PCSX;
using PCSX::Tests::makeZip;

std::string contentsOf(ZipArchive& archive, const std::string& name) {
    IO<File> file(archive.openFile(name));
    if (file->failed()) return "failed";
    return file->readString(file->size());
}

std::vector<std::string> names(ZipArchive& archive) {
    std::vector<std::string> ret;
    archive.listAllFiles([&ret](std::string_view name) { ret.emplace_back(name); });
    return ret;
}

}  // namespace

TEST(ZipArchive, StoredAndDeflated) {
    const std::string text(5000, 'x');
    ZipArchive archive(makeZip({{"a.txt", "first"}, {"dir/", ""}, {"dir/b.txt", text, true}}));
    ASSERT_FALSE(archive.failed());
    EXPECT_EQ(names(archive), (std::vector<std::string>{"a.txt", "dir/b.txt"}));
    EXPECT_EQ(contentsOf(archive, "a.txt"), "first");
    EXPECT_EQ(contentsOf(archive, "dir/b.txt"), text);
    EXPECT_EQ(contentsOf(archive, "dir\\b.txt"), text);
    EXPECT_EQ(contentsOf(archive, "c.txt"), "failed");
}

// Goes back and forth without decompressing anything twice, which a source that fails after one pass shows.
TEST(ZipArchive, AnyOrder) {
    std::string text;
    for (unsigned i = 0; text.size() < 300000; i++) text += std::to_string(i * i) + ' ';
    IO<File> zip = makeZip({{"a.txt", text, true}});
    ZipArchive archive(zip);
    IO<File> member(archive.openFile("a.txt"));
    IO<File> cache(new ZCache(member.asA<ZReader>()));
    ASSERT_EQ(cache->size(), text.size());
    EXPECT_EQ(cache->readStringAt(10, 65530), text.substr(65530, 10));
    EXPECT_EQ(member->rTell(), 2 * 65536);
    EXPECT_EQ(cache->readStringAt(text.size(), 0), text);
    // Only what is kept can still come out now.
    zip->wSeek(0, SEEK_SET);
    zip->writeString(std::string(zip->size(), '\xff'));
    EXPECT_EQ(cache->readStringAt(200000, 1), text.substr(1, 200000));
    cache->rSeek(-5, SEEK_END);
    char last[10];
    EXPECT_EQ(cache->read(last, sizeof(last)), 5);
    EXPECT_EQ(cache->read(last, sizeof(last)), 0);
}

TEST(ZipArchive, DamagedMember) {
    std::string text;
    for (unsigned i = 0; text.size() < 300000; i++) text += std::to_string(i * i) + ' ';
    IO<File> zip = makeZip({{"a.txt", text, true}});
    zip->writeStringAt(std::string(1000, '\xff'), zip->size() / 2);
    ZipArchive archive(zip);
    IO<File> member(archive.openFile("a.txt"));
    IO<File> cache(new ZCache(member.asA<ZReader>()));
    EXPECT_EQ(cache->readStringAt(65536, 0), text.substr(0, 65536));
    std::string all(text.size(), '\0');
    EXPECT_LT(cache->read(all.data(), all.size()), ssize_t(text.size()));
    EXPECT_LE(cache->read(all.data(), all.size()), 0);
}

TEST(ZipArchive, NamesWithSomethingInFront) {
    ZipArchive archive(makeZip({{"./a.txt", "dot"}, {"/b.txt", "slash"}, {"./c.txt", "dot"}, {"c.txt", "plain"}}));
    ASSERT_FALSE(archive.failed());
    EXPECT_EQ(contentsOf(archive, "a.txt"), "dot");
    EXPECT_EQ(contentsOf(archive, "./a.txt"), "dot");
    EXPECT_EQ(contentsOf(archive, "b.txt"), "slash");
    EXPECT_EQ(contentsOf(archive, "c.txt"), "plain");
}

TEST(ZipArchive, Directories) {
    auto zip = makeZip(
        {{"a/", ""}, {"b/c/one.txt", "one"}, {"./d/two.txt", "two"}, {"top.txt", "top"}, {"e//./f.txt", "odd"}});
    ZipArchive archive(zip);
    EXPECT_EQ(contentsOf(archive, "e/f.txt"), "odd");
    for (auto name : {"", "a/", "b/", "b/c/", "d/", "e/"}) EXPECT_TRUE(archive.hasDirectory(name)) << name;
    for (auto name : {"c/", "top.txt/", "b/c/one.txt/"}) EXPECT_FALSE(archive.hasDirectory(name)) << name;
    EXPECT_EQ(contentsOf(archive, "a/"), "failed");

    const auto path = std::filesystem::temp_directory_path() / "zip-directories.zip";
    IO<File>(new PosixFile(path, FileOps::TRUNCATE))->writeString(zip->readStringAt(zip->size(), 0));
    auto read = [](const std::filesystem::path& base, const char* name) -> std::string {
        auto directory = ArchiveDirectory::open(base);
        if (!directory) return "not in an archive";
        if (!directory->exists()) return "no directory";
        IO<File> file(directory->openFile(name));
        return file->failed() ? "failed" : file->readString(file->size());
    };
    for (auto base : {path, path / "", path / ".", path / "b" / ".."}) {
        EXPECT_EQ(read(base, "top.txt"), "top") << base;
        EXPECT_EQ(read(base, "/b/../b/c/one.txt"), "one") << base;
        EXPECT_EQ(read(base, "b\\c\\one.txt"), "one") << base;
        EXPECT_EQ(read(base, "../zip-directories.zip"), "failed") << base;
        EXPECT_EQ(read(base, "b"), "failed") << base;
        EXPECT_EQ(read(base, ""), "failed") << base;
    }
    EXPECT_EQ(read(path / "b", "c/one.txt"), "one");
    EXPECT_EQ(read(path / "d", "two.txt"), "two");
    EXPECT_EQ(read(path / "d" / "", "../top.txt"), "top");
    EXPECT_EQ(read(path / "e", "f.txt"), "odd");
    EXPECT_EQ(read(path / "f", "two.txt"), "no directory");
    EXPECT_EQ(read(path.parent_path(), "two.txt"), "not in an archive");
    zip = makeZip({});
    IO<File>(new PosixFile(path, FileOps::TRUNCATE))->writeString(zip->readStringAt(zip->size(), 0));
    EXPECT_EQ(read(path, "top.txt"), "failed");
    IO<File>(new PosixFile(path, FileOps::TRUNCATE))->writeString("no zip");
    EXPECT_EQ(read(path, "top.txt"), "no directory");
    std::filesystem::remove(path);
    ZipArchive missing(IO<File>(new PosixFile(path)));
    EXPECT_TRUE(missing.failed());
}

TEST(ZipArchive, SizesOnlyInTheDirectory) {
    ZipArchive archive(makeZip({{"a.txt", "streamed text", true, true}, {"b.txt", "stored", false, true}}));
    ASSERT_FALSE(archive.failed());
    EXPECT_EQ(contentsOf(archive, "a.txt"), "streamed text");
    EXPECT_EQ(contentsOf(archive, "b.txt"), "stored");
}

TEST(ZipArchive, SomethingInFrontAndAComment) {
    // The comment has the signature of the end record in it.
    ZipArchive archive(makeZip({{"a.txt", "text"}}, "#!/bin/sh\n", "not the end: PK\5\6 but this is, or not at all"));
    ASSERT_FALSE(archive.failed());
    EXPECT_EQ(contentsOf(archive, "a.txt"), "text");
}

// A whole end record in the comment, of an archive with nothing in it.
TEST(ZipArchive, EndRecordInTheComment) {
    const std::string end = "PK\5\6" + std::string(18, '\0');
    ZipArchive archive(makeZip({{"a.txt", "text"}}, "", "comment " + end));
    ASSERT_FALSE(archive.failed());
    EXPECT_EQ(contentsOf(archive, "a.txt"), "text");
    ZipArchive empty(makeZip({}));
    EXPECT_FALSE(empty.failed());
    EXPECT_TRUE(names(empty).empty());
}

// The name it has comes first.
TEST(ZipArchive, NormalFormOfNames) {
    ZipArchive archive(makeZip({{"./dir/a.txt", "a"}, {"./b.txt", "dot"}, {"b.txt", "plain"}, {"/c.txt", "c"}}));
    EXPECT_EQ(contentsOf(archive, "./dir/a.txt"), "a");
    EXPECT_EQ(contentsOf(archive, "dir/a.txt"), "a");
    EXPECT_EQ(contentsOf(archive, "./b.txt"), "dot");
    EXPECT_EQ(contentsOf(archive, "b.txt"), "plain");
    EXPECT_EQ(contentsOf(archive, "c.txt"), "c");
    // In the archive, and not at the root of the disk.
    IO<File> file(archive.openFile("/c.txt"));
    EXPECT_EQ(file->filename(), archive.archiveFilename() / "c.txt");
}

// Written by "cat file | zip archive.zip -", for one: another end record with the same in 64 bits, and an extra
// field with the sizes. Then padded, as tar does.
TEST(ZipArchive, Zip64AndPadding) {
    IO<File> plain = makeZip({{"a.txt", "hello"}});
    const std::string zip = plain->readStringAt(plain->size(), 0);
    const size_t end = zip.size() - 22;
    const size_t directory = end - 46 - 5;
    auto number = [](uint64_t value, unsigned size) {
        std::string ret;
        for (unsigned i = 0; i < size; i++) ret += char(value >> (i * 8));
        return ret;
    };
    const std::string extra = number(1, 2) + number(16, 2) + number(5, 8) + number(5, 8);
    std::string entry = zip.substr(directory, end - directory);
    entry.replace(20, 8, std::string(8, '\xff'));
    entry.replace(30, 2, number(extra.size(), 2));
    entry += extra;
    std::string record = "PK\6\6" + number(44, 8) + number(45, 2) + number(45, 2) + std::string(8, '\0') +
                         number(1, 8) + number(1, 8) + number(entry.size(), 8) + number(directory, 8);
    std::string locator = "PK\6\7" + std::string(4, '\0') + number(directory + entry.size(), 8) + number(1, 4);
    for (bool escaped : {false, true}) {
        std::string last = zip.substr(end);
        last.replace(12, 4, number(entry.size(), 4));
        if (escaped) last.replace(8, 12, std::string(12, '\xff'));
        const std::string whole = zip.substr(0, directory) + entry + record + locator + last + std::string(10000, '\0');
        IO<File> file(new BufferFile(FileOps::READWRITE));
        file->writeString(whole);
        ZipArchive archive(file);
        ASSERT_FALSE(archive.failed());
        IO<File> member(archive.openFile("a.txt"));
        ASSERT_FALSE(member->failed());
        EXPECT_EQ(member->readString(member->size()), "hello");
    }
}

// Cut short, with a whole archive as one of its members: the directory of that one isn't the one to read.
TEST(ZipArchive, ArchiveInACutArchive) {
    IO<File> inner = makeZip({{"inner.txt", "hello"}});
    IO<File> file = makeZip({{"a.txt", "a"}, {"inner.zip", inner->readStringAt(inner->size(), 0)}, {"z.txt", "z"}});
    IO<File> cut(new SubFile(file, 0, file->size() - 10));
    ZipArchive archive(cut);
    EXPECT_EQ(names(archive), (std::vector<std::string>{"a.txt", "inner.zip", "z.txt"}));
}

// One member nothing can be done with doesn't take the others with it.
TEST(ZipArchive, UnreadableMembers) {
    ZipArchive archive(makeZip(
        {{"secret.txt", "text", false, false, 1}, {"bzip2.txt", "text", false, false, 0, 12}, {"a.txt", "text"}}));
    ASSERT_FALSE(archive.failed());
    EXPECT_EQ(contentsOf(archive, "secret.txt"), "failed");
    EXPECT_EQ(contentsOf(archive, "bzip2.txt"), "failed");
    EXPECT_EQ(contentsOf(archive, "a.txt"), "text");
}

TEST(ZipArchive, WithoutADirectory) {
    IO<File> whole = makeZip({{"a.txt", "text"}, {"b.txt", "more text", true}});
    // Cut in the directory: the local headers still tell where everything is.
    ZipArchive archive(new SubFile(whole, 0, whole->size() - 22));
    ASSERT_FALSE(archive.failed());
    EXPECT_EQ(contentsOf(archive, "a.txt"), "text");
    EXPECT_EQ(contentsOf(archive, "b.txt"), "more text");
}

TEST(ZipArchive, NotOne) {
    IO<File> file(new BufferFile(FileOps::READWRITE));
    file->writeString("This is not a zip file, but it is longer than an end of central directory record.");
    ZipArchive archive(file);
    EXPECT_TRUE(archive.failed());
}
