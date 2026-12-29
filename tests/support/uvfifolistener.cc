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

#include <uv.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "loop.h"
#include "support/uvfile.h"

using namespace PCSX;

namespace {

// Odd ports to reduce the odds of colliding with anything real on a developer
// box or CI runner, and below 32768: Linux takes the ports of outgoing
// connections from there on up, and one of those makes the bind fail.
constexpr unsigned c_squattedPort = 27821;
constexpr unsigned c_freePort = 27823;
constexpr unsigned c_notifyPort = 27825;
constexpr unsigned c_deadPort = 27827;
constexpr unsigned c_flushPort = 27829;
constexpr unsigned c_dropPort = 27831;
constexpr unsigned c_cyclePort = 27833;
constexpr unsigned c_clientDropPort = 27835;

// Pump the caller-side loop for a while, giving the uv worker thread time to
// service the queued request() and hand anything back through the async.
void pump(uv_loop_t* loop, int milliseconds = 250) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
        uv_run(loop, UV_RUN_NOWAIT);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Takes a port and holds it, so UvFifoListener's bind is guaranteed to fail.
struct Squatter {
    explicit Squatter(uv_loop_t* loop, unsigned port) {
        uv_tcp_init(loop, m_tcp);
        struct sockaddr_in addr;
        EXPECT_EQ(uv_ip4_addr("0.0.0.0", port, &addr), 0);
        EXPECT_EQ(uv_tcp_bind(m_tcp, reinterpret_cast<const sockaddr*>(&addr), 0), 0);
        EXPECT_EQ(uv_listen(reinterpret_cast<uv_stream_t*>(m_tcp), 16, [](uv_stream_t*, int) {}), 0);
    }
    void release(uv_loop_t* loop) {
        if (m_released) return;
        m_released = true;
        close();
    }
    ~Squatter() {
        if (!m_released) close();
    }
    // The handle outlives this object until the loop runs its close callback,
    // which can be after the test body has returned, so the callback owns it.
    void close() {
        uv_close(reinterpret_cast<uv_handle_t*>(m_tcp),
                 [](uv_handle_t* handle) { delete reinterpret_cast<uv_tcp_t*>(handle); });
        m_tcp = nullptr;
    }
    uv_tcp_t* m_tcp = new uv_tcp_t();
    bool m_released = false;
};

// A uv_async_t the loop can keep using after the test body has returned, which
// is exactly what an early return from a fatal assertion does to a stack one.
// The close callback frees it, and the Loop's destructor pumps until that has
// run. A handle start() or setNotifier() never initialized is just freed.
class AsyncHandle {
  public:
    AsyncHandle() : m_async(new uv_async_t()) {}
    AsyncHandle(const AsyncHandle&) = delete;
    AsyncHandle& operator=(const AsyncHandle&) = delete;
    ~AsyncHandle() {
        auto handle = reinterpret_cast<uv_handle_t*>(m_async);
        if (handle->type == UV_UNKNOWN_HANDLE) {
            delete m_async;
        } else if (!uv_is_closing(handle)) {
            uv_close(handle, [](uv_handle_t* handle) { delete reinterpret_cast<uv_async_t*>(handle); });
        }
    }
    uv_async_t* get() { return m_async; }

  private:
    uv_async_t* m_async;
};

// Runs its function on every way out of a scope, including the early return of
// a fatal assertion. A listener left listening keeps the worker loop busy, and
// ~UvThread then waits on that loop forever: a failed ASSERT turned into a hang
// that only the CI job timeout ended.
template <typename F>
class AtScopeExit {
  public:
    explicit AtScopeExit(F&& f) : m_f(std::move(f)) {}
    AtScopeExit(const AtScopeExit&) = delete;
    AtScopeExit& operator=(const AtScopeExit&) = delete;
    ~AtScopeExit() { m_f(); }

  private:
    F m_f;
};

#ifndef _WIN32
// The emulator ignores SIGPIPE in main(), and the tests have to as well: a peer
// closed on an early return, while the worker is still writing to it, would
// otherwise kill the whole run instead of failing one test.
[[maybe_unused]] const bool c_sigpipeIgnored = (std::signal(SIGPIPE, SIG_IGN), true);
#endif

// Pumps until `done` is set. Used before letting storage go out of scope that
// libuv or the worker thread may still touch, so giving up is not an option:
// past the deadline the run is aborted rather than left to a use-after-free.
template <typename Flag>
void pumpUntil(uv_loop_t* loop, const Flag& done, const char* what) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done && (std::chrono::steady_clock::now() < deadline)) pump(loop, 5);
    if (done) return;
    ADD_FAILURE() << "Timed out waiting for " << what;
    fflush(stdout);
    std::abort();
}

