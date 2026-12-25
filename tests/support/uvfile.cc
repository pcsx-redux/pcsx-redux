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

#include "support/uvfile.h"

#include <uv.h>

#if defined(__linux__)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "support/zfile.h"

using namespace PCSX;

TEST(UvFile, CloseAndWaitReportsSuccess) {
    UvThreadOp::UvThread uvThread;
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-uvfile-close-ok.bin";
    IO<UvFile> file(new UvFile(path, FileOps::TRUNCATE));
    ASSERT_FALSE(file->failed());
    std::string payload(200000, 'x');
    file->write(payload.data(), payload.size());
    EXPECT_EQ(file->closeAndWait(), 0);
    EXPECT_EQ(std::filesystem::file_size(path), payload.size());
    std::filesystem::remove(path);
}

#if defined(__linux__)
// Every write to /dev/full fails with ENOSPC, while the open succeeds.
TEST(UvFile, CloseAndWaitReportsQueuedWriteError) {
    UvThreadOp::UvThread uvThread;
    IO<UvFile> file(new UvFile("/dev/full", FileOps::TRUNCATE));
    ASSERT_FALSE(file->failed());
    {
        ZWriter writer(file, ZWriter::GZIP);
        std::string payload(200000, 'x');
        writer.write(payload.data(), payload.size());
        writer.close();
    }
    EXPECT_EQ(file->closeAndWait(), UV_ENOSPC);
}

// The wasm build's UvFile is a PosixFile, and closes through this.
TEST(PosixFile, CloseCheckedReportsWriteError) {
    IO<PosixFile> file(new PosixFile("/dev/full", FileOps::TRUNCATE));
    ASSERT_FALSE(file->failed());
    std::string payload(200000, 'x');
    file->write(payload.data(), payload.size());
    EXPECT_EQ(file->closeChecked(), -1);
}
#endif

// Writing to a file that did not open is an error, not a crash on the uv thread.
TEST(UvFile, WriteAfterFailedOpen) {
    UvThreadOp::UvThread uvThread;
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-no-such-dir" / "x.bin";
    IO<UvFile> file(new UvFile(path, FileOps::TRUNCATE));
    ASSERT_TRUE(file->failed());
    EXPECT_EQ(file->write("abcd", 4), -1);
    EXPECT_EQ(file->writeAt("abcd", 4, 0), -1);
    Slice slice;
    slice.copy("abcd", 4);
    file->write(std::move(slice));
}

// So is writing to one already closed.
TEST(UvFile, WriteAfterClose) {
    UvThreadOp::UvThread uvThread;
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-uvfile-write-closed.bin";
    IO<UvFile> file(new UvFile(path, FileOps::TRUNCATE));
    ASSERT_FALSE(file->failed());
    file->write("abcd", 4);
    EXPECT_EQ(file->closeAndWait(), 0);
    EXPECT_EQ(file->write("efgh", 4), -1);
    EXPECT_EQ(file->writeAt("efgh", 4, 0), -1);
    Slice slice;
    slice.copy("efgh", 4);
    file->writeAt(std::move(slice), 0);
    std::filesystem::remove(path);
}

#if defined(__linux__)
// A server that takes the connection and never answers: close() cancels the download and returns.
TEST(UvFile, CloseCancelsStalledDownload) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(listen(listener, 4), 0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len), 0);
    std::string url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/";

    UvThreadOp::UvThread uvThread;
    auto file = new UvFile(url, UvFile::DOWNLOAD_URL);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto closed = std::make_shared<std::promise<void>>();
    auto done = closed->get_future();
    std::thread([file, closed]() {
        file->close();
        closed->set_value();
    }).detach();
    ASSERT_EQ(done.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(file->failed());
    delete file;
    ::close(listener);
}

