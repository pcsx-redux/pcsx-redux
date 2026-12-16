/***************************************************************************
 *   Copyright (C) 2025 PCSX-Redux authors                                 *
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

#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"
#include "main/main.h"

TEST(PSYQo, Interpreter) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-loadexe", "src/mips/tests/psyqo/psyqo/psyqo-tests.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

TEST(PSYQo, Dynarec) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec",
                        "-loadexe", "src/mips/tests/psyqo/psyqo/psyqo-tests.ps-exe");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

// The psyqo suite writes its snitch report (Catch2 XML) through REPORT_WRITE
// when the emulator collects one. report-fixture is a small suite that fails on
// purpose; these tests run it with PCSX_TEST_REPORT_DIR pointed at a scratch
// directory, so its failures never reach the CI results, and check the report.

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

bool isEntity(std::string_view s, size_t pos) {
    for (std::string_view e : {"&amp;", "&lt;", "&gt;", "&quot;", "&apos;"}) {
        if (s.substr(pos, e.size()) == e) return true;
    }
    return false;
}

// Enough of XML to catch a broken report: balanced elements, quoted attribute
// values, and no raw '<' or stray '&' in text or in attribute values.
std::string wellFormed(std::string_view s) {
    std::vector<std::string_view> open;
    bool sawRoot = false;
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '&') {
            if (!isEntity(s, i)) return "bare & at offset " + std::to_string(i);
            i++;
            continue;
        }
        if (s[i] != '<') {
            i++;
            continue;
        }
        if (s.substr(i, 2) == "<?") {
            auto end = s.find("?>", i);
            if (end == std::string_view::npos) return "unterminated declaration";
            i = end + 2;
            continue;
        }
        bool closing = s.substr(i, 2) == "</";
        size_t start = i + (closing ? 2 : 1);
        size_t n = start;
        while (n < s.size() && (std::isalnum(static_cast<unsigned char>(s[n])) || s[n] == '-' || s[n] == '_')) n++;
        if (n == start) return "raw < at offset " + std::to_string(i);
        std::string_view name = s.substr(start, n - start);
        size_t k = n;
        while (k < s.size() && s[k] != '>') {
            if (s[k] == '<') return "raw < inside a tag at offset " + std::to_string(k);
            if (s[k] == '"') {
                auto q = s.find('"', k + 1);
                if (q == std::string_view::npos) return "unterminated attribute at offset " + std::to_string(k);
                for (size_t p = k + 1; p < q; p++) {
                    if (s[p] == '<') return "raw < in an attribute at offset " + std::to_string(p);
                    if (s[p] == '&' && !isEntity(s, p)) return "bare & in an attribute at offset " + std::to_string(p);
                }
                k = q + 1;
                continue;
            }
            k++;
        }
        if (k == s.size()) return "unterminated tag";
        bool selfClosing = s[k - 1] == '/';
        if (closing) {
            if (open.empty() || open.back() != name) return "mismatched </" + std::string(name) + ">";
            open.pop_back();
        } else {
            if (open.empty()) {
                if (sawRoot) return "second root element";
                sawRoot = true;
            }
            if (!selfClosing) open.push_back(name);
        }
        i = k + 1;
    }
    if (!open.empty()) return "unclosed <" + std::string(open.back()) + ">";
    if (!sawRoot) return "no root element";
    return "";
}

// The TestCase elements of a report, keyed by their (escaped) name attribute.
std::vector<std::pair<std::string, std::string>> testCases(const std::string& doc) {
    std::vector<std::pair<std::string, std::string>> cases;
    static const std::string tag = "<TestCase name=\"";
    for (auto pos = doc.find(tag); pos != std::string::npos; pos = doc.find(tag, pos + 1)) {
        auto nameEnd = doc.find('"', pos + tag.size());
        auto end = doc.find("</TestCase>", pos);
        if (nameEnd == std::string::npos || end == std::string::npos) break;
        cases.emplace_back(doc.substr(pos + tag.size(), nameEnd - pos - tag.size()), doc.substr(pos, end - pos));
    }
    return cases;
}

void checkReport(const char* core) {
    auto dir = std::filesystem::temp_directory_path() / (std::string("psyqo-report-") + core);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    ASSERT_FALSE(ec) << "cannot clear " << dir.string() << ": " << ec.message();
    std::filesystem::create_directories(dir);
    int ret;
    {
        ReportDir collect(dir.string().c_str());
        MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode",
                            (std::string("-") + core).c_str(), "-loadexe",
                            "src/mips/tests/psyqo/report-fixture/report-fixture.ps-exe");
        ret = invoker.invoke();
    }
    EXPECT_EQ(ret, 1);

    auto path = dir / "guest" / (std::string("report-fixture.") + core + ".xml");
    std::string doc;
    {
        std::ifstream in(path, std::ios::binary);
        ASSERT_TRUE(in.good()) << "no report at " << path.string();
        std::stringstream buffer;
        buffer << in.rdbuf();
        doc = buffer.str();
    }

    EXPECT_EQ(wellFormed(doc), "") << doc;
    auto cases = testCases(doc);
    ASSERT_EQ(cases.size(), 4u) << doc;
    auto find = [&](std::string_view name) -> std::string {
        for (auto& [n, body] : cases) {
            if (n == name) return body;
        }
        return "";
    };
    auto pass = find("fixture passes");
    auto fail = find("fixture fails &lt;a&gt; &amp; &lt;b&gt;");
    auto twice = find("fixture fails twice");
    auto skip = find("fixture skips");
    EXPECT_EQ(find("fixture hidden"), "");
    EXPECT_NE(pass.find("<OverallResult success=\"true\" skips=\"0\""), std::string::npos) << pass;
    EXPECT_NE(fail.find("(v &amp; 1) &lt; 0"), std::string::npos) << fail;
    EXPECT_NE(fail.find("<OverallResult success=\"false\""), std::string::npos) << fail;
    EXPECT_NE(twice.find("two &lt; 1"), std::string::npos) << twice;
    EXPECT_NE(twice.find("two == 5"), std::string::npos) << twice;
    EXPECT_NE(skip.find("not on this target &lt;&amp;&gt;"), std::string::npos) << skip;
    EXPECT_NE(skip.find("skips=\"1\""), std::string::npos) << skip;
    EXPECT_NE(doc.find("<OverallResultsCases successes=\"2\" failures=\"2\" expectedFailures=\"0\" skips=\"1\""),
              std::string::npos)
        << doc;
    std::filesystem::remove_all(dir, ec);
}

void checkNoReport(const char* core) {
    int ret;
    {
        ReportDir none(nullptr);
        MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode",
                            (std::string("-") + core).c_str(), "-loadexe",
                            "src/mips/tests/psyqo/report-fixture/report-fixture.ps-exe");
        ret = invoker.invoke();
    }
    EXPECT_EQ(ret, 1);
}

}  // namespace

TEST(PSYQo, ReportWellFormedCheck) {
    EXPECT_EQ(wellFormed("<a b=\"x &amp; y\"><c/>1 &lt; 2</a>"), "");
    EXPECT_NE(wellFormed("<a>1 < 2</a>"), "");
    EXPECT_NE(wellFormed("<a>x & y</a>"), "");
    EXPECT_NE(wellFormed("<a b=\"x & y\"/>"), "");
    EXPECT_NE(wellFormed("<a><b></a>"), "");
    EXPECT_NE(wellFormed("<a>"), "");
    EXPECT_EQ(wellFormed("<a/>"), "");
    EXPECT_NE(wellFormed("<a></a><b/>"), "");
    EXPECT_NE(wellFormed("<a/><b/>"), "");
}

TEST(PSYQo, ReportInterpreter) { checkReport("interpreter"); }

TEST(PSYQo, ReportDynarec) { checkReport("dynarec"); }

TEST(PSYQo, NoReportInterpreter) { checkNoReport("interpreter"); }

TEST(PSYQo, NoReportDynarec) { checkNoReport("dynarec"); }