// The worker runs requests in the order they were queued, so once this one has
// run, everything queued before it has finished too.
struct WorkerBarrier : UvThreadOp {
    static void post(std::atomic<bool>& done) {
        request([&done](uv_loop_t*) { done.store(true); });
    }
};

// libuv still writes to a closing handle, and to its requests, until the close
// callback has run.
void closeAndWait(uv_loop_t* loop, uv_handle_t* handle) {
    if (uv_is_closing(handle)) return;
    bool closed = false;
    handle->data = &closed;
    uv_close(handle, [](uv_handle_t* handle) { *static_cast<bool*>(handle->data) = true; });
    pumpUntil(loop, closed, "a handle to close");
}

// Pumps until `ready()` holds or the time runs out, and says which. For waits
// a test can fail on, as opposed to pumpUntil's waits it cannot walk away from.
template <typename Pred>
bool pumpFor(uv_loop_t* loop, Pred ready, int milliseconds) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!ready() && (std::chrono::steady_clock::now() < deadline)) pump(loop, 5);
    return ready();
}

// The teardown the guards below share: stop, wait for the listener's last
// callback, then for the worker to have run everything queued before it.
void stopAndDrain(uv_loop_t* loop, UvFifoListener& listener, const bool& done) {
    listener.stop();
    pumpUntil(loop, done, "the listener to stop");
    std::atomic<bool> drained = false;
    WorkerBarrier::post(drained);
    pumpUntil(loop, drained, "the worker to drain");
}

}  // namespace

// Control: a listener that binds cleanly must start and stop without incident.
// If this one ever fails, the busy-port test below proves nothing.
TEST(UvFifoListener, StartStopOnFreePort) {
    UvThreadOp::UvThread uvThread;
    Loop loop;

    int nullptrCallbacks = 0;
    bool listenerDone = false;
    UvFifoListener listener;
    AsyncHandle async;
    listener.start(c_freePort, &loop, async.get(), [&](UvFifo* fifo) {
        if (fifo) return;
        nullptrCallbacks++;
        listenerDone = true;
    });
    pump(&loop);

    EXPECT_EQ(listener.status(), UvFifoListener::Status::Listening);
    EXPECT_TRUE(listener.isListening());
    EXPECT_EQ(listener.lastErrorCode(), 0);
    EXPECT_EQ(nullptrCallbacks, 0);

    stopAndDrain(&loop, listener, listenerDone);

    EXPECT_EQ(listener.status(), UvFifoListener::Status::Stopped);
    EXPECT_EQ(nullptrCallbacks, 1);
}

// The bug: start() on an occupied port hits the uv_tcp_bind failure path, which
// uv_close()es m_server and tells nobody. Nothing in UvFifoListener records that
// it is already closing, so a subsequent stop() - which is exactly what the GUI
// checkbox and the Quitting event both do, since SIO1Server/ATConsServer set
// SERVER_STARTED unconditionally - closes the same handle a second time.
TEST(UvFifoListener, StopAfterFailedBindIsSafe) {
    UvThreadOp::UvThread uvThread;
    Loop loop;

    Squatter squatter(&loop, c_squattedPort);

    int nullptrCallbacks = 0;
    UvFifoListener listener;
    AsyncHandle async;
    listener.start(c_squattedPort, &loop, async.get(), [&nullptrCallbacks](UvFifo* fifo) {
        if (!fifo) nullptrCallbacks++;
    });
    pump(&loop);

    // The failure has to be visible, and it has to be the *right* failure -
    // an unreported bind error and a bind error reported as the wrong code are
    // both things a status bullet would render identically.
    EXPECT_EQ(listener.status(), UvFifoListener::Status::Failed);
    EXPECT_FALSE(listener.isListening());
    EXPECT_EQ(listener.lastErrorCode(), UV_EADDRINUSE);
    EXPECT_STREQ(listener.lastError(), uv_strerror(UV_EADDRINUSE));
    // Consumers learn about it through the same nullptr they get on shutdown,
    // so nobody has to grow a second teardown path.
    EXPECT_EQ(nullptrCallbacks, 1);

    // This is the line that used to abort inside uv_close.
    listener.stop();
    pump(&loop);

    EXPECT_EQ(listener.status(), UvFifoListener::Status::Failed);

    squatter.release(&loop);
}

