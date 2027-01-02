/*

MIT License

Copyright (c) 2022 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

// v1 wasm replaces UvFile with PosixFile via uvfile-wasm.h.
#ifndef __EMSCRIPTEN__

#include "support/uvfile.h"

#include <curl/curl.h>
#include <stdlib.h>
#include <uv.h>
#include <zlib.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <limits>
#include <set>

struct CurlContext {
    CurlContext(curl_socket_t sockfd, uv_loop_t *loop) : sockfd(sockfd) {
        uv_poll_init_socket(loop, &poll_handle, sockfd);
        poll_handle.data = this;
    }
    void close() {
        uv_close(reinterpret_cast<uv_handle_t *>(&poll_handle), [](uv_handle_t *handle) -> void {
            CurlContext *context = reinterpret_cast<CurlContext *>(handle->data);
            delete context;
        });
    }
    uv_poll_t poll_handle;
    curl_socket_t sockfd;
};

std::thread PCSX::UvThreadOp::s_uvThread;
// A library or a script can call exit() while the thread runs, and destroying a joinable std::thread calls
// std::terminate. Defined after the thread, so destroyed before it.
struct PCSX::UvThreadOp::DetachAtExit {
    ~DetachAtExit() {
        if (s_uvThread.joinable()) s_uvThread.detach();
    }
};
PCSX::UvThreadOp::DetachAtExit PCSX::UvThreadOp::s_detachAtExit;
bool PCSX::UvThreadOp::s_threadRunning = false;
uv_async_t PCSX::UvThreadOp::s_kicker;
uv_timer_t PCSX::UvThreadOp::s_timer;
size_t PCSX::UvThreadOp::s_writesInFlight = 0;
size_t PCSX::UvThreadOp::s_dataReadTotal;
size_t PCSX::UvThreadOp::s_dataWrittenTotal;
size_t PCSX::UvThreadOp::s_dataDownloadTotal;
size_t PCSX::UvThreadOp::s_dataReadSinceLastTick;
size_t PCSX::UvThreadOp::s_dataWrittenSinceLastTick;
size_t PCSX::UvThreadOp::s_dataDownloadSinceLastTick;
std::atomic<size_t> PCSX::UvThreadOp::s_dataReadLastTick;
std::atomic<size_t> PCSX::UvThreadOp::s_dataWrittenLastTick;
std::atomic<size_t> PCSX::UvThreadOp::s_dataDownloadLastTick;
ConcurrentQueue<PCSX::UvThreadOp::UvRequest> PCSX::UvThreadOp::s_queue;
PCSX::UvThreadOpListType PCSX::UvThreadOp::s_allOps;
uv_loop_t PCSX::UvThreadOp::s_uvLoop;
uv_timer_t PCSX::UvThreadOp::s_curlTimeout;
CURLM *PCSX::UvThreadOp::s_curlMulti = nullptr;

uint64_t PCSX::UvThreadOp::s_readSequence = 0;
uint64_t PCSX::UvThreadOp::s_writeSequence = 0;

// Only touched from the uv thread; reset each time the thread starts, since a process can run several emulators.
static std::set<PCSX::UvHttpRequest *> s_httpInFlight;
static bool s_httpCancelled = false;
static constexpr uint64_t c_defaultLingerTimeoutMs = 30000;
static uint64_t s_lingerTimeoutMs = c_defaultLingerTimeoutMs;
static std::set<uv_timer_t *> s_lingerTimers;

void PCSX::UvThreadOp::startThread() {
    if (s_threadRunning) throw std::runtime_error("UV thread already running");
    std::promise<void> barrier;
    auto f = barrier.get_future();
#ifdef __linux__
    // Before 1.49, libuv hands file operations to a kernel thread through io_uring, and can miss that the
    // thread went to sleep. The operation then waits for the next one, which never comes when something waits
    // for its result. https://github.com/libuv/libuv/issues/5408
    setenv("UV_USE_IO_URING", "0", 0);
#endif
    s_threadRunning = true;
    s_uvThread = std::thread([barrier = std::move(barrier)]() mutable -> void {
        if (curl_global_init(CURL_GLOBAL_ALL)) {
            throw std::runtime_error("Failed to initialize libcurl");
        }
        uv_loop_init(&s_uvLoop);
        uv_timer_init(&s_uvLoop, &s_curlTimeout);
        s_curlMulti = curl_multi_init();
        curl_multi_setopt(s_curlMulti, CURLMOPT_SOCKETFUNCTION, curlSocketFunction);
        curl_multi_setopt(s_curlMulti, CURLMOPT_TIMERFUNCTION, curlTimerFunction);
        s_dataReadTotal = 0;
        s_dataWrittenTotal = 0;
        s_dataDownloadTotal = 0;
        s_dataReadSinceLastTick = 0;
        s_dataWrittenSinceLastTick = 0;
        s_dataDownloadSinceLastTick = 0;
        s_dataReadLastTick = 0;
        s_dataWrittenLastTick = 0;
        s_dataDownloadLastTick = 0;
        s_httpInFlight.clear();
        s_httpCancelled = false;
        s_lingerTimeoutMs = c_defaultLingerTimeoutMs;
        s_lingerTimers.clear();
        uv_async_init(&s_uvLoop, &s_kicker, [](uv_async_t *async) {
            UvRequest req;
            while (s_queue.Dequeue(req)) {
                if (req.sequence == s_readSequence) {
                    s_readSequence++;
                    req.functor(async->loop);
                } else {
                    s_queue.Enqueue(std::move(req));
                }
            }
        });
        uv_timer_init(&s_uvLoop, &s_timer);
        uv_timer_start(
            &s_timer,
            [](uv_timer_t *timer) {
                s_dataReadLastTick.store(s_dataReadTotal - s_dataReadSinceLastTick, std::memory_order_relaxed);
                s_dataWrittenLastTick.store(s_dataWrittenTotal - s_dataWrittenSinceLastTick, std::memory_order_relaxed);
                s_dataDownloadLastTick.store(s_dataDownloadTotal - s_dataDownloadSinceLastTick,
                                             std::memory_order_relaxed);
                s_dataReadSinceLastTick = s_dataReadTotal;
                s_dataWrittenSinceLastTick = s_dataWrittenTotal;
                s_dataDownloadSinceLastTick = s_dataDownloadTotal;
            },
            c_tick, c_tick);
        barrier.set_value();
        uv_run(&s_uvLoop, UV_RUN_DEFAULT);
        uv_close(reinterpret_cast<uv_handle_t *>(&s_kicker), [](auto handle) {});
        uv_close(reinterpret_cast<uv_handle_t *>(&s_timer), [](auto handle) {});
        uv_close(reinterpret_cast<uv_handle_t *>(&s_curlTimeout), [](auto handle) {});
        while (uv_loop_close(&s_uvLoop) == UV_EBUSY) {
            uv_run(&s_uvLoop, UV_RUN_NOWAIT);
        }
        curl_multi_cleanup(s_curlMulti);
    });
    f.wait();
}

int PCSX::UvThreadOp::curlSocketFunction(CURL *easy, curl_socket_t s, int action, void *userp, void *socketp) {
    CurlContext *curlContext = reinterpret_cast<CurlContext *>(socketp);
    int events = 0;

    switch (action) {
        case CURL_POLL_IN:
        case CURL_POLL_OUT:
        case CURL_POLL_INOUT:
            if (!curlContext) curlContext = new CurlContext(s, &s_uvLoop);

            curl_multi_assign(s_curlMulti, s, (void *)curlContext);

            if (action != CURL_POLL_IN) events |= UV_WRITABLE;
            if (action != CURL_POLL_OUT) events |= UV_READABLE;

            uv_poll_start(&curlContext->poll_handle, events, [](uv_poll_t *req, int status, int events) -> void {
                int running_handles;
                int flags = 0;
                CurlContext *context;

                if (events & UV_READABLE) flags |= CURL_CSELECT_IN;
                if (events & UV_WRITABLE) flags |= CURL_CSELECT_OUT;

                context = reinterpret_cast<CurlContext *>(req->data);

                curl_multi_socket_action(s_curlMulti, context->sockfd, flags, &running_handles);

                processCurlMultiInfo();
            });
            break;
        case CURL_POLL_REMOVE:
            if (socketp) {
                uv_poll_stop(&curlContext->poll_handle);
                curlContext->close();
                curl_multi_assign(s_curlMulti, s, NULL);
            }
            break;
        default:
            throw std::runtime_error("Shouldn't happen - corrupted curl state");
    }

    return 0;
}

int PCSX::UvThreadOp::curlTimerFunction(CURLM *multi, long timeout_ms, void *userp) {
    if (timeout_ms < 0) {
        uv_timer_stop(&s_curlTimeout);
    } else {
        if (timeout_ms == 0)
            timeout_ms = 1; /* 0 means directly call socket_action, but we will do it
                               in a bit */
        uv_timer_start(
            &s_curlTimeout,
            [](uv_timer_t *req) -> void {
                int running_handles;
                curl_multi_socket_action(s_curlMulti, CURL_SOCKET_TIMEOUT, 0, &running_handles);
                processCurlMultiInfo();
            },
            timeout_ms, 0);
    }
    return 0;
}

