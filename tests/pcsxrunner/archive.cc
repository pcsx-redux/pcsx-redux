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

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

#include "gtest/gtest.h"
#include "main/main.h"
#include "support/file.h"
#include "support/zip-internal.h"

namespace {

std::string archive1test1 = R"(
local success, result = pcall(function()
        Support.extra.dofile('dummy.lua')
end
)
if success then
        error('Should have failed to open dummy.lua')
end
Support.extra.dofile('overlay/test.lua')
ran.archive1test1 = true
)";
std::string archive1test2 = R"(
local notfile = Support.extra.open('dummy.nothere')
if not notfile:failed() then
        error('Should have failed to open dummy.nothere')
end
local success, result = pcall(function()
        Support.extra.addArchive('dummy.zip')
end
)
if success then
        error('Should have failed to open dummy.zip')
end
Support.extra.dofile('test1.lua')
ran.archive1test2 = true
)";
std::string archive1test3 = R"(
local file = Support.extra.open('arc/somedata.txt')
if file:failed() then
        error('Should have opened arc/somedata.txt')
end
local str = tostring(file:read(file:size()))
if str ~= 'This is some data' then
        error('Should have read the correct data from arc/somedata.txt')
end
Support.extra.dofile('test2.lua')
ran.archive1test3 = true
)";
std::string archive2test1 = R"(
Support.extra.addArchive('test1.zip')
Support.extra.dofile('arc/test3.lua')
ran.archive2test1 = true
)";
std::string archive2test2 = R"(
Support.extra.dofile('dir1/test.lua')
ran.archive2test2 = true
)";
std::string archive2autoexec = R"(
ran = {}
Support.extra.dofile('dir2/test.lua')
gotall = true
if not ran.archive1test1 then
        gotall = false
end
if not ran.archive1test2 then
        gotall = false
end
if not ran.archive1test3 then
        gotall = false
end
if not ran.archive2test1 then
        gotall = false
end
if not ran.archive2test2 then
        gotall = false
end
if not gotall then
        error('Not all tests ran successfully')
end
if not ran.overlaytest then
        error('Overlay test did not run successfully')
end
if ran.wrongoverlaytest then
        error('Wrong overlay test ran')
end
PCSX.quit(0)
)";
}  // namespace

void closeArchivesForTests();

class ArchiveTest : public ::testing::Test {
  private:
    void writeOneFile(PCSX::IO<PCSX::File> out, std::string_view filename, std::string_view contents) {
        PCSX::LocalFileHeader header;
        header.reset();
        header.get<PCSX::Signature>().value = 0x04034b50;
        header.get<PCSX::FilenameLength>().value = filename.size();
        header.get<PCSX::CompressedSize>().value = contents.size();
        header.get<PCSX::UncompressedSize>().value = contents.size();
        header.serialize(out);
        out->writeString(filename);
        out->writeString(contents);
    }

  protected:
    void SetUp() override {
        PCSX::IO<PCSX::File> out = new PCSX::PosixFile("test1.zip", PCSX::FileOps::TRUNCATE);
        writeOneFile(out, "arc/somedata.txt", "This is some data");
        writeOneFile(out, "arc/test1.lua", archive1test1);
        writeOneFile(out, "arc/test2.lua", archive1test2);
        writeOneFile(out, "arc/test3.lua", archive1test3);
        writeOneFile(out, "overlay/test.lua", "ran.overlaytest = true");
        out->write<uint32_t>(0x06054b50);
        out->close();
        out = new PCSX::PosixFile("test2.zip", PCSX::FileOps::TRUNCATE);
        writeOneFile(out, "dir1/test.lua", archive2test1);
        writeOneFile(out, "dir2/test.lua", archive2test2);
        writeOneFile(out, "autoexec.lua", archive2autoexec);
        writeOneFile(out, "overlay/test.lua", "ran.wrongoverlaytest = true");
        out->write<uint32_t>(0x06054b50);
        out->close();
    }
    void TearDown() override {
        closeArchivesForTests();
        std::filesystem::remove("test1.zip");
        std::filesystem::remove("test2.zip");
    }
};

