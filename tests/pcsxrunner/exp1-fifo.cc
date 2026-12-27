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

#include "core/exp1-fifo.h"

#include <stdint.h>
#include <string.h>
#include <uv.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "fmt/format.h"
#include "gtest/gtest.h"
#include "main/main.h"
#include "mips-common/util/encoder.hh"

// A guest program polls the cart's status register, sends back every byte it gets with its bits flipped, and exits with
// code 0 after c_transfer of them. The host side is a plain TCP client on another thread.

namespace {

constexpr uint32_t c_base = 0x80010000;
constexpr uint32_t c_transfer = 0x10000;
// The host sends most of it at once, so that the guest meets a full queue. The rest goes in small pieces that each wait
// for the reply to the previous one, so that it meets an empty one too. These are the round trips that get timed.
constexpr uint32_t c_piece = 64;
constexpr uint32_t c_pieces = 64;
constexpr uint32_t c_burst = c_transfer - c_pieces * c_piece;
// How many times the guest looks at the status for one byte before it gives up.
constexpr uint32_t c_maxPolls = 0x02000000;
constexpr double c_maxRoundTrip = 20.0;  // milliseconds, for the median

std::filesystem::path writeEcho(const std::string& name, uint32_t data, uint32_t status, bool activeLow) {
    using namespace Mips::Encoder;
    constexpr uint32_t c_exp1Size8MB = (23 << 16) | 0x2422;
    const uint16_t flip = activeLow ? 3 : 0;
    const uint32_t code[] = {
        lui(Reg::T0, 0xbf80),
        lui(Reg::T1, c_exp1Size8MB >> 16),
        ori(Reg::T1, c_exp1Size8MB & 0xffff),
        sw(Reg::T1, 0x1008, Reg::T0),
        lui(Reg::A0, data >> 16),
        ori(Reg::A0, data & 0xffff),
        lui(Reg::A1, status >> 16),
        ori(Reg::A1, status & 0xffff),
        lui(Reg::S0, c_transfer >> 16),
        // 9: wait for a byte
        lui(Reg::S2, c_maxPolls >> 16),
        lbu(Reg::T2, 0, Reg::A1),
        addiu(Reg::S2, -1),
        beqz(Reg::S2, 24 * 4),  // to 37
        xori(Reg::T2, flip),
        andi(Reg::T2, 1),
        beqz(Reg::T2, -6 * 4),
        nop(),
        lbu(Reg::T3, 0, Reg::A0),
        // 18: wait for room to send it back
        lui(Reg::S2, c_maxPolls >> 16),
        lbu(Reg::T2, 0, Reg::A1),
        addiu(Reg::S2, -1),
        beqz(Reg::S2, 15 * 4),  // to 37
        xori(Reg::T2, flip),
        andi(Reg::T2, 2),
        beqz(Reg::T2, -6 * 4),
        xori(Reg::T4, Reg::T3, 0xff),
        sb(Reg::T4, 0, Reg::A0),
        addiu(Reg::S0, -1),
        bnez(Reg::S0, -20 * 4),
        nop(),
        // 30: leave the emulator some time to send the last bytes
        lui(Reg::S1, 8),
        addiu(Reg::S1, -1),
        bnez(Reg::S1, -2 * 4),
        nop(),
        sh(Reg::R0, 0x2082, Reg::T0),  // pcsx_exit(0)
        beqz(Reg::R0, -1 * 4),
        nop(),
        // 37: gave up
        addiu(Reg::T1, Reg::R0, 1),
        sh(Reg::T1, 0x2082, Reg::T0),  // pcsx_exit(1)
        beqz(Reg::R0, -1 * 4),
        nop(),
    };
    std::vector<uint8_t> exe(2048 + 2048, 0);
    memcpy(exe.data(), "PS-X EXE", 8);
    auto put = [&exe](size_t offset, uint32_t value) { memcpy(exe.data() + offset, &value, 4); };
    put(0x10, c_base);  // pc0
    put(0x18, c_base);  // t_addr
    put(0x1c, 2048);    // t_size
    memcpy(exe.data() + 2048, code, sizeof(code));
    const auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(exe.data()), exe.size());
    out.close();
    EXPECT_TRUE(out.good()) << path;
    return path;
}