// UvFifo has no readable callback of its own - data lands in a lock-free queue
// on the worker thread and the consumer is expected to poll size(). That is
// what SIO1 and ATCons do off the counters, and it is why porting the GDB and
// web servers onto this transport needs a wake-up first: frame-granularity
// polling would put visible latency on every GDB packet.
//
// This test only passes if uv_async_send actually reached the caller's loop.
// Nothing else runs the callback, so a notifier that never fires fails it.
TEST(UvFifo, ReadableNotifierFires) {
    UvThreadOp::UvThread uvThread;
    Loop loop;

    UvFifo* accepted = nullptr;
    // Owns every accepted fifo, including one delivered while the guard pumps.
    IO<File> serverSide;
    UvFifoListener listener;
    AsyncHandle listenerAsync;
    bool listenerDone = false;
    listener.start(c_notifyPort, &loop, listenerAsync.get(), [&](UvFifo* fifo) {
        if (!fifo) {
            listenerDone = true;
            return;
        }
        accepted = fifo;
        serverSide.setFile(fifo);
    });
    // An early ASSERT return must still stop the listening server, or the
    // worker's loop stays alive and the thread join hangs.
    AtScopeExit stopListener([&]() {
        stopAndDrain(&loop, listener, listenerDone);
        serverSide.reset();
    });
    pump(&loop);
    ASSERT_EQ(listener.status(), UvFifoListener::Status::Listening);

    IO<File> client(new UvFifo("127.0.0.1", c_notifyPort));
    pump(&loop);
    ASSERT_NE(accepted, nullptr);

    int notifications = 0;
    AsyncHandle notifyAsync;
    accepted->setNotifier(&loop, notifyAsync.get(), [&notifications]() { notifications++; });
    pump(&loop);
    const int baseline = notifications;

    static const char c_payload[] = "hello";
    constexpr size_t c_payloadSize = sizeof(c_payload) - 1;
    client->write(c_payload, c_payloadSize);
    pump(&loop, 500);

    EXPECT_GT(notifications, baseline);
    EXPECT_EQ(serverSide->size(), c_payloadSize);

    char buffer[16] = {};
    EXPECT_EQ(serverSide->read(buffer, c_payloadSize), static_cast<ssize_t>(c_payloadSize));
    EXPECT_STREQ(buffer, c_payload);

    // A peer hanging up has to wake the consumer too, or anything waiting on
    // the notifier instead of polling never learns the connection is gone.
    const int beforeClose = notifications;
    client.reset();
    // The client closes gracefully (shutdown, then the peer's EOF), which can
    // take well over half a second on Windows, so wait for it instead.
    pumpFor(&loop, [&]() { return notifications > beforeClose && serverSide->isClosed(); }, 10000);
    EXPECT_GT(notifications, beforeClose);
    EXPECT_TRUE(serverSide->isClosed());

    accepted->clearNotifier();
    serverSide.reset();
}