void PCSX::UvThreadOp::stopThread() {
    if (!s_threadRunning) throw std::runtime_error("UV thread isn't running");
    std::promise<void> barrier;
    request([&barrier](auto loop) { barrier.set_value(); });
    barrier.get_future().wait();
    // The unref lets uv_run return, and the thread then closes the kicker. A kicker callback
    // still draining the queue can pick this request up before request() has made its
    // uv_async_send, which then lands on a closing handle: an assert on Windows. So the unref
    // waits for that send to be done.
    std::promise<void> sent;
    auto sentFuture = sent.get_future();
    request([&sentFuture](auto loop) {
        sentFuture.wait();
        uv_unref(reinterpret_cast<uv_handle_t *>(&s_kicker));
        uv_unref(reinterpret_cast<uv_handle_t *>(&s_timer));
        uv_unref(reinterpret_cast<uv_handle_t *>(&s_curlTimeout));
    });
    sent.set_value();
    s_uvThread.join();
    s_threadRunning = false;
}

bool PCSX::UvThreadOp::waitForWrites(std::chrono::milliseconds timeout) {
    if (!s_threadRunning) return true;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        // Shared, as the request can run after this function gave up on it.
        auto inFlight = std::make_shared<std::promise<size_t>>();
        auto result = inFlight->get_future();
        request([inFlight](auto loop) { inFlight->set_value(s_writesInFlight); });
        if (result.wait_until(deadline) != std::future_status::ready) return false;
        if (result.get() == 0) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// The decompressor belongs to the uv thread, once the caching has started.
struct PCSX::UvFile::Inflater {
    Inflater(const std::filesystem::path &archive, const Deflated &member) : archive(archive), member(member) {
        if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) throw std::runtime_error("inflateInit2 didn't work");
    }
    ~Inflater() { inflateEnd(&stream); }
    void publish(size_t size, bool isLast) {
        {
            std::lock_guard<std::mutex> guard(lock);
            available = size;
            last = isLast;
        }
        moved.notify_all();
    }
    const std::filesystem::path archive;
    const Deflated member;
    z_stream stream = {};
    size_t in = 0;  // how much of the member was read
    uint8_t buffer[64 * 1024];

    std::mutex lock;
    std::condition_variable moved;
    size_t available = 0;  // how much of the cache can be read
    bool last = false;     // and whether that's all there will be
};

void PCSX::UvFile::closeInternal() {
    if (m_cachingDone) {
        std::lock_guard<std::recursive_mutex> guard(m_cachingDone->lock);
        m_cachingDone->file = nullptr;
    }
    // A download that just finished can still be inside finishDownload() on the uv thread after it
    // stored the final progress, so a finished download takes the same round trip as a running one.
    if (m_download) {
        m_cancelDownload.store(true, std::memory_order_release);
        // The flag only reaches curl through its callbacks, which a stalled transfer never calls. Wait on
        // this request, not the barrier: a transfer finishing first sets the barrier while the request
        // is still queued, and the request touches this file when it runs.
        std::promise<void> cancelled;
        auto done = cancelled.get_future();
        request([this, &cancelled](auto loop) {
            if (m_curlHandle) {
                m_failed = true;
                finishDownload();
            }
            cancelled.set_value();
        });
        done.wait();
    } else if (m_cache) {
        // Same for a cache: a read that just finished can still be inside readCacheChunk() after it
        // stored the final progress, and the stop request touches this file when it runs.
        std::promise<bool> stopped;
        auto done = stopped.get_future();
        request([this, &stopped](auto loop) {
            bool finished = m_cacheProgress.load(std::memory_order_acquire) == 1.0;
            if (!finished) m_cachePtr = m_size;
            stopped.set_value(finished);
        });
        if (!done.get()) {
            // A read was in flight: it ends the cache when it lands. Wait for that, then for the uv
            // thread to be done with this file.
            m_cacheDone.wait();
            std::promise<void> flushed;
            auto flush = flushed.get_future();
            request([&flushed](auto loop) { flushed.set_value(); });
            flush.wait();
        }
    }
    free(m_cache);
    m_cache = nullptr;
    if (m_inflater) m_inflater->publish(0, true);
    m_download = false;
    m_cacheProgress.store(0.0f);
    if (m_handle < 0) return;
    request([handle = m_handle, pendingCloseInfo = m_pendingCloseInfo, closeDone = m_closeWaiter](auto loop) {
        pendingCloseInfo->closeDone = closeDone;
        if (pendingCloseInfo->writing) {
            pendingCloseInfo->closePending = true;
            return;
        }
        closeUVHandle(handle, loop, pendingCloseInfo);
    });
    // The uv thread owns pendingCloseInfo from here, and a write after close is refused on m_handle.
    m_handle = -1;
    m_pendingCloseInfo = nullptr;
}

int PCSX::UvFile::closeAndWait() {
    if (m_handle < 0) {
        close();
        return UV_EBADF;
    }
    std::promise<int> done;
    auto result = done.get_future();
    m_closeWaiter = &done;
    close();
    m_closeWaiter = nullptr;
    return result.get();
}

void PCSX::UvFile::closeUVHandle(uv_file handle, uv_loop_s *loop, PendingCloseInfo *pendingCloseInfo) {
    auto req = new uv_fs_t();
    req->data = pendingCloseInfo;
    static constexpr auto finish = [](PendingCloseInfo *info, int result) {
        if (info->closeDone) info->closeDone->set_value(info->error != 0 ? info->error : result);
        delete info;
    };
    int ret = uv_fs_close(loop, req, handle, [](uv_fs_t *req) {
        int result = req->result < 0 ? int(req->result) : 0;
        uv_fs_req_cleanup(req);
        finish(reinterpret_cast<PendingCloseInfo *>(req->data), result);
        delete req;
    });
    if (ret != 0) {
        finish(pendingCloseInfo, ret);
        delete req;
    }
}

void PCSX::UvFile::afterWrites(PendingCloseInfo *pendingCloseInfo, std::function<void()> &&operation) {
    if (pendingCloseInfo && pendingCloseInfo->writing) {
        pendingCloseInfo->waiting.push_back(std::move(operation));
    } else {
        operation();
    }
}

