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

// Disc images and the files next to them come from anywhere. Cut short, damaged or made up, they must not
// take the emulator down, and the healthy ones have to keep loading.

#include <stdint.h>
#include <string.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "cdrom/cdriso.h"
#include "cdrom/file.h"
#include "cdrom/iso9660-reader.h"
#include "cdrom/ppf.h"
#include "core/psxemulator.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "support/uvfile.h"
#include "tests/test-system.h"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace {

class DiscImage : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_dir = std::filesystem::temp_directory_path() / ("pcsx-redux-image-test-" + std::to_string(::getpid()));
        std::filesystem::remove_all(m_dir);
        std::filesystem::create_directories(m_dir);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }
    std::filesystem::path write(const char* name, const std::string& data) {
        std::ofstream(m_dir / name, std::ios::binary) << data;
        return m_dir / name;
    }
    // Raw sectors, each filled with its own number after a sync pattern.
    static std::string sectors(unsigned count) {
        std::string ret;
        for (unsigned i = 0; i < count; i++) ret += sector(i);
        return ret;
    }
    static std::string sector(uint8_t fill) {
        std::string ret(2352, char(fill));
        memcpy(ret.data(), PCSX::IEC60908b::SYNC, sizeof(PCSX::IEC60908b::SYNC));
        return ret;
    }
    static std::string le32(uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); }
    static std::string le16(uint16_t v) { return std::string(reinterpret_cast<const char*>(&v), 2); }
    static std::string read(PCSX::CDRIso& iso, uint32_t lba) {
        std::string ret(2352, '\x55');
        if (iso.readSectors(lba, ret.data(), 1) != 1) return "";
        return ret;
    }
    static std::string ciso(uint64_t total, uint32_t block) {
        return "CISO" + le32(24) + le32(total) + le32(total >> 32) + le32(block) + std::string("\1\0\0\0", 4);
    }

    // CDRIso reads through UvFile, which needs the uv thread.
    PCSX::UvThreadOp::UvThread m_uvThread;
    PCSX::Tests::TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    std::filesystem::path m_dir;
};

using MSF = PCSX::IEC60908b::MSF;
using TrackType = PCSX::CDRIso::TrackType;

}  // namespace

TEST_F(DiscImage, PpfRecordAcrossTwoSectors) {
    write("disc.ppf", "PPF10" + std::string(1, '\0') + std::string(50, ' ') + le32(2351) + "\x02\xaa\xbb");
    PCSX::PPF ppf;
    ASSERT_TRUE(ppf.load(m_dir / "disc.bin"));
    uint8_t first[2352] = {}, second[2352] = {};
    ppf.maybePatchSector(first, MSF(150));
    ppf.maybePatchSector(second, MSF(151));
    EXPECT_EQ(first[2351], 0xaa);
    EXPECT_EQ(first[2350], 0);
    EXPECT_EQ(second[0], 0xbb);
    EXPECT_EQ(second[1], 0);
}

TEST_F(DiscImage, PpfCutShortInTheHeader) {
    write("disc.ppf", "PPF20" + std::string(1, '\1') + std::string(50, ' '));
    PCSX::PPF ppf;
    EXPECT_FALSE(ppf.load(m_dir / "disc.bin"));
}

TEST_F(DiscImage, PpfCutShortInARecord) {
    write("disc.ppf",
          "PPF10" + std::string(1, '\0') + std::string(50, ' ') + le32(16) + "\x01\xaa" + le32(32) + "\x08\xbb\xbb");
    PCSX::PPF ppf;
    ASSERT_TRUE(ppf.load(m_dir / "disc.bin"));
    uint8_t sector[2352] = {};
    ppf.maybePatchSector(sector, MSF(150));
    EXPECT_EQ(sector[16], 0xaa);
    for (unsigned i = 32; i < 40; i++) EXPECT_EQ(sector[i], 0) << i;
}

TEST_F(DiscImage, CbinReadsItsSectors) {
    // two blocks, stored as they are
    const uint32_t data = 24 + 3 * 4;
    const uint32_t stored = 0x80000000;
    PCSX::CDRIso iso(write("disc.cbn", ciso(2 * 2352, 2352) + le32(data | stored) + le32((data + 2352) | stored) +
                                           le32(data + 2 * 2352) + sectors(2)));
    ASSERT_FALSE(iso.failed());
    EXPECT_EQ(iso.getLength(1).toLBA(), 2u);
    EXPECT_EQ(read(iso, 0), sector(0));
    EXPECT_EQ(read(iso, 1), sector(1));
}

