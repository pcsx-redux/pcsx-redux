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

// GetlocP's SubQ comes from CDRIso::getLocP. A sector listed in the image's SBI file must not
// report its position, which is what LibCrypt reads its key from.

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <string>

#include "cdrom/cdriso.h"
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
    void printf(std::string&& s) override { m_printed += s; }
    void log(PCSX::LogClass, std::string&&) override {}
    void message(std::string&&) override {}
    void luaMessage(const std::string&, bool) override {}
    void update(bool) override {}
    void close() override {}
    void purgeAllEvents() override {}
    void testQuit(int) override {}
    std::string m_printed;

  private:
    PCSX::CommandLine m_commandLine;
    PCSX::Arguments m_args;
};

class CDRIsoSBI : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_dir = std::filesystem::temp_directory_path() / ("pcsx-redux-sbi-test-" + std::to_string(::getpid()));
        std::filesystem::remove_all(m_dir);
        std::filesystem::create_directories(m_dir);
        // 300 raw sectors of a single data track, from 00:02:00.
        std::ofstream(m_dir / "disc.bin", std::ios::binary) << std::string(300 * 2352, '\0');
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }
    // One redump-style entry: BCD MSF, type 1, ten bytes of replacement SubQ.
    void writeSBI(uint8_t m, uint8_t s, uint8_t f) {
        std::string sbi("SBI\0", 4);
        sbi += std::string{char(m), char(s), char(f), char(1)};
        sbi += std::string(10, '\x41');
        std::ofstream(m_dir / "disc.sbi", std::ios::binary) << sbi;
    }

    // Several entries in one file, each {m, s, f, format}, with the payload size the format defines.
    void writeSBI(std::initializer_list<std::array<uint8_t, 4>> entries) {
        std::string sbi("SBI\0", 4);
        for (auto& e : entries) {
            sbi += std::string{char(e[0]), char(e[1]), char(e[2]), char(e[3])};
            sbi += std::string(e[3] == 1 ? 10 : 3, '\x41');
        }
        std::ofstream(m_dir / "disc.sbi", std::ios::binary) << sbi;
    }

    // CDRIso reads through UvFile, which needs the uv thread.
    PCSX::UvThreadOp::UvThread m_uvThread;
    TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    std::filesystem::path m_dir;
};

}  // namespace

TEST_F(CDRIsoSBI, ListedSectorReportsNoPosition) {
    writeSBI(0x00, 0x02, 0x16);
    PCSX::CDRIso iso(m_dir / "disc.bin");
    ASSERT_FALSE(iso.failed());

    uint8_t locP[8];
    ASSERT_TRUE(iso.getLocP(PCSX::IEC60908b::MSF{0, 2, 16}, locP));
    EXPECT_EQ(locP[0], 0x01);  // track
    EXPECT_EQ(locP[1], 0x01);  // index
    for (unsigned i = 2; i < 8; i++) EXPECT_EQ(locP[i], 0) << "byte " << i;

    // The sectors around it keep their position.
    ASSERT_TRUE(iso.getLocP(PCSX::IEC60908b::MSF{0, 2, 15}, locP));
    EXPECT_EQ(locP[5], 0x00);
    EXPECT_EQ(locP[6], 0x02);
    EXPECT_EQ(locP[7], 0x15);
    EXPECT_EQ(locP[4], 0x15);  // relative frame, track 1 starts at 00:02:00
    ASSERT_TRUE(iso.getLocP(PCSX::IEC60908b::MSF{0, 2, 17}, locP));
    EXPECT_EQ(locP[7], 0x17);
}

TEST_F(CDRIsoSBI, NoSBIFileReportsEveryPosition) {
    PCSX::CDRIso iso(m_dir / "disc.bin");
    ASSERT_FALSE(iso.failed());

    uint8_t locP[8];
    ASSERT_TRUE(iso.getLocP(PCSX::IEC60908b::MSF{0, 2, 16}, locP));
    EXPECT_EQ(locP[5], 0x00);
    EXPECT_EQ(locP[6], 0x02);
    EXPECT_EQ(locP[7], 0x16);
}

TEST_F(CDRIsoSBI, ShortFormatRecordsKeepTheFileAligned) {
    // Formats 2 and 3 carry 3 payload bytes, not 10: every entry after them must still be found.
    writeSBI({{0x00, 0x02, 0x10, 2}, {0x00, 0x02, 0x20, 3}, {0x00, 0x02, 0x30, 1}, {0x00, 0x02, 0x40, 2}});
    PCSX::CDRIso iso(m_dir / "disc.bin");
    ASSERT_FALSE(iso.failed());

    uint8_t locP[8];
    for (uint8_t f : {0x10, 0x20, 0x30, 0x40}) {
        ASSERT_TRUE(iso.getLocP(PCSX::IEC60908b::MSF{0, 2, uint8_t((f >> 4) * 10)}, locP));
        for (unsigned i = 2; i < 8; i++) EXPECT_EQ(locP[i], 0) << "frame " << int(f) << " byte " << i;
    }
    ASSERT_TRUE(iso.getLocP(PCSX::IEC60908b::MSF{0, 2, 11}, locP));
    EXPECT_EQ(locP[7], 0x11);
}

