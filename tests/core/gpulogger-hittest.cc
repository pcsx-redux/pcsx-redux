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

// The GPU logger's "filter by pixel" keeps a primitive when Logged::isInside() says the pixel
// is in it. Each case here sends one primitive's GP0 words to the soft GPU with the logger on,
// and compares isInside() over all of VRAM against the pixels the soft renderer changed.

#include <stdint.h>

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/gpu.h"
#include "core/gpulogger.h"
#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "tests/test-system.h"

namespace {

using PCSX::Tests::TestSystem;

constexpr uint32_t xy(int x, int y) { return (uint32_t(y & 0xffff) << 16) | uint32_t(x & 0xffff); }
constexpr uint32_t c_white = 0xffffff;

struct Coverage {
    std::vector<bool> drawn, hit;
    unsigned misses = 0, extras = 0, drawnCount = 0;
    std::string firstMiss, firstExtra;
};

class GPULoggerHitTest : public ::testing::Test {
  protected:
    void SetUp() override {
        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        m_emulator = std::make_unique<PCSX::Emulator>();
        PCSX::g_emulator = m_emulator.get();
        m_emulator->m_cpu = PCSX::Cpus::Interpreted();
        ASSERT_NE(m_emulator->m_cpu, nullptr);
        m_emulator->m_gpu = PCSX::GPU::getSoft();
        ASSERT_EQ(gpu()->init(nullptr), 0);
        gp0({0xe3000000, 0xe4000000 | (511 << 10) | 1023, 0xe5000000});
        logger()->setLogging(true);
    }
    void TearDown() override {
        logger()->setLogging(false);
        logger()->clearFrameLog();
        gpu()->shutdown();
        m_emulator.reset();
        PCSX::g_emulator = m_oldEmulator;
        PCSX::g_system = m_oldSystem;
    }

    PCSX::GPU* gpu() { return m_emulator->m_gpu.get(); }
    PCSX::GPULogger* logger() { return m_emulator->m_gpuLogger.get(); }
    void gp0(std::initializer_list<uint32_t> words) {
        for (auto w : words) gpu()->writeData(w);
    }
    std::vector<uint16_t> vram() {
        gpu()->drainRenderer();
        auto slice = gpu()->getVRAM(PCSX::GPU::Ownership::ACQUIRE);
        auto p = slice.data<uint16_t>();
        return std::vector<uint16_t>(p, p + 1024 * 512);
    }
    void setOffset(int x, int y) { gp0({0xe5000000 | ((uint32_t(y) & 0x7ff) << 11) | (uint32_t(x) & 0x7ff)}); }
    // The corners are both inside the area.
    void setDrawingArea(unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
        gp0({0xe3000000 | (y0 << 10) | x0, 0xe4000000 | (y1 << 10) | x1});
    }
    // Fast fill ignores the drawing offset and area. Two halves, because a height of 512 does not fit.
    void clearVram() { gp0({0x02000000, xy(0, 0), xy(1023, 256), 0x02000000, xy(0, 256), xy(1023, 256)}); }

    // Clears the left half, which leaves a texture at 640, 0.
    void clearLeftOfTexture() { gp0({0x02000000, xy(0, 0), xy(512, 256)}); }

    // Sends one primitive and returns how its isInside() compares to the pixels it changed.
    Coverage measure(std::initializer_list<uint32_t> words) { return measure(std::vector<uint32_t>(words)); }
    Coverage measure(const std::vector<uint32_t>& words) {
        logger()->clearFrameLog();
        auto before = vram();
        for (auto w : words) gpu()->writeData(w);
        auto after = vram();
        Coverage c;
        c.drawn.resize(1024 * 512);
        c.hit.resize(1024 * 512);
        auto& list = logger()->frameLog();
        PCSX::GPU::Logged* node = nullptr;
        for (auto& n : list) {
            EXPECT_EQ(node, nullptr) << "more than one primitive logged";
            node = &n;
        }
        if (!node) {
            ADD_FAILURE() << "nothing logged";
            return c;
        }
        for (unsigned y = 0; y < 512; y++) {
            for (unsigned x = 0; x < 1024; x++) {
                unsigned i = y * 1024 + x;
                bool d = before[i] != after[i];
                bool h = node->isInside(x, y);
                c.drawn[i] = d;
                c.hit[i] = h;
                if (d) c.drawnCount++;
                if (d && !h) {
                    if (!c.misses++) c.firstMiss = std::to_string(x) + "," + std::to_string(y);
                }
                if (h && !d) {
                    if (!c.extras++) c.firstExtra = std::to_string(x) + "," + std::to_string(y);
                }
            }
        }
        return c;
    }

    // Every pixel the renderer wrote is listed by the filter.
    static void expectCovers(const Coverage& c) {
        EXPECT_GT(c.drawnCount, 0u) << "the primitive drew nothing, so the comparison proves nothing";
        EXPECT_EQ(c.misses, 0u) << "first drawn pixel the filter misses: " << c.firstMiss;
    }
    // ... and nothing else is.
    static void expectExact(const Coverage& c) {
        expectCovers(c);
        EXPECT_EQ(c.extras, 0u) << "first undrawn pixel the filter lists: " << c.firstExtra;
    }

    void expectNotDrawn(const std::vector<uint32_t>& words) {
        const auto c = measure(words);
        EXPECT_EQ(c.drawnCount, 0u);
        EXPECT_EQ(c.extras, 0u) << "first pixel the filter lists: " << c.firstExtra;
    }

    // The triangles of the last primitive's footprint, and its statistics.
    struct Footprint {
        unsigned triangles = 0;
        int minX = 4096, minY = 4096, maxX = -4096, maxY = -4096;
        PCSX::GPU::GPUStats stats;
    };
    Footprint footprint(PCSX::GPU::Logged::PixelOp op = PCSX::GPU::Logged::PixelOp::WRITE) {
        Footprint f;
        for (auto& node : logger()->frameLog()) {
            node.cumulateStats(&f.stats);
            node.getVertices(
                [&f](auto a, auto b, auto c) {
                    f.triangles++;
                    for (auto p : {a, b, c}) {
                        f.minX = std::min(f.minX, int(p.x()));
                        f.maxX = std::max(f.maxX, int(p.x()));
                        f.minY = std::min(f.minY, int(p.y()));
                        f.maxY = std::max(f.maxY, int(p.y()));
                    }
                },
                op);
        }
        return f;
    }
    // The spans of rows the last primitive's footprint covers, first row included and last excluded,
    // in order and joined where they touch.
    using Rows = std::vector<std::pair<int, int>>;
    Rows footprintRows(PCSX::GPU::Logged::PixelOp op) {
        Rows spans, joined;
        for (auto& node : logger()->frameLog()) {
            node.getVertices(
                [&spans](auto a, auto b, auto c) {
                    spans.emplace_back(std::min({int(a.y()), int(b.y()), int(c.y())}),
                                       std::max({int(a.y()), int(b.y()), int(c.y())}));
                },
                op);
        }
        std::sort(spans.begin(), spans.end());
        for (auto span : spans) {
            if (!joined.empty() && (span.first <= joined.back().second)) {
                joined.back().second = std::max(joined.back().second, span.second);
            } else {
                joined.push_back(span);
            }
        }
        return joined;
    }
    // GP0(A0h) words sending w x h white pixels. w is even.
    static std::vector<uint32_t> upload(unsigned x, unsigned y, unsigned w, unsigned h) {
        std::vector<uint32_t> words = {0xa0000000, xy(x, y), xy(w, h)};
        words.resize(3 + w * h / 2, 0x7fff7fff);
        return words;
    }
    // A primitive the GPU drops changes nothing, and the logger says so everywhere.
    void expectDropped(const std::vector<uint32_t>& words) {
        const auto c = measure(words);
        EXPECT_EQ(c.drawnCount, 0u);
        EXPECT_EQ(c.extras, 0u) << "first pixel the filter lists: " << c.firstExtra;
        const auto f = footprint();
        EXPECT_EQ(f.triangles, 0u);
        EXPECT_EQ(footprint(PCSX::GPU::Logged::PixelOp::READ).triangles, 0u);
        EXPECT_EQ(f.stats.triangles + f.stats.texturedTriangles + f.stats.rectangles + f.stats.sprites, 0u);
        EXPECT_EQ(f.stats.pixelWrites, 0u);
        EXPECT_EQ(f.stats.pixelReads, 0u);
        EXPECT_EQ(f.stats.texelReads, 0u);
    }

    TestSystem m_system;
    std::unique_ptr<PCSX::Emulator> m_emulator;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
};

}  // namespace

TEST_F(GPULoggerHitTest, FlatQuad) {
    auto c = measure({0x28000000 | c_white, xy(0, 0), xy(100, 0), xy(0, 100), xy(100, 100)});
    EXPECT_TRUE(c.drawn[50 * 1024 + 90]);
    EXPECT_TRUE(c.hit[50 * 1024 + 90]);
    expectCovers(c);
}

TEST_F(GPULoggerHitTest, FlatQuadSkewed) {
    expectCovers(measure({0x28000000 | c_white, xy(20, 10), xy(120, 30), xy(10, 110), xy(130, 140)}));
}

TEST_F(GPULoggerHitTest, FlatQuadWithOffset) {
    setOffset(200, 50);
    expectCovers(measure({0x28000000 | c_white, xy(0, 0), xy(100, 0), xy(0, 100), xy(100, 100)}));
}