TEST_F(DiscImage, CbinIndexThatDoesNotFit) {
    for (uint64_t total : {0xffffffffull, 0xfffffffeull, 0xffffffffull * 2352, 5000ull * 2352}) {
        SCOPED_TRACE(total);
        for (uint32_t block : {1u, 2352u}) {
            // Refused, so it opens as the plain file it is.
            const auto image = ciso(total, block) + std::string(4096, '\x41');
            PCSX::CDRIso iso(write("disc.cbn", image));
            EXPECT_EQ(iso.getLength(1).toLBA(), 1u);
            EXPECT_EQ(read(iso, 0), image.substr(0, 2352));
            EXPECT_FALSE(iso.readTrack(MSF(152)));
        }
    }
}

// The second block is stored, and half of it is missing.
TEST_F(DiscImage, CbinBlockCutShort) {
    const uint32_t data = 24 + 3 * 4;
    const uint32_t stored = 0x80000000;
    const auto index = le32(data | stored) + le32((data + 2352) | stored);
    for (uint32_t end : {data + 2 * 2352, data + 2352 + 1176}) {
        SCOPED_TRACE(end);
        PCSX::CDRIso iso(
            write("disc.cbn", ciso(2 * 2352, 2352) + index + le32(end) + sectors(2).substr(0, 2352 + 1176)));
        EXPECT_EQ(read(iso, 0), sector(0));
        EXPECT_EQ(read(iso, 1), "");
        EXPECT_EQ(read(iso, 0), sector(0));
    }
}

TEST_F(DiscImage, CueNamesATrackModeWeRefuse) {
    write("disc.cue", "FILE \"disc.bin\" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n");
    PCSX::CDRIso iso(write("disc.bin", sectors(20)));
    EXPECT_EQ(iso.getTN(), 1u);
    EXPECT_EQ(iso.getTrackType(1), TrackType::DATA);
    EXPECT_EQ(iso.getLength(1).toLBA(), 20u);
    EXPECT_EQ(read(iso, 3), sector(3));
}

TEST_F(DiscImage, TocWithDataAndAudio) {
    write("disc.bin", sectors(300));
    PCSX::CDRIso iso(write("disc.toc",
                           "CD_ROM_XA\n\nTRACK MODE2_RAW\nDATAFILE \"disc.bin\" 00:02:00 // length in bytes\n"
                           "TRACK AUDIO\nSILENCE 00:02:00\nFILE \"disc.bin\" #352800 0 00:01:00\nSTART 00:02:00\n"));
    EXPECT_EQ(iso.getTN(), 2u);
    EXPECT_EQ(iso.getTrackType(1), TrackType::DATA);
    EXPECT_EQ(iso.getLength(1).toLBA(), 150u);
    EXPECT_EQ(iso.getTrackType(2), TrackType::CDDA);
    EXPECT_EQ(iso.getLength(2).toLBA(), 75u);
}

TEST_F(DiscImage, TocAudioWithoutALength) {
    write("disc.bin", sectors(300));
    for (auto line : {"FILE \"disc.bin\" #352800 0", "FILE \"disc.bin\" 00:02:00", "DATAFILE \"disc.bin\" #352800"}) {
        SCOPED_TRACE(line);
        PCSX::CDRIso iso(write(
            "disc.toc",
            std::string("CD_ROM_XA\nTRACK MODE2_RAW\nDATAFILE \"disc.bin\" 00:02:00\nTRACK AUDIO\n") + line + "\n"));
        EXPECT_EQ(iso.getTN(), 2u);
        EXPECT_EQ(iso.getTrackType(2), TrackType::CDDA);
        EXPECT_EQ(iso.getLength(2).toLBA(), 150u);
    }
}

TEST_F(DiscImage, TocLinesThatLackSomething) {
    const char* const c_lines[] = {
        "SILENCE 1000",
        "ZERO",
        "TRACK",
        "TRACK AUDIO\nFILE",
        "TRACK AUDIO\nFILE \"disc.bin",
        "TRACK AUDIO\nFILE \"disc.bin\"",
        "TRACK AUDIO\nFILE \"disc.bin\" #99999999999999 0 00:01:00",
        "TRACK AUDIO\nDATAFILE \"disc.bin",
        "TRACK AUDIO\nSILENCE 1000",
        "FILE \"disc.bin\" 0 00:01:00",
    };
    for (auto line : c_lines) {
        SCOPED_TRACE(line);
        write("disc.toc", std::string("CD_DA\n") + line + "\n");
        PCSX::CDRIso iso(write("disc.bin", sectors(20)));
        EXPECT_FALSE(iso.failed());
        EXPECT_EQ(iso.getTN(), 1u);
    }
}