bool isFree(int port) {
    uv_loop_t loop;
    uv_tcp_t tcp;
    struct sockaddr_in address;
    uv_loop_init(&loop);
    uv_tcp_init(&loop, &tcp);
    uv_ip4_addr("127.0.0.1", port, &address);
    int result = uv_tcp_bind(&tcp, reinterpret_cast<const sockaddr*>(&address), 0);
    if (result == 0) result = uv_listen(reinterpret_cast<uv_stream_t*>(&tcp), 1, [](uv_stream_t*, int) {});
    uv_close(reinterpret_cast<uv_handle_t*>(&tcp), nullptr);
    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);
    return result == 0;
}

// Test programs that run side by side get different ports. They stay below the ones the system hands out to clients.
int nextPort() {
    static int port = 20000 + (uv_os_getpid() % 1000) * 10;
    while (!isFree(++port)) {
    }
    return port;
}

// Sends m_sent and collects the reply, on a loop and a thread of its own. It tries to connect until the emulator
// listens, and closes its socket when the emulator does.
class Host {
  public:
    Host(int port) : m_port(port) {
        for (uint32_t i = 0; i < c_transfer; i++) m_sent.push_back(uint8_t((i * 7) ^ (i >> 8)));
        m_thread = std::thread([this]() { run(); });
    }
    ~Host() { stop(); }
    void stop() {
        m_stop = true;
        if (m_thread.joinable()) m_thread.join();
    }

    // To look at after stop().
    std::vector<uint8_t> m_sent, m_received;
    std::vector<double> m_roundTrips;  // milliseconds

  private:
    void run() {
        uv_loop_init(&m_loop);
        uv_timer_init(&m_loop, &m_timer);
        m_timer.data = this;
        connect();
        uv_timer_start(
            &m_timer,
            [](uv_timer_t* timer) {
                auto self = static_cast<Host*>(timer->data);
                if (!self->m_stop) return;
                uv_close(reinterpret_cast<uv_handle_t*>(timer), nullptr);
                if (self->m_tcp) self->closeSocket();
            },
            50, 50);
        uv_run(&m_loop, UV_RUN_DEFAULT);
        uv_loop_close(&m_loop);
    }
    void closeSocket() {
        uv_close(reinterpret_cast<uv_handle_t*>(m_tcp),
                 [](uv_handle_t* handle) { delete reinterpret_cast<uv_tcp_t*>(handle); });
        m_tcp = nullptr;
    }
    void connect() {
        m_tcp = new uv_tcp_t();
        uv_tcp_init(&m_loop, m_tcp);
        uv_tcp_nodelay(m_tcp, 1);
        m_tcp->data = this;
        m_connect.data = this;
        struct sockaddr_in address;
        uv_ip4_addr("127.0.0.1", m_port, &address);
        uv_tcp_connect(&m_connect, m_tcp, reinterpret_cast<const sockaddr*>(&address), [](uv_connect_t* req, int s) {
            auto self = static_cast<Host*>(req->data);
            if (s == UV_ECANCELED) return;
            if (s < 0) {
                self->closeSocket();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                if (!self->m_stop) self->connect();
                return;
            }
            self->talk();
        });
    }
    void talk() {
        send(c_burst);
        uv_read_start(
            reinterpret_cast<uv_stream_t*>(m_tcp),
            [](uv_handle_t* handle, size_t, uv_buf_t* buf) {
                auto self = static_cast<Host*>(handle->data);
                *buf = uv_buf_init(self->m_buffer, sizeof(self->m_buffer));
            },
            [](uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
                auto self = static_cast<Host*>(stream->data);
                if (nread < 0) {
                    self->closeSocket();
                    return;
                }
                self->m_received.insert(self->m_received.end(), buf->base, buf->base + nread);
                if (self->m_received.size() != self->m_queued) return;
                if (self->m_queued > c_burst) self->m_roundTrips.push_back((uv_hrtime() - self->m_sentAt) / 1e6);
                if (self->m_queued < c_transfer) self->send(c_piece);
            });
    }
    void send(unsigned size) {
        uv_buf_t buf = uv_buf_init(reinterpret_cast<char*>(m_sent.data() + m_queued), size);
        m_queued += size;
        m_sentAt = uv_hrtime();
        uv_write(&m_write, reinterpret_cast<uv_stream_t*>(m_tcp), &buf, 1, nullptr);
    }

    const int m_port;
    uv_loop_t m_loop;
    uv_timer_t m_timer;
    uv_tcp_t* m_tcp = nullptr;
    uv_connect_t m_connect;
    uv_write_t m_write;
    size_t m_queued = 0;
    uint64_t m_sentAt = 0;
    char m_buffer[4096];
    std::atomic<bool> m_stop = false;
    std::thread m_thread;
};

