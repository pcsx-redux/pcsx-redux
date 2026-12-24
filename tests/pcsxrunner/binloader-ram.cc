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

#include <stdint.h>

#include <filesystem>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "elfio/elfio.hpp"
#include "gtest/gtest.h"
#include "support/file.h"
#include "support/mem4g.h"
#include "supportpsx/binloader.h"
#include "zlib.h"

// The caller's span check sees every span of a binary before any of it is read or written,
// and a refusal from it leaves the destination untouched.

namespace {

using Spans = std::vector<std::pair<uint32_t, uint64_t>>;

std::vector<uint8_t> makePSEXE(uint32_t addr, uint32_t size, uint32_t dataSize) {
    std::vector<uint8_t> exe(2048 + dataSize, 0x55);
    std::fill(exe.begin(), exe.begin() + 2048, 0);
    memcpy(exe.data(), "PS-X EXE", 8);
    auto put = [&exe](size_t offset, uint32_t value) { memcpy(exe.data() + offset, &value, 4); };
    put(0x10, addr);
    put(0x18, addr);
    put(0x1c, size);
    return exe;
}

// Records what it is asked, and refuses anything bigger than 2MB.
PCSX::BinaryLoader::Info recordingInfo(Spans& spans) {
    PCSX::BinaryLoader::Info info;
    info.spanCheck = [&spans](uint32_t address, uint64_t size) -> std::optional<std::string> {
        spans.emplace_back(address, size);
        if (size > 0x200000) return "too big";
        return {};
    };
    return info;
}

bool load(std::vector<uint8_t>& exe, PCSX::IO<PCSX::Mem4G> dest, PCSX::BinaryLoader::Info info) {
    PCSX::IO<PCSX::File> in(new PCSX::BufferFile(exe.data(), exe.size()));
    std::map<uint32_t, std::string> symbols;
    return PCSX::BinaryLoader::load(in, dest.asA<PCSX::File>(), info, symbols);
}

}  // namespace

TEST(BinaryLoader, PSEXESpanIsChecked) {
    Spans spans;
    auto exe = makePSEXE(0x80010000, 0x800, 0x800);
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    EXPECT_TRUE(load(exe, dest, recordingInfo(spans)));
    ASSERT_EQ(spans.size(), 1);
    EXPECT_EQ(spans[0].first, 0x80010000);
    EXPECT_EQ(spans[0].second, 0x800);
    EXPECT_EQ(dest->lowestAddress(), 0x80010000);
    EXPECT_EQ(dest->actualSize(), 0x800);
}

TEST(BinaryLoader, RefusedPSEXEWritesNothing) {
    Spans spans;
    auto exe = makePSEXE(0x80010000, 0x200004, 0x200004);
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    EXPECT_THROW(load(exe, dest, recordingInfo(spans)), std::runtime_error);
    EXPECT_TRUE(dest->isEmpty());
}

TEST(BinaryLoader, PSEXEHeaderSizeIsIgnored) {
    // The load is sized by the file body, whatever the header claims, in either direction.
    for (uint32_t claimed : {0x40000000u, 0x12cu}) {
        Spans spans;
        auto exe = makePSEXE(0x80010000, claimed, 0x800);
        PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
        EXPECT_TRUE(load(exe, dest, recordingInfo(spans)));
        ASSERT_EQ(spans.size(), 1);
        EXPECT_EQ(spans[0].second, 0x800);
        EXPECT_EQ(dest->actualSize(), 0x800);
    }
}

