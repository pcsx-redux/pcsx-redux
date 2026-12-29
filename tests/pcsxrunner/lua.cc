/***************************************************************************
 *   Copyright (C) 2024 PCSX-Redux authors                                 *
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

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "gtest/gtest.h"
#include "main/main.h"
#include "tests/core/make-zip.h"
#include "uv.h"

static const char prefix[] = R"(
package.path = package.path
    .. ';../../../third_party/luaunit/?.lua'
    .. ';./third_party/luaunit/?.lua'
    .. ';../../../?.lua'
    .. ';./?.lua'
)";

// With PCSX_TEST_REPORT_DIR set, luaunit also writes a JUnit report named after
// the running gtest into that directory, for the CI summary.
static std::string suffix() {
    std::string options = "'--verbose'";
    const char* dir = std::getenv("PCSX_TEST_REPORT_DIR");
    auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    if (dir && *dir && info) {
        auto report = std::filesystem::path(dir) / "luaunit";
        std::filesystem::create_directories(report);
        report /= std::string(info->test_suite_name()) + "." + info->name() + ".xml";
        options += ", '-o', 'junit', '-n', [==[" + report.generic_string() + "]==]";
    }
    return "coroutine.resume(coroutine.create(function()\n"
           "    PCSX.quit(require('luaunit').LuaUnit.new():runSuite(" +
           options + "))\nend))\n";
}

template <typename... Args>
int runLuaInt(Args... args) {
    std::string end = suffix();
    MainInvoker invoker("-no-ui", "-cli", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-luacov", "-exec", prefix, args..., "-exec", end.c_str());
    return invoker.invoke();
}

template <typename... Args>
int runLuaDyn(Args... args) {
    std::string end = suffix();
    MainInvoker invoker("-no-ui", "-cli", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec", "-luacov",
                        "-exec", prefix, args..., "-exec", end.c_str());
    return invoker.invoke();
}

// A port nothing on the host is bound to right now, the way the servers bind it (0.0.0.0), so
// concurrent test processes and services on the host don't collide on a fixed one. Falls back to
// the given port if the probe fails.
static std::string freePort(int fallback) {
    int port = fallback;
    uv_loop_t loop;
    if (uv_loop_init(&loop) != 0) return std::to_string(port);
    uv_tcp_t tcp;
    uv_tcp_init(&loop, &tcp);
    sockaddr_in addr;
    uv_ip4_addr("0.0.0.0", 0, &addr);
    if (uv_tcp_bind(&tcp, reinterpret_cast<const sockaddr*>(&addr), 0) == 0) {
        sockaddr_storage name;
        int len = sizeof(name);
        if (uv_tcp_getsockname(&tcp, reinterpret_cast<sockaddr*>(&name), &len) == 0 && name.ss_family == AF_INET) {
            port = ntohs(reinterpret_cast<sockaddr_in*>(&name)->sin_port);
        }
    }
    uv_close(reinterpret_cast<uv_handle_t*>(&tcp), nullptr);
    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);
    return std::to_string(port);
}

// The Lua side reads the port back from FREE_PORT.
static std::string testPortGlobal(const std::string& port) { return "FREE_PORT = " + port; }

static int runLuaIntTest(const char* name) {
    std::string req = "require '";
    req += name;
    req += "'";
    return runLuaInt("-exec", req.c_str());
}

static int runLuaDynTest(const char* name) {
    std::string req = "require '";
    req += name;
    req += "'";
    return runLuaDyn("-exec", req.c_str());
}

TEST(LuaBasic, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.basic"), 0); }
TEST(LuaBasic, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.basic"), 0); }
TEST(LuaFile, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.file"), 0); }
TEST(LuaFile, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.file"), 0); }
TEST(LuaNilArguments, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.nil-arguments"), 0); }

// os.exit ends the process, so these run in one of their own.
static int runAndExit(const char* script) {
    MainInvoker invoker("-no-ui", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-exec", script);
    return invoker.invoke();
}

TEST(LuaOsExit, ReturnsTheCode) {
    testing::FLAGS_gtest_death_test_style = "threadsafe";
    // The pcall and the PCSX.quit make sure that nothing after it runs.
    EXPECT_EXIT(std::exit(runAndExit("pcall(os.exit, 3) PCSX.quit(4)")), testing::ExitedWithCode(3), "");
    EXPECT_EXIT(std::exit(runAndExit("os.exit() PCSX.quit(4)")), testing::ExitedWithCode(0), "");
    EXPECT_EXIT(std::exit(runAndExit("os.exit(false) PCSX.quit(4)")), testing::ExitedWithCode(1), "");
}

TEST(LuaOsExit, FilesAreComplete) {
    testing::FLAGS_gtest_death_test_style = "threadsafe";
    // The child process runs the whole test again, so both need to come up with the same name.
    const std::filesystem::path path = "lua-os-exit-test.bin";
    std::error_code ec;
    std::filesystem::remove(path, ec);
    const std::string script = "local f = Support.File.open([==[" + path.generic_string() +
                               "]==], 'TRUNCATE') for i = 1, 200 do f:write(string.rep('x', 65536)) end os.exit(3)";
    EXPECT_EXIT(std::exit(runAndExit(script.c_str())), testing::ExitedWithCode(3), "");
    EXPECT_EQ(std::filesystem::file_size(path, ec), 200 * 65536);
    std::filesystem::remove(path, ec);
}
TEST(LuaAdpcm, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.adpcm"), 0); }
TEST(LuaAdpcm, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.adpcm"), 0); }
TEST(LuaVag, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.vag"), 0); }
TEST(LuaMdec, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.mdec"), 0); }
TEST(LuaMdec, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.mdec"), 0); }
TEST(LuaAudioPlayback, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.audioplayback"), 0); }
TEST(LuaBIUCache, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.biucache"), 0); }
TEST(LuaBIUCache, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.biucache"), 0); }
TEST(LuaGPUChainProtect, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.gpu-chain-protect"), 0); }
TEST(LuaCallGuest, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.callguest"), 0); }
TEST(LuaCallGuest, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.callguest"), 0); }
TEST(LuaRunSlice, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.runslice"), 0); }
TEST(LuaRunSlice, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.runslice"), 0); }
TEST(LuaGPUCopyBusy, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.gpu-copy-busy"), 0); }
TEST(LuaGPUVRangeZero, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.gpu-vrange-zero"), 0); }
TEST(LuaGPUResetDisplayY, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.gpu-reset-display-y"), 0); }
TEST(LuaSStateLegacyField, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.sstate-legacy-field"), 0); }
TEST(LuaGPUReadSaveState, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.gpuread-sstate"), 0); }
TEST(LuaCompression, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.compression"), 0); }
TEST(LuaCompression, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.compression"), 0); }
TEST(LuaSQLite, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.sqlite"), 0); }
TEST(LuaTextTable, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.texttable"), 0); }
TEST(LuaHtml, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.html"), 0); }
TEST(LuaRewind, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.rewind"), 0); }
TEST(LuaRewind, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.rewind"), 0); }
TEST(LuaFrameStep, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.framestep"), 0); }
TEST(LuaFrameStep, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.framestep"), 0); }
TEST(LuaHttpRequest, Interpreter) {
    auto port = freePort(18197);
    auto global = testPortGlobal(port);
    EXPECT_EQ(runLuaInt("-webserver", "-webserver-port", port.c_str(), "-exec", global.c_str(), "-exec",
                        "require 'tests.lua.http-request'"),
              0);
}
// A startup script starts a request that never gets an answer and has no timeout, then fails. The failed startup must
// cancel it, or the join of the uv thread waits on the transfer forever.
TEST(LuaHttpRequest, StartupFailureCancelsRequests) {
#ifdef _WIN32
    GTEST_SKIP() << "needs POSIX sockets";
#else
    // The listener belongs to the test and stays open through the run, so the request never gets an answer. A marker
    // written by the chunk after the request started keeps a setup failure from passing for a cancellation.
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(listen(listener, 8), 0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len), 0);
    int port = ntohs(addr.sin_port);

    auto marker =
        std::filesystem::temp_directory_path() / ("httpreq-startup-" + std::to_string(std::random_device()()));
    std::filesystem::remove(marker);
    std::string chunk = "Support.File.httpRequest({ url = 'http://127.0.0.1:" + std::to_string(port) +
                        "/' }, function() end)\nlocal f = assert(io.open('" + marker.generic_string() +
                        "', 'w'))\nf:write('started')\nf:close()\nerror('expected startup failure')\n";
    bool threw = false;
    try {
        runLuaInt("-exec", chunk.c_str());
    } catch (...) {
        threw = true;
    }
    close(listener);
    EXPECT_TRUE(threw);
    EXPECT_TRUE(std::filesystem::exists(marker)) << "the request never started";
    std::filesystem::remove(marker);
#endif
}
TEST(LuaGdbReverse, Interpreter) {
    auto port = freePort(3462);
    auto global = testPortGlobal(port);
    EXPECT_EQ(runLuaInt("-gdb", "-gdb-port", port.c_str(), "-exec", global.c_str(), "-exec",
                        "require 'tests.lua.gdb-reverse'"),
              0);
}
static int runGdbReverseShell(bool dynarec, const char* mode, const char* exe = nullptr) {
    std::string select = "GDB_REVERSE_SHELL = '";
    select += mode;
    select += "'";
    auto port = freePort(3463);
    auto global = testPortGlobal(port);
    auto run = [dynarec](auto... args) { return dynarec ? runLuaDyn(args...) : runLuaInt(args...); };
    if (!exe) {
        return run("-gdb", "-gdb-port", port.c_str(), "-exec", global.c_str(), "-exec", select.c_str(), "-exec",
                   "require 'tests.lua.gdb-reverse-shell'");
    }
    // -run, or the binary is loaded with the emulator paused and stays paused after the load.
    return run("-gdb", "-gdb-port", port.c_str(), "-run", "-loadexe", exe, "-exec", global.c_str(), "-exec",
               select.c_str(), "-exec", "require 'tests.lua.gdb-reverse-shell'");
}
// Named per run, so concurrent test processes don't share it. Entry and load address 0x80010000:
// li $t2, 0x1234 once, then addiu $t0, $t0, 1 in a loop.
static std::filesystem::path writeGdbReverseShellExe() {
    std::random_device random;
    auto exe = std::filesystem::temp_directory_path() /
               ("pcsx-gdb-reverse-shell-" + std::to_string(random()) + "-" + std::to_string(random()) + ".ps-exe");
    std::string image(4096, '\0');
    auto put32 = [&image](size_t offset, uint32_t value) {
        for (unsigned i = 0; i < 4; i++) image[offset + i] = char((value >> (i * 8)) & 0xff);
    };
    image.replace(0, 8, "PS-X EXE");
    put32(0x10, 0x80010000);
    put32(0x18, 0x80010000);
    put32(0x1c, 2048);
    put32(0x30, 0x801ffff0);
    const uint32_t code[] = {0x240a1234, 0x25080001, 0x1000fffe, 0x00000000};
    for (unsigned i = 0; i < 4; i++) put32(2048 + i * 4, code[i]);
    std::ofstream out(exe, std::ios::binary);
    out.write(image.data(), image.size());
    if (!out.good()) return {};
    return exe;
}
// -loadexe wants the file to exist already.
static int runGdbReverseShellExe(bool dynarec) {
    auto exe = writeGdbReverseShellExe();
    if (exe.empty()) return -1;
    int ret = runGdbReverseShell(dynarec, "exe", exe.string().c_str());
    std::filesystem::remove(exe);
    return ret;
}
TEST(LuaGdbReverseShell, FastBoot) { EXPECT_EQ(runGdbReverseShell(false, "fastboot"), 0); }
TEST(LuaGdbReverseShell, FastBootDynarec) { EXPECT_EQ(runGdbReverseShell(true, "fastboot"), 0); }
TEST(LuaGdbReverseShell, HandMade) { EXPECT_EQ(runGdbReverseShell(false, "handmade"), 0); }
TEST(LuaGdbReverseShell, HandMadeDynarec) { EXPECT_EQ(runGdbReverseShell(true, "handmade"), 0); }
TEST(LuaGdbReverseShell, LoadExe) { EXPECT_EQ(runGdbReverseShellExe(false), 0); }
TEST(LuaGdbReverseShell, LoadExeDynarec) { EXPECT_EQ(runGdbReverseShellExe(true), 0); }
TEST(LuaGdbReverseShell, ShellHalt) { EXPECT_EQ(runGdbReverseShell(false, "shellhalt"), 0); }
TEST(LuaGdbReverseShell, ShellHaltLeave) { EXPECT_EQ(runGdbReverseShell(false, "shellhalt-leave"), 0); }
TEST(LuaPCdrv, Interpreter) {
    std::string lines;
    for (char letter = 'A'; letter <= 'Z'; letter++) lines += std::string(3999, letter) + '\n';
    auto zip = PCSX::Tests::makeZip(
        {{"stored.txt", lines}, {"dir/", ""}, {"dir/deflated.txt", lines, true}, {"./dotted.txt", "dotted"}});
    const std::string bytes = zip->readStringAt(zip->size(), 0);
    std::ofstream("pcdrv-archive.zip", std::ios::binary) << bytes;
    EXPECT_EQ(runLuaIntTest("tests.lua.pcdrv"), 0);
    std::filesystem::remove("pcdrv-archive.zip");
}
// Waits for Vsyncs, so the emulator has to run: no luaunit here.
TEST(LuaPadAnalogButton, Interpreter) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-softgpu", "-dofile", "tests/lua/pad-analog-button.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}
TEST(LuaPCWrite, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.pcwrite"), 0); }
TEST(LuaSaveStateBranchSlot, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.sstate-branchslot"), 0); }
TEST(LuaSaveStateSIOFifo, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.sstate-sio-fifo"), 0); }
TEST(LuaSaveStateSPUCnt, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.sstate-spucnt"), 0); }
TEST(LuaSIO1TxIrq, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.sio1-txirq"), 0); }
TEST(LuaSIOBaudTimer, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.sio-baud-timer"), 0); }
TEST(LuaSaveStateResult, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.sstate-result"), 0); }
TEST(LuaSPULogger, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.spulogger"), 0); }
TEST(LuaWebServer, Interpreter) {
    auto port = freePort(34568);
    auto global = testPortGlobal(port);
    EXPECT_EQ(runLuaInt("-webserver", "-webserver-port", port.c_str(), "-exec", global.c_str(), "-exec",
                        "require 'tests.lua.webserver'"),
              0);
}
TEST(LuaGdbServer, Interpreter) {
    auto port = freePort(3464);
    auto global = testPortGlobal(port);
    EXPECT_EQ(runLuaInt("-debugger", "-gdb", "-gdb-port", port.c_str(), "-exec", global.c_str(), "-exec",
                        "require 'tests.lua.gdbserver'"),
              0);
}
TEST(LuaIsoBuilder, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.isobuilder"), 0); }
TEST(LuaIsoBuilder, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.isobuilder"), 0); }
TEST(LuaMds, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.mds"), 0); }
TEST(LuaCuePregap, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.cuepregap"), 0); }
TEST(LuaAssembler, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.assembler"), 0); }
TEST(LuaBinary, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.binary"), 0); }
TEST(LuaDemoArchive, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.demo-archive"), 0); }
TEST(LuaDemoArchive, Dynarec) { EXPECT_EQ(runLuaDynTest("tests.lua.demo-archive"), 0); }
TEST(LuaCDRomApi, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.cdromapi"), 0); }
TEST(LuaScheduleInterrupt, Interpreter) { EXPECT_EQ(runLuaIntTest("tests.lua.scheduleinterrupt"), 0); }

TEST(LuaStartup, DofileError) {
    MainInvoker failing("-no-ui", "-cli", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-dofile", "tests/lua/startup-error.lua");
    EXPECT_THROW(failing.invoke(), std::runtime_error);
    // The failed startup still has to shut down cleanly, or nothing else can start afterwards.
    MainInvoker next("-no-ui", "-cli", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter", "-exec",
                     "PCSX.quit(0)");
    EXPECT_EQ(next.invoke(), 0);
}

// Lua listeners that pause and resume from inside other listeners, with every path compiled. No
// -luacov: its line hook keeps LuaJIT from compiling anything.
TEST(LuaEvents, ReentryFromCompiledFFI) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-dofile", "tests/lua/ffi-event-reentry.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}

TEST(LuaEvents, ResetFromVsyncInterpreter) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter",
                        "-dofile", "tests/lua/reset-in-vsync.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}
TEST(LuaEvents, ResetFromVsyncDynarec) {
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", "-dynarec", "-dofile",
                        "tests/lua/reset-in-vsync.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}

// A thorvg resolver, which is a Lua callback, called from a compiled setFrame. The tvg API only
// exists with the GUI, so this needs a display: CI runs the suite under xvfb on Linux.
#if defined(__linux__)
TEST(LuaEvents, TvgResolverFromCompiledFFI) {
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) GTEST_SKIP() << "no display";
    MainInvoker invoker("-bios", "src/mips/openbios/openbios.bin", "-testmode", "-interpreter", "-dofile",
                        "tests/lua/tvg-resolver-reentry.lua");
    EXPECT_EQ(invoker.invoke(), 0);
}
#endif