void echo(const char* cpu, const char* board, uint32_t data, uint32_t status, bool activeLow) {
    const std::string port = std::to_string(nextPort());
    const auto exe = writeEcho("exp1-fifo-" + port + ".ps-exe", data, status, activeLow);
    Host host(std::stoi(port));
    MainInvoker invoker("-no-ui", "-run", "-bios", "src/mips/openbios/openbios.bin", "-testmode", cpu, "-exp1-fifo",
                        board, "-exp1-fifo-port", port.c_str(), "-loadexe", exe.string().c_str());
    EXPECT_EQ(invoker.invoke(), 0) << "the guest gave up on a status bit";
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    host.stop();
    std::filesystem::remove(exe);

    ASSERT_EQ(host.m_received.size(), c_transfer);
    for (uint32_t i = 0; i < c_transfer; i++) {
        ASSERT_EQ(host.m_received[i], uint8_t(host.m_sent[i] ^ 0xff)) << "byte " << i;
    }
    ASSERT_EQ(host.m_roundTrips.size(), c_pieces);
    std::sort(host.m_roundTrips.begin(), host.m_roundTrips.end());
    const double median = host.m_roundTrips[c_pieces / 2];
    fmt::print("{} {}: median round trip of {} bytes: {:.2f} ms\n", board, cpu, c_piece, median);
    EXPECT_LT(median, c_maxRoundTrip);
}

}  // namespace

// Adjacent registers, through KSEG1.
TEST(EXP1Fifo, EchoInterpreter) { echo("-interpreter", "picodev-usb", 0xbf000000, 0xbf000001, false); }
TEST(EXP1Fifo, EchoDynarec) { echo("-dynarec", "picodev-usb", 0xbf000000, 0xbf000001, false); }
// Registers in different pages, active low, through KUSEG and KSEG0.
TEST(EXP1Fifo, EchoActiveLowInterpreter) { echo("-interpreter", "orion", 0x1f020000, 0x9f060000, true); }
TEST(EXP1Fifo, EchoActiveLowDynarec) { echo("-dynarec", "orion", 0x1f020000, 0x9f060000, true); }

TEST(EXP1Fifo, BoardNames) {
    const struct {
        const char* name;
        PCSX::EXP1Fifo::Board board;
    } boards[] = {
        {"psx232h-a20", {0x1f000000, 0x1f100000, false}}, {"psx232h-a0", {0x1f060004, 0x1f060005, false}},
        {"picodev-usb", {0x1f000000, 0x1f000001, false}}, {"picodev-uart", {0x1f000002, 0x1f000003, false}},
        {"piodev-lite", {0x1f200000, 0x1f200001, false}}, {"orion", {0x1f020000, 0x1f060000, true}},
        {"powerreplay", {0x1f060008, 0x1f060009, false}},
    };
    for (const auto& expected : boards) {
        const auto board = PCSX::EXP1Fifo::parseBoard(expected.name);
        ASSERT_TRUE(board.has_value()) << expected.name;
        EXPECT_EQ(board->data, expected.board.data) << expected.name;
        EXPECT_EQ(board->status, expected.board.status) << expected.name;
        EXPECT_EQ(board->activeLow, expected.board.activeLow) << expected.name;
    }
}

TEST(EXP1Fifo, BoardAddresses) {
    auto board = PCSX::EXP1Fifo::parseBoard("1f000000,1F7fffff");
    ASSERT_TRUE(board.has_value());
    EXPECT_EQ(board->data, 0x1f000000u);
    EXPECT_EQ(board->status, 0x1f7fffffu);
    EXPECT_FALSE(board->activeLow);
    board = PCSX::EXP1Fifo::parseBoard("0xbf020000,0x9f060000,low");
    ASSERT_TRUE(board.has_value());
    EXPECT_EQ(board->data, 0x1f020000u);
    EXPECT_EQ(board->status, 0x1f060000u);
    EXPECT_TRUE(board->activeLow);

    for (auto bad : {"", "nope", ",", "1f000000", "1f000000,", ",1f000001", "1f000000,1f000001,", "1f000000,1f000001,x",
                     "1f000000,1f000001,low,low", "zz,1f000001", "1f000000,1f00000g", "1f000000,11f000001",
                     "1f000000,1f000000", "1f000000,bf000000", "1effffff,1f000001", "1f000000,1f800000"}) {
        EXPECT_FALSE(PCSX::EXP1Fifo::parseBoard(bad).has_value()) << bad;
    }
}