TEST_F(ArchiveTest, test) {
    MainInvoker invoker("-no-ui", "-testmode", "-interpreter", "-luacov", "-archive", "test2.zip");
    int ret = invoker.invoke();
    EXPECT_EQ(ret, 0);
}

class ArchiveFilesTest : public ::testing::Test {
  protected:
    void writeZip(const char* path, std::initializer_list<std::pair<std::string_view, std::string_view>> entries) {
        PCSX::IO<PCSX::File> out = new PCSX::PosixFile(path, PCSX::FileOps::TRUNCATE);
        for (auto& [filename, contents] : entries) {
            PCSX::LocalFileHeader header;
            header.reset();
            header.get<PCSX::Signature>().value = 0x04034b50;
            header.get<PCSX::FilenameLength>().value = filename.size();
            header.get<PCSX::CompressedSize>().value = contents.size();
            header.get<PCSX::UncompressedSize>().value = contents.size();
            header.serialize(out);
            out->writeString(filename);
            out->writeString(contents);
        }
        out->write<uint32_t>(0x06054b50);
        out->close();
    }
    int run() {
        MainInvoker invoker("-no-ui", "-testmode", "-interpreter", "-archive", "files.zip");
        return invoker.invoke();
    }
    void TearDown() override {
        closeArchivesForTests();
        std::filesystem::remove("files.zip");
        std::filesystem::remove("files-inner.zip");
        std::filesystem::remove_all("archive-test-moddir");
    }
    // Runs archive-test-moddir/a.lua and expects it to return 'from archive'.
    static constexpr std::string_view c_runA = R"(
local success, result = pcall(function()
    local r = Support.extra.dofile('archive-test-moddir/a.lua')
    return r
end)
if success and result == 'from archive' then
    PCSX.quit(0)
else
    print('archive-test-moddir/a.lua returned: ' .. tostring(result))
    PCSX.quit(1)
end
)";
};

