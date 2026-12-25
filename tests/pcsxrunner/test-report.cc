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

#include "test-report.h"

#include <fstream>
#include <system_error>

#include "gtest/gtest.h"
#include "main/main.h"

std::filesystem::path testReportDirectory(const std::string& output) {
    static const std::string prefix = "xml:";
    if (output.size() <= prefix.size() || output.compare(0, prefix.size(), prefix) != 0) return {};
    // Like gtest, relative to the directory the run was started from.
    auto path = std::filesystem::path(::testing::UnitTest::GetInstance()->original_working_dir()) /
                output.substr(prefix.size());
    std::error_code ec;
    if (path.has_filename() && std::filesystem::is_directory(path, ec)) return path;
    return path.parent_path();
}

std::filesystem::path testReportDirectory() { return testReportDirectory(::testing::GTEST_FLAG(output)); }

void addTestReport(std::vector<std::string>& args, const std::filesystem::path& directory) {
    std::filesystem::path exe;
    std::string core = "dynarec";
    for (size_t i = 0; i < args.size(); i++) {
        auto& arg = args[i];
        // A run that sets up PCDRV or the arguments of the guest itself is left alone.
        if (arg.starts_with("-pcdrv") || arg == "-no-pcdrv" || arg.starts_with("-guestarg")) return;
        if (arg == "-interpreter") core = "interpreter";
        if (arg == "-loadexe" && i + 1 < args.size()) exe = args[i + 1];
    }
    if (exe.empty()) return;
    auto name = exe.stem().string() + "." + core;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    auto file = name + ".xml";
    for (unsigned n = 2; std::filesystem::exists(directory / file, ec); n++) {
        file = name + "." + std::to_string(n) + ".xml";
    }
    auto base = directory.u8string();
    args.insert(args.end(), {"-pcdrv", "-pcdrvbase", reinterpret_cast<const char*>(base.c_str()), "-guestarg",
                             "--reporter", "-guestarg", "xml", "-guestarg", "--out", "-guestarg", file});
}

namespace {

// When gtest writes an XML report, the guest tests write theirs next to it, in the directory guest.
// This is an environment because the flag is only known once main() has initialized gtest.
class TestReportEnvironment : public ::testing::Environment {
  public:
    void SetUp() override {
        auto dir = testReportDirectory();
        if (dir.empty()) return;
        MainInvoker::setArgsHook([dir](std::vector<std::string>& args) { addTestReport(args, dir / "guest"); });
    }
};

[[maybe_unused]] ::testing::Environment* const s_environment =
    ::testing::AddGlobalTestEnvironment(new TestReportEnvironment);

}  // namespace

TEST(TestReportDirectory, NoXmlOutput) {
    EXPECT_TRUE(testReportDirectory("").empty());
    EXPECT_TRUE(testReportDirectory("xml").empty());
    EXPECT_TRUE(testReportDirectory("xml:").empty());
    EXPECT_TRUE(testReportDirectory("json:/no-such-dir/").empty());
    EXPECT_TRUE(testReportDirectory("/no-such-dir/report.xml").empty());
}

TEST(TestReportDirectory, TrailingSeparator) {
    auto base = std::filesystem::temp_directory_path() / "no-such-dir";
    EXPECT_EQ(testReportDirectory("xml:" + (base / "").string()), base);
}

TEST(TestReportDirectory, File) {
    auto base = std::filesystem::temp_directory_path() / "no-such-dir";
    EXPECT_EQ(testReportDirectory("xml:" + (base / "report.xml").string()), base);
}

TEST(TestReportDirectory, ExistingDirectory) {
    auto dir = std::filesystem::temp_directory_path() / "test-report-directory";
    std::filesystem::create_directories(dir);
    EXPECT_EQ(testReportDirectory("xml:" + dir.string()), dir);
    std::error_code ec;
    std::filesystem::remove(dir, ec);
}

TEST(TestReportDirectory, Relative) {
    std::filesystem::path start = ::testing::UnitTest::GetInstance()->original_working_dir();
    EXPECT_EQ(testReportDirectory("xml:report.xml"), start);
    EXPECT_EQ(testReportDirectory("xml:no-such-dir/report.xml"), start / "no-such-dir");
}

TEST(TestReportArgs, Added) {
    auto dir = std::filesystem::temp_directory_path() / "test-report-args";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const std::vector<std::string> base = {"pcsx-redux", "-interpreter", "-loadexe", "some/dir/cpu.ps-exe"};
    auto args = base;
    addTestReport(args, dir);
    ASSERT_GT(args.size(), base.size());
    EXPECT_EQ(args.back(), "cpu.interpreter.xml");
    EXPECT_TRUE(std::filesystem::is_directory(dir));

    // The report of an earlier run is kept.
    std::ofstream(dir / "cpu.interpreter.xml") << "x";
    args = base;
    addTestReport(args, dir);
    EXPECT_EQ(args.back(), "cpu.interpreter.2.xml");

    args = {"pcsx-redux", "-loadexe", "cpu.ps-exe", "-dynarec"};
    addTestReport(args, dir);
    EXPECT_EQ(args.back(), "cpu.dynarec.xml");
    std::filesystem::remove_all(dir, ec);
}

TEST(TestReportArgs, NotAdded) {
    for (std::vector<std::string> base : {std::vector<std::string>{"pcsx-redux", "-dumpproto"},
                                          {"pcsx-redux", "-loadexe", "a.ps-exe", "-no-pcdrv"},
                                          {"pcsx-redux", "-loadexe", "a.ps-exe", "-pcdrv", "-pcdrvbase", "."},
                                          {"pcsx-redux", "-guestarg", "x", "-loadexe", "a.ps-exe"}}) {
        auto args = base;
        addTestReport(args, "no-such-dir");
        EXPECT_EQ(args, base);
    }
    EXPECT_FALSE(std::filesystem::exists("no-such-dir"));
}