TEST_F(CDRIsoSBI, HasSBIFollowsTheFile) {
    {
        PCSX::CDRIso iso(m_dir / "disc.bin");
        ASSERT_FALSE(iso.failed());
        EXPECT_FALSE(iso.hasSBI());
    }
    writeSBI(0x00, 0x02, 0x16);
    PCSX::CDRIso iso(m_dir / "disc.bin");
    ASSERT_FALSE(iso.failed());
    EXPECT_TRUE(iso.hasSBI());
}

TEST(CDRIsoLibCrypt, KnownDiscs) {
    EXPECT_TRUE(PCSX::CDRIso::isLibCryptDisc("SLES01906"));   // Mission: Impossible (Europe)
    EXPECT_TRUE(PCSX::CDRIso::isLibCryptDisc("SCES01564"));   // Ape Escape (Europe)
    EXPECT_FALSE(PCSX::CDRIso::isLibCryptDisc("SLUS01016"));  // Mission: Impossible (USA)
    EXPECT_FALSE(PCSX::CDRIso::isLibCryptDisc(""));
    EXPECT_FALSE(PCSX::CDRIso::isLibCryptDisc("SLES0190"));
}

// The .sub and .sbi names are made from the image's, which can be in any script. "Nihon" is six bytes of
// UTF-8, and cutting a fixed number of bytes off the end of the name used to split its last character.
TEST_F(CDRIsoSBI, NonAsciiNames) {
    const std::filesystem::path name = u8"disc-\u65e5\u672c";
    auto withExt = [&](const char* ext) {
        auto ret = m_dir / name;
        ret += ext;
        return ret;
    };
    std::filesystem::rename(m_dir / "disc.bin", withExt(".bin"));
    {
        PCSX::CDRIso iso(withExt(".bin"));
        ASSERT_FALSE(iso.failed());
        EXPECT_EQ(m_system.m_printed.find("[+s"), std::string::npos) << m_system.m_printed;
    }

    writeSBI(0x00, 0x02, 0x16);
    std::filesystem::rename(m_dir / "disc.sbi", withExt(".sbi"));
    std::ofstream(withExt(".sub"), std::ios::binary) << std::string(300 * 96, '\0');
    PCSX::CDRIso iso(withExt(".bin"));
    ASSERT_FALSE(iso.failed());
    EXPECT_NE(m_system.m_printed.find("[+sub]"), std::string::npos) << m_system.m_printed;
    EXPECT_NE(m_system.m_printed.find("[+sbi]"), std::string::npos) << m_system.m_printed;
}

TEST_F(CDRIsoSBI, DotsInTheNamePickNoOtherImage) {
    std::filesystem::rename(m_dir / "disc.bin", m_dir / "disc v1.2.bin");
    std::ofstream(m_dir / "disc v1.sub", std::ios::binary) << std::string(300 * 96, '\0');
    PCSX::CDRIso iso(m_dir / "disc v1.2.bin");
    ASSERT_FALSE(iso.failed());
    EXPECT_EQ(m_system.m_printed.find("[+sub]"), std::string::npos) << m_system.m_printed;
}

// A cue sheet in an old code page: its FILE name is not UTF-8. Other systems use the bytes as they are.
#ifndef __APPLE__
TEST_F(CDRIsoSBI, CueSheetNotInUTF8) {
#ifdef _WIN32
    if (PCSX::pathFromBytes("\xe9") != std::filesystem::path(u8"\u00e9")) GTEST_SKIP() << "needs code page 1252";
#endif
    const char name[] = "disc-\xe9.bin";
    std::filesystem::rename(m_dir / "disc.bin", m_dir / PCSX::pathFromBytes(name));
    std::ofstream(m_dir / "other.cue", std::ios::binary)
        << "FILE \"" << name << "\" BINARY\r\n  TRACK 01 MODE2/2352\r\n    INDEX 01 00:00:00\r\n";
    PCSX::CDRIso iso(m_dir / "other.cue");
    ASSERT_FALSE(iso.failed());
    EXPECT_EQ(iso.getTN(), 1);
    EXPECT_EQ(iso.getTD(0), PCSX::IEC60908b::MSF(0, 6, 0));
}
#endif