// A relative load inside an archive has to resolve inside the archive,
// whatever happens to exist in the current directory.
TEST_F(ArchiveFilesTest, HostDirectoryOfTheSameName) {
    std::filesystem::create_directories("archive-test-moddir");
    writeZip("files.zip", {{"archive-test-moddir/a.lua", "local r = Support.extra.dofile('b.lua')\nreturn r"},
                           {"archive-test-moddir/b.lua", "return 'from archive'"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

TEST_F(ArchiveFilesTest, HostFileOfTheSameName) {
    std::filesystem::create_directories("archive-test-moddir");
    {
        PCSX::IO<PCSX::File> out = new PCSX::PosixFile("archive-test-moddir/b.lua", PCSX::FileOps::TRUNCATE);
        out->writeString("return 'from disk'");
        out->close();
    }
    writeZip("files.zip", {{"archive-test-moddir/a.lua", "local r = Support.extra.dofile('b.lua')\nreturn r"},
                           {"archive-test-moddir/b.lua", "return 'from archive'"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

// Forwarding to another file with a tail call still loads it next to the calling file.
TEST_F(ArchiveFilesTest, TailCall) {
    writeZip("files.zip", {{"archive-test-moddir/a.lua", "return Support.extra.dofile('b.lua')"},
                           {"archive-test-moddir/b.lua", "return 'from archive'"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

// loadfile and open, with a path going up a directory first.
TEST_F(ArchiveFilesTest, LoadfileAndParentPath) {
    writeZip("files.zip", {{"archive-test-moddir/a.lua", R"(
local f = Support.extra.loadfile('../other/b.lua')
local data = Support.extra.open('../other/data.txt')
local r = f() .. ' ' .. tostring(data:read(data:size()))
if r ~= 'from archive and data' then error('got ' .. r) end
return 'from archive'
)"},
                           {"other/b.lua", "return 'from archive and'"},
                           {"other/data.txt", "data"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

// An archive's autoexec runs once when it is mounted, and not again when its files are used.
TEST_F(ArchiveFilesTest, AutoexecRunsOnce) {
    writeZip("files-inner.zip",
             {{"autoexec.lua", "autoexecRuns = (autoexecRuns or 0) + 1"}, {"lib/b.lua", "return 'from archive'"}});
    writeZip("files.zip", {{"archive-test-moddir/a.lua", R"(
Support.extra.addArchive('files-inner.zip')
local r = Support.extra.dofile('lib/b.lua')
Support.extra.dofile('lib/b.lua')
if autoexecRuns ~= 1 then error('autoexec ran ' .. tostring(autoexecRuns) .. ' times') end
return r
)"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

// Error messages name the archived file: missing files, runtime errors, syntax errors.
TEST_F(ArchiveFilesTest, ErrorMessages) {
    writeZip("files.zip", {{"archive-test-moddir/a.lua", R"(
local function expect(msg, needle)
    if not tostring(msg):find(needle, 1, true) then error('"' .. tostring(msg) .. '" does not mention "' .. needle .. '"') end
end
local ok, msg = pcall(Support.extra.dofile, 'nothere.lua')
if ok then error('nothere.lua loaded') end
expect(msg, 'nothere.lua')
ok, msg = pcall(function() local r = Support.extra.dofile('boom.lua') return r end)
if ok then error('boom.lua did not fail') end
expect(msg, 'archive-test-moddir/boom.lua:2:')
local f, err = Support.extra.loadfile('broken.lua')
if f then error('broken.lua compiled') end
expect(err, 'archive-test-moddir/broken.lua:1:')
return 'from archive'
)"},
                           {"archive-test-moddir/boom.lua", "local x = 1\nerror('boom')\n"},
                           {"archive-test-moddir/broken.lua", "this is not lua\n"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

// A file loaded from disk resolves "../" the way the host filesystem does. From a symlinked directory
// on POSIX systems that is next to the link target; Windows path parsing collapses ".." before
// following links, so there it is next to the link. Either way it matches opening the path directly.
TEST_F(ArchiveFilesTest, DiskFallbackThroughSymlink) {
    std::filesystem::create_directories("archive-test-moddir/real/inner");
    std::error_code ec;
    std::filesystem::create_directory_symlink("real/inner", "archive-test-moddir/link", ec);
    // Creating symlinks on Windows needs a privilege or developer mode, which CI may not have.
    if (ec) GTEST_SKIP() << "cannot create a directory symlink here: " << ec.message();
    auto writeDiskFile = [](const char* path, std::string_view contents) {
        PCSX::IO<PCSX::File> out = new PCSX::PosixFile(path, PCSX::FileOps::TRUNCATE);
        out->writeString(contents);
        out->close();
    };
    writeDiskFile("archive-test-moddir/real/inner/a.lua", "local r = Support.extra.dofile('../b.lua')\nreturn r");
    writeDiskFile("archive-test-moddir/real/b.lua", "return 'through the link'");
    writeDiskFile("archive-test-moddir/b.lua", "return 'next to the link'");
    std::string expected;
    {
        PCSX::IO<PCSX::File> in = new PCSX::PosixFile("archive-test-moddir/link/../b.lua");
        ASSERT_FALSE(in->failed());
        expected = in->readString(in->size());
    }
#ifndef _WIN32
    EXPECT_EQ(expected, "return 'through the link'");
#endif
    expected = expected.substr(std::string_view("return ").size());
    std::string autoexec = R"(
local success, result = pcall(function()
    local r = Support.extra.dofile('archive-test-moddir/link/a.lua')
    return r
end)
if success and result == )" +
                           expected + R"( then
    PCSX.quit(0)
else
    print('archive-test-moddir/link/a.lua returned: ' .. tostring(result))
    PCSX.quit(1)
end
)";
    writeZip("files.zip", {{"autoexec.lua", autoexec}});
    EXPECT_EQ(run(), 0);
}

// A helper defined in one file and called normally from another loads next to the file defining it.
TEST_F(ArchiveFilesTest, HelperFromTheLoadingFile) {
    writeZip("files.zip", {{"archive-test-moddir/a.lua", R"(
function loadNextToA(name)
    local r = Support.extra.dofile(name)
    return r
end
local r = Support.extra.dofile('sub/c.lua')
return r
)"},
                           {"archive-test-moddir/sub/c.lua", "local r = loadNextToA('b.lua')\nreturn r"},
                           {"archive-test-moddir/b.lua", "return 'from archive'"},
                           {"archive-test-moddir/sub/b.lua", "return 'next to the calling file'"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

// loadfile returns the chunk itself, so setfenv on it changes what the chunk sees.
TEST_F(ArchiveFilesTest, LoadfileSetfenv) {
    writeZip("files.zip", {{"archive-test-moddir/a.lua", R"(
local f = Support.extra.loadfile('b.lua')
setfenv(f, { answer = 'from archive' })
local r = f()
return r
)"},
                           {"archive-test-moddir/b.lua", "return answer"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

// Names used by an archive's autoexec resolve from the archive root, not next to the file that mounted it.
TEST_F(ArchiveFilesTest, AutoexecFromAMountingFile) {
    writeZip("files-inner.zip", {{"autoexec.lua", "autoexecGot = Support.extra.dofile('init.lua')"},
                                 {"init.lua", "return 'from archive'"},
                                 {"archive-test-moddir/init.lua", "return 'next to the mounting file'"}});
    writeZip("files.zip", {{"archive-test-moddir/a.lua", R"(
Support.extra.addArchive('files-inner.zip')
return autoexecGot
)"},
                           {"autoexec.lua", c_runA}});
    EXPECT_EQ(run(), 0);
}

// The `require` Lua function loads modules from archives, and resolves relative to the calling file.
TEST_F(ArchiveFilesTest, Require) {
    writeZip("files.zip", {{"archive-test-moddir/a.lua", R"(
local M = {}
function M.exported()
    return 'from archive'
end
return M
)"},
                           {"autoexec.lua", R"(
local success, result = pcall(function()
    local M = require('archive-test-moddir.a')
    return M.exported()
end)

if success and result == 'from archive' then
    PCSX.quit(0)
else
    print('archive-test-moddir.a returned: ' .. tostring(result))
    PCSX.quit(1)
end
)"}});
    EXPECT_EQ(run(), 0);
}

TEST_F(ArchiveFilesTest, RequireInit) {
    writeZip("files.zip", {{"archive-test-moddir/a/init.lua", R"(
local M = {}
function M.exported()
    return 'from archive'
end
return M
)"},
                           {"autoexec.lua", R"(
local success, result = pcall(function()
    local M = require('archive-test-moddir.a')
    return M.exported()
end)

if success and result == 'from archive' then
    PCSX.quit(0)
else
    print('archive-test-moddir.a returned: ' .. tostring(result))
    PCSX.quit(1)
end
)"}});
    EXPECT_EQ(run(), 0);
}

TEST_F(ArchiveFilesTest, RequireBoth) {
    writeZip("files.zip", {{"archive-test-moddir/a/init.lua", R"(
local M = {}
function M.exported()
    return 'from archive but wrong file'
end
return M
)"},
                           {"archive-test-moddir/a.lua", R"(
local M = {}
function M.exported()
    return 'from archive'
end
return M
)"},
                           {"autoexec.lua", R"(
local success, result = pcall(function()
    local M = require('archive-test-moddir.a')
    return M.exported()
end)

if success and result == 'from archive' then
    PCSX.quit(0)
else
    print('archive-test-moddir.a returned: ' .. tostring(result))
    PCSX.quit(1)
end
)"}});
    EXPECT_EQ(run(), 0);
}

TEST_F(ArchiveFilesTest, RequireNotPresent) {
    writeZip("files.zip", {{"archive-test-moddir/a/init.lua", R"(
local M = {}
function M.exported()
    return 'from archive but wrong file'
end
return M
)"},
                           {"archive-test-moddir/a.lua", R"(
local M = {}
function M.exported()
    return 'from archive'
end
return M
)"},
                           {"autoexec.lua", R"(
local success, result = pcall(require, 'unknown.or.non.present.a')

if success then
    print('require of a missing module returned: ' .. tostring(result))
    PCSX.quit(1)
elseif not tostring(result):find('unknown.or.non.present.a', 1, true) then
    print('error does not name the missing module: ' .. tostring(result))
    PCSX.quit(1)
else
    PCSX.quit(0)
end
)"}});
    EXPECT_EQ(run(), 0);
}

TEST_F(ArchiveFilesTest, RequireSiblingOfCaller) {
    writeZip("files.zip", {{"pkg/main.lua", R"(
return require('child')
)"},
                           {"pkg/child.lua", R"(
return 'sibling'
)"},
                           {"child.lua", R"(
return 'root'
)"},
                           {"autoexec.lua", R"(
local success, result = pcall(function() return require('pkg.main') end)

if success and result == 'sibling' then
    PCSX.quit(0)
else
    print('pkg.main returned: ' .. tostring(result))
    PCSX.quit(1)
end
)"}});
    EXPECT_EQ(run(), 0);
}

TEST_F(ArchiveFilesTest, RequireSiblingOfCallerInit) {
    writeZip("files.zip", {{"pkg/init.lua", R"(
local ok, child = pcall(require, 'child')
return child
)"},
                           {"pkg/child.lua", R"(
return 'sibling'
)"},
                           {"child.lua", R"(
return 'root'
)"},
                           {"autoexec.lua", R"(
local success, result = pcall(function() return require('pkg') end)

if success and result == 'sibling' then
    PCSX.quit(0)
else
    print('pkg returned: ' .. tostring(result))
    PCSX.quit(1)
end
)"}});
    EXPECT_EQ(run(), 0);
}

// Every package gets its own module, and the same one each time.
TEST_F(ArchiveFilesTest, RequireSiblingsOfTheSameName) {
    const char* main = "return function() local child = require('child') return child end\n";
    writeZip("files.zip", {{"pkgA/main.lua", main},
                           {"pkgA/child.lua", "return { name = 'A' }\n"},
                           {"pkgB/main.lua", main},
                           {"pkgB/child.lua", "return { name = 'B' }\n"},
                           {"autoexec.lua", R"(
local a, b = require('pkgA.main'), require('pkgB.main')
local childA, childB = a(), b()
assert(childA.name == 'A' and childB.name == 'B')
assert(a() == childA and b() == childB)
assert(require('pkgA.child') == childA and require('pkgB.child') == childB)
assert(package.loaded['pkgA/child.lua'] == childA)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// One package's file gives a false, which is no module and runs again: the other package keeps its own.
TEST_F(ArchiveFilesTest, RequireSiblingOfAFalseOne) {
    const char* main = "return function() local child = require('child') return child end\n";
    writeZip("files.zip", {{"pkgA/main.lua", main},
                           {"pkgA/child.lua", "return { name = 'A' }\n"},
                           {"pkgB/main.lua", main},
                           {"pkgB/child.lua", "runs = (runs or 0) + 1\nreturn false\n"},
                           {"autoexec.lua", R"(
local a, b = require('pkgA.main'), require('pkgB.main')
local childA = a()
assert(b() == false and runs == 1)
assert(a() == childA)
assert(b() == false and b() == false and runs == 3)
assert(a() == childA)
package.loaded.child = nil
assert(a() ~= childA)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// A package's own file does not replace a module of the same name from elsewhere for others.
TEST_F(ArchiveFilesTest, RequireStockModuleOfTheSameName) {
    writeZip("files.zip", {{"pkg/main.lua", "return function() local lu = require('common') return lu end\n"},
                           {"pkg/common.lua", "return 'own'\n"},
                           {"autoexec.lua", R"(
package.preload.common = function() return { 'stock' } end
local own = require('pkg.main')
assert(own() == 'own')
local stock = require('common')
assert(type(stock) == 'table')
assert(own() == 'own')
assert(require('common') == stock)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// What scripts do with package.loaded keeps working.
TEST_F(ArchiveFilesTest, RequirePackageLoaded) {
    writeZip("files.zip", {{"counted.lua", "count = (count or 0) + 1\nreturn { count = count }\n"},
                           {"stores.lua", "package.loaded[...] = 'stored'\n"},
                           {"nothing.lua", "ran = true\n"},
                           {"fails.lua", "attempts = (attempts or 0) + 1\nerror('attempt ' .. attempts)\n"},
                           {"loopa.lua", "return require('loopb')\n"},
                           {"loopb.lua", "return require('loopa')\n"},
                           {"early.lua", "local M = {}\npackage.loaded[...] = M\nM.user = require('user')\nreturn M\n"},
                           {"user.lua", "return { early = require('early') }\n"},
                           {"mocked.lua", "return 'file'\n"},
                           {"autoexec.lua", R"(
assert(require('counted').count == 1 and require('counted').count == 1)
package.loaded.counted = nil
assert(require('counted').count == 2 and require('counted').count == 2)
assert(require('stores') == 'stored' and require('stores') == 'stored')
assert(require('nothing') == true and ran)
for i = 1, 2 do
    local ok, msg = pcall(require, 'fails')
    assert(not ok and msg:find('attempt ' .. i, 1, true), msg)
end
local ok, msg = pcall(require, 'loopa')
assert(not ok and msg:find("loop or previous error loading module 'loopa'", 1, true), msg)
local early = require('early')
assert(early.user.early == early)
package.loaded.mocked = 'mock'
assert(require('mocked') == 'mock')
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// Several files of one name at once: what one leaves in package.loaded is never taken for another one's.
TEST_F(ArchiveFilesTest, RequireSiblingsWhileLoading) {
    writeZip("files.zip", {{"a/quiet.lua", "other = require('b.main')\n"},
                           {"a/main.lua", "return function() local m = require('quiet') return m end\n"},
                           {"a/early.lua", "local M = {}\npackage.loaded[...] = M\nM.other = require('b.early2')\n"},
                           {"a/main2.lua", "return function() local m = require('early') return m end\n"},
                           {"b/main.lua", "local m = require('quiet')\nreturn m\n"},
                           {"b/quiet.lua", "return 'b'\n"},
                           {"b/early2.lua", "local m = require('early')\nreturn m\n"},
                           {"b/early.lua", "return 'early b'\n"},
                           {"autoexec.lua", R"(
local quiet, early = require('a.main'), require('a.main2')
assert(quiet() == true and other == 'b')
local M = early()
assert(type(M) == 'table' and M.other == 'early b' and early() == M)
local ok = pcall(require, 'quiet')
assert(quiet() == true)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// A name that has no file next to the caller still gets the module that was loaded under it.
TEST_F(ArchiveFilesTest, RequireLoadedByAnotherFile) {
    writeZip("files.zip", {{"pkg/main.lua",
                            "local common = require('common')\nlocal x = require('sub.x')\n"
                            "return { common, x }\n"},
                           {"pkg/common.lua", "return {}\n"},
                           {"pkg/sub/x.lua", "local common = require('common')\nreturn common\n"},
                           {"autoexec.lua", R"(
local main = require('pkg.main')
assert(type(main[1]) == 'table' and main[1] == main[2])
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// A module without a value is only run once, also one that has the same name as a file elsewhere.
TEST_F(ArchiveFilesTest, RequireStockModuleRunsOnce) {
    writeZip("files.zip", {{"pkg/main.lua", "local common = require('common')\nreturn common\n"},
                           {"pkg/common.lua", "own = (own or 0) + 1\n"},
                           {"autoexec.lua", R"(
local count = 0
package.preload.common = function() count = count + 1 end
assert(require('pkg.main') == true and own == 1)
for i = 1, 3 do assert(require('common') == true) end
assert(count == 1)
package.loaded.common = nil
assert(require('common') == true and count == 2 and own == 1)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// A module that returns false runs again at the next require, as with the stock one.
TEST_F(ArchiveFilesTest, RequireRunsAFalseModuleAgain) {
    writeZip("files.zip", {{"no.lua", "runs = (runs or 0) + 1\nreturn runs == 3\n"},
                           {"yes.lua", "loads = (loads or 0) + 1\nreturn loads\n"},
                           {"autoexec.lua", R"(
assert(require('no') == false and require('no') == false and runs == 2)
assert(require('no') == true and require('no') == true and runs == 3)
assert(require('yes') == 1)
package.loaded.yes = false
assert(require('yes') == 2 and require('yes') == 2)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// What the stock require does with loops and errors stays the same.
TEST_F(ArchiveFilesTest, RequireStockErrors) {
    writeZip("files.zip", {{"pkg/main.lua", "return 1\n"}, {"autoexec.lua", R"(
package.preload.bad = function() error('on purpose') end
package.preload.p = function() return require('q') end
package.preload.q = function() return require('p') end
local ok, msg = pcall(require, 'bad')
assert(not ok and msg:find('on purpose', 1, true), msg)
assert(not pcall(require, 'bad'))
ok, msg = pcall(require, 'p')
assert(not ok and msg:find('loop or previous error', 1, true), msg)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// A stock module that is first needed while a file of the same name loads.
TEST_F(ArchiveFilesTest, RequireStockModuleInsideFile) {
    writeZip("files.zip", {{"a/common.lua", "local dep = require('b.dep')\nstock = dep\n"},
                           {"a/main.lua", "local common = require('common')\nreturn common\n"},
                           {"b/dep.lua", "local common = require('common')\nreturn common\n"},
                           {"autoexec.lua", R"(
local count = 0
package.preload.common = function() count = count + 1 return {} end
assert(require('a.main') == true and type(stock) == 'table')
assert(require('common') == stock and count == 1)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// A searcher that a script puts first is asked first.
TEST_F(ArchiveFilesTest, RequireOwnSearcherFirst) {
    writeZip("files.zip",
             {{"a/util.lua", "local util = require('util')\nreturn { shared = util }\n"}, {"autoexec.lua", R"(
local util = {}
table.insert(package.searchers, 1, function(name)
    if name == 'util' then return function() return util end end
end)
assert(require('a.util').shared == util and require('util') == util)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// The same file on disk, once relative to the caller and once to the current directory.
TEST_F(ArchiveFilesTest, RequireFileOnDiskOnce) {
    std::filesystem::create_directory("archive-test-moddir");
    std::ofstream("archive-test-moddir/util.lua") << "runs = (runs or 0) + 1\nreturn {}\n";
    std::ofstream("archive-test-moddir/a.lua") << "local util = require('util')\nreturn util\n";
    writeZip("files.zip", {{"autoexec.lua", R"(
local util = require('archive-test-moddir.util')
assert(require('archive-test-moddir.a') == util and runs == 1)
PCSX.quit(0)
)"}});
    EXPECT_EQ(run(), 0);
}

// Each searcher miss is its own "\n\t"-prefixed line of the not-found error.
TEST_F(ArchiveFilesTest, RequireMissMessageFormat) {
    writeZip("files.zip", {{"x.lua", "return 1\n"}, {"autoexec.lua", R"(
local ok, msg = pcall(require, 'nope.x')
msg = tostring(msg)
local first = msg:find('\n', 1, true)
local header = first and msg:sub(1, first - 1) or msg
local _, count = msg:gsub('no archive', '')
if not ok and header == "module 'nope.x' not found:" and count == 2 and
   msg:find('\n\tno archive or relative file found for nope.x as nope/x.lua\n', 1, true) and
   msg:find('\n\tno archive or relative file found for nope.x as nope/x/init.lua\n', 1, true) then
    PCSX.quit(0)
else
    print('error was: [' .. msg .. ']')
    PCSX.quit(1)
end
)"}});
    EXPECT_EQ(run(), 0);
}
