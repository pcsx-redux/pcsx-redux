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
#include "cdrom/ppf.h"
#include "core/arguments.h"
#include "core/commandline.h"
#include "core/psxemulator.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "support/uvfile.h"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace {

const char* const c_argv[] = {"pcsx-redux", "-testmode"};

class TestSystem final : public PCSX::System {
  public:
    TestSystem() : m_commandLine(2, c_argv), m_args(m_commandLine) {}
    void softReset() override {}
    void hardReset() override {}
    void biosPutc(int) override {}
    const PCSX::Arguments& getArgs() const override { return m_args; }
    void printf(std::string&&) override {}
    void log(PCSX::LogClass, std::string&&) override {}
    void message(std::string&&) override {}
    void luaMessage(const std::string&, bool) override {}
    void update(bool) override {}
    void close() override {}
    void purgeAllEvents() override {}
    void testQuit(int) override {}

  private:
    PCSX::CommandLine m_commandLine;
    PCSX::Arguments m_args;
};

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
    TestSystem m_system;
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
    write("disc.ppf", "PPF10" + std::string(1, '\0') + std::string(50, ' ') + le32(16) + "\x01\xaa" + le32(32) +
                          "\x08\xbb\xbb");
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
            PCSX::CDRIso iso(write("disc.cbn", ciso(total, block) + std::string(4096, '\x41')));
            uint8_t buffer[2352];
            iso.readSectors(2, buffer, 1);
        }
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

TEST_F(DiscImage, TocLinesThatLackSomething) {
    const char* const c_lines[] = {
        "SILENCE 1000",
        "ZERO",
        "TRACK",
        "TRACK AUDIO\nFILE",
        "TRACK AUDIO\nFILE \"disc.bin",
        "TRACK AUDIO\nFILE \"disc.bin\"",
        "TRACK AUDIO\nFILE \"disc.bin\" #99999999999999 0 00:01:00",
        "TRACK AUDIO\nDATAFILE \"disc.bin\"",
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
    PCSX::CDRIso iso(write("disc.ecm", ecm + std::string(40 * 2352, '\0')));
    for (unsigned lba : {0u, 3u, 1u, 0u, 2u}) {
        SCOPED_TRACE(lba);
        const auto got = read(iso, lba);
        ASSERT_EQ(got.size(), 2352u);
        EXPECT_EQ(got.substr(24, 2048), std::string(2048, char(0x10 + lba)));
        EXPECT_EQ(got[12], char(lba));
    }
    EXPECT_EQ(read(iso, 4), "");
    EXPECT_EQ(read(iso, 0).substr(24, 2048), std::string(2048, '\x10'));
}

TEST_F(DiscImage, EcmThatClaimsMoreThanADisc) {
    // one record of 362500 mode 2 sectors
    PCSX::CDRIso iso(write("disc.ecm", std::string("ECM\0\x8e\xc0\x58", 7) + std::string(20 * 2352, '\0')));
    for (unsigned lba : {0u, 1u, 15u}) {
        uint8_t buffer[2352];
        iso.readSectors(lba, buffer, 1);
        iso.readTrack(MSF(0, 0, 0));
    }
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