TEST_F(GPULoggerHitTest, GouraudQuad) {
    expectCovers(
        measure({0x38000000 | c_white, xy(0, 0), c_white, xy(100, 0), c_white, xy(0, 100), c_white, xy(100, 100)}));
}

TEST_F(GPULoggerHitTest, FlatTriangle) {
    expectCovers(measure({0x20000000 | c_white, xy(10, 10), xy(90, 20), xy(40, 80)}));
}

// The renderer leaves out the right and bottom edges of a polygon.
TEST_F(GPULoggerHitTest, FlatQuadEdges) {
    expectExact(measure({0x28000000 | c_white, xy(0, 0), xy(100, 0), xy(0, 100), xy(100, 100)}));
}

TEST_F(GPULoggerHitTest, FlatTriangleEdges) {
    expectExact(measure({0x20000000 | c_white, xy(10, 10), xy(90, 20), xy(40, 80)}));
}

// The pixel address wraps modulo 2048: -1000 + -500 is -1500, which the renderer draws at 548.
TEST_F(GPULoggerHitTest, FlatQuadOffsetWraps) {
    setOffset(-500, 0);
    expectExact(measure({0x28000000 | c_white, xy(-1000, 10), xy(-900, 10), xy(-1000, 60), xy(-900, 60)}));
}

TEST_F(GPULoggerHitTest, LineOffsetWraps) {
    setOffset(-600, -1000);
    expectExact(measure({0x40000000 | c_white, xy(-900, -900), xy(-700, -860)}));
}

TEST_F(GPULoggerHitTest, RectOffsetWraps) {
    setOffset(-1000, 0);
    expectExact(measure({0x60000000 | c_white, xy(-300, 40), xy(50, 20)}));
}

// A line covers its Bresenham steps between its two ends, and nothing past them.
TEST_F(GPULoggerHitTest, LineDiagonal) { expectExact(measure({0x40000000 | c_white, xy(10, 10), xy(80, 40)})); }

TEST_F(GPULoggerHitTest, LineVertical) { expectExact(measure({0x40000000 | c_white, xy(5, 100), xy(5, 150)})); }

// A polyline is open: nothing joins the last vertex back to the first.
TEST_F(GPULoggerHitTest, PolyLineOpen) {
    auto c = measure({0x48000000 | c_white, xy(10, 10), xy(60, 10), xy(60, 60), 0x55555555});
    // On the closing segment, and on neither drawn segment nor their extensions.
    EXPECT_FALSE(c.hit[35 * 1024 + 35]);
    expectExact(c);
}

// Seeded random shapes in every orientation, some placed so the offset sum wraps.
class Lcg {
  public:
    explicit Lcg(uint32_t seed) : m_state(seed) {}
    int range(int lo, int hi) {
        m_state = m_state * 1664525u + 1013904223u;
        return lo + int((m_state >> 8) % uint32_t(hi - lo + 1));
    }

  private:
    uint32_t m_state;
};

TEST_F(GPULoggerHitTest, RandomTriangles) {
    Lcg rng(1);
    unsigned drawn = 0, wrapped = 0;
    for (unsigned i = 0; i < 48; i++) {
        bool wrap = (i % 4) == 3;
        setOffset(wrap ? -1000 : 0, wrap ? -1000 : 0);
        int bx = rng.range(wrap ? -600 : 0, wrap ? -300 : 800), by = rng.range(wrap ? -1000 : 0, wrap ? -900 : 380);
        uint32_t v[3];
        for (auto& w : v) w = xy(bx + rng.range(0, 200), by + rng.range(0, 120));
        clearVram();
        auto c = measure({0x20000000 | c_white, v[0], v[1], v[2]});
        if (c.drawnCount == 0) continue;
        drawn++;
        if (wrap) wrapped++;
        SCOPED_TRACE("triangle " + std::to_string(i));
        expectExact(c);
    }
    // A random triangle can be degenerate, but most are not, and the wrapped ones must draw too.
    EXPECT_GE(drawn, 40u);
    EXPECT_GE(wrapped, 8u);
}

TEST_F(GPULoggerHitTest, RandomQuads) {
    Lcg rng(2);
    unsigned drawn = 0, wrapped = 0;
    for (unsigned i = 0; i < 32; i++) {
        bool wrap = (i % 4) == 3;
        setOffset(wrap ? -1000 : 0, wrap ? -1000 : 0);
        int bx = rng.range(wrap ? -600 : 0, wrap ? -300 : 800), by = rng.range(wrap ? -1000 : 0, wrap ? -900 : 380);
        uint32_t v[4];
        for (auto& w : v) w = xy(bx + rng.range(0, 200), by + rng.range(0, 120));
        clearVram();
        auto c = measure({0x28000000 | c_white, v[0], v[1], v[2], v[3]});
        if (c.drawnCount == 0) continue;
        drawn++;
        if (wrap) wrapped++;
        SCOPED_TRACE("quad " + std::to_string(i));
        expectExact(c);
    }
    EXPECT_GE(drawn, 28u);
    EXPECT_GE(wrapped, 6u);
}

TEST_F(GPULoggerHitTest, RandomLines) {
    Lcg rng(3);
    for (unsigned i = 0; i < 64; i++) {
        bool wrap = (i % 4) == 3;
        setOffset(wrap ? -1000 : 0, wrap ? -1000 : 0);
        int bx = rng.range(wrap ? -600 : 0, wrap ? -300 : 800), by = rng.range(wrap ? -1000 : 0, wrap ? -900 : 380);
        clearVram();
        auto c = measure({0x40000000 | c_white, xy(bx + rng.range(0, 200), by + rng.range(0, 120)),
                          xy(bx + rng.range(0, 200), by + rng.range(0, 120))});
        SCOPED_TRACE("line " + std::to_string(i));
        expectExact(c);
    }
}

TEST_F(GPULoggerHitTest, RectVariable) { expectExact(measure({0x60000000 | c_white, xy(30, 40), xy(50, 20)})); }

TEST_F(GPULoggerHitTest, RectVariableWithOffset) {
    setOffset(300, 100);
    expectExact(measure({0x60000000 | c_white, xy(30, 40), xy(50, 20)}));
}

TEST_F(GPULoggerHitTest, Rect1) { expectExact(measure({0x68000000 | c_white, xy(100, 100)})); }

TEST_F(GPULoggerHitTest, Rect8) { expectExact(measure({0x70000000 | c_white, xy(100, 100)})); }

TEST_F(GPULoggerHitTest, Rect16) { expectExact(measure({0x78000000 | c_white, xy(100, 100)})); }

TEST_F(GPULoggerHitTest, FastFill) { expectExact(measure({0x02000000 | c_white, xy(32, 16), xy(64, 32)})); }

TEST_F(GPULoggerHitTest, BlitRamVram) {
    std::vector<uint32_t> words = {0xa0000000, xy(50, 60), xy(20, 10)};
    for (unsigned i = 0; i < 20 * 10 / 2; i++) words.push_back(0x7fff7fff);
    expectExact(measure(words));
}

TEST_F(GPULoggerHitTest, BlitVramVram) {
    gp0({0x02000000 | c_white, xy(0, 300), xy(48, 30)});
    expectExact(measure({0x80000000, xy(0, 300), xy(200, 200), xy(40, 30)}));
}

// GP0(A0h) and GP0(80h) columns past 1023 wrap to 0 on the same row, as on v2 silicon
// (SCPH-1001, gpu-transfer-ffff), instead of the whole rectangle moving to x=0.
TEST_F(GPULoggerHitTest, BlitRamVramWrapsAtColumn1024) {
    clearVram();
    std::vector<uint32_t> words = {0xa0000000, xy(1000, 60), xy(40, 10)};
    for (unsigned i = 0; i < 40 * 10 / 2; i++) words.push_back(0x7fff7fff);
    auto c = measure(words);
    auto v = vram();
    EXPECT_EQ(v[60 * 1024 + 1000], 0x7fff);
    EXPECT_EQ(v[69 * 1024 + 15], 0x7fff);
    EXPECT_EQ(v[60 * 1024 + 16], 0);
    EXPECT_EQ(v[60 * 1024 + 999], 0);
    expectExact(c);
}

TEST_F(GPULoggerHitTest, BlitVramVramWrapsAtColumn1024) {
    clearVram();
    gp0({0x02000000 | c_white, xy(0, 300), xy(48, 30)});
    auto c = measure({0x80000000, xy(0, 300), xy(1000, 100), xy(40, 30)});
    auto v = vram();
    EXPECT_NE(v[100 * 1024 + 1000], 0);
    EXPECT_NE(v[129 * 1024 + 15], 0);
    EXPECT_EQ(v[100 * 1024 + 16], 0);
    expectExact(c);
}