TEST_F(DiscImage, SidecarsWithTooManyTracks) {
    write("disc.bin", sectors(20));
    for (unsigned count : {100u, 3000u}) {
        SCOPED_TRACE(count);
        std::string toc = "CD_DA\n", ccd;
        for (unsigned i = 0; i < count; i++) {
            toc += "TRACK AUDIO\nFILE \"disc.bin\" 0 00:01:00\n";
            ccd += "[TRACK 1]\nMODE=0\nINDEX 1=1\n";
        }
        write("disc.toc", toc);
        EXPECT_LT(PCSX::CDRIso(m_dir / "disc.bin").getTN(), 100u);
        std::filesystem::remove(m_dir / "disc.toc");
        write("disc.ccd", ccd);
        EXPECT_LT(PCSX::CDRIso(m_dir / "disc.bin").getTN(), 100u);
        std::filesystem::remove(m_dir / "disc.ccd");
        std::string mds(0x100, '\0');
        mds.replace(0, 4, "MEDI");
        mds.replace(0x50, 4, le32(0x58));
        mds.replace(0x66, 2, le16(count));
        write("disc.mds", mds);
        EXPECT_LT(PCSX::CDRIso(m_dir / "disc.bin").getTN(), 100u);
        std::filesystem::remove(m_dir / "disc.mds");
    }
}

TEST_F(DiscImage, SidecarThatIsADirectory) {
    write("disc.bin", sectors(20));
    for (auto name : {"disc.toc", "disc.cue", "disc.ccd", "disc.mds"}) {
        SCOPED_TRACE(name);
        std::filesystem::create_directory(m_dir / name);
        PCSX::CDRIso iso(m_dir / "disc.bin");
        EXPECT_EQ(iso.getTN(), 1u);
        EXPECT_EQ(iso.getLength(1).toLBA(), 20u);
        std::filesystem::remove(m_dir / name);
    }
}

TEST_F(DiscImage, SingleAudioTrackPlays) {
    write("disc.ccd", "[TRACK 1]\nMODE=0\nINDEX 1=0\n");
    PCSX::CDRIso iso(write("disc.img", sectors(20)));
    ASSERT_EQ(iso.getTrackType(1), TrackType::CDDA);
    std::string got(2352, '\0');
    ASSERT_TRUE(iso.readCDDA(MSF(153), reinterpret_cast<unsigned char*>(got.data())));
    EXPECT_EQ(got, sector(3));
}

// Every sector is 16 bytes as they are, then a mode 2 form 1 sector without what can be computed.
TEST_F(DiscImage, EcmReadsEverySectorAndNoMore) {
    std::string ecm("ECM\0", 4);
    for (unsigned i = 0; i < 4; i++) {
        ecm += '\x3c' + std::string(16, char(i));
        ecm += '\x02' + std::string(0x804, char(0x10 + i));
    }
    ecm += "\xfc\xff\xff\xff\x3f" + std::string(4, '\0');
    PCSX::CDRIso iso(write("disc.ecm", ecm));
    EXPECT_EQ(iso.getLength(1).toLBA(), 4u);
    for (unsigned lba : {0u, 3u, 1u, 0u, 2u}) {
        SCOPED_TRACE(lba);
        const auto got = read(iso, lba);
        ASSERT_EQ(got.size(), 2352u);
        EXPECT_EQ(got.substr(24, 2048), std::string(2048, char(0x10 + lba)));
        EXPECT_EQ(got[12], char(lba));
    }
    EXPECT_FALSE(iso.readTrack(MSF(154)));
    EXPECT_EQ(read(iso, 0).substr(24, 2048), std::string(2048, '\x10'));
}

// One record holds all the sectors of a mode 1 image.
TEST_F(DiscImage, EcmMode1ReadsEverySector) {
    std::string ecm("ECM\0\x0d", 5);
    for (unsigned i = 0; i < 4; i++) ecm += std::string(3, char(i)) + std::string(0x800, char(0x10 + i));
    ecm += "\xfc\xff\xff\xff\x3f" + std::string(4, '\0');
    PCSX::CDRIso iso(write("disc.ecm", ecm));
    EXPECT_EQ(iso.getLength(1).toLBA(), 4u);
    for (unsigned lba : {0u, 1u, 2u, 3u, 1u}) {
        SCOPED_TRACE(lba);
        const auto got = read(iso, lba);
        ASSERT_EQ(got.size(), 2352u);
        EXPECT_EQ(got.substr(16, 2048), std::string(2048, char(0x10 + lba)));
    }
}

