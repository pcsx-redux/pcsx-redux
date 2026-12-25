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
#include <string.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "cdrom/cdriso.h"
#include "cdrom/image-files.h"
#include "core/psxemulator.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "support/uvfile.h"
#include "tests/core/make-zip.h"
#include "tests/test-system.h"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace {

using namespace PCSX;
using PCSX::Tests::makeZip;
using PCSX::Tests::ZipMember;

// Raw sectors which each have their number in them, from the given one on.
std::string sectors(unsigned count, uint32_t first = 0) {
    std::string ret(count * 2352, '\0');
    for (unsigned i = 0; i < count; i++) {
        for (unsigned j = 0; j < 2352; j += 4) {
            const uint32_t word = (first + i) ^ (j << 20);
            memcpy(ret.data() + i * 2352 + j, &word, 4);
        }
    }
    return ret;
}

std::string volume(unsigned count) {
    std::string ret(count * 2048, '\0');
    ret.replace(16 * 2048, 6, "\1CD001");
    return ret;
}

std::string cueFor(std::string_view bin) {
    return "FILE \"" + std::string(bin) + "\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n";
}

class CDRIsoArchive : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = g_system;
        m_oldEmulator = g_emulator;
        g_system = &m_system;
        m_emulator = std::make_unique<Emulator>();
        g_emulator = m_emulator.get();
        m_dir = std::filesystem::temp_directory_path() / ("pcsx-redux-archive-test-" + std::to_string(::getpid()));
        std::filesystem::remove_all(m_dir);
        std::filesystem::create_directories(m_dir);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
        m_emulator.reset();
        g_emulator = m_oldEmulator;
        g_system = m_oldSystem;
    }
    std::filesystem::path write(std::string_view name, std::string_view contents) {
        const auto path = m_dir / name;
        std::ofstream(path, std::ios::binary) << contents;
        return path;
    }
    std::filesystem::path zip(std::string_view name, const std::vector<ZipMember>& members) {
        auto file = makeZip(members);
        return write(name, file->readStringAt(file->size(), 0));
    }
    std::vector<std::string> discs(const std::filesystem::path& archive) {
        std::vector<std::string> ret;
        for (auto& disc : ImageFiles::findDiscs(archive)) {
            ret.push_back(disc.lexically_relative(archive).generic_string());
        }
        return ret;
    }
    // Reads one sector the way the drive does, and gives the number it has in it.
    static uint32_t sectorAt(CDRIso& iso, uint32_t lba) {
        uint32_t sector[2352 / 4] = {};
        if (!iso.readTrack(IEC60908b::MSF(lba + 150))) return 0xffffffff;
        memcpy(sector, iso.getBuffer(), 16);
        return sector[0] ^ (12 << 20);
    }

    // CDRIso reads through UvFile, which needs the uv thread.
    UvThreadOp::UvThread m_uvThread;
    Tests::TestSystem m_system;
    System* m_oldSystem = nullptr;
    Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<Emulator> m_emulator;
    std::filesystem::path m_dir;
};

using Names = std::vector<std::string>;

}  // namespace

TEST_F(CDRIsoArchive, CueInAnArchive) {
    const auto path = zip("game.zip", {{"Game/game.cue",
                                        "FILE \"Track 1.bin\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n"
                                        "FILE \"Track 2.bin\" BINARY\n  TRACK 02 AUDIO\n    INDEX 01 00:00:00\n"},
                                       {"Game/Track 1.bin", sectors(1000), true},
                                       {"Game/Track 2.bin", sectors(300, 1000)}});
    CDRIso iso(path);
    ASSERT_FALSE(iso.failed());
    EXPECT_EQ(iso.getIsoPath(), path / "Game/game.cue");
    EXPECT_EQ(iso.getTN(), 2);
    EXPECT_EQ(iso.getTrackType(2), CDRIso::TrackType::CDDA);
    for (uint32_t lba : {999, 0, 16, 500, 499, 998}) EXPECT_EQ(sectorAt(iso, lba), lba);
    uint32_t audio[2352 / 4];
    ASSERT_TRUE(iso.readCDDA(IEC60908b::MSF(1007 + 150), reinterpret_cast<unsigned char*>(audio)));
    EXPECT_EQ(audio[0], 1007u);
    // Overwriting the archive would pull the disc out from under the game.
    EXPECT_EQ(iso.isEquivalent(path), std::optional<bool>(true));
}