// GP0(02h) rows wrap at row 512 with the bank gate closed. Expected rows are the retail silicon
// readings (SCPH-1000/1001/5501/7001) of a probe filling each rectangle on a cleared VRAM.
TEST_F(GPULoggerHitTest, FastFillWrapsAtRow512) {
    struct Arm {
        unsigned y, h, wrappedRows;
    };
    for (auto arm : {Arm{256, 480, 224}, Arm{300, 300, 88}, Arm{500, 20, 8}}) {
        clearVram();
        auto c = measure({0x02000000 | c_white, xy(0, arm.y), xy(640, arm.h)});
        auto v = vram();
        for (unsigned y = 0; y < 512; y++) {
            bool expected = y < arm.wrappedRows || y >= arm.y;
            EXPECT_EQ(v[y * 1024 + 8] != 0, expected) << "fill y=" << arm.y << " h=" << arm.h << ", row " << y;
        }
        expectExact(c);

        // The heatmap geometry covers the same rows: two rectangles, none past row 512.
        unsigned tris = 0;
        int minY = 1024, maxY = -1;
        for (auto& n : logger()->frameLog()) {
            n.getVertices(
                [&](auto a, auto b, auto d) {
                    tris++;
                    for (auto p : {a, b, d}) {
                        minY = std::min(minY, int(p.y()));
                        maxY = std::max(maxY, int(p.y()));
                    }
                },
                PCSX::GPU::Logged::PixelOp::WRITE);
        }
        EXPECT_EQ(tris, 4u) << "fill y=" << arm.y << " h=" << arm.h;
        EXPECT_EQ(minY, 0) << "fill y=" << arm.y << " h=" << arm.h;
        EXPECT_EQ(maxY, 512) << "fill y=" << arm.y << " h=" << arm.h;
    }
}

// The rows of the transfers wrap at row 512 with the bank gate closed, as on every retail console.
// The filter, the footprint and the statistics all follow the wrap, for reads and for writes.
TEST_F(GPULoggerHitTest, TransfersWrapAtRow512) {
    using PixelOp = PCSX::GPU::Logged::PixelOp;
    struct Arm {
        unsigned y, h;
        Rows rows;
    };
    for (auto arm : {Arm{100, 20, {{100, 120}}}, Arm{500, 20, {{0, 8}, {500, 512}}}, Arm{800, 16, {{288, 304}}},
                     Arm{1020, 10, {{0, 6}, {508, 512}}}, Arm{300, 512, {{0, 512}}}}) {
        SCOPED_TRACE("y=" + std::to_string(arm.y) + " h=" + std::to_string(arm.h));
        clearVram();
        expectExact(measure(upload(40, arm.y, 16, arm.h)));
        EXPECT_EQ(footprintRows(PixelOp::WRITE), arm.rows);
        EXPECT_EQ(footprintRows(PixelOp::READ), Rows{});
        EXPECT_EQ(footprint().stats.pixelWrites, 16u * arm.h);

        clearVram();
        gp0({0x02000000 | c_white, xy(0, 200), xy(16, 511), 0x02000000 | c_white, xy(0, 199), xy(16, 1)});
        expectExact(measure({0x80000000, xy(0, 200), xy(400, arm.y), xy(16, arm.h)}));
        EXPECT_EQ(footprintRows(PixelOp::WRITE), arm.rows);
        measure({0x80000000, xy(0, arm.y), xy(400, 0), xy(16, arm.h)});
        EXPECT_EQ(footprintRows(PixelOp::READ), arm.rows);
        EXPECT_EQ(footprint().stats.pixelReads, 16u * arm.h);

        measure({0xc0000000, xy(40, arm.y), xy(16, arm.h)});
        EXPECT_EQ(footprintRows(PixelOp::READ), arm.rows);
        EXPECT_EQ(footprintRows(PixelOp::WRITE), Rows{});
        EXPECT_EQ(footprint().stats.pixelReads, 16u * arm.h);
    }
}

// With the bank gate open the rows wrap at 1024. Rows 512 and up are the second bank: a 1MB board
// has nothing there, so they are neither written nor read.
TEST_F(GPULoggerHitTest, TransfersInTheSecondBank) {
    using PixelOp = PCSX::GPU::Logged::PixelOp;
    struct Arm {
        unsigned y, h;
        Rows with1MB, with2MB;
    };
    for (bool fitted : {false, true}) {
        m_emulator->settings.get<PCSX::Emulator::Setting2MBVRAM>() = fitted;
        gpu()->writeStatus(0x09000001);
        gpu()->vramConfigChanged();
        for (auto arm : {Arm{500, 20, {{500, 512}}, {{500, 520}}}, Arm{800, 16, {}, {{800, 816}}},
                         Arm{1020, 10, {{0, 6}}, {{0, 6}, {1020, 1024}}}}) {
            SCOPED_TRACE((fitted ? "2MB, y=" : "1MB, y=") + std::to_string(arm.y));
            const auto& rows = fitted ? arm.with2MB : arm.with1MB;
            unsigned count = 0;
            for (auto [from, to] : rows) count += to - from;
            clearVram();
            const auto c = measure(upload(40, arm.y, 16, arm.h));
            EXPECT_EQ(c.misses, 0u) << "first drawn pixel the filter misses: " << c.firstMiss;
            EXPECT_EQ(c.extras, 0u) << "first undrawn pixel the filter lists: " << c.firstExtra;
            EXPECT_EQ(footprintRows(PixelOp::WRITE), rows);
            EXPECT_EQ(footprint().stats.pixelWrites, 16u * count);
            auto& node = *logger()->frameLog().begin();
            for (unsigned y = 0; y < 1024; y++) {
                const bool in = std::any_of(rows.begin(), rows.end(),
                                            [y](auto r) { return int(y) >= r.first && int(y) < r.second; });
                EXPECT_EQ(node.isInside(40, y), in) << "row " << y;
            }

            measure({0x80000000, xy(0, 100), xy(400, arm.y), xy(16, arm.h)});
            EXPECT_EQ(footprintRows(PixelOp::WRITE), rows);
            measure({0x80000000, xy(0, arm.y), xy(400, 100), xy(16, arm.h)});
            EXPECT_EQ(footprintRows(PixelOp::READ), rows);
            measure({0xc0000000, xy(40, arm.y), xy(16, arm.h)});
            EXPECT_EQ(footprintRows(PixelOp::READ), rows);
        }
    }
}

// GP0(02h) decodes its size as Xsiz=((w AND 3FFh)+0Fh) AND NOT 0Fh and Ysiz=h AND 1FFh, and a
// zero Xsiz or Ysiz fills nothing. So a 1024x512 "clear everything" fill leaves VRAM untouched.
// The height arm matches a System 573 reading (h=512 filled no row); the width arm is psx-spx.
TEST_F(GPULoggerHitTest, FastFillZeroSizeFillsNothing) {
    struct Arm {
        unsigned w, h;
    };
    for (auto arm : {Arm{1024, 512}, Arm{1024, 100}, Arm{640, 512}, Arm{2048, 1024}}) {
        clearVram();
        gp0({0x02000000 | c_white, xy(0, 0), xy(arm.w, arm.h)});
        auto v = vram();
        auto filled = std::count_if(v.begin(), v.end(), [](uint16_t p) { return p != 0; });
        EXPECT_EQ(filled, 0) << "fill w=" << arm.w << " h=" << arm.h;
    }
    // Positive control: one under each mask fills 1024 columns and 511 rows.
    clearVram();
    gp0({0x02000000 | c_white, xy(0, 0), xy(0x3f1, 0x1ff)});
    auto v = vram();
    auto filled = std::count_if(v.begin(), v.end(), [](uint16_t p) { return p != 0; });
    EXPECT_EQ(filled, 1024 * 511);
}

// A fill that decodes to nothing is still logged, with its parameters as sent, and has no
// footprint: no triangles for the heatmaps or the VRAM breakpoints, and no pixel for the filter.
TEST_F(GPULoggerHitTest, FastFillZeroSizeIsLoggedAsSent) {
    struct Arm {
        unsigned x, y, w, h;
    };
    for (auto arm : {Arm{0, 0, 0, 16}, Arm{37, 5, 1024, 100}, Arm{0x1234, 0x8000, 640, 512}}) {
        logger()->clearFrameLog();
        gp0({0x02000000 | c_white, xy(arm.x, arm.y), xy(arm.w, arm.h)});
        unsigned nodes = 0, tris = 0;
        for (auto& n : logger()->frameLog()) {
            nodes++;
            auto fill = dynamic_cast<PCSX::GPU::FastFill*>(&n);
            ASSERT_NE(fill, nullptr);
            EXPECT_EQ(fill->x, arm.x);
            EXPECT_EQ(fill->y, arm.y);
            EXPECT_EQ(fill->w, arm.w);
            EXPECT_EQ(fill->h, arm.h);
            for (auto op : {PCSX::GPU::Logged::PixelOp::WRITE, PCSX::GPU::Logged::PixelOp::READ}) {
                n.getVertices([&](auto, auto, auto) { tris++; }, op);
            }
            EXPECT_FALSE(n.isInside(arm.x & 0x3f0, arm.y & 0x1ff));
        }
        EXPECT_EQ(nodes, 1u) << "fill w=" << arm.w << " h=" << arm.h;
        EXPECT_EQ(tris, 0u) << "fill w=" << arm.w << " h=" << arm.h;
    }
}

// A fill that does decode keeps its parameters as sent too: x is not snapped to 16 pixels, and
// the width is not rounded up, on the node.
TEST_F(GPULoggerHitTest, FastFillLogsParametersAsSent) {
    clearVram();
    auto c = measure({0x02000000 | c_white, xy(37, 20), xy(50, 10)});
    expectExact(c);
    auto& list = logger()->frameLog();
    ASSERT_NE(list.begin(), list.end());
    auto fill = dynamic_cast<PCSX::GPU::FastFill*>(&*list.begin());
    ASSERT_NE(fill, nullptr);
    EXPECT_EQ(fill->x, 37u);
    EXPECT_EQ(fill->w, 50u);
    // Decoded: columns 32..95.
    EXPECT_TRUE(c.drawn[20 * 1024 + 32]);
    EXPECT_TRUE(c.drawn[20 * 1024 + 95]);
    EXPECT_FALSE(c.drawn[20 * 1024 + 96]);
}