TEST_F(DiscImage, EcmThatClaimsMoreThanADisc) {
    // one record of 362500 mode 2 sectors
    PCSX::CDRIso iso(write("disc.ecm", std::string("ECM\0\x8e\xc0\x58", 7) + std::string(20 * 2352, '\0')));
    // The file has room for 22 of them, at 2336 bytes each once decoded.
    EXPECT_EQ(iso.getLength(1).toLBA(), 21u);
    for (unsigned lba : {0u, 1u, 15u}) {
        SCOPED_TRACE(lba);
        const auto got = read(iso, lba);
        ASSERT_EQ(got.size(), 2352u);
        EXPECT_EQ(got.substr(0, 12), sector(0).substr(0, 12));
        EXPECT_EQ(got.substr(24, 2048), std::string(2048, '\0'));
        EXPECT_FALSE(iso.readTrack(MSF(0, 0, 0)));
    }
    EXPECT_FALSE(iso.readTrack(MSF(150 + 30)));
}

TEST_F(DiscImage, PbpReadsItsSectors) {
    for (uint8_t tracks : {0x01, 0xff, 0x00}) {
        SCOPED_TRACE(tracks);
        // A header, the disc at 100h, its toc at +800h, its index at +4000h and its data at +100000h.
        std::string pbp(0x100 + 0x100000, '\0');
        pbp.replace(36, 4, le32(0x100));
        pbp.replace(0x100, 10, "PSISOIMG00");
        auto entry = [&pbp](unsigned n, uint8_t type, uint8_t m, uint8_t s, uint8_t f) {
            const char data[] = {char(type), 0, char(n), 0, 0, 0, 0, char(m), char(s), char(f)};
            pbp.replace(0x100 + 0x800 + n * 10, 10, std::string(data, 10));
        };
        entry(1, 0, tracks, 0, 0);
        entry(2, 0, 0x00, 0x02, 0x16);
        entry(3, 0x41, 0x00, 0x02, 0x00);
        std::string blocks = sectors(16);
        uLongf size = compressBound(blocks.size());
        std::string packed(size, '\0');
        z_stream z = {};
        ASSERT_EQ(deflateInit2(&z, 9, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY), Z_OK);
        z.next_in = reinterpret_cast<Bytef*>(blocks.data());
        z.avail_in = blocks.size();
        z.next_out = reinterpret_cast<Bytef*>(packed.data());
        z.avail_out = packed.size();
        ASSERT_EQ(deflate(&z, Z_FINISH), Z_STREAM_END);
        packed.resize(z.total_out);
        deflateEnd(&z);
        pbp.replace(0x100 + 0x4000, 8, le32(0) + le32(packed.size()));
        PCSX::CDRIso iso(write("disc.pbp", pbp + packed));
        EXPECT_LT(iso.getTN(), 100u);
        if (tracks != 1) continue;
        EXPECT_EQ(iso.getLength(1).toLBA(), 166u);
        EXPECT_EQ(read(iso, 0), sector(0));
        EXPECT_EQ(read(iso, 15), sector(15));
        EXPECT_EQ(read(iso, 16), "");
    }
}

// What the console gets goes through readTrack and getBuffer, in compressed images too.
TEST_F(DiscImage, PpfOfACompressedImage) {
    const uint32_t data = 24 + 3 * 4;
    const uint32_t stored = 0x80000000;
    write("disc.ppf", "PPF10" + std::string(1, '\0') + std::string(50, ' ') + le32(2352 + 100) + "\x01\xaa");
    const auto cbin = write("disc.cbn", ciso(2 * 2352, 2352) + le32(data | stored) + le32((data + 2352) | stored) +
                                            le32(data + 2 * 2352) + sectors(2));
    for (const auto& image : {write("disc.bin", sectors(2)), cbin}) {
        SCOPED_TRACE(image.string());
        PCSX::CDRIso iso(image);
        for (unsigned i = 0; i < 2; i++) {
            ASSERT_TRUE(iso.readTrack(MSF(150)));
            EXPECT_EQ(iso.getBuffer()[100 - 12], 0);
            ASSERT_TRUE(iso.readTrack(MSF(151)));
            EXPECT_EQ(iso.getBuffer()[99 - 12], 1);
            EXPECT_EQ(iso.getBuffer()[100 - 12], 0xaa);
        }
    }
}

