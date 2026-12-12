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

#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include "gtest/gtest.h"
#include "main/main.h"

// report-scratchpad hands every chunk of its cester junitxml report to
// REPORT_WRITE from the first 1KB of the scratchpad, through all three of its
// segments, so the report only arrives whole if that path does. Run with
// PCSX_TEST_REPORT_DIR pointed at a scratch directory, and check the report.

namespace {

void setReportDir(const char* value) {
#ifdef _WIN32
    _putenv_s("PCSX_TEST_REPORT_DIR", value ? value : "");
#else
    if (value) {
        setenv("PCSX_TEST_REPORT_DIR", value, 1);
    } else {
        unsetenv("PCSX_TEST_REPORT_DIR");
    }
#endif
}

class ReportDir {
  public:
    explicit ReportDir(const char* value) {
        if (const char* old = getenv("PCSX_TEST_REPORT_DIR")) m_old = old;
        setReportDir(value);
    }
    ~ReportDir() { setReportDir(m_old ? m_old->c_str() : nullptr); }

  private:
    std::optional<std::string> m_old;
};

void checkScratchpadReport(const char* core) {
    auto dir = std::filesystem::temp_directory_path() / (std::string("scratchpad-report-") + core);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    ASSERT_FALSE(ec) << "cannot clear " << dir.string() << ": " << ec.message();
    std::filesystem::create_directories(dir);
    int ret;
    {
        ReportDir collect(dir.string().c_str());
        MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode",
                            (std::string("-") + core).c_str(), "-loadexe",
                            "src/mips/tests/tooling/report-scratchpad/report-scratchpad.ps-exe");
        ret = invoker.invoke();
    }
    EXPECT_EQ(ret, 0);

    auto path = dir / "guest" / (std::string("report-scratchpad.") + core + ".xml");
    std::string doc;
    {
        std::ifstream in(path, std::ios::binary);
        ASSERT_TRUE(in.good()) << "no report at " << path.string();
        std::stringstream buffer;
        buffer << in.rdbuf();
        doc = buffer.str();
    }

    // Nothing ahead of the declaration, and the guest's refused chunk, a run
    // of '<', nowhere in it.
    EXPECT_EQ(doc.rfind("<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\n", 0), 0u) << doc;
    EXPECT_EQ(doc.find("<<"), std::string::npos) << doc;
    EXPECT_NE(doc.find("<testsuite tests=\"1\" failures=\"0\""), std::string::npos) << doc;
    EXPECT_NE(doc.find("name=\"scratchpad_edge\""), std::string::npos) << doc;
    std::string_view closing = "</testsuite>";
    auto last = doc.find_last_not_of("\r\n");
    ASSERT_NE(last, std::string::npos) << doc;
    EXPECT_EQ(doc.rfind(closing), last + 1 - closing.size()) << doc;
    std::filesystem::remove_all(dir, ec);
}

}  // namespace

TEST(GuestCommand, ReportScratchpadInterpreter) { checkScratchpadReport("interpreter"); }

TEST(GuestCommand, ReportScratchpadDynarec) { checkScratchpadReport("dynarec"); }