// The transfers keep their parameters as sent too; the footprint is the decoded rectangle.
TEST_F(GPULoggerHitTest, BlitsLogParametersAsSent) {
    clearVram();
    // GP0(A0h) at x = 2048 + 50 with h = 202h: decoded to x 50, 2 rows.
    logger()->clearFrameLog();
    gp0({0xa0000000, xy(2048 + 50, 60), xy(2, 0x202), 0x7fff7fff, 0x7fff7fff});
    // GP0(80h) from x = 8005h, to y = 410h, w = 0, h = 201h: decoded from x 5, to y 10h, 1024x1.
    gp0({0x80000000, xy(0x8005, 3), xy(10, 0x410), xy(0, 0x201)});
    // GP0(C0h) at x = 1030: decoded to x 6.
    gp0({0xc0000000, xy(1030, 5), xy(2, 1)});
    auto& list = logger()->frameLog();
    auto it = list.begin();
    ASSERT_NE(it, list.end());
    auto up = dynamic_cast<PCSX::GPU::BlitRamVram*>(&*it++);
    ASSERT_NE(it, list.end());
    auto copy = dynamic_cast<PCSX::GPU::BlitVramVram*>(&*it++);
    ASSERT_NE(it, list.end());
    auto down = dynamic_cast<PCSX::GPU::BlitVramRam*>(&*it++);
    EXPECT_EQ(it, list.end());
    ASSERT_NE(up, nullptr);
    ASSERT_NE(copy, nullptr);
    ASSERT_NE(down, nullptr);
    EXPECT_EQ(up->x, 2048u + 50);
    EXPECT_EQ(up->h, 0x202u);
    EXPECT_EQ(copy->sX, 0x8005u);
    EXPECT_EQ(copy->dY, 0x410u);
    EXPECT_EQ(copy->w, 0u);
    EXPECT_EQ(copy->h, 0x201u);
    EXPECT_EQ(down->x, 1030u);
    auto bounds = [](PCSX::GPU::Logged& n, PCSX::GPU::Logged::PixelOp op) {
        int minX = 4096, minY = 4096, maxX = -1, maxY = -1;
        n.getVertices(
            [&](auto a, auto b, auto d) {
                for (auto p : {a, b, d}) {
                    minX = std::min(minX, int(p.x()));
                    minY = std::min(minY, int(p.y()));
                    maxX = std::max(maxX, int(p.x()));
                    maxY = std::max(maxY, int(p.y()));
                }
            },
            op);
        return std::vector<int>{minX, minY, maxX, maxY};
    };
    EXPECT_EQ(bounds(*up, PCSX::GPU::Logged::PixelOp::WRITE), (std::vector<int>{50, 60, 52, 62}));
    EXPECT_EQ(bounds(*copy, PCSX::GPU::Logged::PixelOp::READ), (std::vector<int>{0, 3, 1024, 4}));
    EXPECT_EQ(bounds(*copy, PCSX::GPU::Logged::PixelOp::WRITE), (std::vector<int>{0, 0x10, 1024, 0x11}));
    EXPECT_EQ(bounds(*down, PCSX::GPU::Logged::PixelOp::READ), (std::vector<int>{6, 5, 8, 6}));
    auto v = vram();
    EXPECT_EQ(v[60 * 1024 + 50], 0x7fff);
    EXPECT_EQ(v[61 * 1024 + 51], 0x7fff);
    EXPECT_EQ(v[62 * 1024 + 50], 0);
    // Replaying the logged nodes lands the same pixels.
    clearVram();
    up->execute(gpu());
    v = vram();
    EXPECT_EQ(v[60 * 1024 + 50], 0x7fff);
    EXPECT_EQ(v[61 * 1024 + 51], 0x7fff);
    EXPECT_EQ(v[62 * 1024 + 50], 0);
}

// A fill logged with the bank gate closed replays with the wrap it had when logged, even if
// the gate has opened since.
TEST_F(GPULoggerHitTest, FastFillReplayKeepsLoggedWrap) {
    clearVram();
    logger()->clearFrameLog();
    gp0({0x02000000 | c_white, xy(0, 500), xy(640, 20)});
    clearVram();
    gpu()->writeStatus(0x09000001);
    // The two clearing fills after it are logged too; replay only the first node.
    auto& list = logger()->frameLog();
    ASSERT_NE(list.begin(), list.end());
    list.begin()->execute(gpu());
    auto v = vram();
    for (unsigned y = 0; y < 512; y++) {
        bool expected = y < 8 || y >= 500;
        EXPECT_EQ(v[y * 1024 + 8] != 0, expected) << "replayed row " << y;
    }
}

// Replay starts from the VRAM captured when the frame's first primitive was logged. getVRAM()
// returns all 1024 rows, so the rows above 511 (the 2MB bank) have to come back too.
TEST_F(GPULoggerHitTest, ReplayRestoresAllRows) {
    auto pixel = [this](int x, int y) {
        gpu()->drainRenderer();
        auto slice = gpu()->getVRAM(PCSX::GPU::Ownership::ACQUIRE);
        return slice.data<uint16_t>()[y * 1024 + x];
    };
    auto poke = [this](int x, int y, uint16_t value) {
        gpu()->partialUpdateVRAM(x, y, 1, 1, &value);
        gpu()->drainRenderer();
    };
    logger()->clearFrameLog();
    poke(10, 100, 0x1234);
    poke(10, 700, 0x2345);
    poke(10, 1023, 0x3456);
    gp0({0x02000000 | c_white, xy(0, 0), xy(16, 1)});
    poke(10, 100, 0x5555);
    poke(10, 700, 0x6666);
    poke(10, 1023, 0x7777);
    logger()->replay(gpu());
    EXPECT_EQ(pixel(10, 100), 0x1234);
    EXPECT_EQ(pixel(10, 700), 0x2345);
    EXPECT_EQ(pixel(10, 1023), 0x3456);
}

// An upload is logged when its last word arrives, but its rows reach VRAM as they complete. The frame it is
// logged in starts from the VRAM before its first row, so without the upload none of its rows are left.
TEST_F(GPULoggerHitTest, SplitUploadIsNotInTheStartingVram) {
    for (bool acrossFrames : {false, true}) {
        SCOPED_TRACE(acrossFrames ? "frame change during the upload" : "one frame");
        logger()->clearFrameLog();
        clearVram();
        logger()->setFrame(1);
        logger()->clearFrameLog();
        const auto words = upload(40, 100, 16, 8);
        for (unsigned i = 0; i < 40; i++) gpu()->writeData(words[i]);
        ASSERT_NE(vram()[100 * 1024 + 40], 0);
        if (acrossFrames) logger()->setFrame(2);
        for (unsigned i = 40; i < words.size(); i++) gpu()->writeData(words[i]);
        ASSERT_EQ(logger()->loggedCount(), 1u);
        auto& node = *logger()->frameLog().begin();
        node.enabled = false;
        logger()->replay(gpu());
        auto v = vram();
        for (unsigned y = 100; y < 108; y++) EXPECT_EQ(v[y * 1024 + 40], 0) << "row " << y;
        node.enabled = true;
        logger()->replay(gpu());
        v = vram();
        for (unsigned y = 100; y < 108; y++) EXPECT_NE(v[y * 1024 + 40], 0) << "row " << y;
    }
}

// GP1(01h) ends an upload, and what it wrote is logged: the finished rows, then the partial one.
TEST_F(GPULoggerHitTest, CutUploadIsLogged) {
    uint64_t frame = 0;
    // The words sent: no finished row, 4 rows and 10 pixels, and 4 rows exactly. A row is 8 words.
    for (unsigned pixelWords : {3u, 37u, 32u}) {
        for (bool startsInUpload : {false, true}) {
            SCOPED_TRACE(std::to_string(pixelWords) + (startsInUpload ? ", frame starts in the upload" : ""));
            const unsigned rows = pixelWords / 8, held = (pixelWords % 8) * 2;
            clearVram();
            logger()->setFrame(++frame);
            logger()->clearFrameLog();
            if (!startsInUpload) gp0({0x60000000 | 0xff, xy(30, 100), xy(40, 8)});
            const auto start = vram();
            const auto words = upload(1020, 100, 16, 8);
            for (unsigned i = 0; i < 3 + pixelWords; i++) gpu()->writeData(words[i]);
            if (startsInUpload) gpu()->writeStatus(0x05000000);
            gpu()->writeStatus(0x01000000);
            gp0({0x60000000 | c_white, xy(200, 200), xy(4, 4)});
            const auto drawn = vram();
            unsigned changed = 0;
            for (size_t i = 0; i < drawn.size(); i++) changed += drawn[i] != start[i];
            EXPECT_EQ(changed, pixelWords * 2 + 16);
            std::vector<std::pair<unsigned, unsigned>> parts;
            for (auto& node : logger()->frameLog()) {
                if (auto blit = dynamic_cast<PCSX::GPU::BlitRamVram*>(&node)) parts.emplace_back(blit->w, blit->h);
            }
            decltype(parts) expected;
            if (rows) expected.emplace_back(16, rows);
            if (held) expected.emplace_back(held, 1);
            EXPECT_EQ(parts, expected);
            logger()->replay(gpu());
            EXPECT_EQ(vram(), drawn);
            // Without them none of the upload is left.
            for (auto& node : logger()->frameLog()) {
                if (dynamic_cast<PCSX::GPU::BlitRamVram*>(&node)) node.enabled = false;
            }
            logger()->replay(gpu());
            const auto without = vram();
            for (unsigned y = 100; y < 108; y++) EXPECT_EQ(without[y * 1024 + 1020], 0) << "row " << y;
        }
    }
}