void PCSX::UvFile::writeDone(WriteInfo *info, ssize_t result) {
    auto pendingCloseInfo = info->pendingCloseInfo;
    s_writesInFlight--;
    if (result >= 0) s_dataWrittenTotal += result;
    if (pendingCloseInfo->error == 0) {
        if (result < 0) {
            pendingCloseInfo->error = int(result);
        } else if (size_t(result) != info->buf.len) {
            pendingCloseInfo->error = UV_EIO;
        }
    }
    pendingCloseInfo->writing = false;
    delete info;
}

void PCSX::UvFile::queueWrite(uv_loop_s *loop, WriteInfo *info, size_t offset) {
    s_writesInFlight++;
    info->req.data = info;
    info->buf.base = reinterpret_cast<decltype(info->buf.base)>(const_cast<void *>(info->slice.data()));
    afterWrites(info->pendingCloseInfo, [loop, info, offset]() {
        info->pendingCloseInfo->writing = true;
        int ret = uv_fs_write(loop, &info->req, info->handle, &info->buf, 1, offset, [](uv_fs_t *req) {
            ssize_t result = req->result;
            auto info = reinterpret_cast<WriteInfo *>(req->data);
            auto loop = req->loop;
            auto handle = info->handle;
            auto pendingCloseInfo = info->pendingCloseInfo;
            uv_fs_req_cleanup(req);
            writeDone(info, result);
            auto &waiting = pendingCloseInfo->waiting;
            while (!pendingCloseInfo->writing && !waiting.empty()) {
                auto operation = std::move(waiting.front());
                waiting.pop_front();
                operation();
            }
            if (!pendingCloseInfo->writing && pendingCloseInfo->closePending) {
                closeUVHandle(handle, loop, pendingCloseInfo);
            }
        });
        if (ret != 0) writeDone(info, ret);
    });
}

void PCSX::UvFile::openwrapper(const char *filename, int flags) {
    s_allOps.push_back(this);
    struct Info {
        std::promise<uv_file> handle;
        std::promise<size_t> size;
        std::optional<Identity> identity;
        uv_fs_t req;
    };
    Info info;
    info.req.data = &info;
    size_t size = 0;
    uv_file handle = -1;  // why isn't there any good "failed" value in libuv?
    request([&info, filename, flags](auto loop) {
        int ret = uv_fs_open(loop, &info.req, filename, flags, 0644, [](uv_fs_t *req) {
            auto info = reinterpret_cast<Info *>(req->data);
            auto loop = req->loop;
            auto handle = req->result;
            uv_fs_req_cleanup(req);
            info->handle.set_value(handle);
            if (handle < 0) return;
            req->data = info;
            int ret = uv_fs_fstat(loop, req, handle, [](uv_fs_t *req) {
                auto info = reinterpret_cast<Info *>(req->data);
                auto size = req->result == 0 ? req->statbuf.st_size : 0;
                if ((req->result == 0) && (req->statbuf.st_dev || req->statbuf.st_ino)) {
                    info->identity = Identity{req->statbuf.st_dev, req->statbuf.st_ino};
                }
                uv_fs_req_cleanup(req);
                info->size.set_value(size);
            });
            if (ret != 0) {
                info->size.set_exception(std::make_exception_ptr(std::runtime_error("uv_fs_fstat failed")));
            }
        });
        if (ret != 0) {
            info.handle.set_exception(std::make_exception_ptr(std::runtime_error("uv_fs_open failed")));
        }
    });
    try {
        handle = info.handle.get_future().get();
        if (handle >= 0) size = info.size.get_future().get();
    } catch (...) {
    }
    m_handle = handle;
    m_size = size;
    m_identity = info.identity;
    if (handle >= 0) {
        m_failed = false;
        m_pendingCloseInfo = new PendingCloseInfo();
    }
}

std::optional<bool> PCSX::UvFile::isEquivalent(PCSX::IO<PCSX::File> other) {
    if (other.holds(this)) return true;
    // A download's bytes come from the network, and its name is a URL, not a path.
    if ((m_failed && !(m_inflater && m_identity)) || m_download || !other) return std::nullopt;
    auto theirs = other->identity();
    if (m_identity && theirs) return *m_identity == *theirs;
    return other->isEquivalent(m_filename);
}

std::optional<bool> PCSX::UvFile::isEquivalent(std::filesystem::path path) {
    // A damaged member still is in its archive.
    if (m_failed && !(m_inflater && m_identity)) return std::nullopt;
    if (m_download) return false;
    if (!m_identity) return equivalentPaths(m_filename, path);
    if (path.empty()) return std::nullopt;
    auto u8path = path.u8string();
    uv_fs_t req;
    int ret = uv_fs_stat(nullptr, &req, reinterpret_cast<const char *>(u8path.c_str()), nullptr);
    std::optional<bool> result;
    if (ret == 0) {
        result = *m_identity == Identity{req.statbuf.st_dev, req.statbuf.st_ino};
    } else if ((ret == UV_ENOENT) || (ret == UV_ENOTDIR)) {
        result = false;
    }
    uv_fs_req_cleanup(&req);
    return result;
}

PCSX::UvFile::~UvFile() = default;

PCSX::UvFile::UvFile(const char *filename) : File(RO_SEEKABLE), m_filename(filename) {
    openwrapper(filename, UV_FS_O_RDONLY);
}
PCSX::UvFile::UvFile(const char *filename, FileOps::Create) : File(RW_SEEKABLE), m_filename(filename) {
    openwrapper(filename, UV_FS_O_RDWR | UV_FS_O_CREAT);
}
PCSX::UvFile::UvFile(const char *filename, FileOps::Truncate) : File(RW_SEEKABLE), m_filename(filename) {
    openwrapper(filename, UV_FS_O_RDWR | UV_FS_O_CREAT | UV_FS_O_TRUNC);
}
PCSX::UvFile::UvFile(const char *filename, FileOps::ReadWrite) : File(RW_SEEKABLE), m_filename(filename) {
    openwrapper(filename, UV_FS_O_RDWR);
}

PCSX::UvFile::UvFile(const std::filesystem::path &archive, const Deflated &member, const std::filesystem::path &name)
    : File(RO_SEEKABLE), m_filename(name) {
    openwrapper(reinterpret_cast<const char *>(archive.u8string().c_str()), UV_FS_O_RDONLY);
    if (m_failed) return;
    m_inflater = std::make_unique<Inflater>(archive, member);
    // Deflate can't do better than this, so the archive is wrong about the size. That much memory isn't
    // asked for.
    if (member.size / 1032 > member.compressedSize) {
        m_failed = true;
        m_size = 0;
        m_inflater->publish(0, true);
        m_cacheBarrier.set_value();
        return;
    }
    m_size = member.size;
    startCaching(nullptr, nullptr);
}

PCSX::File *PCSX::UvFile::dupDeflated() { return new UvFile(m_inflater->archive, m_inflater->member, m_filename); }