TEST(BinaryLoader, MagiclessPSEXENeedsForcing) {
    // The BIOS never checks the magic, but nothing else identifies such a file, so it only loads
    // as a PS-X EXE when the caller asks for it.
    auto exe = makePSEXE(0x80010000, 0x800, 0x800);
    memset(exe.data(), 0, 8);
    {
        PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
        EXPECT_FALSE(load(exe, dest, {}));
        EXPECT_TRUE(dest->isEmpty());
    }
    Spans spans;
    auto info = recordingInfo(spans);
    info.forcePsExe = true;
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    PCSX::IO<PCSX::File> in(new PCSX::BufferFile(exe.data(), exe.size()));
    std::map<uint32_t, std::string> symbols;
    EXPECT_TRUE(PCSX::BinaryLoader::load(in, dest.asA<PCSX::File>(), info, symbols));
    EXPECT_EQ(info.pc, 0x80010000);
    ASSERT_EQ(spans.size(), 1);
    EXPECT_EQ(dest->lowestAddress(), 0x80010000);
    EXPECT_EQ(dest->actualSize(), 0x800);

    // A forced file with no body past the header is refused rather than run from a pc read out
    // of whatever bytes it has.
    std::vector<uint8_t> shortFile(16, 0);
    PCSX::IO<PCSX::Mem4G> shortDest(new PCSX::Mem4G());
    PCSX::BinaryLoader::Info shortInfo;
    shortInfo.forcePsExe = true;
    PCSX::IO<PCSX::File> shortIn(new PCSX::BufferFile(shortFile.data(), shortFile.size()));
    EXPECT_FALSE(PCSX::BinaryLoader::load(shortIn, shortDest.asA<PCSX::File>(), shortInfo, symbols));
    EXPECT_FALSE(shortInfo.pc.has_value());
}

TEST(BinaryLoader, PSEXEInsidePSFKeepsTheDeclaredSize) {
    // The EXE inside a PSF is a zlib stream with no known size, so the header's size stands.
    auto exe = makePSEXE(0x80010000, 0x800, 0x800);
    uLongf packedSize = compressBound(exe.size());
    std::vector<uint8_t> packed(packedSize);
    ASSERT_EQ(compress(packed.data(), &packedSize, exe.data(), exe.size()), Z_OK);
    std::vector<uint8_t> psf(16 + packedSize);
    auto put = [&psf](size_t offset, uint32_t value) { memcpy(psf.data() + offset, &value, 4); };
    put(0, 0x01465350);
    put(4, 0);
    put(8, packedSize);
    put(12, 0);
    memcpy(psf.data() + 16, packed.data(), packedSize);
    Spans spans;
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    EXPECT_TRUE(load(psf, dest, recordingInfo(spans)));
    ASSERT_EQ(spans.size(), 1);
    EXPECT_EQ(spans[0].second, 0x800);
    EXPECT_EQ(dest->actualSize(), 0x800);
}

TEST(BinaryLoader, PSEXEIsntBoundedWithoutACheck) {
    auto exe = makePSEXE(0xc0000000, 0x1000, 0x1000);
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    EXPECT_TRUE(load(exe, dest, {}));
    EXPECT_EQ(dest->actualSize(), 0x1000);
}