// An upload replays into the bank it was written to, whether the gate is closed later or it is ended early.
TEST_F(GPULoggerHitTest, UploadReplayKeepsItsBank) {
    m_emulator->settings.get<PCSX::Emulator::Setting2MBVRAM>() = true;
    auto pixel = [this](int x, int y) {
        gpu()->drainRenderer();
        auto slice = gpu()->getVRAM(PCSX::GPU::Ownership::ACQUIRE);
        return slice.data<uint16_t>()[y * 1024 + x];
    };
    const uint16_t black = 0;
    for (bool cut : {false, true}) {
        SCOPED_TRACE(cut ? "cut" : "complete");
        gpu()->writeStatus(0x09000001);
        gpu()->vramConfigChanged();
        clearVram();
        gpu()->partialUpdateVRAM(40, 520, 1, 1, &black);
        logger()->clearFrameLog();
        const auto words = upload(40, 520, 16, 8);
        for (unsigned i = 0; i < (cut ? 20 : words.size()); i++) gpu()->writeData(words[i]);
        gpu()->writeStatus(0x09000000);
        // Closing the gate doesn't make the rows of an unfinished upload fit in a dump.
        EXPECT_FALSE(logger()->canSaveFrame());
        if (cut) gpu()->writeStatus(0x01000000);
        ASSERT_EQ(pixel(40, 520), 0x7fff);
        logger()->replay(gpu());
        EXPECT_EQ(pixel(40, 520), 0x7fff);
        EXPECT_EQ(pixel(40, 8), 0);
    }
}

// Nothing logged before a reset can be replayed: the reset clears VRAM, and isn't in the log.
TEST_F(GPULoggerHitTest, ResetClearsTheLog) {
    const auto words = upload(40, 100, 16, 8);
    for (unsigned i = 0; i < 20; i++) gpu()->writeData(words[i]);
    gpu()->writeStatus(0x05000000);
    ASSERT_NE(logger()->loggedCount(), 0u);
    gpu()->reset();
    EXPECT_EQ(logger()->loggedCount(), 0u);
    EXPECT_FALSE(logger()->canSaveFrame());
    gp0({0xe3000000, 0xe4000000 | (511 << 10) | 1023, 0xe5000000, 0x60000000 | c_white, xy(200, 200), xy(4, 4)});
    const auto drawn = vram();
    EXPECT_EQ(drawn[100 * 1024 + 40], 0);
    EXPECT_NE(drawn[200 * 1024 + 200], 0);
    logger()->replay(gpu());
    EXPECT_EQ(vram(), drawn);
}

// A replay with a disabled node leaves the GPU drawing as the emulated machine set it up.
TEST_F(GPULoggerHitTest, ReplayKeepsTheDrawingEnvironment) {
    clearVram();
    logger()->clearFrameLog();
    logger()->setFrame(1);
    setOffset(100, 0);
    logger()->frameLog().begin()->enabled = false;
    logger()->replay(gpu());
    gp0({0x60000000 | c_white, xy(0, 50), xy(4, 4)});
    const auto v = vram();
    EXPECT_NE(v[50 * 1024 + 100], 0);
    EXPECT_EQ(v[50 * 1024], 0);
}

// GP0 draws skip the rows of one field in 480i only, and a frame can change the display mode between two
// commands. Replay draws each one in the mode it was sent in.
TEST_F(GPULoggerHitTest, ReplayFollowsTheDisplayMode) {
    gp0({0xe1000000});
    // There is no beam here to take the field from.
    gpu()->m_fieldOverride = 1;
    for (bool interlacedFirst : {true, false}) {
        SCOPED_TRACE(interlacedFirst ? "480i first" : "240p first");
        clearVram();
        gpu()->writeStatus(interlacedFirst ? 0x08000024 : 0x08000000);
        logger()->setFrame(1);
        logger()->clearFrameLog();
        gp0({0x60000000 | c_white, xy(10, 10), xy(8, 8)});
        gpu()->writeStatus(interlacedFirst ? 0x08000000 : 0x08000024);
        gp0({0x60000000 | c_white, xy(40, 10), xy(8, 8)});
        const auto drawn = vram();
        const bool first = (drawn[10 * 1024 + 10] != 0) != (drawn[11 * 1024 + 10] != 0);
        const bool second = (drawn[10 * 1024 + 40] != 0) != (drawn[11 * 1024 + 40] != 0);
        ASSERT_EQ(first, interlacedFirst);
        ASSERT_EQ(second, !interlacedFirst);
        const uint32_t mode = gpu()->getStatusControl(8);
        logger()->replay(gpu());
        EXPECT_EQ(vram(), drawn);
        EXPECT_EQ(gpu()->getStatusControl(8), mode);
    }
}

// The overdraw history starts over when the frames go backwards, with the statistics on or off, so it never
// holds the same frame number twice.
TEST_F(GPULoggerHitTest, OverdrawHistoryRestartsWhenFramesGoBack) {
    ASSERT_FALSE(logger()->m_overdrawStats);
    logger()->setFrame(1);
    logger()->setFrame(2);
    const auto generation = logger()->getOverdrawGeneration();
    logger()->setFrame(3);
    EXPECT_EQ(logger()->getOverdrawGeneration(), generation);
    logger()->setFrame(0);
    EXPECT_NE(logger()->getOverdrawGeneration(), generation);
}

// Every GP0 and GP1 word is logged, including the ones the GPU does nothing with.
TEST_F(GPULoggerHitTest, NonCommandsAreLogged) {
    logger()->clearFrameLog();
    gp0({0x00000000, 0x03123456, 0xe0000000, 0xe7abcdef});
    gpu()->writeStatus(0x09000000);
    gpu()->writeStatus(0x0b000000);
    std::vector<std::string> names;
    for (auto& n : logger()->frameLog()) names.emplace_back(n.getName());
    EXPECT_EQ(names, (std::vector<std::string>{"NOP", "NOP", "NOP", "NOP", "VRAM Size", "Unknown Control"}));
    auto it = logger()->frameLog().begin();
    ++it;
    auto nop = dynamic_cast<PCSX::GPU::Nop*>(&*it);
    ASSERT_NE(nop, nullptr);
    EXPECT_EQ(nop->raw, 0x03123456u);
}

// The GPU drops a triangle or a line spanning 1024 columns or 512 rows, and a rectangle whose masked size is
// zero, even when part of it is on screen.
TEST_F(GPULoggerHitTest, OversizedTriangleIsDropped) {
    expectDropped({0x20000000 | c_white, xy(-100, 10), xy(924, 10), xy(0, 100)});
    expectDropped({0x22000000 | c_white, xy(10, -100), xy(100, 412), xy(10, 200)});
    expectDropped({0x26808080, xy(-100, 10), 0, xy(924, 10), 0x0100000f, xy(0, 100), 0x00000f00});
    // Controls, one column and one row under the limit.
    expectCovers(measure({0x20000000 | c_white, xy(-100, 10), xy(923, 10), xy(0, 100)}));
    EXPECT_EQ(footprint().stats.triangles, 1u);
    expectCovers(measure({0x20000000 | c_white, xy(10, -100), xy(100, 411), xy(10, 200)}));
}

TEST_F(GPULoggerHitTest, OversizedQuadIsDropped) {
    // v1-v2 belongs to both triangles.
    expectDropped({0x2a000000 | c_white, xy(0, 0), xy(924, 0), xy(-100, 100), xy(900, 100)});
}

TEST_F(GPULoggerHitTest, QuadWithOneOversizedTriangle) {
    // Only v0-v1 is over the limit, then only v1-v3.
    clearVram();
    expectExact(measure({0x28000000 | c_white, xy(-600, 10), xy(500, 10), xy(400, 60), xy(500, 60)}));
    auto f = footprint();
    EXPECT_EQ(f.triangles, 1u);
    EXPECT_EQ(f.minX, 400);
    EXPECT_EQ(f.maxX, 500);
    EXPECT_EQ(f.stats.triangles, 1u);
    EXPECT_NEAR(f.stats.pixelWrites, 100 * 50 / 2, 2);

    clearVram();
    expectExact(measure({0x28000000 | c_white, xy(400, 10), xy(500, 10), xy(400, 60), xy(-600, 60)}));
    f = footprint();
    EXPECT_EQ(f.triangles, 1u);
    EXPECT_EQ(f.minX, 400);
    EXPECT_EQ(f.maxX, 500);
    EXPECT_NEAR(f.stats.pixelWrites, 100 * 50 / 2, 2);
}

TEST_F(GPULoggerHitTest, OversizedLineIsDropped) {
    expectDropped({0x42000000 | c_white, xy(-100, 10), xy(924, 20)});
    expectDropped({0x42000000 | c_white, xy(10, -100), xy(20, 412)});
    expectExact(measure({0x40000000 | c_white, xy(-100, 10), xy(923, 10)}));
}

// Each segment of a poly-line is tested on its own.
TEST_F(GPULoggerHitTest, PolyLineWithOneOversizedSegment) {
    clearVram();
    expectExact(measure({0x48000000 | c_white, xy(-500, 10), xy(600, 10), xy(700, 10), 0x55555555}));
    const auto f = footprint();
    EXPECT_EQ(f.triangles, 2u);
    EXPECT_EQ(f.minX, 600);
    EXPECT_EQ(f.stats.pixelWrites, 100u);
}