// A failed outgoing connection has to end up in a state the UI can act on.
// Both halves of this matter and only one of them is about the error string:
// m_connecting was set in the constructor and cleared ONLY on the success
// path, so a fifo that failed to connect reported isConnecting() forever. The
// SIO1 "Reconnect" button - the single piece of network error UI in the whole
// emulator - is gated on `!connecting() && fifoError()`, so it could never
// become clickable after exactly the failure it exists to recover from.
TEST(UvFifo, FailedConnectIsActionable) {
    UvThreadOp::UvThread uvThread;

    // Nothing is listening here; c_deadPort is never bound by any test.
    IO<File> client(new UvFifo("127.0.0.1", c_deadPort));

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto fifo = client.asA<UvFifo>();
    while (fifo->isConnecting() && (std::chrono::steady_clock::now() < deadline)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    EXPECT_TRUE(fifo->failed());
    EXPECT_FALSE(fifo->isConnecting());
    EXPECT_EQ(fifo->connectErrorCode(), UV_ECONNREFUSED);
    EXPECT_STREQ(fifo->connectError(), uv_strerror(UV_ECONNREFUSED));
}

// Writes are queued to the worker thread, so "write() returned" and "the bytes
// left the machine" are different moments. uv_close cancels pending uv_writes,
// so closing between the two truncates the tail - for an HTTP response that is
// a silently short reply, and it is why the web server carried its own
// m_closeScheduled / m_requests.size() bookkeeping. close() is graceful now so
// consumers do not each have to reinvent that.
//
// The peer here deliberately does NOT read while the write is in flight. An
// earlier version of this test used two UvFifos, which share the worker thread,
// so the receiver drained as fast as the sender wrote and nothing was ever
// pending at close time - that version passed with the graceful close removed,
// i.e. it measured nothing. A silent peer fills the socket buffers and forces
// the writes to stay queued, which is the only state in which this is a test.
TEST(UvFifo, CloseFlushesPendingWrites) {
    UvThreadOp::UvThread uvThread;
    Loop loop;

    UvFifo* accepted = nullptr;
    // Owns every accepted fifo, including one the listener only delivers while
    // the guard below is pumping, so none of them is left open.
    IO<File> serverSide;
    UvFifoListener listener;
    AsyncHandle listenerAsync;
    bool listenerDone = false;
    listener.start(c_flushPort, &loop, listenerAsync.get(), [&](UvFifo* fifo) {
        if (!fifo) {
            listenerDone = true;
            return;
        }
        accepted = fifo;
        serverSide.setFile(fifo);
    });
    AtScopeExit stopListener([&]() {
        // stop() is harmless on a listener that already failed. The nullptr is
        // sent from the worker's close callback, and a request queued after it
        // arrives can only run once that callback, and the queued stop(), have
        // returned. Only then is it safe to let the listener go.
        listener.stop();
        pumpUntil(&loop, listenerDone, "the listener to stop");
        std::atomic<bool> drained = false;
        WorkerBarrier::post(drained);
        pumpUntil(&loop, drained, "the worker to drain");
        serverSide.reset();
    });
    pump(&loop);
    ASSERT_EQ(listener.status(), UvFifoListener::Status::Listening);

    // A raw peer on the test loop, with no uv_read_start: it accepts the
    // connection and then stays silent.
    struct Peer {
        uv_tcp_t m_tcp = {};
        size_t m_received = 0;
        bool m_eof = false;
        bool m_reading = false;
    } peer;
    // Declared before the peer's guard, so a request still in flight on an early
    // return is cancelled while its storage is alive.
    uv_connect_t connectReq;
    uv_tcp_init(&loop, &peer.m_tcp);
    peer.m_tcp.data = &peer;
    AtScopeExit closePeer([&]() { closeAndWait(&loop, reinterpret_cast<uv_handle_t*>(&peer.m_tcp)); });
    struct sockaddr_in target;
    ASSERT_EQ(uv_ip4_addr("127.0.0.1", c_flushPort, &target), 0);
    ASSERT_EQ(uv_tcp_connect(&connectReq, &peer.m_tcp, reinterpret_cast<const sockaddr*>(&target),
                             [](uv_connect_t*, int status) { EXPECT_EQ(status, 0); }),
              0);
    pump(&loop);
    ASSERT_NE(accepted, nullptr);

    // Big enough that it cannot possibly fit in the socket buffers, so the tail
    // is genuinely still queued when close() lands.
    constexpr size_t c_payloadSize = 64 * 1024 * 1024;
    std::string payload(c_payloadSize, 'x');
    serverSide->write(payload.data(), payload.size());
    // The write completes on the worker thread, and a fast enough kernel can
    // take the whole payload before this line runs. Then nothing is pending and
    // there is nothing for this test to measure.
    // The worker records a write error before it drops the pending count, so
    // read the count first.
    const auto pending = accepted->pendingWrites();
    ASSERT_FALSE(accepted->failed());
    if (pending == 0) GTEST_SKIP() << "The whole payload left before close(); nothing was pending.";
    // No drain wait: close straight away, the way a handler that has finished
    // writing its response does.
    serverSide.reset();

    // Only now start reading.
    peer.m_reading = true;
    uv_read_start(
        reinterpret_cast<uv_stream_t*>(&peer.m_tcp),
        [](uv_handle_t*, size_t suggested, uv_buf_t* buf) {
            buf->base = static_cast<char*>(malloc(suggested));
            buf->len = suggested;
        },
        [](uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
            auto self = static_cast<Peer*>(stream->data);
            if (nread > 0) {
                self->m_received += nread;
            } else if (nread < 0) {
                self->m_eof = true;
            }
            free(buf->base);
        });

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!peer.m_eof && (std::chrono::steady_clock::now() < deadline)) {
        pump(&loop, 50);
    }

    EXPECT_TRUE(peer.m_eof);
    EXPECT_EQ(peer.m_received, c_payloadSize);
}