TEST(BinaryLoader, ELFIsCheckedBeforeAnySectionIsWritten) {
    using namespace ELFIO;
    elfio writer;
    writer.create(ELFCLASS32, ELFDATA2LSB);
    writer.set_type(ET_EXEC);
    writer.set_machine(EM_MIPS);
    writer.set_entry(0x80010000);

    char code[0x40] = {};
    std::vector<char> big(0x200004);
    section* text = writer.sections.add(".text");
    text->set_type(SHT_PROGBITS);
    text->set_flags(SHF_ALLOC | SHF_EXECINSTR);
    text->set_address(0x80010000);
    text->set_addr_align(4);
    text->set_data(code, sizeof(code));
    // The second section is the one refused, so the first must not have been written.
    section* data = writer.sections.add(".data");
    data->set_type(SHT_PROGBITS);
    data->set_flags(SHF_ALLOC | SHF_WRITE);
    data->set_address(0x80020000);
    data->set_addr_align(4);
    data->set_data(big.data(), big.size());

    auto path = (std::filesystem::temp_directory_path() / "binloader-ram.elf").string();
    ASSERT_TRUE(writer.save(path));
    Spans spans;
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    {
        PCSX::IO<PCSX::File> in(new PCSX::PosixFile(path));
        std::map<uint32_t, std::string> symbols;
        auto info = recordingInfo(spans);
        EXPECT_THROW(PCSX::BinaryLoader::load(in, dest.asA<PCSX::File>(), info, symbols), std::runtime_error);
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    EXPECT_EQ(spans.size(), 2);
    EXPECT_TRUE(dest->isEmpty());
}

TEST(BinaryLoader, ELFSectionPastFourGigabytesIsRefused) {
    using namespace ELFIO;
    elfio writer;
    writer.create(ELFCLASS32, ELFDATA2LSB);
    writer.set_type(ET_EXEC);
    writer.set_machine(EM_MIPS);
    writer.set_entry(0x80010000);

    char code[0x200] = {};
    section* text = writer.sections.add(".text");
    text->set_type(SHT_PROGBITS);
    text->set_flags(SHF_ALLOC | SHF_EXECINSTR);
    text->set_address(0x80010000);
    text->set_addr_align(4);
    text->set_data(code, sizeof(code));
    // The segment loads it at 0xffffff00, so its last bytes would land past 0xffffffff.
    segment* load = writer.segments.add();
    load->set_type(PT_LOAD);
    load->set_virtual_address(0x80010000);
    load->set_physical_address(0xffffff00);
    load->set_flags(PF_R | PF_X);
    load->set_align(4);
    load->add_section(text, 4);

    auto path = (std::filesystem::temp_directory_path() / "binloader-ram-4g.elf").string();
    ASSERT_TRUE(writer.save(path));
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    {
        PCSX::IO<PCSX::File> in(new PCSX::PosixFile(path));
        std::map<uint32_t, std::string> symbols;
        PCSX::BinaryLoader::Info info;
        info.spanCheck = [](uint32_t, uint64_t) -> std::optional<std::string> { return {}; };
        EXPECT_THROW(PCSX::BinaryLoader::load(in, dest.asA<PCSX::File>(), info, symbols), std::runtime_error);
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    EXPECT_TRUE(dest->isEmpty());
}

// A library that names itself eight times over, at every level.
TEST(BinaryLoader, PSFLibrariesThatLoopEnd) {
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-loop.psf";
    auto exe = makePSEXE(0x80010000, 0x800, 0x800);
    uLongf packedSize = compressBound(exe.size());
    std::vector<uint8_t> packed(packedSize);
    ASSERT_EQ(compress(packed.data(), &packedSize, exe.data(), exe.size()), Z_OK);
    {
        PCSX::IO<PCSX::File> f(new PCSX::PosixFile(path, PCSX::FileOps::TRUNCATE));
        for (uint32_t v : {0x01465350u, 0u, uint32_t(packedSize), 0u}) f->write<uint32_t>(v);
        f->write(packed.data(), packedSize);
        f->writeString("[TAG]");
        for (unsigned i = 1; i <= 8; i++) {
            f->writeString("_lib" + (i == 1 ? std::string() : std::to_string(i)) + "=pcsx-redux-loop.psf\n");
        }
    }
    PCSX::IO<PCSX::File> in(new PCSX::PosixFile(path));
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    Spans spans;
    auto info = recordingInfo(spans);
    std::map<uint32_t, std::string> symbols;
    EXPECT_TRUE(PCSX::BinaryLoader::load(in, dest.asA<PCSX::File>(), info, symbols));
    in.reset();  // Windows does not remove a file that is open.
    std::filesystem::remove(path);
    EXPECT_GT(spans.size(), 1u);
    EXPECT_LE(spans.size(), 64u);
    EXPECT_EQ(dest->lowestAddress(), 0x80010000);
    EXPECT_EQ(dest->actualSize(), 0x800);
}

TEST(BinaryLoader, ELFSectionThatIsNotInTheFile) {
    ELFIO::elfio writer;
    writer.create(ELFIO::ELFCLASS32, ELFIO::ELFDATA2LSB);
    writer.set_type(ELFIO::ET_EXEC);
    writer.set_machine(ELFIO::EM_MIPS);
    auto text = writer.sections.add(".text");
    text->set_type(ELFIO::SHT_PROGBITS);
    text->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_EXECINSTR);
    text->set_address(0x80010000);
    text->set_data(std::string(16, 'A'));
    std::stringstream stream;
    ASSERT_TRUE(writer.save(stream));
    std::string data = stream.str();
    // sh_size of the .text section, the one with that address
    uint32_t sections, entry = 0;
    memcpy(&sections, data.data() + 0x20, 4);
    for (uint32_t at = sections; at + 40 <= data.size(); at += 40) {
        uint32_t address;
        memcpy(&address, data.data() + at + 12, 4);
        if (address == 0x80010000) entry = at;
    }
    ASSERT_NE(entry, 0u);
    const uint32_t size = 0x100000;
    memcpy(data.data() + entry + 20, &size, 4);
    std::vector<uint8_t> elf(data.begin(), data.end());
    PCSX::IO<PCSX::Mem4G> dest(new PCSX::Mem4G());
    EXPECT_THROW(load(elf, dest, {}), std::runtime_error);
}