TEST_F(GPULoggerHitTest, RectSizeIsMasked) {
    expectDropped({0x62000000 | c_white, xy(10, 10), xy(1024, 20)});
    expectDropped({0x62000000 | c_white, xy(10, 10), xy(20, 512)});
    expectDropped({0x66808080, xy(10, 10), 0, xy(1024, 20)});
    clearVram();
    expectExact(measure({0x60000000 | c_white, xy(10, 10), xy(1025, 513)}));
    const auto f = footprint();
    EXPECT_EQ(f.maxX - f.minX, 1);
    EXPECT_EQ(f.maxY - f.minY, 1);
    EXPECT_EQ(f.stats.pixelWrites, 1u);
}

// U and V are 8 bits: a flipped rectangle counts down through 0, and reads from both ends of its page.
TEST_F(GPULoggerHitTest, FlippedRectangleReadsBothEndsOfThePage) {
    clearVram();
    logger()->clearFrameLog();
    gp0({0xe1003100});                            // X and Y flip, 15-bit texels, page at 0, 0
    gp0({0x75808080, xy(100, 100), 0x00000000});  // 8x8 from U = 0, V = 0
    PCSX::GPU::Logged* rect = nullptr;
    for (auto& n : logger()->frameLog()) rect = &n;
    ASSERT_NE(rect, nullptr);
    auto reads = [&](int x, int y) {
        bool found = false;
        rect->getVertices(
            [&](auto a, auto b, auto c) {
                // Two triangles make a rectangle, so each has its bounds.
                const auto [x0, x1] = std::minmax({int(a.x()), int(b.x()), int(c.x())});
                const auto [y0, y1] = std::minmax({int(a.y()), int(b.y()), int(c.y())});
                found |= (x >= x0) && (x < x1) && (y >= y0) && (y < y1);
            },
            PCSX::GPU::Logged::PixelOp::READ);
        return found;
    };
    // U goes 1, 0, 255 to 250, and V goes 0, 255 to 249.
    for (int y : {0, 249, 255}) {
        for (int x : {0, 1, 250, 255}) EXPECT_TRUE(reads(x, y)) << x << ", " << y;
        for (int x : {2, 249, 256}) EXPECT_FALSE(reads(x, y)) << x << ", " << y;
    }
    for (int y : {1, 248, 256}) EXPECT_FALSE(reads(0, y)) << y;
}

// Two texels of a 4-bit page are less than a word of VRAM, and still a read of it.
TEST_F(GPULoggerHitTest, FlippedRectangleReadsPartOfAWord) {
    clearVram();
    logger()->clearFrameLog();
    gp0({0xe1001000});                            // X flip, 4-bit texels, page at 0, 0
    gp0({0x75808080, xy(100, 100), 0x00000000});  // 8x8 from U = 0, V = 0
    PCSX::GPU::Logged* rect = nullptr;
    for (auto& n : logger()->frameLog()) rect = &n;
    ASSERT_NE(rect, nullptr);
    auto reads = [&](int x) {
        bool found = false;
        rect->getVertices(
            [&](auto a, auto b, auto c) {
                const auto [x0, x1] = std::minmax({int(a.x()), int(b.x()), int(c.x())});
                const auto [y0, y1] = std::minmax({int(a.y()), int(b.y()), int(c.y())});
                found |= (x >= x0) && (x < x1) && (y0 <= 0) && (y1 > 0);
            },
            PCSX::GPU::Logged::PixelOp::READ);
        return found;
    };
    // U goes 1, 0, 255 to 250.
    for (int x : {0, 62, 63}) EXPECT_TRUE(reads(x)) << x;
    for (int x : {1, 61, 64}) EXPECT_FALSE(reads(x)) << x;
}

TEST_F(GPULoggerHitTest, RectangleWithoutWidthReadsNothing) {
    clearVram();
    logger()->clearFrameLog();
    gp0({0xe1001000});                                      // X flip, 4-bit texels, page at 0, 0
    gp0({0x65808080, xy(100, 100), 0x00000001, 8u << 16});  // 0x8 from U = 1
    PCSX::GPU::Logged* rect = nullptr;
    for (auto& n : logger()->frameLog()) rect = &n;
    ASSERT_NE(rect, nullptr);
    int triangles = 0;
    rect->getVertices([&](auto, auto, auto) { triangles++; }, PCSX::GPU::Logged::PixelOp::READ);
    EXPECT_EQ(triangles, 0);
}

// Measured with nugget's tests/gpu/cache-flush for the rectangle.
TEST_F(GPULoggerHitTest, FifoResetDropsACutCommand) {
    const std::vector<std::vector<uint32_t>> commands = {
        {0x600000ff, xy(40, 40), xy(16, 16)},
        {0x200000ff, xy(40, 40), xy(56, 40), xy(40, 56)},
        {0x400000ff, xy(40, 40), xy(56, 56)},
        {0x020000ff, xy(32, 40), xy(16, 16)},
    };
    for (const auto& command : commands) {
        clearVram();
        for (size_t i = 0; i + 1 < command.size(); i++) gpu()->writeData(command[i]);
        gpu()->writeStatus(0x01000000);
        EXPECT_TRUE(gpu()->isIdle());
        const auto cut = vram();
        for (auto w : command) gpu()->writeData(w);
        const auto whole = vram();
        EXPECT_EQ(std::count(cut.begin(), cut.end(), 0), std::ptrdiff_t(cut.size())) << std::hex << command[0];
        EXPECT_NE(whole[41 * 1024 + 41], 0) << std::hex << command[0];
    }
    // A GP0(C0h) cut before its size doesn't lend its position to the next one.
    clearVram();
    gp0({0x02123456, xy(64, 8), xy(16, 1)});
    gp0({0xc0000000, xy(0, 0)});
    gpu()->writeStatus(0x01000000);
    gp0({0xc0000000, xy(64, 8), xy(2, 1)});
    EXPECT_TRUE(gpu()->isIdle());
    const auto pixels = vram();
    EXPECT_EQ(gpu()->readData(), pixels[8 * 1024 + 64] * 0x10001u);
    EXPECT_NE(pixels[8 * 1024 + 64], 0);
}

// The GPU goes on after a replay as if there had been none.
TEST_F(GPULoggerHitTest, ReplayKeepsIrqFlagAndDisplay) {
    // GP0(1Fh) raises an interrupt.
    ASSERT_NE(m_emulator->m_mem->init(), -1);
    gpu()->writeStatus(0x08000008);  // PAL
    gpu()->writeStatus(0x05000000 | (16 << 10) | 64);
    gp0({0x1f000000});
    logger()->clearFrameLog();
    // Logged only: sending GP1(00h) moves the counters to vblank, which takes a whole machine.
    logger()->addNode(PCSX::GPU::CtrlReset(), PCSX::GPU::Logged::Origin::CTRLWRITE, 0, 1);
    ASSERT_EQ(logger()->frameLog().size(), 1u);
    logger()->replay(gpu());
    EXPECT_NE(gpu()->readStatus() & 0x01000000, 0u);
    EXPECT_EQ(gpu()->m_display.info.mode, PCSX::GPU::CtrlDisplayMode::VM_PAL);
    EXPECT_EQ(gpu()->m_display.start.x(), 64);
    EXPECT_EQ(gpu()->m_display.start.y(), 16);
    m_emulator->m_mem->shutdown();
}

TEST_F(GPULoggerHitTest, ReplayKeepsTheRowsOfAnUnfinishedUpload) {
    clearVram();
    logger()->clearFrameLog();
    gp0({0x02123456, xy(64, 8), xy(16, 1)});
    gp0({0xa0000000, xy(200, 20), xy(2, 3), 0x11111111, 0x22222222});
    const auto before = vram();
    ASSERT_EQ(before[20 * 1024 + 200], 0x1111);
    ASSERT_EQ(before[21 * 1024 + 201], 0x2222);
    logger()->replay(gpu());
    EXPECT_EQ(vram(), before);
    gp0({0x33333333});
    EXPECT_TRUE(gpu()->isIdle());
    const auto after = vram();
    EXPECT_EQ(after[20 * 1024 + 200], 0x1111);
    EXPECT_EQ(after[22 * 1024 + 201], 0x3333);
}