// The fifo is deleted as soon as its last reference goes, but the socket stays
// open until the queued writes drain and the peer hangs up, and the peer is free
// to keep talking in the meantime. Its bytes must not be read into the deleted fifo. Under ASan
// this is a heap-use-after-free without the fix; without ASan it may pass.
TEST(UvFifo, PeerTrafficAfterDropIsSafe) {
    UvThreadOp::UvThread uvThread;
    Loop loop;

    UvFifo* accepted = nullptr;
    // Owns every accepted fifo, including one the listener only delivers while
    // the guard below is pumping, so none of them is left open.
    IO<File> serverSide;
    UvFifoListener listener;
    AsyncHandle listenerAsync;
    bool listenerDone = false;
    listener.start(c_dropPort, &loop, listenerAsync.get(), [&](UvFifo* fifo) {
        if (!fifo) {
            listenerDone = true;
            return;
        }
        accepted = fifo;
        serverSide.setFile(fifo);
    });
    AtScopeExit stopListener([&]() {
        // stop() is harmless on a listener that already failed. The nullptr is
        // sent from the worker's close callback, and a request queued after it
        // arrives can only run once that callback, and the queued stop(), have
        // returned. Only then is it safe to let the listener go.
        listener.stop();
        pumpUntil(&loop, listenerDone, "the listener to stop");
        std::atomic<bool> drained = false;
        WorkerBarrier::post(drained);
        pumpUntil(&loop, drained, "the worker to drain");
        serverSide.reset();
    });
    pump(&loop);
    ASSERT_EQ(listener.status(), UvFifoListener::Status::Listening);

    struct Peer {
        uv_tcp_t m_tcp = {};
        size_t m_received = 0;
        bool m_eof = false;
        ssize_t m_endCode = 0;
    } peer;
    // Declared before the peer's guard, so a request still in flight on an early
    // return is cancelled while its storage is alive.
    uv_connect_t connectReq;
    uv_write_t writeReq;
    uv_tcp_init(&loop, &peer.m_tcp);
    peer.m_tcp.data = &peer;
    AtScopeExit closePeer([&]() { closeAndWait(&loop, reinterpret_cast<uv_handle_t*>(&peer.m_tcp)); });
    struct sockaddr_in target;
    ASSERT_EQ(uv_ip4_addr("127.0.0.1", c_dropPort, &target), 0);
    ASSERT_EQ(uv_tcp_connect(&connectReq, &peer.m_tcp, reinterpret_cast<const sockaddr*>(&target),
                             [](uv_connect_t*, int status) { EXPECT_EQ(status, 0); }),
              0);
    pump(&loop);
    ASSERT_NE(accepted, nullptr);

    // The graceful close keeps the socket open past the fifo's lifetime until
    // the peer hangs up, whether or not the write below is still pending.
    constexpr size_t c_payloadSize = 16 * 1024 * 1024;
    std::string payload(c_payloadSize, 'x');
    serverSide->write(payload.data(), payload.size());
    serverSide.reset();

    // Now talk to the socket whose fifo is gone.
    static const char c_chatter[] = "still here";
    uv_buf_t chatter = uv_buf_init(const_cast<char*>(c_chatter), sizeof(c_chatter) - 1);
    ASSERT_EQ(uv_write(&writeReq, reinterpret_cast<uv_stream_t*>(&peer.m_tcp), &chatter, 1,
                       [](uv_write_t*, int status) { EXPECT_EQ(status, 0); }),
              0);
    uv_read_start(
        reinterpret_cast<uv_stream_t*>(&peer.m_tcp),
        [](uv_handle_t*, size_t suggested, uv_buf_t* buf) {
            buf->base = static_cast<char*>(malloc(suggested));
            buf->len = suggested;
        },
        [](uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
            auto self = static_cast<Peer*>(stream->data);
            if (nread > 0) {
                self->m_received += nread;
            } else if (nread < 0) {
                self->m_eof = true;
                self->m_endCode = nread;
            }
            free(buf->base);
        });

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!peer.m_eof && (std::chrono::steady_clock::now() < deadline)) {
        pump(&loop, 50);
    }

    EXPECT_TRUE(peer.m_eof);
    // A reset rather than an orderly EOF means the socket was closed with
    // unread data on it, which also throws away what the peer had not read yet.
    EXPECT_STREQ(uv_err_name(static_cast<int>(peer.m_endCode)), "EOF");
    EXPECT_EQ(peer.m_received, c_payloadSize);
}