// The same with a completion callback on another loop: once close() lets the file be deleted, that
// loop's pending notification frees its handle without calling back into the file.
TEST(UvFile, CloseCancelsStalledDownloadWithCallback) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(listen(listener, 4), 0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len), 0);
    std::string url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/";

    uv_loop_t other;
    ASSERT_EQ(uv_loop_init(&other), 0);
    bool called = false;
    {
        UvThreadOp::UvThread uvThread;
        auto file = new UvFile(url, [&called]() { called = true; }, &other, UvFile::DOWNLOAD_URL);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        file->close();
        delete file;
        for (int i = 0; i < 50; i++) {
            uv_run(&other, UV_RUN_NOWAIT);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_FALSE(called);
    uv_run(&other, UV_RUN_DEFAULT);
    EXPECT_EQ(uv_loop_close(&other), 0);
    ::close(listener);
}

// A download that finished before close() still has its notification pending on the other loop when
// the file is deleted: the handler must not call back into the deleted file.
TEST(UvFile, CloseAfterFinishedDownloadWithCallback) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(listen(listener, 4), 0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len), 0);
    std::thread server([listener]() {
        int c = accept(listener, nullptr, nullptr);
        if (c < 0) return;
        char buf[4096];
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
            auto n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            request.append(buf, n);
        }
        std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nabcd";
        send(c, response.data(), response.size(), MSG_NOSIGNAL);
        ::close(c);
    });
    std::string url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/";
    setenv("no_proxy", "127.0.0.1", 1);

    uv_loop_t other;
    ASSERT_EQ(uv_loop_init(&other), 0);
    bool called = false;
    {
        UvThreadOp::UvThread uvThread;
        auto file = new UvFile(url, [&called]() { called = true; }, &other, UvFile::DOWNLOAD_URL);
        // The download sends its notification before it releases this wait.
        file->waitCache();
        EXPECT_FALSE(file->failed());
        file->close();
        delete file;
    }
    uv_run(&other, UV_RUN_DEFAULT);
    EXPECT_FALSE(called);
    EXPECT_EQ(uv_loop_close(&other), 0);
    ::shutdown(listener, SHUT_RDWR);
    server.join();
    ::close(listener);
}
#endif