// 128 raw sectors are also 147 of 2048 bytes, and audio has no sync pattern that says which it is.
TEST_F(DiscImage, AudioOfAnySize) {
    write("disc.cue", "FILE \"disc.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n");
    for (unsigned count : {127u, 128u}) {
        SCOPED_TRACE(count);
        PCSX::CDRIso iso(write("disc.bin", std::string(count * 2352, '\x41')));
        ASSERT_EQ(iso.getTrackType(1), TrackType::CDDA);
        std::string got(2352, '\0');
        EXPECT_TRUE(iso.readCDDA(MSF(150 + 20), reinterpret_cast<unsigned char*>(got.data())));
        EXPECT_EQ(got, std::string(2352, '\x41'));
    }
}

// The same disc, once with each sheet.
TEST_F(DiscImage, PregapsInACcd) {
    write("a.cue",
          "FILE \"a.bin\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n"
          "  TRACK 02 AUDIO\n    INDEX 00 00:00:20\n    INDEX 01 00:00:30\n"
          "  TRACK 03 AUDIO\n    INDEX 00 00:00:50\n    INDEX 01 00:00:55\n");
    write("b.ccd",
          "[TRACK 1]\nMODE=2\nINDEX 1=0\n[TRACK 2]\nMODE=0\nINDEX 0=20\nINDEX 1=30\n"
          "[TRACK 3]\nMODE=0\nINDEX 0=50\nINDEX 1=55\n");
    PCSX::CDRIso cue(write("a.bin", sectors(70))), ccd(write("b.img", sectors(70)));
    ASSERT_EQ(cue.getTN(), 3u);
    ASSERT_EQ(ccd.getTN(), 3u);
    for (unsigned track = 0; track <= 3; track++) {
        SCOPED_TRACE(track);
        EXPECT_EQ(cue.getTD(track).toLBA(), ccd.getTD(track).toLBA());
        EXPECT_EQ(cue.getLength(track).toLBA(), ccd.getLength(track).toLBA());
        EXPECT_EQ(cue.getPregap(track).toLBA(), ccd.getPregap(track).toLBA());
    }
    for (unsigned lba = 150; lba < 150 + 72; lba++) {
        SCOPED_TRACE(lba);
        uint8_t a[8] = {}, b[8] = {};
        EXPECT_EQ(cue.getTrack(MSF(lba)), ccd.getTrack(MSF(lba)));
        cue.getLocP(MSF(lba), a);
        ccd.getLocP(MSF(lba), b);
        EXPECT_EQ(memcmp(a, b, 8), 0);
        std::string x(2352, '\0'), y(2352, '\0');
        EXPECT_EQ(cue.readCDDA(MSF(lba), reinterpret_cast<unsigned char*>(x.data())),
                  ccd.readCDDA(MSF(lba), reinterpret_cast<unsigned char*>(y.data())));
        EXPECT_EQ(x, y);
    }
}

// A plain image has no end of file marks in its sectors, so a file of unknown size has none to find.
TEST_F(DiscImage, FileWithoutAnEndMark) {
    auto iso = std::make_shared<PCSX::CDRIso>(write("disc.iso", std::string(32 * 2048, '\x41')));
    EXPECT_TRUE(PCSX::CDRIsoFile(iso, 0).failed());
    PCSX::CDRIsoFile sized(iso, 1, 2048);
    std::string got(2048, '\0');
    ASSERT_EQ(sized.read(got.data(), 2048), 2048);
    EXPECT_EQ(got, std::string(2048, '\x41'));
}

// The sidecar promises more than the image has.
TEST_F(DiscImage, SectorThatCanNotBeRead) {
    std::string mds(0x200, '\0');
    mds.replace(0, 4, "MEDI");
    mds.replace(0x50, 4, le32(0x58));
    mds.replace(0x66, 2, le16(1));
    mds.replace(0x6c, 4, le32(0x100));
    mds.replace(0x100, 1, "\xaa");
    mds.replace(0x10a, 1, "\2");
    mds.replace(0x10c, 4, le32(0x180));
    mds.replace(0x184, 4, le32(300));
    write("disc.mds", mds);
    auto iso = std::make_shared<PCSX::CDRIso>(write("disc.mdf", sectors(10)));
    ASSERT_EQ(iso->getLength(1).toLBA(), 300u);
    PCSX::CDRIsoFile file(iso, 100, 2048);
    uint8_t buffer[16];
    EXPECT_EQ(file.read(buffer, 16), -1);
    EXPECT_EQ(file.read(buffer, 16), -1);
}