// The path of a disc in an archive can be given back, which is what reloading the image does.
TEST_F(CDRIsoArchive, PathOfADisc) {
    const auto path = zip("game.zip", {{"disc1.cue", cueFor("disc1.bin")},
                                       {"disc1.bin", sectors(300), true},
                                       {"disc2.cue", cueFor("disc2.bin")},
                                       {"disc2.bin", sectors(300, 5000), true}});
    CDRIso first(path);
    EXPECT_EQ(sectorAt(first, 20), 20u);
    CDRIso second(path / "disc2.cue");
    ASSERT_FALSE(second.failed());
    EXPECT_EQ(sectorAt(second, 20), 5020u);
    CDRIso again(second.getIsoPath());
    EXPECT_EQ(sectorAt(again, 20), 5020u);
    CDRIso missing(path / "disc3.cue");
    EXPECT_TRUE(missing.failed());
}

TEST_F(CDRIsoArchive, RelativePath) {
    zip("game.zip", {{"disc.cue", cueFor("disc.bin")}, {"disc.bin", sectors(300), true}});
    const auto before = std::filesystem::current_path();
    std::filesystem::current_path(m_dir);
    for (auto path : {"game.zip", "./game.zip", "game.zip/disc.cue"}) {
        CDRIso iso{std::filesystem::path(path)};
        EXPECT_FALSE(iso.failed()) << path;
        EXPECT_EQ(sectorAt(iso, 20), 20u) << path;
    }
    std::filesystem::current_path(before);
}

// How some tools name the members. None of them is a file outside of the archive.
TEST_F(CDRIsoArchive, UnusualNames) {
    const std::string outside = write("disc.bin", sectors(300, 9000)).generic_string();
    for (std::string prefix : {"./", "/", "a/../"}) {
        const auto path =
            zip("game.zip", {{prefix + "disc.cue", cueFor("disc.bin")}, {prefix + "disc.bin", sectors(300), true}});
        CDRIso iso(path);
        ASSERT_FALSE(iso.failed()) << prefix;
        EXPECT_EQ(iso.getIsoPath(), path / "disc.cue");
        EXPECT_EQ(sectorAt(iso, 20), 20u) << prefix;
    }
    CDRIso iso(zip("other.zip", {{"disc.cue", cueFor(outside)}}));
    EXPECT_NE(sectorAt(iso, 20), 9020u);
}

TEST_F(CDRIsoArchive, SheetFromWindows) {
    CDRIso iso(zip("game.zip", {{"disc.cue", cueFor("CD\\disc.bin")}, {"CD/disc.bin", sectors(300), true}}));
    EXPECT_EQ(sectorAt(iso, 20), 20u);
}

// Same as on disk: whatever is wrong, there is no exception.
TEST_F(CDRIsoArchive, SheetsWithoutTheirImage) {
    const std::string toc = "CD_ROM_XA\nTRACK MODE2_RAW\nDATAFILE \"nope.bin\"\n";
    EXPECT_NO_THROW(CDRIso(zip("a.zip", {{"disc.toc", toc}, {"disc.bin", sectors(30)}})));
    ZipMember encrypted = {"nope.bin", sectors(30)};
    encrypted.flags = 1;
    EXPECT_NO_THROW(CDRIso(zip("d.zip", {{"disc.toc", toc}, encrypted}) / "disc.toc"));
    EXPECT_NO_THROW(CDRIso(zip("b.zip", {{"disc.cue", cueFor("nope.bin")}})));
    EXPECT_NO_THROW(CDRIso(zip("c.zip", {{"disc.cue", ""}})));
}

// Windows wrote the sheet, and the archive has the name the file had.
TEST_F(CDRIsoArchive, CaseOfTheNames) {
    const auto path = zip("game.zip", {{"GAME.CUE", cueFor("Game.Bin")}, {"game.bin", sectors(300), true}});
    CDRIso iso(path);
    ASSERT_FALSE(iso.failed());
    EXPECT_EQ(sectorAt(iso, 42), 42u);
}

TEST_F(CDRIsoArchive, SBIAndPPFInTheArchive) {
    std::string sbiFile("SBI\0", 4);
    sbiFile += std::string("\x00\x03\x08\x01", 4) + std::string(10, 'A');
    // One change of 2 bytes, at the start of the data of sector 20.
    std::string ppf = "PPF10" + std::string(1, '\0') + std::string(50, ' ');
    const uint32_t offset = 20 * 2352 + 24;
    ppf += std::string(reinterpret_cast<const char*>(&offset), 4) + "\2ok";
    const std::vector<ZipMember> image = {{"disc.cue", cueFor("disc.bin")}, {"disc.bin", sectors(300), true}};
    auto check = [](CDRIso& iso) {
        ASSERT_FALSE(iso.failed());
        EXPECT_TRUE(iso.hasSBI());
        const uint8_t msf[3] = {0x00, 0x03, 0x08};
        EXPECT_TRUE(iso.CheckSBI(msf));
        ASSERT_TRUE(iso.readTrack(IEC60908b::MSF(20 + 150)));
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(iso.getBuffer()) + 12, 2), "ok");
    };
    {
        auto members = image;
        members.push_back({"disc.sbi", sbiFile});
        members.push_back({"disc.ppf", ppf, true});
        CDRIso iso(zip("inside.zip", members));
        check(iso);
    }
    // Next to the archive, for a disc which came without them.
    write("disc.sbi", sbiFile);
    write("disc.ppf", ppf);
    CDRIso iso(zip("outside.zip", image));
    check(iso);
}