// The drawing area clips polygons, lines and rectangles. Its bottom right corner is inside. Each primitive sticks
// out of one edge or corner of it, covers it, or misses it.
TEST_F(GPULoggerHitTest, DrawingAreaClips) {
    constexpr int left = 100, top = 80, right = 199, bottom = 159;
    // A white texture, as large as a texture page.
    gp0({0x02000000 | c_white, xy(640, 0), xy(256, 256)});
    gp0({0xe1000000 | 10 | (2 << 7)});
    setDrawingArea(left, top, right, bottom);
    struct Arm {
        const char* name;
        // The box the primitives fill, last column and row excluded.
        int x0, y0, x1, y1;
        // A pixel on the edge and its neighbour past it.
        int inX, inY, outX, outY;
    };
    const Arm arms[] = {
        {"left", left - 20, top + 20, left + 20, top + 50, left, top + 30, left - 1, top + 30},
        {"top", left + 20, top - 20, left + 50, top + 20, left + 30, top, left + 30, top - 1},
        {"right", right - 20, top + 20, right + 20, top + 50, right, top + 30, right + 1, top + 30},
        {"bottom", left + 20, bottom - 20, left + 50, bottom + 20, left + 30, bottom, left + 30, bottom + 1},
        {"top left", left - 20, top - 20, left + 20, top + 20, left, top, left - 1, top - 1},
        {"bottom right", right - 20, bottom - 20, right + 20, bottom + 20, right, bottom, right + 1, bottom + 1},
        {"all", left - 20, top - 20, right + 20, bottom + 20, left, bottom, left - 1, bottom},
    };
    for (const auto& arm : arms) {
        const auto a = xy(arm.x0, arm.y0), b = xy(arm.x1, arm.y0), c = xy(arm.x0, arm.y1), d = xy(arm.x1, arm.y1);
        const auto size = xy(arm.x1 - arm.x0, arm.y1 - arm.y0);
        constexpr uint32_t page = (10 | (2 << 7)) << 16;
        const struct {
            const char* name;
            std::vector<uint32_t> words;
        } boxes[] = {
            {"quad", {0x28000000 | c_white, a, b, c, d}},
            {"textured quad", {0x2c808080, a, 0, b, page | 63, c, 63 << 8, d, (63 << 8) | 63}},
            {"rectangle", {0x60000000 | c_white, a, size}},
            {"textured rectangle", {0x64808080, a, 0, size}},
        };
        for (const auto& box : boxes) {
            SCOPED_TRACE(std::string(box.name) + ", " + arm.name);
            clearLeftOfTexture();
            const auto cover = measure(box.words);
            EXPECT_TRUE(cover.drawn[arm.inY * 1024 + arm.inX]);
            EXPECT_FALSE(cover.drawn[arm.outY * 1024 + arm.outX]);
            expectExact(cover);
        }
        const struct {
            const char* name;
            std::vector<uint32_t> words;
        } others[] = {
            {"triangle", {0x20000000 | c_white, a, b, d}},
            {"line", {0x40000000 | c_white, a, d}},
            {"polyline", {0x48000000 | c_white, a, d, b, c, 0x55555555}},
        };
        for (const auto& other : others) {
            SCOPED_TRACE(std::string(other.name) + ", " + arm.name);
            clearLeftOfTexture();
            expectExact(measure(other.words));
        }
    }
    // Entirely outside, and an area that ends before it starts.
    expectNotDrawn({0x28000000 | c_white, xy(0, 0), xy(50, 0), xy(0, 50), xy(50, 50)});
    expectNotDrawn({0x40000000 | c_white, xy(0, 0), xy(50, 40)});
    expectNotDrawn({0x60000000 | c_white, xy(right + 1, top), xy(50, 50)});
    setDrawingArea(right, top, left, bottom);
    expectNotDrawn({0x28000000 | c_white, xy(90, 70), xy(220, 70), xy(90, 180), xy(220, 180)});
    expectNotDrawn({0x40000000 | c_white, xy(90, 70), xy(220, 180)});
    expectNotDrawn({0x60000000 | c_white, xy(90, 70), xy(130, 110)});
    expectNotDrawn({0x64808080, xy(90, 70), 0, xy(130, 110)});
}

// The clip comes after the wrap of the pixel address: a vertex at -1500 draws at 548.
TEST_F(GPULoggerHitTest, DrawingAreaClipsWrappedPixels) {
    setDrawingArea(560, 20, 599, 39);
    setOffset(-500, 0);
    expectExact(measure({0x28000000 | c_white, xy(-1000, 10), xy(-900, 10), xy(-1000, 60), xy(-900, 60)}));
    clearVram();
    expectExact(measure({0x60000000 | c_white, xy(-1000, 10), xy(100, 50)}));
}

// Fills and transfers ignore the drawing area.
TEST_F(GPULoggerHitTest, DrawingAreaDoesNotClipFillsAndTransfers) {
    setDrawingArea(100, 80, 109, 89);
    expectExact(measure({0x02000000 | c_white, xy(96, 70), xy(64, 32)}));
    expectExact(measure({0x80000000, xy(96, 70), xy(300, 200), xy(40, 20)}));
    expectExact(measure(upload(400, 75, 16, 8)));
}

// Each primitive keeps the drawing area it was sent with.
TEST_F(GPULoggerHitTest, DrawingAreaMovesInTheFrame) {
    const std::vector<uint32_t> rect = {0x60000000 | c_white, xy(0, 0), xy(300, 300)};
    logger()->clearFrameLog();
    setDrawingArea(10, 10, 19, 19);
    for (auto w : rect) gpu()->writeData(w);
    setDrawingArea(200, 200, 209, 209);
    for (auto w : rect) gpu()->writeData(w);
    std::vector<PCSX::GPU::Logged*> nodes;
    for (auto& node : logger()->frameLog()) {
        if (node.getName() == "Rectangle") nodes.push_back(&node);
    }
    ASSERT_EQ(nodes.size(), 2u);
    EXPECT_TRUE(nodes[0]->isInside(15, 15));
    EXPECT_FALSE(nodes[0]->isInside(205, 205));
    EXPECT_FALSE(nodes[1]->isInside(15, 15));
    EXPECT_TRUE(nodes[1]->isInside(205, 205));
}

// A reset leaves a drawing area of one pixel, from 0, 0 to 0, 0.
TEST_F(GPULoggerHitTest, ResetClearsTheDrawingArea) {
    gpu()->reset();
    auto c = measure({0x60000000 | c_white, xy(0, 0), xy(50, 50)});
    EXPECT_EQ(c.drawnCount, 1u);
    expectExact(c);
}

// A game with two buffers, one above the other. It draws one while it shows the other.
class GPULoggerPicture : public GPULoggerHitTest {
  protected:
    static constexpr unsigned c_height = 240;
    void SetUp() override {
        GPULoggerHitTest::SetUp();
        setDisplay();
        show(0);
        clearVram();
        logger()->clearFrameLog();
    }
    void setDisplay() {
        gpu()->writeStatus(0x08000001);
        gpu()->writeStatus(0x06000000 | (0xc60 << 12) | 0x260);
        gpu()->writeStatus(0x07000000 | (0x100 << 10) | 0x10);
        ASSERT_EQ(gpu()->m_display.size.x(), 320);
        ASSERT_EQ(gpu()->m_display.size.y(), int(c_height));
    }
    void show(unsigned buffer) { gpu()->writeStatus(0x05000000 | ((buffer * c_height) << 10)); }
    void vsync() { logger()->setFrame(++m_frame); }
    void setBuffer(unsigned buffer) {
        setDrawingArea(0, buffer * c_height, 319, (buffer + 1) * c_height - 1);
        setOffset(0, buffer * c_height);
    }
    void drawBackground(uint32_t color) { gp0({0x60000000 | color, xy(0, 0), xy(320, 240)}); }
    void drawSprite(uint32_t color) { gp0({0x60000000 | color, xy(100, 100), xy(16, 16)}); }

    struct Named {
        uint64_t frame = ~uint64_t(0);
        uint32_t color = 0;
        unsigned commands = 0;
    };
    // The last command of the log that covers a pixel of the display, and how many do.
    Named probe(unsigned x, unsigned y) {
        auto& start = gpu()->m_display.start;
        Named named;
        for (auto list : {&logger()->earlierLog(), &logger()->frameLog()}) {
            for (auto& node : *list) {
                if (!node.isInside(start.x() + x, start.y() + y)) continue;
                using Rect = PCSX::GPU::Rect<PCSX::GPU::Size::Variable, PCSX::GPU::Textured::No, PCSX::GPU::Blend::Off,
                                             PCSX::GPU::Modulation::On>;
                auto rect = dynamic_cast<Rect*>(&node);
                if (!rect) {
                    ADD_FAILURE() << "a " << node.getName() << " covers the pixel";
                    continue;
                }
                named.frame = node.frame;
                named.color = rect->color;
                named.commands++;
            }
        }
        return named;
    }
    uint16_t shownPixel(unsigned x, unsigned y) {
        auto& start = gpu()->m_display.start;
        return vram()[(start.y() + y) * 1024 + start.x() + x];
    }
    // The command the log names for a pixel is the one that drew what is there.
    void expectNamed(uint32_t sprite, uint32_t background, uint64_t frame, unsigned commands = 2) {
        auto to555 = [](uint32_t c) { return ((c >> 3) & 0x1f) | ((c >> 6) & 0x3e0) | ((c >> 9) & 0x7c00); };
        ASSERT_EQ(shownPixel(105, 105), to555(sprite));
        ASSERT_EQ(shownPixel(10, 10), to555(background));
        auto named = probe(105, 105);
        EXPECT_EQ(named.color, sprite);
        EXPECT_EQ(named.frame, frame);
        EXPECT_EQ(named.commands, commands);
        named = probe(10, 10);
        EXPECT_EQ(named.color, background);
        EXPECT_EQ(named.frame, frame);
        EXPECT_EQ(named.commands, commands - 1);
    }
    static uint32_t spriteColor(unsigned i) { return 0x0000f8 - i * 8; }
    static uint32_t backgroundColor(unsigned i) { return 0xf80000 - i * 0x080000; }

    uint64_t m_frame = 0;
};