// A volume descriptor whose root directory has the given size, and whatever is at sector 20 as its contents.
// A length for extended attributes says what comes ahead of the file's data, not how long its record is.
TEST_F(DiscImage, DirectoryRecords) {
    std::string iso(40 * 2048, '\0');
    auto record = [&iso](size_t at, uint32_t lba, uint32_t size, char flags, std::string_view name, char extended) {
        const size_t length = 33 + name.size() + (name.size() + 1) % 2;
        iso[at] = char(length);
        iso[at + 1] = extended;
        iso.replace(at + 2, 4, le32(lba));
        iso.replace(at + 10, 4, le32(size));
        iso[at + 25] = flags;
        iso[at + 32] = char(name.size());
        iso.replace(at + 33, name.size(), name);
        return at + length;
    };
    iso.replace(16 * 2048, 7, "\1CD001\1", 7);
    record(16 * 2048 + 156, 20, 2048, 2, std::string_view("\0", 1), 0);
    iso.replace(17 * 2048, 7,
                "\xff"
                "CD001\1",
                7);
    size_t at = record(20 * 2048, 20, 2048, 2, std::string_view("\0", 1), 0);
    at = record(at, 20, 2048, 2, "\1", 0);
    at = record(at, 21, 2048, 2, "DATA", 0);
    at = record(at, 30, 4, 0, "FIRST.TXT;1", 1);
    record(at, 32, 4, 0, "SECOND.TXT;1", 0);
    record(21 * 2048, 33, 4, 0, "THIRD.TXT;1", 0);
    iso.replace(31 * 2048, 4, "ONE.");
    iso.replace(32 * 2048, 4, "TWO.");
    iso.replace(33 * 2048, 4, "3...");
    PCSX::ISO9660Reader reader(std::make_shared<PCSX::CDRIso>(write("disc.iso", iso)));
    ASSERT_FALSE(reader.failed());
    auto contents = [&reader](std::string_view name) -> std::string {
        PCSX::IO<PCSX::File> file(reader.open(name));
        return file->failed() ? "failed" : file->readString(4);
    };
    EXPECT_EQ(contents("FIRST.TXT;1"), "ONE.");
    EXPECT_EQ(contents("SECOND.TXT;1"), "TWO.");
    EXPECT_EQ(contents("DATA/THIRD.TXT;1"), "3...");
    EXPECT_EQ(contents("DATA/DATA"), "failed");
}

TEST_F(DiscImage, SeekingAheadOfAFile) {
    PCSX::CDRIsoFile file(std::make_shared<PCSX::CDRIso>(write("disc.bin", sectors(10))), 1, 100,
                          PCSX::IEC60908b::SectorMode::M2_FORM1);
    EXPECT_EQ(file.rSeek(-5, SEEK_SET), 0);
    EXPECT_EQ(file.rSeek(-101, SEEK_END), 0);
    EXPECT_EQ(file.wSeek(-5, SEEK_SET), 0);
    EXPECT_EQ(file.size(), 100u);
}

TEST_F(DiscImage, DirectoryWithAnImpossibleSize) {
    for (uint32_t size : {0xffffffffu, 0x7fffffffu}) {
        for (char fill : {'\0', '\1'}) {
            SCOPED_TRACE(size);
            std::string iso(40 * 2048, '\0');
            iso.replace(16 * 2048, 7, "\1CD001\1", 7);
            iso.replace(16 * 2048 + 156, 1, "\x22");
            iso.replace(16 * 2048 + 156 + 2, 4, le32(20));
            iso.replace(16 * 2048 + 156 + 10, 4, le32(size));
            iso.replace(16 * 2048 + 156 + 25, 1, "\2");
            iso.replace(16 * 2048 + 156 + 32, 1, "\1");
            iso.replace(17 * 2048, 7,
                        "\xff"
                        "CD001\1",
                        7);
            iso.replace(20 * 2048, 2048, std::string(2048, fill));
            PCSX::ISO9660Reader reader(std::make_shared<PCSX::CDRIso>(write("disc.iso", iso)));
            ASSERT_FALSE(reader.failed());
            PCSX::IO<PCSX::File> file(reader.open("SYSTEM.CNF;1"));
            EXPECT_TRUE(file->failed());
        }
    }
}