PCSX::UvFile::UvFile(const std::string_view &url, std::function<void()> &&callbackDone, uv_loop_t *otherLoop,
                     DownloadUrl)
    : File(RO_SEEKABLE), m_failed(false), m_download(true), m_filename(url) {
    s_allOps.push_back(this);
    std::string urlCopy(url);
    cacheCallbackSetup(std::move(callbackDone), otherLoop);
    request([url = std::move(urlCopy), this](auto loop) {
        m_curlHandle = curl_easy_init();
        curl_easy_setopt(m_curlHandle, CURLOPT_URL, url.data());
        curl_easy_setopt(m_curlHandle, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(m_curlHandle, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(m_curlHandle, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(m_curlHandle, CURLOPT_PRIVATE, dynamic_cast<UvThreadOp *>(this));
        curl_easy_setopt(m_curlHandle, CURLOPT_WRITEDATA, this);
        curl_easy_setopt(m_curlHandle, CURLOPT_XFERINFODATA, this);
        curl_easy_setopt(m_curlHandle, CURLOPT_WRITEFUNCTION, curlWriteFunctionTrampoline);
        curl_easy_setopt(m_curlHandle, CURLOPT_XFERINFOFUNCTION, curlXferInfoFunctionTrampoline);
        curl_multi_add_handle(s_curlMulti, m_curlHandle);
    });
}

size_t PCSX::UvFile::curlWriteFunctionTrampoline(char *ptr, size_t size, size_t nmemb, void *userdata) {
    UvFile *file = reinterpret_cast<UvFile *>(userdata);
    return file->curlWriteFunction(ptr, size * nmemb);
}

int PCSX::UvFile::curlXferInfoFunctionTrampoline(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                                                 curl_off_t ultotal, curl_off_t ulnow) {
    UvFile *file = reinterpret_cast<UvFile *>(clientp);
    return file->curlXferInfoFunction(dltotal, dlnow, ultotal, ulnow);
}

size_t PCSX::UvFile::curlWriteFunction(char *ptr, size_t size) {
    s_dataDownloadTotal += size;
    if (size == 0) return 0;
    if (m_cancelDownload.load(std::memory_order_acquire)) {
        m_failed = true;
        return 0;
    }
    size_t endPtr = m_cachePtr + size;
    if (endPtr > m_cacheCapacity) {
        // Returning less than size ends the transfer with an error.
        const size_t newCapacity = std::max(endPtr, std::max<size_t>(m_cacheCapacity * 2, 64 * 1024));
        auto cache = reinterpret_cast<uint8_t *>(realloc(m_cache, newCapacity));
        if (!cache) {
            m_failed = true;
            return 0;
        }
        m_cache = cache;
        m_cacheCapacity = newCapacity;
    }
    memcpy(m_cache + m_cachePtr, ptr, size);
    m_cachePtr = endPtr;
    return size;
}

int PCSX::UvFile::curlXferInfoFunction(curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    if (m_cancelDownload.load(std::memory_order_acquire)) {
        m_failed = true;
        return -1;
    }
    if (dltotal == 0) return 0;
    // Only what the server announced, so it is good for a progress bar and nothing else.
    float progress = float(dlnow) / float(dltotal);
    m_cacheProgress.store(std::min(progress, 0.99f));
    return 0;
}

void PCSX::UvThreadOp::processCurlMultiInfo() {
    CURLMsg *message;
    int pending;

    while ((message = curl_multi_info_read(s_curlMulti, &pending))) {
        if (message->msg == CURLMSG_DONE) {
            CURL *easy_handle = message->easy_handle;
            UvThreadOp *self;

            curl_easy_getinfo(easy_handle, CURLINFO_PRIVATE, &self);
            // Several transfers can finish in one tick; each one's barrier is set here or never.
            self->downloadDone(message);
        }
    }
}

void PCSX::UvFile::downloadDone(CURLMsg *message) {
    if (message->data.result != CURLE_OK) m_failed = true;
    finishDownload();
}

void PCSX::UvFile::finishDownload() {
    // The file is what arrived, whatever length the server announced.
    m_size = m_cachePtr;
    curl_multi_remove_handle(s_curlMulti, m_curlHandle);
    curl_easy_cleanup(m_curlHandle);
    m_curlHandle = nullptr;
    m_cacheProgress.store(1.0f, std::memory_order_release);
    if (m_cbAsync) uv_async_send(m_cbAsync);
    m_cacheBarrier.set_value();
}

ssize_t PCSX::UvFile::rSeek(ssize_t pos, int wheel) {
    // A rewind is the one seek that does not depend on the size.
    if ((wheel == SEEK_SET) && (pos <= 0)) {
        m_ptrR = 0;
        return 0;
    }
    waitDownload();
    const size_t end = size();
    m_ptrR = seekTarget(m_ptrR, end, pos, wheel, end);
    return m_ptrR;
}

ssize_t PCSX::UvFile::wSeek(ssize_t pos, int wheel) {
    waitDownload();
    m_ptrW = seekTarget(m_ptrW, m_size, pos, wheel, c_unboundedSeek);
    return m_ptrW;
}

// The size of a download is only final once it is done.
void PCSX::UvFile::waitDownload() {
    if (m_download && (m_cacheProgress.load(std::memory_order_acquire) != 1.0f)) m_cacheDone.wait();
}

size_t PCSX::UvFile::size() {
    // What the archive says, and not how much of it is good, which is only known at the end.
    if (m_inflater && !m_failed) return m_inflater->member.size;
    waitDownload();
    return m_size;
}

ssize_t PCSX::UvFile::readDeflated(void *dest, size_t size, size_t ptr) {
    size_t available;
    {
        constexpr size_t max = std::numeric_limits<size_t>::max();
        const size_t end = size > max - ptr ? max : ptr + size;
        std::unique_lock<std::mutex> guard(m_inflater->lock);
        m_inflater->moved.wait(guard, [&]() { return m_inflater->last || (m_inflater->available >= end); });
        available = m_inflater->available;
    }
    if (ptr >= available) return -1;
    size = std::min(available - ptr, size);
    if (size == 0) return -1;
    memcpy(dest, m_cache + ptr, size);
    return size;
}

ssize_t PCSX::UvFile::read(void *dest, size_t size) {
    if (m_inflater) {
        const ssize_t ret = readDeflated(dest, size, m_ptrR);
        if (ret > 0) m_ptrR += ret;
        return ret;
    }
    float progress = m_cacheProgress.load(std::memory_order_acquire);

    if (progress != 1.0f) {
        if (m_download) {
            m_cacheDone.wait();
            progress = 1.0f;
        }
    }

    // A cache or download that ended short leaves m_size below where the cursor may already sit.
    if (m_ptrR >= m_size) return -1;
    size = std::min(m_size - m_ptrR, size);
    if (size == 0) return -1;

    if (progress == 1.0f) {
        if ((m_handle >= 0) && !writable()) {
            request([handle = m_handle, pendingCloseInfo = m_pendingCloseInfo](auto loop) {
                closeUVHandle(handle, loop, pendingCloseInfo);
            });
            m_handle = -1;
            m_pendingCloseInfo = nullptr;
        }
        memcpy(dest, m_cache + m_ptrR, size);
        m_ptrR += size;
        return size;
    }
    struct Info {
        std::promise<ssize_t> res;
        uv_buf_t buf;
        uv_fs_t req;
    };
    Info info;
    info.req.data = &info;
    info.buf.base = reinterpret_cast<decltype(info.buf.base)>(dest);
    info.buf.len = size;
    request([&info, handle = m_handle, offset = m_ptrR, pendingCloseInfo = m_pendingCloseInfo](auto loop) {
        afterWrites(pendingCloseInfo, [&info, handle, offset, loop]() {
            int ret = uv_fs_read(loop, &info.req, handle, &info.buf, 1, offset, [](uv_fs_t *req) {
                auto info = reinterpret_cast<Info *>(req->data);
                ssize_t ret = req->result;
                uv_fs_req_cleanup(req);
                info->res.set_value(ret);
                if (ret >= 0) s_dataReadTotal += ret;
            });
            if (ret != 0) {
                info.res.set_exception(std::make_exception_ptr(std::runtime_error("uv_fs_read failed")));
            }
        });
    });
    size = -1;
    try {
        size = info.res.get_future().get();
    } catch (...) {
    }
    if (size > 0) m_ptrR += size;
    return size;
}

ssize_t PCSX::UvFile::write(const void *src, size_t size) {
    if (!writable() || (m_handle < 0)) return -1;
    if (size == 0) return 0;
    if (m_cache) {
        m_cacheDone.wait();
        size_t newSize = m_ptrW + size;
        if (newSize > m_size) {
            m_cache = reinterpret_cast<uint8_t *>(realloc(m_cache, newSize));
            if (m_cache == nullptr) throw std::runtime_error("Out of memory");
            m_size = newSize;
        }

        memcpy(m_cache + m_ptrW, src, size);
    }
    auto info = new WriteInfo();
    info->slice.copy(src, size);
    info->buf.len = size;
    info->handle = m_handle;
    info->pendingCloseInfo = m_pendingCloseInfo;
    request([info, offset = m_ptrW](auto loop) { queueWrite(loop, info, offset); });
    m_ptrW += size;
    if (m_ptrW >= m_size) {
        m_size = m_ptrW;
    }
    return size;
}

void PCSX::UvFile::write(Slice &&slice) {
    if (!writable() || (m_handle < 0) || (slice.size() == 0)) return;
    if (m_cache) {
        m_cacheDone.wait();
        size_t newSize = m_ptrW + slice.size();
        if (newSize > m_size) {
            m_cache = reinterpret_cast<uint8_t *>(realloc(m_cache, newSize));
            if (m_cache == nullptr) throw std::runtime_error("Out of memory");
            m_size = newSize;
        }

        memcpy(m_cache + m_ptrW, slice.data(), slice.size());
    }
    auto info = new WriteInfo();
    auto size = slice.size();
    info->slice = std::move(slice);
    info->buf.len = size;
    info->handle = m_handle;
    info->pendingCloseInfo = m_pendingCloseInfo;
    request([info, offset = m_ptrW](auto loop) { queueWrite(loop, info, offset); });
    m_ptrW += size;
    if (m_ptrW >= m_size) {
        m_size = m_ptrW;
    }
}

ssize_t PCSX::UvFile::readAt(void *dest, size_t size, size_t ptr) {
    if (m_inflater) return readDeflated(dest, size, ptr);
    float progress = m_cacheProgress.load(std::memory_order_acquire);

    if (progress != 1.0f) {
        if (m_download) {
            m_cacheDone.wait();
            progress = 1.0f;
        }
    }

    if (ptr >= m_size) return -1;
    size = std::min(m_size - ptr, size);
    if (size == 0) return -1;

    if (progress == 1.0f) {
        if ((m_handle >= 0) && !writable()) {
            request([handle = m_handle, pendingCloseInfo = m_pendingCloseInfo](auto loop) {
                closeUVHandle(handle, loop, pendingCloseInfo);
            });
            m_handle = -1;
            m_pendingCloseInfo = nullptr;
        }
        memcpy(dest, m_cache + ptr, size);
        return size;
    }
    struct Info {
        std::promise<ssize_t> res;
        uv_buf_t buf;
        uv_fs_t req;
    };
    Info info;
    info.req.data = &info;
    info.buf.base = reinterpret_cast<decltype(info.buf.base)>(dest);
    info.buf.len = size;
    request([&info, handle = m_handle, offset = ptr, pendingCloseInfo = m_pendingCloseInfo](auto loop) {
        afterWrites(pendingCloseInfo, [&info, handle, offset, loop]() {
            int ret = uv_fs_read(loop, &info.req, handle, &info.buf, 1, offset, [](uv_fs_t *req) {
                auto info = reinterpret_cast<Info *>(req->data);
                ssize_t ret = req->result;
                uv_fs_req_cleanup(req);
                info->res.set_value(ret);
                if (ret >= 0) s_dataReadTotal += ret;
            });
            if (ret != 0) {
                info.res.set_exception(std::make_exception_ptr(std::runtime_error("uv_fs_read failed")));
            }
        });
    });
    size = -1;
    try {
        size = info.res.get_future().get();
    } catch (...) {
    }
    return size;
}

ssize_t PCSX::UvFile::writeAt(const void *src, size_t size, size_t ptr) {
    if (!writable() || (m_handle < 0)) return -1;
    if (size == 0) return 0;
    if (m_cache) {
        m_cacheDone.wait();
        size_t newSize = ptr + size;
        if (newSize > m_size) {
            m_cache = reinterpret_cast<uint8_t *>(realloc(m_cache, newSize));
            if (m_cache == nullptr) throw std::runtime_error("Out of memory");
            m_size = newSize;
        }

        memcpy(m_cache + ptr, src, size);
    }
    auto info = new WriteInfo();
    info->slice.copy(src, size);
    info->buf.len = size;
    info->handle = m_handle;
    info->pendingCloseInfo = m_pendingCloseInfo;
    request([info, offset = ptr](auto loop) { queueWrite(loop, info, offset); });
    if (ptr + size > m_size) m_size = ptr + size;
    return size;
}

void PCSX::UvFile::writeAt(Slice &&slice, size_t ptr) {
    if (!writable() || (m_handle < 0) || (slice.size() == 0)) return;
    if (m_cache) {
        m_cacheDone.wait();
        size_t newSize = ptr + slice.size();
        if (newSize > m_size) {
            m_cache = reinterpret_cast<uint8_t *>(realloc(m_cache, newSize));
            if (m_cache == nullptr) throw std::runtime_error("Out of memory");
            m_size = newSize;
        }

        memcpy(m_cache + ptr, slice.data(), slice.size());
    }
    auto info = new WriteInfo();
    auto size = slice.size();
    info->slice = std::move(slice);
    info->buf.len = size;
    info->handle = m_handle;
    info->pendingCloseInfo = m_pendingCloseInfo;
    request([info, offset = ptr](auto loop) { queueWrite(loop, info, offset); });
    if (ptr + size > m_size) m_size = ptr + size;
}

bool PCSX::UvFile::eof() {
    waitDownload();
    return m_ptrR >= m_size;
}

void PCSX::UvFile::readCacheChunk(uv_loop_t *loop) {
    if (m_cachePtr >= m_size) {
        if (m_inflater) m_inflater->publish(m_size, true);
        m_cacheProgress.store(1.0f, std::memory_order_release);
        if (m_cbAsync) uv_async_send(m_cbAsync);
        m_cacheBarrier.set_value();
        return;
    }
    ssize_t delta = m_size - m_cachePtr;
    m_cacheReq.data = this;
    size_t offset = m_cachePtr;
    if (m_inflater) {
        const auto &member = m_inflater->member;
        offset = member.offset + m_inflater->in;
        m_cacheBuf.base = reinterpret_cast<decltype(m_cacheBuf.base)>(m_inflater->buffer);
        m_cacheBuf.len = std::min(member.compressedSize - m_inflater->in, sizeof(m_inflater->buffer));
    } else {
        m_cacheBuf.base = reinterpret_cast<decltype(m_cacheBuf.base)>(m_cache + m_cachePtr);
        m_cacheBuf.len = std::min(delta, ssize_t(64 * 1024));
    }

    int ret = uv_fs_read(loop, &m_cacheReq, m_handle, &m_cacheBuf, 1, offset, [](uv_fs_t *req) {
        auto file = reinterpret_cast<UvFile *>(req->data);
        file->readCacheChunkResult();
    });
    if (ret != 0) {
        uv_fs_req_cleanup(&m_cacheReq);
        stopCaching(loop, true);
    }
}

// This runs on the uv thread, where a throw is std::terminate. The cache ends at what was read, so a
// file shorter than its stat size reads to its real end, and a read error also fails the file. A damaged member
// is a file which is too short, unless nothing of it is good.
void PCSX::UvFile::stopCaching(uv_loop_t *loop, bool error) {
    if (error && (!m_inflater || (m_cachePtr == 0))) m_failed = true;
    m_size = m_cachePtr;
    readCacheChunk(loop);
}

void PCSX::UvFile::readCacheChunkResult() {
    auto loop = m_cacheReq.loop;
    auto res = m_cacheReq.result;

    uv_fs_req_cleanup(&m_cacheReq);

    if (res <= 0) {
        // A member has all its bytes in the archive.
        stopCaching(loop, (res < 0) || m_inflater);
        return;
    }

    s_dataReadTotal += res;

    if (m_inflater) {
        // Closing the file moves the end of the cache.
        if (m_cachePtr < m_size) res = inflateCacheChunk(res);
        if (res < 0) {
            stopCaching(loop, true);
            return;
        }
        m_inflater->publish(m_cachePtr + res, false);
    }

    m_cachePtr += res;
    if (m_cachePtr < m_size) {
        // 1 means done. Just below it, the division rounds up to it in large files.
        m_cacheProgress.store(std::min(float(m_cachePtr) / float(m_size), 0.99f), std::memory_order_release);
    }
    readCacheChunk(loop);
}

// What was read of the member goes into the cache. Returns how much that gave, or -1 when the data is damaged,
// or ends too early.
ssize_t PCSX::UvFile::inflateCacheChunk(size_t size) {
    auto &stream = m_inflater->stream;
    m_inflater->in += size;
    stream.next_in = m_inflater->buffer;
    stream.avail_in = size;
    size_t done = 0;
    while (true) {
        const uInt room = std::min(m_size - m_cachePtr - done, size_t(std::numeric_limits<uInt>::max()));
        stream.next_out = m_cache + m_cachePtr + done;
        stream.avail_out = room;
        const int res = inflate(&stream, Z_NO_FLUSH);
        done += room - stream.avail_out;
        if (m_cachePtr + done == m_size) return done;
        if ((res != Z_OK) && (res != Z_BUF_ERROR)) {
            // Keeps what is good.
            m_cachePtr += done;
            return -1;
        }
        if (stream.avail_in == 0) return done;
    }
}

void PCSX::UvFile::startCaching(std::function<void()> &&completed, uv_loop_t *loop) {
    if (m_cache || m_download) throw std::runtime_error("File is already cached");
    if (!failed() && (m_handle < 0)) throw std::runtime_error("File is closed");
    cacheCallbackSetup(std::move(completed), loop);
    if (failed()) return;
    m_cache = reinterpret_cast<uint8_t *>(malloc(std::max<size_t>(m_size, 1)));
    if (!m_cache) {
        if (!m_inflater) throw std::runtime_error("Out of memory");
        m_failed = true;
        m_size = 0;
        m_inflater->publish(0, true);
        m_cacheBarrier.set_value();
        return;
    }
    request([this](auto loop) { afterWrites(m_pendingCloseInfo, [this, loop]() { readCacheChunk(loop); }); });
}

void PCSX::UvFile::cacheCallbackSetup(std::function<void()> &&callbackDone, uv_loop_t *otherLoop) {
    if (otherLoop && callbackDone) {
        m_cachingDone = std::make_shared<CachingDone>();
        m_cachingDone->file = this;
        m_cachingDone->callback = std::move(callbackDone);
        m_cbAsync = new uv_async_t();
        uv_async_init(otherLoop, m_cbAsync, [](uv_async_t *handle) -> void {
            auto holder = reinterpret_cast<std::shared_ptr<CachingDone> *>(handle->data);
            auto done = std::move(*holder);
            delete holder;
            uv_close(reinterpret_cast<uv_handle_t *>(handle), [](uv_handle_t *handle_) {
                uv_async_t *handle = reinterpret_cast<uv_async_t *>(handle_);
                delete handle;
            });
            std::lock_guard<std::recursive_mutex> guard(done->lock);
            if (done->file) done->callback();
        });
        m_cbAsync->data = new std::shared_ptr<CachingDone>(m_cachingDone);
        if (failed()) uv_async_send(m_cbAsync);
    }
}

PCSX::UvFifo::UvFifo(uv_tcp_t *tcp) : File(File::FileType::RW_STREAM) {
    m_tcp = tcp;
    m_control->m_tcp = tcp;
    m_control->m_fifo = this;
    startRead(m_control.get());
}

PCSX::UvFifo::UvFifo(const std::string_view address, unsigned port) : File(File::FileType::RW_STREAM) {
    m_control->m_failed.clear();
    m_control->m_connecting.test_and_set();
    // something to parse uri here
    uv_tcp_t *tcp = new uv_tcp_t();
    m_tcp = tcp;
    m_control->m_tcp = tcp;
    m_control->m_fifo = this;
    // Same rule as the write path: the fifo may be gone by the time any of this
    // runs, so only the control block is captured.
    request([control = m_control, host = std::string(address), port](auto loop) {
        auto failConnect = [&control](int code) {
            std::lock_guard lock(control->m_lock);
            auto fifo = control->m_fifo;
            if (!fifo) return;
            fifo->m_connectErrorCode.store(code, std::memory_order_release);
            control->m_connecting.clear();
            control->m_failed.test_and_set();
            fifo->notify();
        };
        uv_tcp_init(loop, control->m_tcp);
        struct sockaddr_in connectAddr;
        int result = uv_ip4_addr(host.c_str(), port, &connectAddr);
        if (result != 0) {
            failConnect(result);
            return;
        }
        // uv_close on a connecting socket still runs the connect callback, with
        // UV_ECANCELED, so the request keeps its own reference to the block.
        struct Connect {
            uv_connect_t req;
            std::shared_ptr<Control> control;
        };
        auto connect = new Connect{{}, control};
        connect->req.data = connect;
        result = uv_tcp_connect(&connect->req, control->m_tcp, reinterpret_cast<const sockaddr *>(&connectAddr),
                                [](uv_connect_t *req, int status) {
                                    auto connect = reinterpret_cast<Connect *>(req->data);
                                    auto control = std::move(connect->control);
                                    delete connect;
                                    std::lock_guard lock(control->m_lock);
                                    auto fifo = control->m_fifo;
                                    if (!fifo) return;
                                    if (status < 0) {
                                        fifo->m_connectErrorCode.store(status, std::memory_order_release);
                                        control->m_connecting.clear();
                                        control->m_failed.test_and_set();
                                        fifo->notify();
                                        return;
                                    }
                                    control->m_connecting.clear();
                                    if (!control->m_closeRequested) startRead(control.get());
                                });
        if (result != 0) {
            delete connect;
            failConnect(result);
            return;
        }
    });
}

void PCSX::UvFifo::startRead(Control *control) {
    control->m_tcp->data = control;
    // SIO1 and the debuggers send small messages and wait for the answers.
    uv_tcp_nodelay(control->m_tcp, 1);
    uv_read_start(
        reinterpret_cast<uv_stream_t *>(control->m_tcp),
        [](uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf) {
            buf->base = reinterpret_cast<char *>(malloc(c_chunkSize));
            buf->len = c_chunkSize;
        },
        [](uv_stream_t *client, ssize_t nread, const uv_buf_t *buf) {
            auto control = reinterpret_cast<Control *>(client->data);
            if (nread <= 0) free(buf->base);
            if (nread < 0) {
                control->m_peerDone = true;
                if (control->m_shutdownDone) control->closeNow();
            }
            std::lock_guard lock(control->m_lock);
            auto fifo = control->m_fifo;
            if (!fifo) {
                if (nread > 0) free(buf->base);
                return;
            }
            if (nread <= 0) {
                if (nread < 0) {
                    fifo->m_closed = true;
                    // A peer hanging up is a state change too; a consumer
                    // waiting to be woken would otherwise wait forever.
                    fifo->notify();
                }
                return;
            }
            void *b = realloc(buf->base, nread);
            Slice slice;
            slice.acquire(b, nread);
            fifo->m_queue.Enqueue(std::move(slice));
            fifo->m_size.fetch_add(nread);
            fifo->notify();
        });
}

void PCSX::UvFifo::setNotifier(uv_loop_t *loop, uv_async_t *async, std::function<void()> &&cb) {
    m_notifyCb = std::move(cb);
    async->data = this;
    uv_async_init(loop, async, [](uv_async_t *async) {
        UvFifo *fifo = reinterpret_cast<UvFifo *>(async->data);
        if (fifo->m_notifyCb) fifo->m_notifyCb();
    });
    {
        // Publish under the lock the worker's read callback holds while it
        // queues data and calls notify(). Without it, the release store here
        // and the m_size load below can pass the worker's increment and its
        // load of m_notifyAsync, so both sides miss and the request sits
        // unread until the peer hangs up.
        std::lock_guard lock(m_control->m_lock);
        m_notifyAsync.store(async, std::memory_order_release);
    }
    // The fifo may have been readable since before we were installed - an
    // accepted connection starts reading on the worker thread the instant it
    // exists, well before the consumer gets it back through the listener's
    // async. Fire once so that traffic isn't stranded waiting for the next
    // packet to arrive.
    if ((m_size.load() > 0) || m_closed.load()) notify();
}

void PCSX::UvFifo::setLingerTimeout(uint64_t ms) {
    request([ms](auto loop) {
        s_lingerTimeoutMs = ms;
        for (auto timer : s_lingerTimers) {
            if (uv_timer_get_due_in(timer) > ms) uv_timer_start(timer, lingerExpired, ms, 0);
        }
    });
}

void PCSX::UvFifo::lingerExpired(uv_timer_t *timer) { reinterpret_cast<Control *>(timer->data)->closeNow(); }

void PCSX::UvFifo::Control::closeNow() {
    if (m_lingerSelf && !uv_is_closing(reinterpret_cast<uv_handle_t *>(&m_linger))) {
        s_lingerTimers.erase(&m_linger);
        uv_close(reinterpret_cast<uv_handle_t *>(&m_linger), [](uv_handle_t *handle) {
            // May be the last reference to the block holding this timer.
            auto self = std::move(reinterpret_cast<Control *>(handle->data)->m_lingerSelf);
        });
    }
    auto tcp = m_tcp;
    m_tcp = nullptr;
    if (!tcp) return;
    uv_close(reinterpret_cast<uv_handle_t *>(tcp), [](uv_handle_t *handle) {
        auto tcp = reinterpret_cast<uv_tcp_t *>(handle);
        delete tcp;
    });
}

void PCSX::UvFifo::Control::writeFailed() {
    // Writes cancelled by the close are expected.
    if (m_closeRequested) return;
    // Some platforms refuse writes until the connection completes; that is not a broken socket.
    if (m_connecting.test()) return;
    m_failed.test_and_set();
    std::lock_guard lock(m_lock);
    if (m_fifo) m_fifo->notify();
}

void PCSX::UvFifo::Control::writeCompleted() {
    auto remaining = m_pending.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (m_closeRequested && (remaining == 0)) shutdown();
}

void PCSX::UvFifo::Control::shutdown() {
    // A write completing only means the kernel has the bytes, and on Windows
    // that is as soon as it copies them. Closing then, with the peer still
    // sending, resets the connection, and the peer drops whatever it had not
    // read yet. So send a FIN behind the data instead, keep reading into
    // nothing, and close once the peer has hung up as well.
    if (!m_tcp || m_shutdownStarted) return;
    m_shutdownStarted = true;
    m_shutdown.data = this;
    int result = uv_shutdown(&m_shutdown, reinterpret_cast<uv_stream_t *>(m_tcp), [](uv_shutdown_t *req, int status) {
        auto control = reinterpret_cast<Control *>(req->data);
        control->m_shutdownDone = true;
        if ((status < 0) || control->m_peerDone) control->closeNow();
    });
    if (result != 0) closeNow();
}

void PCSX::UvFifo::closeInternal() {
    m_closed.store(true);
    {
        // File::delRef() deletes the fifo as soon as this returns.
        std::lock_guard lock(m_control->m_lock);
        m_control->m_fifo = nullptr;
    }
    request([control = m_control](uv_loop_t *loop) {
        // Reading carries on, into nothing, until closeNow(): closing a socket
        // with unread bytes in its receive buffer sends a reset, and the reset
        // throws away whatever the writes had already handed to the kernel.
        // The read callbacks cannot outlive the block, because the linger
        // timer below holds a reference until the socket is closed.
        //
        // Graceful: uv_close cancels pending uv_writes, so tearing down here
        // while writes are still in flight truncates them - for an HTTP
        // response that is a silently short reply. Hand the shutdown to
        // whichever write finishes last instead. Everything in the block past
        // m_fifo is touched only on the worker thread, so none of it races.
        control->m_closeRequested = true;
        if (!control->m_tcp) return;
        // A peer that stops reading keeps the writes pending, and one that
        // never hangs up keeps the shutdown waiting. Past the timeout, close
        // anyway and let the truncation be theirs.
        uv_timer_init(loop, &control->m_linger);
        control->m_linger.data = control.get();
        control->m_lingerSelf = control;
        uv_timer_start(&control->m_linger, lingerExpired, s_lingerTimeoutMs, 0);
        s_lingerTimers.insert(&control->m_linger);
        if (control->m_pending.load(std::memory_order_acquire) == 0) control->shutdown();
    });
}

ssize_t PCSX::UvFifo::read(void *dest_, size_t size) {
    uint8_t *dest = static_cast<uint8_t *>(dest_);
    ssize_t ret = 0;

    while (size) {
        if (m_slice.size() == m_currentPtr) {
            m_currentPtr = 0;
            m_slice.reset();
            if (m_size.load() == 0) {
                return ret == 0 ? -1 : ret;
            }
            while (!m_queue.Dequeue(m_slice));
        }
        auto toRead = std::min(size, static_cast<size_t>(m_slice.size()) - m_currentPtr);
        memcpy(dest, m_slice.data<uint8_t>() + m_currentPtr, toRead);
        dest += toRead;
        m_currentPtr += toRead;
        size -= toRead;
        ret += toRead;
        m_size.fetch_sub(toRead);
    }

    return ret;
}

ssize_t PCSX::UvFifo::write(const void *src, size_t size) {
    Slice slice;
    slice.copy(src, size);
    write(std::move(slice));
    return size;
}

void PCSX::UvFifo::write(Slice &&slice) {
    struct Info {
        uv_buf_t buf;
        uv_write_t req;
        Slice slice;
        std::shared_ptr<Control> control;
    };
    auto size = slice.size();
    auto info = new Info();
    info->req.data = info;
    info->buf.len = size;
    info->slice = std::move(slice);
    m_control->m_pending.fetch_add(1, std::memory_order_acq_rel);
    // Capture the control block, never `this`: the fifo may be destroyed while
    // this write is still queued, and the worker thread must still be able to
    // finish and account for it.
    request([control = m_control, info](auto loop) {
        if (!control->m_tcp) {
            delete info;
            control->writeCompleted();
            return;
        }
        info->control = control;
        info->buf.base = reinterpret_cast<decltype(info->buf.base)>(const_cast<void *>(info->slice.data()));
        int result = uv_write(&info->req, reinterpret_cast<uv_stream_t *>(control->m_tcp), &info->buf, 1,
                              [](uv_write_t *req, int status) {
                                  auto info = reinterpret_cast<Info *>(req->data);
                                  auto control = info->control;
                                  delete info;
                                  if (status < 0) control->writeFailed();
                                  control->writeCompleted();
                              });
        if (result != 0) {
            // A refused write never gets its callback.
            delete info;
            control->writeFailed();
            control->writeCompleted();
        }
    });
}

void PCSX::UvFifoListener::failed(int code) {
    m_lastErrorCode.store(code, std::memory_order_release);
    uv_close(reinterpret_cast<uv_handle_t *>(&m_server), [](uv_handle_t *handle) {
        UvFifoListener *listener = reinterpret_cast<UvFifoListener *>(handle->data);
        listener->m_status.store(Status::Failed, std::memory_order_release);
        // Same wake-up an orderly stop() produces, so the consumer's nullptr
        // branch runs and closes its async instead of leaking it.
        listener->m_pending.Enqueue(nullptr);
        uv_async_send(listener->m_async);
    });
}

void PCSX::UvFifoListener::start(unsigned port, uv_loop_t *loop, uv_async_t *async,
                                 std::function<void(UvFifo *)> &&cb) {
    m_cb = std::move(cb);
    async->data = this;
    m_async = async;
    m_lastErrorCode.store(0, std::memory_order_release);
    m_status.store(Status::Starting, std::memory_order_release);
    uv_async_init(loop, async, [](uv_async_t *async) {
        UvFifoListener *self = reinterpret_cast<UvFifoListener *>(async->data);
        UvFifo *fifo = nullptr;
        while (self->m_pending.Dequeue(fifo)) {
            self->m_cb(fifo);
        }
    });
    request([this, port](auto loop) {
        uv_tcp_init(loop, &m_server);
        m_server.data = this;

        struct sockaddr_in bindAddr;
        int result = uv_ip4_addr("0.0.0.0", port, &bindAddr);
        if (result != 0) {
            failed(result);
            return;
        }
        result = uv_tcp_bind(&m_server, reinterpret_cast<const sockaddr *>(&bindAddr), 0);
        if (result != 0) {
            failed(result);
            return;
        }
        result = uv_listen((uv_stream_t *)&m_server, 16, [](uv_stream_t *server, int status) {
            if (status < 0) return;
            UvFifoListener *listener = reinterpret_cast<UvFifoListener *>(server->data);
            uv_tcp_t *tcp = new uv_tcp_t();
            auto loop = server->loop;
            uv_tcp_init(loop, tcp);
            if (uv_accept(reinterpret_cast<uv_stream_t *>(server), reinterpret_cast<uv_stream_t *>(tcp)) == 0) {
                UvFifo *fifo = new UvFifo(tcp);
                listener->m_pending.Enqueue(fifo);
                uv_async_send(listener->m_async);
            } else {
                uv_close(reinterpret_cast<uv_handle_t *>(tcp),
                         [](uv_handle_t *handle) { delete reinterpret_cast<uv_tcp_t *>(handle); });
            }
        });
        if (result != 0) {
            failed(result);
            return;
        }
        m_status.store(Status::Listening, std::memory_order_release);
    });
}

void PCSX::UvFifoListener::stop() {
    request([this](auto loop) {
        // Runs on the same worker thread as start()'s body and after it, so a
        // failed bind or listen has already called uv_close on m_server. Its
        // close callback, which is what sets Failed, may not have run yet
        // though, so the status alone cannot tell; ask libuv. Closing twice
        // aborts inside uv_close (`!uv__is_closing(handle)`), and the pending
        // close callback delivers the nullptr on its own.
        auto status = m_status.load(std::memory_order_acquire);
        if ((status == Status::Failed) || (status == Status::Stopped)) return;
        if (uv_is_closing(reinterpret_cast<uv_handle_t *>(&m_server))) return;
        uv_close(reinterpret_cast<uv_handle_t *>(&m_server), [](uv_handle_t *handle) {
            UvFifoListener *listener = reinterpret_cast<UvFifoListener *>(handle->data);
            listener->m_status.store(Status::Stopped, std::memory_order_release);
            listener->m_pending.Enqueue(nullptr);
            uv_async_send(listener->m_async);
        });
    });
}

void PCSX::UvHttpRequest::start(Request &&request, uv_loop_t *loop, std::function<void(Response &&)> &&done) {
    auto *op = new UvHttpRequest(std::move(request), std::move(done));
    op->m_async = new uv_async_t();
    op->m_async->data = op;
    uv_async_init(loop, op->m_async, [](uv_async_t *handle) -> void {
        auto *op = reinterpret_cast<UvHttpRequest *>(handle->data);
        if (!op->m_finished.load(std::memory_order_acquire)) return;
        uv_close(reinterpret_cast<uv_handle_t *>(handle),
                 [](uv_handle_t *handle_) { delete reinterpret_cast<uv_async_t *>(handle_); });
        auto done = std::move(op->m_done);
        auto response = std::move(op->m_response);
        delete op;
        done(std::move(response));
    });
    UvThreadOp::request([op](auto loop) { op->begin(); });
}

void PCSX::UvHttpRequest::cancelAll() {
    request([](auto loop) {
        s_httpCancelled = true;
        auto pending = s_httpInFlight;
        for (auto *op : pending) {
            op->m_response.error = "Cancelled";
            op->finish();
        }
    });
}

void PCSX::UvHttpRequest::begin() {
    if (s_httpCancelled) {
        m_response.error = "Cancelled";
        wakeCaller();
        return;
    }
    s_httpInFlight.insert(this);
    m_curlHandle = curl_easy_init();
    curl_easy_setopt(m_curlHandle, CURLOPT_URL, m_request.url.c_str());
    curl_easy_setopt(m_curlHandle, CURLOPT_NOSIGNAL, 1L);
    // Redirects are left to the script: following one would replay a custom method and body blindly.
    curl_easy_setopt(m_curlHandle, CURLOPT_FOLLOWLOCATION, 0L);
    if (m_request.method == "HEAD") {
        curl_easy_setopt(m_curlHandle, CURLOPT_NOBODY, 1L);
    } else {
        curl_easy_setopt(m_curlHandle, CURLOPT_CUSTOMREQUEST, m_request.method.c_str());
    }
    // A HEAD never carries a body: setting one would make curl turn it into a POST.
    if (m_request.method != "HEAD" && (!m_request.body.empty() || m_request.method == "POST" ||
                                       m_request.method == "PUT" || m_request.method == "PATCH")) {
        curl_easy_setopt(m_curlHandle, CURLOPT_POSTFIELDS, m_request.body.data());
        curl_easy_setopt(m_curlHandle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(m_request.body.size()));
    }
    for (const auto &header : m_request.headers) m_headers = curl_slist_append(m_headers, header.c_str());
    // Never wait for a 100-continue round trip.
    m_headers = curl_slist_append(m_headers, "Expect:");
    curl_easy_setopt(m_curlHandle, CURLOPT_HTTPHEADER, m_headers);
    if (m_request.timeoutMs > 0) curl_easy_setopt(m_curlHandle, CURLOPT_TIMEOUT_MS, m_request.timeoutMs);
    curl_easy_setopt(m_curlHandle, CURLOPT_PRIVATE, dynamic_cast<UvThreadOp *>(this));
    curl_easy_setopt(m_curlHandle, CURLOPT_WRITEDATA, this);
    curl_easy_setopt(m_curlHandle, CURLOPT_WRITEFUNCTION, writeTrampoline);
    curl_multi_add_handle(s_curlMulti, m_curlHandle);
}

size_t PCSX::UvHttpRequest::writeTrampoline(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *self = reinterpret_cast<UvHttpRequest *>(userdata);
    self->m_response.body.append(ptr, size * nmemb);
    s_dataDownloadTotal += size * nmemb;
    return size * nmemb;
}

void PCSX::UvHttpRequest::downloadDone(CURLMsg *message) {
    if (message->data.result == CURLE_OK) {
        curl_easy_getinfo(m_curlHandle, CURLINFO_RESPONSE_CODE, &m_response.status);
    } else {
        m_response.error = curl_easy_strerror(message->data.result);
    }
    finish();
}

void PCSX::UvHttpRequest::finish() {
    s_httpInFlight.erase(this);
    curl_multi_remove_handle(s_curlMulti, m_curlHandle);
    curl_easy_cleanup(m_curlHandle);
    curl_slist_free_all(m_headers);
    m_curlHandle = nullptr;
    m_headers = nullptr;
    wakeCaller();
}

// The loop thread owns this object from here on.
void PCSX::UvHttpRequest::wakeCaller() {
    auto *async = m_async;
    m_finished.store(true, std::memory_order_release);
    uv_async_send(async);
}

#endif