// Start and stop a listener over and over, half the time with a live connection
// still open when it stops. stop() runs on the worker against a listener the
// test may already be tearing down, which is where a lifetime bug would show,
// most reliably under ASan.
TEST(UvFifoListener, StartStopCycles) {
    UvThreadOp::UvThread uvThread;
    Loop loop;

    for (int i = 0; i < 50; i++) {
        const bool withClient = i & 1;
        UvFifo* accepted = nullptr;
        IO<File> serverSide;
        UvFifoListener listener;
        AsyncHandle listenerAsync;
        bool listenerDone = false;
        listener.start(c_cyclePort, &loop, listenerAsync.get(), [&](UvFifo* fifo) {
            if (!fifo) {
                listenerDone = true;
                return;
            }
            accepted = fifo;
            serverSide.setFile(fifo);
        });
        IO<File> client;
        AtScopeExit stopListener([&]() {
            client.reset();
            stopAndDrain(&loop, listener, listenerDone);
            serverSide.reset();
        });
        ASSERT_TRUE(pumpFor(&loop, [&]() { return listener.isListening(); }, 2000)) << "cycle " << i;
        if (withClient) {
            client.setFile(new UvFifo("127.0.0.1", c_cyclePort));
            ASSERT_TRUE(pumpFor(&loop, [&]() { return accepted != nullptr; }, 2000)) << "cycle " << i;
        }
        listener.stop();
        ASSERT_TRUE(pumpFor(&loop, [&]() { return listenerDone; }, 2000)) << "cycle " << i;
        EXPECT_EQ(listener.status(), UvFifoListener::Status::Stopped) << "cycle " << i;
        if (withClient) {
            // The connection outlives its listener.
            client->write("xyz", 3);
            EXPECT_TRUE(pumpFor(&loop, [&]() { return serverSide->size() == 3; }, 2000)) << "cycle " << i;
        }
    }
}

// A client fifo whose peer hangs up mid-stream, destroyed either before or after
// the hangup reaches it. Its read and close callbacks race its own deletion;
// under ASan a callback reaching a freed fifo is a use-after-free.
TEST(UvFifo, ClientPeerDropCycles) {
    UvThreadOp::UvThread uvThread;
    Loop loop;

    UvFifo* accepted = nullptr;
    IO<File> serverSide;
    UvFifoListener listener;
    AsyncHandle listenerAsync;
    bool listenerDone = false;
    listener.start(c_clientDropPort, &loop, listenerAsync.get(), [&](UvFifo* fifo) {
        if (!fifo) {
            listenerDone = true;
            return;
        }
        accepted = fifo;
        serverSide.setFile(fifo);
    });
    AtScopeExit stopListener([&]() {
        stopAndDrain(&loop, listener, listenerDone);
        serverSide.reset();
    });
    ASSERT_TRUE(pumpFor(&loop, [&]() { return listener.isListening(); }, 2000));

    static const std::string c_blob(64 * 1024, 'x');
    for (int i = 0; i < 50; i++) {
        accepted = nullptr;
        IO<File> client(new UvFifo("127.0.0.1", c_clientDropPort));
        ASSERT_TRUE(pumpFor(&loop, [&]() { return accepted != nullptr; }, 2000)) << "cycle " << i;
        serverSide->write(c_blob.data(), c_blob.size());
        // Vary how much has arrived before the drop.
        pump(&loop, i % 3);
        serverSide.reset();
        // Odd cycles let the hangup reach the client first; even ones destroy
        // the client racing it.
        if (i & 1) pump(&loop, 5);
        client.reset();
        pump(&loop, 10);
    }
}
