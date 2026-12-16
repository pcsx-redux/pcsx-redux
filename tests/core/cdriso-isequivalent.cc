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

// The ISO browser's repair refuses a destination the loaded image reads from. A multi-file
// CUE image reads its later tracks and its subchannel data from their own files, so each counts.

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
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

class CDRIsoEquivalent : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_dir = std::filesystem::temp_directory_path() / ("pcsx-redux-isoequiv-test-" + std::to_string(::getpid()));
        std::filesystem::remove_all(m_dir);
        std::filesystem::create_directories(m_dir);
        std::ofstream(m_dir / "track1.bin", std::ios::binary) << std::string(300 * 2352, '\0');
        std::ofstream(m_dir / "track2.bin", std::ios::binary) << std::string(300 * 2352, '\0');
        std::ofstream(m_dir / "other.bin", std::ios::binary) << std::string(2352, '\0');
        std::ofstream(m_dir / "disc.sub", std::ios::binary) << std::string(600 * 96, '\0');
        std::ofstream(m_dir / "disc.cue") << "FILE \"track1.bin\" BINARY\n"
                                             "  TRACK 01 MODE2/2352\n"
                                             "    INDEX 01 00:00:00\n"
                                             "FILE \"track2.bin\" BINARY\n"
                                             "  TRACK 02 AUDIO\n"
                                             "    INDEX 01 00:00:00\n";
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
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

TEST_F(CDRIsoEquivalent, EveryFileOfAMultiFileCue) {
    PCSX::CDRIso iso(m_dir / "disc.cue");
    ASSERT_FALSE(iso.failed());
    ASSERT_EQ(iso.getTN(), 2);
    EXPECT_EQ(iso.isEquivalent(m_dir / "track1.bin"), std::optional<bool>(true));
    EXPECT_EQ(iso.isEquivalent(m_dir / "track2.bin"), std::optional<bool>(true));
    EXPECT_EQ(iso.isEquivalent(m_dir / "disc.sub"), std::optional<bool>(true));
    EXPECT_EQ(iso.isEquivalent(m_dir / "other.bin"), std::optional<bool>(false));
}
