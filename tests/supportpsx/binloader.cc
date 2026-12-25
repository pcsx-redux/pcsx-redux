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

#include "supportpsx/binloader.h"

#include <stdint.h>
#include <string.h>
#include <zlib.h>

#include <filesystem>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "elfio/elfio.hpp"
#include "gtest/gtest.h"
#include "support/file.h"
#include "support/mem4g.h"
#include "support/zip.h"
#include "tests/core/make-zip.h"

namespace {

void put32(std::vector<uint8_t>& out, uint32_t value) {
    for (unsigned i = 0; i < 4; i++) out.push_back(value >> (i * 8));
}

std::vector<uint8_t> makePSEXE(uint32_t addr, uint32_t declared, uint32_t bodySize) {
    std::vector<uint8_t> exe;
    for (char c : std::string_view("PS-X EXE")) exe.push_back(c);
    exe.resize(0x10);
    put32(exe, addr);
    put32(exe, 0);
    put32(exe, addr);
    put32(exe, declared);
    exe.resize(2048);
    exe.resize(2048 + bodySize, 0x55);
    return exe;
}

std::vector<uint8_t> makePSF(uint32_t addr, std::string_view tags) {
    const auto exe = makePSEXE(addr, 0x800, 0x800);
    uLongf packedSize = compressBound(exe.size());
    std::vector<uint8_t> packed(packedSize);
    EXPECT_EQ(compress(packed.data(), &packedSize, exe.data(), exe.size()), Z_OK);
    std::vector<uint8_t> psf;
    put32(psf, 0x01465350);
    put32(psf, 0);
    put32(psf, packedSize);
    put32(psf, 0);
    psf.insert(psf.end(), packed.begin(), packed.begin() + packedSize);
    for (char c : std::string_view("[TAG]")) psf.push_back(c);
    for (char c : tags) psf.push_back(c);
    return psf;
}

// Sets the pc, then has a load record of `declared` bytes holding `present` of them.
std::vector<uint8_t> makeCPE(uint32_t addr, uint32_t declared, uint32_t present, bool end) {
    std::vector<uint8_t> cpe = {'C', 'P', 'E', 1, 8, 0, 3, 0x90, 0};
    put32(cpe, addr);
    cpe.push_back(1);
    put32(cpe, addr);
    put32(cpe, declared);
    cpe.resize(cpe.size() + present, 0x55);
    if (end) cpe.push_back(0);
    return cpe;
}

struct Loaded {
    bool success;
    PCSX::BinaryLoader::Info info;
    PCSX::IO<PCSX::Mem4G> memory;
    std::string errors;
};

Loaded load(PCSX::IO<PCSX::File> file) {
    Loaded ret;
    ret.memory.setFile(new PCSX::Mem4G());
    std::map<uint32_t, std::string> symbols;
    testing::internal::CaptureStderr();
    ret.success = PCSX::BinaryLoader::load(file, ret.memory.asA<PCSX::File>(), ret.info, symbols);
    ret.errors = testing::internal::GetCapturedStderr();
    return ret;
}

Loaded load(std::vector<uint8_t> data) { return load(new PCSX::BufferFile(data.data(), data.size())); }

// A directory for the files of a PSF and its libraries.
class BinaryLoaderPSF : public testing::Test {
  protected:
    void SetUp() override {
        m_dir = std::filesystem::temp_directory_path() /
                (std::string("binloader-") + testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::create_directories(m_dir);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
    }
    void write(const char* name, const std::vector<uint8_t>& data) {
        PCSX::IO<PCSX::File> out(new PCSX::PosixFile(m_dir / name, PCSX::FileOps::TRUNCATE));
        ASSERT_FALSE(out->failed());
        out->write(data.data(), data.size());
    }
    Loaded loadFile(const char* name) { return load(new PCSX::PosixFile(m_dir / name)); }
    std::filesystem::path m_dir;
};

Loaded loadELF(ELFIO::Elf_Half type) {
    using namespace ELFIO;
    elfio writer;
    writer.create(ELFCLASS32, ELFDATA2LSB);
    writer.set_type(type);
    writer.set_machine(EM_MIPS);
    writer.set_entry(0x80010000);
    char code[0x40] = {};
    section* text = writer.sections.add(".text");
    text->set_type(SHT_PROGBITS);
    text->set_flags(SHF_ALLOC | SHF_EXECINSTR);
    text->set_address(0x80010000);
    text->set_addr_align(4);
    text->set_data(code, sizeof(code));
    std::ostringstream stream;
    EXPECT_TRUE(writer.save(stream));
    const std::string elf = stream.str();
    return load(std::vector<uint8_t>(elf.begin(), elf.end()));
}

}  // namespace

TEST_F(BinaryLoaderPSF, LibrariesAreLoaded) {
    write("main.minipsf", makePSF(0x80010000, "_lib=a.psflib\n_lib2=b.psflib\n"));
    write("a.psflib", makePSF(0x80020000, ""));
    write("b.psflib", makePSF(0x80030000, ""));
    auto loaded = loadFile("main.minipsf");
    EXPECT_TRUE(loaded.success);
    EXPECT_EQ(loaded.info.pc, 0x80020000);
    EXPECT_EQ(loaded.memory->lowestAddress(), 0x80010000);
    EXPECT_EQ(loaded.memory->highestAddress(), 0x80030800);
    EXPECT_EQ(loaded.errors, "");
}

// In an archive, the libraries are the ones next to it in there, and not the ones on disk.
TEST_F(BinaryLoaderPSF, LibrariesInAnArchive) {
    auto str = [](const std::vector<uint8_t>& data) { return std::string(data.begin(), data.end()); };
    auto zip = PCSX::Tests::makeZip({
        {"music/main.minipsf", str(makePSF(0x80010000, "_lib=a.psflib\n_lib2=lib/b.psflib\n")), true},
        {"music/a.psflib", str(makePSF(0x80020000, "")), true},
        {"music/lib/b.psflib", str(makePSF(0x80030000, ""))},
        {"music/broken.minipsf", str(makePSF(0x80010000, "_lib=c.psflib\n"))},
    });
    const auto data = zip->readStringAt(zip->size(), 0);
    write("music.zip", {data.begin(), data.end()});
    write("c.psflib", makePSF(0x80040000, ""));
    auto loaded = load(PCSX::openFileOrMember(m_dir / "music.zip/music/main.minipsf"));
    EXPECT_TRUE(loaded.success);
    EXPECT_EQ(loaded.info.pc, 0x80020000);
    EXPECT_EQ(loaded.memory->lowestAddress(), 0x80010000);
    EXPECT_EQ(loaded.memory->highestAddress(), 0x80030800);
    EXPECT_EQ(loaded.errors, "");
    EXPECT_FALSE(load(PCSX::openFileOrMember(m_dir / "music.zip/music/broken.minipsf")).success);
}

TEST_F(BinaryLoaderPSF, MissingLibraryFails) {
    write("a.psflib", makePSF(0x80020000, ""));
    for (auto tags : {"_lib=missing.psflib\n", "_lib=a.psflib\n_lib2=missing.psflib\n", "_lib2=missing.psflib\n"}) {
        write("main.minipsf", makePSF(0x80010000, tags));
        auto loaded = loadFile("main.minipsf");
        EXPECT_FALSE(loaded.success) << tags;
        EXPECT_FALSE(loaded.info.pc.has_value()) << tags;
        EXPECT_TRUE(loaded.memory->isEmpty()) << tags;
        EXPECT_NE(loaded.errors.find("missing.psflib"), std::string::npos) << loaded.errors;
    }
}

TEST_F(BinaryLoaderPSF, MissingLibraryOfALibraryFails) {
    write("main.minipsf", makePSF(0x80010000, "_lib=a.psflib\n"));
    write("a.psflib", makePSF(0x80020000, "_lib=missing.psflib\n"));
    auto loaded = loadFile("main.minipsf");
    EXPECT_FALSE(loaded.success);
    EXPECT_FALSE(loaded.info.pc.has_value());
}

TEST_F(BinaryLoaderPSF, SelfReferencingLibraryStillLoads) {
    write("main.minipsf", makePSF(0x80010000, "_lib=main.minipsf\n"));
    auto loaded = loadFile("main.minipsf");
    EXPECT_TRUE(loaded.success);
    EXPECT_EQ(loaded.info.pc, 0x80010000);
}

TEST(BinaryLoaderCPE, ShortRecordFails) {
    auto loaded = load(makeCPE(0x80010000, 0x8000, 0x1000, false));
    EXPECT_FALSE(loaded.success);
    EXPECT_FALSE(loaded.info.pc.has_value());
    EXPECT_TRUE(loaded.memory->isEmpty());
    EXPECT_NE(loaded.errors.find("holds 4096 of its 32768 bytes"), std::string::npos) << loaded.errors;
}

TEST(BinaryLoaderCPE, WholeRecordLoads) {
    // The end marker isn't required.
    for (bool end : {true, false}) {
        auto loaded = load(makeCPE(0x80010000, 0x1000, 0x1000, end));
        EXPECT_TRUE(loaded.success);
        EXPECT_EQ(loaded.info.pc, 0x80010000);
        EXPECT_EQ(loaded.memory->actualSize(), 0x1000);
    }
    EXPECT_TRUE(load(makeCPE(0x80010000, 0, 0, true)).success);
}

TEST(BinaryLoaderPSEXE, ShortBodyIsAWarning) {
    auto loaded = load(makePSEXE(0x80010000, 0x20000, 0x3b20));
    EXPECT_TRUE(loaded.success);
    EXPECT_EQ(loaded.info.pc, 0x80010000);
    EXPECT_EQ(loaded.memory->actualSize(), 0x3b20);
    EXPECT_NE(loaded.errors.find("holds 15136 of the 131072 bytes"), std::string::npos) << loaded.errors;
}

TEST(BinaryLoaderPSEXE, BodyAsLongAsTheHeaderSaysIsSilent) {
    for (uint32_t declared : {0x800u, 0x12cu}) {
        auto loaded = load(makePSEXE(0x80010000, declared, 0x800));
        EXPECT_TRUE(loaded.success);
        EXPECT_EQ(loaded.errors, "");
    }
}

TEST(BinaryLoaderELF, RelocatableIsRefused) {
    auto loaded = loadELF(ELFIO::ET_REL);
    EXPECT_FALSE(loaded.success);
    EXPECT_FALSE(loaded.info.pc.has_value());
    EXPECT_TRUE(loaded.memory->isEmpty());
    for (auto type : {ELFIO::ET_EXEC, ELFIO::ET_DYN}) EXPECT_TRUE(loadELF(type).success);
}