// One picture per vsync. The log is looked at right after the vsync, in the middle of the next frame, and at its end.
TEST_F(GPULoggerPicture, ProbeNamesTheCommandsOfTheShownBuffer) {
    for (unsigned i = 0; i < 6; i++) {
        vsync();
        // The picture of frame i - 1, drawn after vsync i - 1, is still to be shown.
        if (i >= 2) expectNamed(spriteColor(i - 2), backgroundColor(i - 2), m_frame - 2);
        show((i + 1) & 1);
        if (i >= 1) expectNamed(spriteColor(i - 1), backgroundColor(i - 1), m_frame - 1);
        setBuffer(i & 1);
        drawBackground(backgroundColor(i));
        if (i >= 1) {
            expectNamed(spriteColor(i - 1), backgroundColor(i - 1), m_frame - 1);
            EXPECT_TRUE(logger()->hasPictureOnScreen());
        }
        drawSprite(spriteColor(i));
        if (i >= 1) expectNamed(spriteColor(i - 1), backgroundColor(i - 1), m_frame - 1);
        // The logged frame holds its own commands only.
        for (auto& node : logger()->frameLog()) EXPECT_EQ(node.frame, m_frame);
        unsigned earlier = 0;
        for (auto& node : logger()->earlierLog()) {
            earlier++;
            EXPECT_TRUE(logger()->isOnScreen(node));
        }
        EXPECT_EQ(earlier, i ? 2u : 0u);
    }
}

// A picture takes three vsyncs, and is drawn in the first two.
TEST_F(GPULoggerPicture, PictureOfSeveralFrames) {
    uint64_t lastSprite = 0;
    for (unsigned i = 0; i < 5; i++) {
        for (unsigned part = 0; part < 3; part++) {
            vsync();
            if (part == 0) {
                show((i + 1) & 1);
                setBuffer(i & 1);
                drawBackground(backgroundColor(i));
            } else if (part == 1) {
                drawSprite(spriteColor(i));
            } else {
                // Commands that draw nothing aren't kept.
                gp0({0xe1000000});
            }
            if (i < 1) continue;
            SCOPED_TRACE("picture " + std::to_string(i) + ", part " + std::to_string(part));
            // The first move of the display start comes after the first picture has begun.
            const auto named = probe(105, 105);
            EXPECT_EQ(named.color, spriteColor(i - 1));
            EXPECT_EQ(named.frame, lastSprite);
            EXPECT_EQ(named.commands, 2u);
            EXPECT_EQ(probe(10, 10).color, backgroundColor(i - 1));
            EXPECT_TRUE(logger()->hasPictureOnScreen());
            EXPECT_LE(logger()->earlierLog().size(), 4u);
        }
        lastSprite = m_frame - 1;
    }
}

// Without a move of the display start, the logged frame is the one on screen, and the log doesn't grow.
TEST_F(GPULoggerPicture, SingleBuffer) {
    setBuffer(0);
    for (unsigned i = 0; i < 20; i++) {
        vsync();
        drawBackground(backgroundColor(i));
        drawSprite(spriteColor(i));
        expectNamed(spriteColor(i), backgroundColor(i), m_frame);
        EXPECT_EQ(logger()->earlierLog().size(), 0u);
        EXPECT_FALSE(logger()->hasPictureOnScreen());
    }
    // A game that stops moving it.
    show(1);
    show(0);
    for (unsigned i = 0; i < 40; i++) {
        vsync();
        drawBackground(0x123456);
        EXPECT_FALSE(logger()->hasPictureOnScreen());
        EXPECT_LE(logger()->earlierLog().size(), 18u);
    }
    EXPECT_EQ(logger()->earlierLog().size(), 0u);
}

// A picture stays in the log for as long as it is shown and nothing new is drawn.
TEST_F(GPULoggerPicture, StillPicture) {
    show(1);
    show(0);
    setBuffer(1);
    vsync();
    drawBackground(0x4080c0);
    drawSprite(0xc08040);
    const auto frame = m_frame;
    vsync();
    show(1);
    for (unsigned i = 0; i < 100; i++) {
        vsync();
        if (i & 1) gpu()->writeStatus(0x02000000);
    }
    expectNamed(0xc08040, 0x4080c0, frame);
    EXPECT_TRUE(logger()->hasPictureOnScreen());
    logger()->clearFrameLog();
    EXPECT_EQ(probe(105, 105).commands, 0u);
    EXPECT_FALSE(logger()->hasPictureOnScreen());
}

// What the log has of a picture that was being drawn when it was cleared isn't all of it.
TEST_F(GPULoggerPicture, PartOfAPicture) {
    show(1);
    show(0);
    setBuffer(1);
    vsync();
    drawBackground(0x4080c0);
    logger()->clearFrameLog();
    drawSprite(0xc08040);
    vsync();
    show(1);
    EXPECT_EQ(probe(105, 105).color, 0xc08040u);
    EXPECT_FALSE(logger()->hasPictureOnScreen());
    setBuffer(0);
    drawBackground(0x4080c0);
    drawSprite(0xc08040);
    vsync();
    show(0);
    expectNamed(0xc08040, 0x4080c0, m_frame - 1);
    EXPECT_TRUE(logger()->hasPictureOnScreen());
}

// A shaking screen moves the display start without drawing, and still shows the same picture.
TEST_F(GPULoggerPicture, MoveWithoutDrawing) {
    show(1);
    setBuffer(0);
    vsync();
    drawBackground(0x4080c0);
    drawSprite(0xc08040);
    vsync();
    show(0);
    for (unsigned i = 0; i < 4; i++) {
        vsync();
        gpu()->writeStatus(0x05000000 | ((i & 1) ? 0 : 2 << 10));
        EXPECT_TRUE(logger()->hasPictureOnScreen());
    }
    expectNamed(0xc08040, 0x4080c0, 1);
}

// Drawing over the picture on screen is remembered after its frame.
TEST_F(GPULoggerPicture, DrawnOverTheShownPicture) {
    show(1);
    setBuffer(0);
    vsync();
    drawBackground(0x4080c0);
    vsync();
    show(0);
    EXPECT_TRUE(logger()->hasPictureOnScreen());
    drawSprite(0xc08040);
    for (unsigned i = 0; i < 4; i++) {
        EXPECT_FALSE(logger()->hasPictureOnScreen());
        EXPECT_EQ(probe(105, 105).color, 0xc08040u);
        vsync();
    }
}

// The same with a fill and with an upload, which have no drawing area. Next to the picture they don't count.
TEST_F(GPULoggerPicture, FilledOverTheShownPicture) {
    for (const bool upload : {false, true}) {
        for (const unsigned row : {c_height, c_height - 1}) {
            SCOPED_TRACE(std::string(upload ? "upload" : "fill") + " at row " + std::to_string(row));
            show(1);
            setBuffer(0);
            vsync();
            drawBackground(0x4080c0);
            vsync();
            show(0);
            ASSERT_TRUE(logger()->hasPictureOnScreen());
            if (upload) {
                gp0({0xa0000000, xy(0, row), xy(2, 1), 0x12345678});
            } else {
                gp0({0x02123456, xy(0, row), xy(16, 1)});
            }
            EXPECT_EQ(logger()->hasPictureOnScreen(), row == c_height);
        }
    }
}

// With 1MB of VRAM, row 512 is row 0, and setting it is no move.
TEST_F(GPULoggerPicture, MoveToTheSameRow) {
    show(1);
    setBuffer(0);
    vsync();
    drawBackground(0x4080c0);
    vsync();
    show(0);
    setBuffer(1);
    drawBackground(0x204060);
    gpu()->writeStatus(0x05000000 | (512 << 10));
    EXPECT_TRUE(logger()->hasPictureOnScreen());
    EXPECT_EQ(probe(10, 10).color, 0x4080c0u);
    for (auto& node : logger()->frameLog()) EXPECT_FALSE(logger()->isOnScreen(node));
}

// Nothing was drawn since the display start moved, and the picture still isn't the one on screen after a reset.
TEST_F(GPULoggerPicture, ResetAfterAMove) {
    show(1);
    show(0);
    setBuffer(1);
    vsync();
    drawBackground(0x4080c0);
    vsync();
    show(1);
    ASSERT_TRUE(logger()->hasPictureOnScreen());
    logger()->addNode(PCSX::GPU::CtrlReset(), PCSX::GPU::Logged::Origin::CTRLWRITE, 0, 1);
    EXPECT_FALSE(logger()->hasPictureOnScreen());
    for (auto& node : logger()->earlierLog()) EXPECT_FALSE(logger()->isOnScreen(node));
}

// A reset moves the display start to 0, 0.
TEST_F(GPULoggerPicture, ResetMovesTheDisplayStart) {
    for (bool whole : {false, true}) {
        SCOPED_TRACE(whole ? "emulator reset" : "GP1(00h)");
        show(1);
        show(0);
        setBuffer(1);
        vsync();
        drawBackground(0x4080c0);
        vsync();
        show(1);
        ASSERT_TRUE(logger()->hasPictureOnScreen());
        if (whole) {
            gpu()->reset();
        } else {
            // Logged only, as in ReplayKeepsIrqFlagAndDisplay.
            drawSprite(0xc08040);
            logger()->addNode(PCSX::GPU::CtrlReset(), PCSX::GPU::Logged::Origin::CTRLWRITE, 0, 1);
        }
        unsigned onScreen = 0;
        for (auto& node : logger()->earlierLog()) onScreen += logger()->isOnScreen(node);
        EXPECT_EQ(onScreen, 0u);
        // The same start as before the reset is a move again.
        setBuffer(1);
        drawBackground(0x204060);
        show(1);
        EXPECT_EQ(probe(10, 10).color, 0x204060u);
        unsigned shown = 0;
        for (auto& node : logger()->frameLog()) shown += logger()->isOnScreen(node);
        EXPECT_EQ(shown, 1u);
        setDisplay();
    }
}
