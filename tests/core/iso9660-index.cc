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

#include "cdrom/iso9660-index.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "cdrom/cdriso.h"
#include "cdrom/iso9660-reader.h"
#include "core/arguments.h"
#include "core/commandline.h"
#include "core/psxemulator.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "support/file.h"
#include "support/uvfile.h"
#include "supportpsx/iso9660-builder.h"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

using Index = PCSX::ISO9660Index;

static Index::Entry entry(const char* path, uint32_t lba, uint32_t sectors) {
    return {path, lba, sectors * 2048, sectors, false, {}};
}

static std::string at(const Index& index, uint32_t lba) {
    auto found = index.find(lba);
    return found ? found->path : "";
}

TEST(ISO9660Index, Empty) { EXPECT_EQ(Index().find(0), nullptr); }

TEST(ISO9660Index, FindsTheFileHoldingASector) {
    Index index({entry("C", 40, 5), entry("A", 22, 1), entry("B", 23, 10)});
    EXPECT_EQ(at(index, 0), "");
    EXPECT_EQ(at(index, 21), "");
    EXPECT_EQ(at(index, 22), "A");
    EXPECT_EQ(at(index, 23), "B");
    EXPECT_EQ(at(index, 32), "B");
    EXPECT_EQ(at(index, 33), "");
    EXPECT_EQ(at(index, 40), "C");
    EXPECT_EQ(at(index, 44), "C");
    EXPECT_EQ(at(index, 45), "");
}

// Discs have files covering others, and empty files sharing a sector with the next one.
TEST(ISO9660Index, OverlapsAndEmptyFiles) {
    Index index({entry("ALL", 100, 1000), entry("IN", 200, 10), entry("EMPTY", 300, 0), entry("NEXT", 300, 2)});
    EXPECT_EQ(at(index, 199), "ALL");
    EXPECT_EQ(at(index, 205), "IN");
    EXPECT_EQ(at(index, 210), "ALL");
    EXPECT_EQ(at(index, 300), "NEXT");
    EXPECT_EQ(at(index, 302), "ALL");
    EXPECT_EQ(at(index, 1099), "ALL");
    EXPECT_EQ(at(index, 1100), "");
}

// A size close to 4GB, as a corrupt directory record holds.
TEST(ISO9660Index, HugeEntry) {
    Index index({entry("HUGE", 0xfffffff0, 0x1000), entry("A", 22, 1)});
    EXPECT_EQ(at(index, 0xffffffff), "HUGE");
    EXPECT_EQ(at(index, 5), "");
}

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

class ISO9660IndexDisc : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_path =
            std::filesystem::temp_directory_path() / ("pcsx-redux-isoindex-" + std::to_string(::getpid()) + ".bin");
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    static PCSX::IO<PCSX::File> content(size_t size) {
        std::vector<uint8_t> bytes(size, 0x5a);
        PCSX::IO<PCSX::File> file(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
        file->write(bytes.data(), bytes.size());
        file->rSeek(0, SEEK_SET);
        return file;
    }

    // CDRIso reads through UvFile, which needs the uv thread.
    PCSX::UvThreadOp::UvThread m_uvThread;
    TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    std::filesystem::path m_path;
};

}  // namespace

TEST_F(ISO9660IndexDisc, WalksTheDirectories) {
    uint32_t mainLBA, movieLBA;
    {
        PCSX::IO<PCSX::File> out(new PCSX::PosixFile(m_path, PCSX::FileOps::TRUNCATE));
        PCSX::ISO9660Builder builder(out);
        builder.writeLicense();
        auto root = builder.createRoot();
        auto main = builder.createFile(root, "MAIN.EXE", content(5000));
        auto dir = builder.createDir(root, "DATA");
        auto movie = builder.createFile(dir, "MOVIE.STR", content(2048));
        // 12 sectors, counted 2048 bytes each as the retail discs do.
        movie->setHasXA(true);
        movie->getXA().get<PCSX::ISO9660LowLevel::DirEntry_XA_Attribs>().value = 0x3d55;
        movie->setDeclaredSize(12 * 2048);
        // A directory claiming to hold 2GB.
        builder.createDir(root, "HUGE")->setDeclaredSize(0x7ffff800);
        builder.close(1);
        mainLBA = main->getLBA();
        movieLBA = movie->getLBA();
    }
    auto iso = std::make_shared<PCSX::CDRIso>(m_path);
    ASSERT_FALSE(iso->failed());
    PCSX::ISO9660Reader reader(iso);
    ASSERT_FALSE(reader.failed());
    Index index(reader);

    EXPECT_EQ(at(index, mainLBA), "MAIN.EXE;1");
    EXPECT_EQ(at(index, mainLBA + 2), "MAIN.EXE;1");
    EXPECT_NE(at(index, mainLBA + 3), "MAIN.EXE;1");
    EXPECT_EQ(at(index, movieLBA), "DATA/MOVIE.STR;1");
    auto found = index.find(movieLBA);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->sectors, 12u);
    EXPECT_FALSE(found->isDirectory);
    // The end of the disc bounds what a corrupt size can add.
    EXPECT_LT(index.entries().size(), 1000u);
}