// Nothing is written into an archive: a patch made on its disc goes next to it.
TEST_F(CDRIsoArchive, SavingAPatch) {
    CDRIso iso(zip("game.zip", {{"cd/disc.cue", cueFor("disc.bin")}, {"cd/disc.bin", sectors(300), true}}));
    ASSERT_FALSE(iso.failed());
    iso.savePPF();
    EXPECT_TRUE(std::filesystem::exists(m_dir / "disc.ppf"));
}

// What was saved is newer than what came in the archive.
TEST_F(CDRIsoArchive, SavedPatchComesFirst) {
    auto patch = [](std::string_view text) {
        const uint32_t offset = 20 * 2352 + 24;
        return "PPF10" + std::string(1, '\0') + std::string(50, ' ') +
               std::string(reinterpret_cast<const char*>(&offset), 4) + "\2" + std::string(text);
    };
    const auto path = zip(
        "game.zip", {{"disc.cue", cueFor("disc.bin")}, {"disc.bin", sectors(300), true}, {"disc.ppf", patch("no")}});
    write("disc.ppf", patch("ok"));
    CDRIso iso(path);
    ASSERT_TRUE(iso.readTrack(IEC60908b::MSF(20 + 150)));
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(iso.getBuffer()) + 12, 2), "ok");
}

TEST_F(CDRIsoArchive, FindDiscs) {
    // In the order of their numbers, with only the cues when there are any.
    EXPECT_EQ(discs(zip("a.zip", {{"Game (Disc 10).cue", ""},
                                  {"Game (Disc 2).cue", ""},
                                  {"Game (Disc 2).bin", ""},
                                  {"Game (Disc 1).CUE", ""},
                                  {"__MACOSX/._Game (Disc 1).cue", ""},
                                  {"readme.txt", ""}})),
              (Names{"Game (Disc 1).CUE", "Game (Disc 2).cue", "Game (Disc 10).cue"}));
    // Other sheets are found through the image they are for.
    EXPECT_EQ(discs(zip("b.zip", {{"a.img", ""}, {"a.ccd", ""}, {"b.mdf", ""}, {"b.mds", ""}, {"c.bin", ""}})),
              (Names{"a.img", "b.mdf"}));
    // Others have to look like a disc.
    std::string raw = sectors(20);
    raw.replace(0, 12, std::string("\0\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\0", 12));
    EXPECT_EQ(discs(zip("c.zip", {{"a.iso", volume(20), true}})), Names{"a.iso"});
    EXPECT_EQ(discs(zip("d.zip", {{"a.bin", raw, true}, {"b.bin", sectors(20), true}, {"autoexec.lua", ""}})),
              Names{"a.bin"});
    EXPECT_EQ(discs(zip("e.zip", {{"bios.bin", std::string(512 * 1024, 'x'), true}, {"cut.bin", raw + "x"}})), Names{});
    EXPECT_EQ(discs(zip("f.zip", {{"b.iso", volume(20)}, {"a.iso", volume(20)}, {"c.ecm", "ECM"}})),
              (Names{"a.iso", "b.iso"}));
    // Not in the archive, by their name.
    EXPECT_EQ(discs(zip("g.zip", {{"../a.cue", ""}, {"a/../../b.cue", ""}})), Names{});
    // And not everything is an archive.
    EXPECT_EQ(discs(write("a.bin", sectors(20))), Names{});
    EXPECT_EQ(discs(m_dir), Names{});
    EXPECT_EQ(discs(m_dir / "nothing.zip"), Names{});
}

// On disk, everything is as it was.
TEST_F(CDRIsoArchive, OnDisk) {
    write("disc.bin", sectors(300));
    CDRIso iso(write("disc.cue", cueFor("disc.bin")));
    ASSERT_FALSE(iso.failed());
    EXPECT_FALSE(iso.getFiles().inArchive());
    EXPECT_EQ(sectorAt(iso, 7), 7u);
    CDRIso missing(m_dir / "nothing.cue");
    EXPECT_TRUE(missing.failed());
}