#if defined(__linux__)
namespace {
// Serves each canned HTTP response to one connection, in order, then closes it.
class CannedServer {
  public:
    // Each response goes out after the delay, so a test can act while the download is in progress.
    explicit CannedServer(std::vector<std::string> responses, std::chrono::milliseconds delay = {}) {
        // A proxy from the environment would take the request away from the listener.
        if (auto old = getenv("no_proxy")) m_oldNoProxy = old;
        setenv("no_proxy", "127.0.0.1", 1);
        m_listener = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(m_listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        listen(m_listener, 4);
        socklen_t len = sizeof(addr);
        getsockname(m_listener, reinterpret_cast<sockaddr*>(&addr), &len);
        m_port = ntohs(addr.sin_port);
        m_thread = std::thread([this, delay, responses = std::move(responses)]() {
            for (auto& response : responses) {
                int c = accept(m_listener, nullptr, nullptr);
                if (c < 0) return;
                char buf[4096];
                std::string request;
                while (request.find("\r\n\r\n") == std::string::npos) {
                    auto n = recv(c, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    request.append(buf, n);
                }
                std::this_thread::sleep_for(delay);
                send(c, response.data(), response.size(), MSG_NOSIGNAL);
                ::close(c);
            }
        });
    }
    ~CannedServer() {
        shutdown(m_listener, SHUT_RDWR);
        ::close(m_listener);
        m_thread.join();
        if (m_oldNoProxy) {
            setenv("no_proxy", m_oldNoProxy->c_str(), 1);
        } else {
            unsetenv("no_proxy");
        }
    }
    std::string url(const char* path = "/") { return "http://127.0.0.1:" + std::to_string(m_port) + path; }

  private:
    int m_listener;
    int m_port;
    std::thread m_thread;
    std::optional<std::string> m_oldNoProxy;
};

bool waitDownloaded(UvFile* file) {
    for (int i = 0; i < 500; i++) {
        if (file->cacheProgress() == 1.0f) {
            // The barrier is what orders the final size and status before the test reads them.
            file->waitCache();
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}
}  // namespace

namespace {
bool waitCached(IO<UvFile>& file) {
    for (int i = 0; i < 500; i++) {
        if (file->cacheProgress() == 1.0f) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}
}  // namespace

// A transfer cut short reads as failed, sized to what arrived.
TEST(UvFile, TruncatedDownloadSizedToData) {
    CannedServer server({"HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n0123456789"});
    UvThreadOp::UvThread uvThread;
    IO<UvFile> file(new UvFile(server.url(), UvFile::DOWNLOAD_URL));
    ASSERT_TRUE(waitDownloaded(file.operator->()));
    EXPECT_TRUE(file->failed());
    EXPECT_EQ(file->size(), 10u);
}

// The announced length is not a size to allocate.
TEST(UvFile, HugeContentLengthFailsTheDownload) {
    // Long enough to come in several pieces, with progress reports in between.
    const std::string body(1000000, 'x');
    CannedServer server({"HTTP/1.1 200 OK\r\nContent-Length: 4611686018427387904\r\n\r\n" + body});
    UvThreadOp::UvThread uvThread;
    IO<UvFile> file(new UvFile(server.url(), UvFile::DOWNLOAD_URL));
    ASSERT_TRUE(waitDownloaded(file.operator->()));
    EXPECT_TRUE(file->failed());
    EXPECT_EQ(file->size(), body.size());
}

// A redirect's own body does not size the file it leads to.
TEST(UvFile, RedirectDownloadSizedToTarget) {
    std::string body302(300, 'r');
    std::string target(50, 't');
    CannedServer server({"HTTP/1.1 302 Found\r\nLocation: /target\r\nContent-Length: 300\r\n\r\n" + body302,
                         "HTTP/1.1 200 OK\r\nContent-Length: 50\r\n\r\n" + target});
    UvThreadOp::UvThread uvThread;
    IO<UvFile> file(new UvFile(server.url(), UvFile::DOWNLOAD_URL));
    ASSERT_TRUE(waitDownloaded(file.operator->()));
    EXPECT_FALSE(file->failed());
    ASSERT_EQ(file->size(), 50u);
    EXPECT_EQ(file->readString(50), target);
}

// A seek lands where it was asked to, whatever part of the download has arrived.
TEST(UvFile, SeekDuringDownload) {
    std::string body(1000000, 'x');
    body[500000] = 'y';
    CannedServer server({"HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n" + body}, std::chrono::milliseconds(300));
    UvThreadOp::UvThread uvThread;
    IO<UvFile> file(new UvFile(server.url(), UvFile::DOWNLOAD_URL));
    EXPECT_EQ(file->rSeek(0, SEEK_SET), 0);
    EXPECT_NE(file->cacheProgress(), 1.0f);
    EXPECT_EQ(file->rSeek(500000, SEEK_SET), 500000);
    EXPECT_EQ(file->getc(), 'y');
    EXPECT_EQ(file->rSeek(0, SEEK_END), 1000000);
    EXPECT_FALSE(file->failed());
}

// A connection closed before the timeout was lowered is held to the new one, and the next uv thread is back
// to the default.
TEST(UvFifo, LingerTimeoutCutsClosedConnectionsShort) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(listen(listener, 4), 0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len), 0);

    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 2; i++) {
        SCOPED_TRACE(i);
        int peer = -1;
        {
            UvThreadOp::UvThread uvThread;
            IO<UvFifo> fifo(new UvFifo("127.0.0.1", ntohs(addr.sin_port)));
            peer = accept(listener, nullptr, nullptr);
            ASSERT_GE(peer, 0);
            while (fifo->isConnecting()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            fifo.reset();
            // Once the other side is gone, the first of these gets a reset and the second one fails.
            for (int j = 0; j < 2; j++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                EXPECT_EQ(send(peer, "x", 1, MSG_NOSIGNAL), 1);
            }
            UvFifo::setLingerTimeout(1);
        }
        ::close(peer);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
    ::close(listener);
}

// Asking for the size or eof of a download in progress leaves waitCache() usable afterwards.
TEST(UvFile, WaitCacheAfterSizeAndEofDuringDownload) {
    CannedServer server({"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n0123456789"}, std::chrono::milliseconds(300));
    UvThreadOp::UvThread uvThread;
    IO<UvFile> file(new UvFile(server.url(), UvFile::DOWNLOAD_URL));
    EXPECT_NE(file->cacheProgress(), 1.0f);
    EXPECT_EQ(file->size(), 10u);
    EXPECT_FALSE(file->eof());
    EXPECT_NO_THROW(file->waitCache());
    EXPECT_FALSE(file->failed());
}
#endif

#if defined(__linux__)
// Reading a download before it finished waits for it, so the size and the data are the final ones.
TEST(UvFile, ReadBeforeDownloadFinishes) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(listen(listener, 4), 0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len), 0);
    std::string body = "0123456789abcdefghij";
    std::thread server([listener, &body]() {
        int c = accept(listener, nullptr, nullptr);
        if (c < 0) return;
        char buf[4096];
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
            auto n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            request.append(buf, n);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\n" + body;
        send(c, response.data(), response.size(), MSG_NOSIGNAL);
        ::close(c);
    });
    std::string url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/";
    // A proxy from the environment would take the request away from the listener.
    setenv("no_proxy", "127.0.0.1", 1);
    {
        UvThreadOp::UvThread uvThread;
        IO<UvFile> file(new UvFile(url, UvFile::DOWNLOAD_URL));
        EXPECT_FALSE(file->eof());
        char b[20] = {};
        EXPECT_EQ(file->read(b, 20), 20);
        EXPECT_EQ(std::string(b, 20), body);
        EXPECT_EQ(file->size(), 20u);
    }
    // Wakes the accept() if curl never connected, so the join cannot hang.
    ::shutdown(listener, SHUT_RDWR);
    server.join();
    ::close(listener);
}
#endif

// writeAt past the end grows the file, as write() does, with or without a cache.
TEST(UvFile, WriteAtGrowsSize) {
    UvThreadOp::UvThread uvThread;
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-uvfile-writeat.bin";
    IO<UvFile> file(new UvFile(path, FileOps::TRUNCATE));
    ASSERT_FALSE(file->failed());
    EXPECT_EQ(file->writeAt("abcd", 4, 0), 4);
    EXPECT_EQ(file->size(), 4u);
    Slice slice;
    slice.copy("ef", 2);
    file->writeAt(std::move(slice), 4);
    EXPECT_EQ(file->size(), 6u);
    EXPECT_EQ(file->closeAndWait(), 0);
    EXPECT_EQ(std::filesystem::file_size(path), 6u);
    std::ifstream in(path, std::ios::binary);
    std::string contents((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    EXPECT_EQ(contents, "abcdef");
    std::filesystem::remove(path);
}

// libuv's threads take file operations in any order. What is written last stays, and reads and caches see it.
TEST(UvFile, OperationsInOrder) {
    UvThreadOp::UvThread uvThread;
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-uvfile-in-order.bin";
    for (unsigned round = 0; round < 20; round++) {
        IO<UvFile> file(new UvFile(path, FileOps::TRUNCATE));
        ASSERT_FALSE(file->failed());
        std::string data(50000, ' ');
        for (char c = 'a'; c <= 'z'; c++) {
            std::fill(data.begin(), data.end(), c);
            ASSERT_EQ(file->writeAt(data.data(), data.size(), 0), data.size());
        }
        std::string got(data.size(), ' ');
        ASSERT_EQ(file->readAt(got.data(), got.size(), 0), got.size());
        EXPECT_TRUE(got == data);
        std::fill(data.begin(), data.end(), '-');
        ASSERT_EQ(file->writeAt(data.data(), data.size(), 0), data.size());
        file->startCaching();
        file->waitCache();
        ASSERT_EQ(file->size(), data.size());
        ASSERT_EQ(file->readAt(got.data(), got.size(), 0), got.size());
        EXPECT_TRUE(got == data);
        EXPECT_EQ(file->closeAndWait(), 0);
    }
    std::filesystem::remove(path);
}

// A zero-byte write past the end writes nothing, so it leaves the size alone, with or without a cache.
TEST(UvFile, EmptyWriteAtKeepsSize) {
    UvThreadOp::UvThread uvThread;
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-uvfile-writeat-empty.bin";
    IO<UvFile> file(new UvFile(path, FileOps::TRUNCATE));
    ASSERT_FALSE(file->failed());
    EXPECT_EQ(file->writeAt("", 0, 4), 0);
    EXPECT_EQ(file->size(), 0u);
    file->writeAt(Slice(), 8);
    EXPECT_EQ(file->size(), 0u);
    EXPECT_EQ(file->writeAt("ab", 2, 0), 2);
    ASSERT_EQ(file->closeAndWait(), 0);
    file.setFile(new UvFile(path, FileOps::READWRITE));
    ASSERT_FALSE(file->failed());
    file->startCaching();
    file->waitCache();
    EXPECT_EQ(file->writeAt("", 0, 4), 0);
    file->writeAt(Slice(), 8);
    file->wSeek(6, SEEK_SET);
    EXPECT_EQ(file->write("", 0), 0);
    file->write(Slice());
    EXPECT_EQ(file->size(), 2u);
    EXPECT_EQ(file->closeAndWait(), 0);
    EXPECT_EQ(std::filesystem::file_size(path), 2u);
    std::filesystem::remove(path);
}

// Downloads that fail in the same uv tick all complete, so none is left waiting on its barrier.
TEST(UvFile, SimultaneousDownloadFailuresAllComplete) {
    UvThreadOp::UvThread uvThread;
    std::vector<IO<UvFile>> files;
    for (int i = 0; i < 4; i++) files.emplace_back(new UvFile("bogus://x/", UvFile::DOWNLOAD_URL));
    bool allDone = false;
    for (int i = 0; (i < 300) && !allDone; i++) {
        allDone = true;
        for (auto& f : files) allDone = allDone && (f->cacheProgress() == 1.0f);
        if (!allDone) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(allDone);
    for (auto& f : files) EXPECT_TRUE(f->failed());
}

#if defined(__linux__)
// A directory opens, but reading it fails: caching stops and the file reads as failed.
TEST(UvFile, CachingReadErrorFailsTheFile) {
    UvThreadOp::UvThread uvThread;
    IO<UvFile> file(new UvFile(std::filesystem::temp_directory_path()));
    if (file->failed()) GTEST_SKIP() << "this libuv refuses to open a directory";
    file->startCaching();
    ASSERT_TRUE(waitCached(file));
    EXPECT_TRUE(file->failed());
    EXPECT_EQ(file->size(), 0u);
}

// A cursor placed at the stat size before caching sits past the short real end afterwards: end of file.
TEST(UvFile, ReadPastShortCacheEnd) {
    UvThreadOp::UvThread uvThread;
    const char* path = "/sys/devices/system/cpu/online";
    if (!std::filesystem::exists(path)) GTEST_SKIP() << path << " is absent";
    IO<UvFile> file(new UvFile(path));
    ASSERT_FALSE(file->failed());
    auto statSize = file->size();
    file->rSeek(statSize, SEEK_SET);
    file->startCaching();
    ASSERT_TRUE(waitCached(file));
    ASSERT_LT(file->size(), statSize);
    char b[64];
    EXPECT_EQ(file->read(b, sizeof(b)), -1);
    EXPECT_TRUE(file->eof());
}

// A sysfs file reports a 4096-byte size and holds a few bytes: caching ends at its real end.
TEST(UvFile, CachingStopsAtShortRead) {
    UvThreadOp::UvThread uvThread;
    const char* path = "/sys/devices/system/cpu/online";
    if (!std::filesystem::exists(path)) GTEST_SKIP() << path << " is absent";
    IO<UvFile> file(new UvFile(path));
    ASSERT_FALSE(file->failed());
    file->startCaching();
    ASSERT_TRUE(waitCached(file));
    EXPECT_FALSE(file->failed());
    EXPECT_GT(file->size(), 0u);
    EXPECT_LT(file->size(), 4096u);
}
#endif

// Closing while a local cache is finishing, at every point of it: close() must not return while the uv
// thread can still touch the file. Run under asan to see the race this covers.
TEST(UvFile, CloseRacesCacheCompletion) {
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-uvfile-cache-race.bin";
    {
        IO<PosixFile> out(new PosixFile(path, FileOps::TRUNCATE));
        std::string payload(64 * 1024 * 3 + 17, 'x');
        out->write(payload.data(), payload.size());
        ASSERT_EQ(out->closeChecked(), 0);
    }
    UvThreadOp::UvThread uvThread;
    for (int i = 0; i < 200; i++) {
        auto file = new UvFile(path);
        ASSERT_FALSE(file->failed());
        file->startCaching();
        if (i % 2) {
            std::this_thread::sleep_for(std::chrono::microseconds((i % 20) * 25));
        } else {
            // The moment the uv thread publishes the final progress, before it is done with the file.
            while (file->cacheProgress() != 1.0f) std::this_thread::yield();
        }
        file->close();
        delete file;
    }
    std::filesystem::remove(path);
}

// The UvFiles widget offers a Cache button on canCache(); a download caches itself and must not offer one.
TEST(UvFile, DownloadCannotStartCaching) {
    UvThreadOp::UvThread uvThread;
    IO<UvFile> file(new UvFile("bogus://x/", UvFile::DOWNLOAD_URL));
    EXPECT_FALSE(static_cast<UvThreadOp*>(file.operator->())->canCache());
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-uvfile-cancache.bin";
    {
        IO<UvFile> local(new UvFile(path, FileOps::TRUNCATE));
        EXPECT_TRUE(static_cast<UvThreadOp*>(local.operator->())->canCache());
    }
    std::filesystem::remove(path);
}

// Nor can a closed file, whether it was cached before or not.
TEST(UvFile, ClosedFileCannotStartCaching) {
    UvThreadOp::UvThread uvThread;
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-uvfile-closed-cache.bin";
    for (bool cached : {false, true}) {
        IO<UvFile> file(new UvFile(path, FileOps::TRUNCATE));
        file->write("abc", 3);
        if (cached) {
            file->startCaching();
            file->waitCache();
        }
        EXPECT_EQ(file->closeAndWait(), 0);
        EXPECT_FALSE(static_cast<UvThreadOp*>(file.operator->())->canCache());
        EXPECT_THROW(file->startCaching(), std::runtime_error);
    }
    std::filesystem::remove(path);
}

TEST(PosixFile, CloseCheckedReportsSuccess) {
    auto path = std::filesystem::temp_directory_path() / "pcsx-redux-posixfile-close-ok.bin";
    IO<PosixFile> file(new PosixFile(path, FileOps::TRUNCATE));
    ASSERT_FALSE(file->failed());
    std::string payload(200000, 'x');
    file->write(payload.data(), payload.size());
    EXPECT_EQ(file->closeChecked(), 0);
    EXPECT_EQ(std::filesystem::file_size(path), payload.size());
    std::filesystem::remove(path);
}
