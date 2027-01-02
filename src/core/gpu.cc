/***************************************************************************
 *   Copyright (C) 2022 PCSX-Redux authors                                 *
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

#define IMGUI_DEFINE_MATH_OPERATORS

#include "core/gpu.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <magic_enum/magic_enum_all.hpp>

#include "core/debug.h"
#include "core/gpudump.h"
#include "core/gpulogger.h"
#include "core/hwevents.h"
#include "core/pgxp_mem.h"
#include "core/psxcounters.h"
#include "core/psxdma.h"
#include "core/psxhw.h"
#include "imgui/imgui.h"
#include "imgui/imgui_internal.h"
#include "support/imgui-helpers.h"

#define GPUSTATUS_READYFORCOMMANDS 0x10000000  // GP0 FIFO empty
#define GPUSTATUS_READYFORVRAM 0x08000000
#define GPUSTATUS_IDLE 0x04000000  // CMD ready
#define GPUSTATUS_MODE 0x02000000  // Data request mode
#define GPUSTATUS_IRQ1 0x01000000  // GP0(1Fh) / GP1(02h)

namespace PCSX {

namespace {

// Drawing times in CPU cycles on the v2 GPU (SCPH-1001, SCPH-7001), from psx-spx's GPU Drawing
// Timings page, measured with nugget's tests/gpu-timing: setup, plus a cost per row drawn, plus
// a cost per pixel drawn.
struct DrawCost {
    uint32_t setup;
    float perRow;
    float perPixel;
};

// Whether a textured primitive's texel footprint fits the 2KB texture cache: 64x64 at 4bpp,
// 64x32 at 8bpp, 32x32 at 15bpp. Past it, texels stream from VRAM at the uncached costs.
bool fitsTextureCache(GPU::TexDepth depth, uint32_t texelsWide, uint32_t texelsHigh) {
    uint32_t bits = depth == GPU::TexDepth::Tex4Bits ? 4 : depth == GPU::TexDepth::Tex8Bits ? 8 : 16;
    return (uint64_t(texelsWide) * texelsHigh * bits) <= 2048 * 8;
}

// Textured and uncached. Semi-transparency was measured at 15bpp only; 4bpp and 8bpp use their
// opaque costs.
DrawCost uncachedCost(GPU::TexDepth depth, bool semi, int kind /* 0 tri, 1 quad, 2 rect */) {
    static constexpr DrawCost table[3][4] = {
        {{170, 6, 1.62f}, {420, 5, 2.25f}, {130, 4, 3.48f}, {165, 6, 3.88f}},
        {{220, 9, 1.69f}, {470, 9, 2.31f}, {215, 9, 3.49f}, {215, 14, 3.90f}},
        {{50, 1, 1.21f}, {300, 1, 1.88f}, {50, 3, 3.03f}, {50, 7, 3.49f}},
    };
    unsigned i = depth == GPU::TexDepth::Tex4Bits ? 0 : depth == GPU::TexDepth::Tex8Bits ? 1 : semi ? 3 : 2;
    return table[kind][i];
}

// Twice the signed area of a triangle.
int64_t area2(int x0, int y0, int x1, int y1, int x2, int y2) {
    return int64_t(x1 - x0) * (y2 - y0) - int64_t(x2 - x0) * (y1 - y0);
}

}  // namespace

bool GPU::drawTiming() const { return !m_detached && g_emulator->settings.get<Emulator::SettingGpuDrawTiming>(); }

void GPU::addDrawCycles(uint32_t cycles) {
    const uint64_t now = g_emulator->m_cpu->m_regs.cycle;
    m_drawBusyUntil = std::max(m_drawBusyUntil, now) + cycles;
}

void GPU::addCopyDrawCycles(uint32_t cycles) {
    const uint64_t now = g_emulator->m_cpu->m_regs.cycle;
    if (m_copyDrawUntil <= now) m_copyDrawCycles = 0;
    addDrawCycles(cycles);
    m_copyDrawUntil = m_drawBusyUntil;
    m_copyDrawCycles += cycles;
}

// The copy cycles still ahead end at m_copyDrawUntil; whatever was queued after them moves up.
void GPU::cancelCopyDrawCycles() {
    const uint64_t now = g_emulator->m_cpu->m_regs.cycle;
    if ((m_copyDrawUntil > now) && (m_drawBusyUntil > now)) {
        const uint64_t left = std::min(m_copyDrawCycles, m_copyDrawUntil - now);
        m_drawBusyUntil = std::max(m_drawBusyUntil - left, now);
    }
    m_copyDrawUntil = 0;
    m_copyDrawCycles = 0;
}

// With SettingGpuDrawTiming off, nothing is outstanding: drop any backlog left from when it was on,
// so turning it back on later does not bring an old deadline back.
bool GPU::drawing() {
    if (!drawTiming()) {
        m_drawBusyUntil = 0;
        return false;
    }
    return g_emulator->m_cpu->m_regs.cycle < m_drawBusyUntil;
}

int GPU::fieldSkipParity() {
    // Same predicate as the renderers' row skip, without the Deinterlace setting: that one changes
    // what is drawn on the host, not what the GPU spends.
    if ((m_envRaw[1] & 0x400) || !is480i()) return -1;
    return readStatusFromBus() >> 31;
}

uint32_t GPU::drawnRows(int y0, int y1, int skipParity) {
    if (y1 <= y0) return 0;
    if (skipParity < 0) return y1 - y0;
    // Rows in [0, n) whose (y & 1) is q: (n + 1 - q) / 2, floored; y0 can be negative.
    const int q = skipParity ^ 1;
    const auto below = [q](int n) { return (n + 1 - q) >= 0 ? (n + 1 - q) / 2 : -((q - n) / 2); };
    return below(y1) - below(y0);
}

uint32_t GPU::clipToDrawingArea(int x0, int y0, int x1, int y1, uint32_t *rows, int skipParity) const {
    const int left = m_drawingStartRaw & 0x3ff, top = (m_drawingStartRaw >> 10) & 0x3ff;
    const int right = (m_drawingEndRaw & 0x3ff) + 1, bottom = ((m_drawingEndRaw >> 10) & 0x3ff) + 1;
    x0 = std::max(x0, left);
    y0 = std::max(y0, top);
    x1 = std::min(x1, right);
    y1 = std::min(y1, bottom);
    if ((x1 <= x0) || (y1 <= y0)) {
        *rows = 0;
        return 0;
    }
    *rows = drawnRows(y0, y1, skipParity);
    return uint32_t(x1 - x0) * *rows;
}

// clang-format off
// clang-format doesn't understand duff's device pattern...
template <GPU::Shading shading, GPU::Shape shape, GPU::Textured textured, GPU::Blend blend, GPU::Modulation modulation>
void GPU::Poly<shading, shape, textured, blend, modulation>::processWrite(Buffer & buf, Logged::Origin origin, uint32_t origvalue, uint32_t length) {
    uint32_t value = buf.get();
    switch (m_state) {
        for (/* m_count = 0 */; m_count < count; m_count++) {
            if (shading == Shading::Gouraud) {
                m_state = READ_COLOR;
                if (buf.isEmpty()) return;
                value = buf.get();
                [[fallthrough]];
        case READ_COLOR:
                if constexpr ((textured == Textured::Yes) && (modulation == Modulation::Off)) {
                    colors[m_count] = 0x808080;
                } else {
                    colors[m_count] = value & 0xffffff;
                }
            } else {
                colors[m_count] = colors[0];
            }
            m_state = READ_XY;
            if (buf.isEmpty()) return;
            value = buf.get();
            [[fallthrough]];
        case READ_XY:
            x[m_count] = GPU::signExtend<int, 11>(value & 0xffff);
            y[m_count] = GPU::signExtend<int, 11>(value >> 16);
            if (textured == Textured::Yes) {
                m_state = READ_UV;
                if (buf.isEmpty()) return;
                value = buf.get();
                [[fallthrough]];
        case READ_UV:
                if constexpr (textured == Textured::Yes) {
                    u[m_count] = value & 0xff;
                    v[m_count] = (value >> 8) & 0xff;
                    value >>= 16;
                    if (m_count == 0) {
                        clutraw = value;
                    } else if (m_count == 1) {
                        value &= 0b0000100111111111;
                        tpage = TPage(value);
                        uint32_t lastTPage = m_gpu->m_lastTPage.raw & ~0b0000100111111111;
                        m_gpu->m_lastTPage = TPage(lastTPage | value);
                        // Save states and snapshots replay GP0(E1h) from m_envRaw[1], and the polygon's
                        // page is the one later sprites use, so the replayed word has to carry it.
                        m_gpu->m_envRaw[1] = (m_gpu->m_envRaw[1] & ~0b0000100111111111) | value;
                    }
                }
            }
        }
    }
    m_count = 0;
    m_state = READ_COLOR;
    if constexpr (textured == Textured::Yes) {
        twindow = TWindow(m_gpu->m_lastTWindow.raw);
    }
    offset = m_gpu->m_lastOffset;
    m_gpu->m_defaultProcessor.setActive();
    m_gpu->m_logger->addNode(*this, origin, origvalue, length);
    if (m_gpu->drawTiming()) m_gpu->addDrawCycles(drawCycles());
    m_gpu->write0(this);
}

template <GPU::Shading shading, GPU::Shape shape, GPU::Textured textured, GPU::Blend blend, GPU::Modulation modulation>
uint32_t GPU::Poly<shading, shape, textured, blend, modulation>::drawCycles() const {
    constexpr bool quad = shape == Shape::Quad;
    constexpr bool semi = blend == Blend::Semi;
    // Untextured and cached-textured rows, opaque then semi-transparent. Semi-transparent
    // textured gouraud was not measured; it takes the textured flat semi-transparent costs.
    static constexpr DrawCost flatCost[2][2] = {{{50, 2, 0.52f}, {50, 5, 0.78f}}, {{50, 5, 0.53f}, {50, 11, 0.79f}}};
    static constexpr DrawCost gouraudCost[2][2] = {{{200, 2, 1.01f}, {200, 3, 1.04f}},
                                                   {{335, 3, 1.02f}, {335, 6, 1.04f}}};
    static constexpr DrawCost texturedCost[2][2] = {{{130, 2, 1.01f}, {130, 3, 1.04f}},
                                                    {{215, 3, 1.02f}, {215, 6, 1.04f}}};
    static constexpr DrawCost texturedGouraudCost[2][2] = {{{295, 2, 1.00f}, {295, 3, 1.04f}},
                                                           {{495, 4, 1.01f}, {495, 6, 1.04f}}};
    // Only the triangles within the size limit cost rows and pixels, and a quad with one triangle over it
    // costs the same as the other one drawn alone (SCPH-1000, SCPH-1001, SCPH-5501 and SCPH-7001).
    const auto drawn = drawnVertices();
    const bool asQuad = quad && ((drawn.end - drawn.first) != 3);
    DrawCost cost;
    if constexpr (textured == Textured::Yes) {
        unsigned umin = 255, umax = 0, vmin = 255, vmax = 0;
        const unsigned first = drawn.first, end = drawn.empty() ? count : drawn.end;
        for (unsigned i = first; i < end; i++) {
            umin = std::min(umin, u[i]);
            umax = std::max(umax, u[i]);
            vmin = std::min(vmin, v[i]);
            vmax = std::max(vmax, v[i]);
        }
        if (fitsTextureCache(tpage.texDepth, umax - umin + 1, vmax - vmin + 1)) {
            cost = shading == Shading::Gouraud ? texturedGouraudCost[asQuad][semi] : texturedCost[asQuad][semi];
        } else {
            cost = uncachedCost(tpage.texDepth, semi, asQuad ? 1 : 0);
        }
    } else {
        cost = shading == Shading::Gouraud ? gouraudCost[asQuad][semi] : flatCost[asQuad][semi];
    }
    if (drawn.empty()) return cost.setup;
    int xmin = x[1], xmax = x[1], ymin = y[1], ymax = y[1];
    for (unsigned i = drawn.first; i < drawn.end; i++) {
        xmin = std::min(xmin, x[i]);
        xmax = std::max(xmax, x[i]);
        ymin = std::min(ymin, y[i]);
        ymax = std::max(ymax, y[i]);
    }
    int64_t twiceArea = 0;
    if (drawn.hasTriangle(0)) twiceArea += std::abs(area2(x[0], y[0], x[1], y[1], x[2], y[2]));
    if constexpr (quad) {
        if (drawn.hasTriangle(1)) twiceArea += std::abs(area2(x[1], y[1], x[2], y[2], x[3], y[3]));
    }
    // The bottom row and the right column are not drawn and cost nothing. In 480i with the field skip a
    // polygon one row high costs its setup on one field and the whole row on the other (SCPH-1000,
    // SCPH-1001 and SCPH-5501). The setup costs were fitted with one row more, hence the + 1.
    if (ymax == ymin) return cost.setup;
    if (xmax == xmin) xmax++;
    const uint64_t box = uint64_t(xmax - xmin) * uint64_t(ymax - ymin);
    uint32_t rows;
    const uint32_t clipped = m_gpu->clipToDrawingArea(xmin + offset.x, ymin + offset.y, xmax + offset.x,
                                                      ymax + offset.y, &rows, m_gpu->fieldSkipParity());
    const float pixels = float(twiceArea) * 0.5f * float(clipped) / float(box);
    return cost.setup + uint32_t(cost.perRow * (rows + 1) + cost.perPixel * pixels);
}

template <GPU::Shading shading, GPU::LineType lineType, GPU::Blend blend>
void GPU::Line<shading, lineType, blend>::processWrite(Buffer & buf, Logged::Origin origin, uint32_t origvalue, uint32_t length) {
    uint32_t value = buf.get();
    if constexpr (lineType == LineType::Poly) {
        // The terminator is only recognized once two vertices are in; before that, the command word and the
        // second vertex's first word are always vertex data, even when they match the pattern.
        while ((x.size() < 2) || ((value & 0xf000f000) != 0x50005000)) {
            switch (m_state) {
                case READ_COLOR:
                    colors.push_back(value & 0xffffff);
                    m_state = READ_XY;
                    if (buf.isEmpty()) return;
                    value = buf.get();
                    [[fallthrough]];
                case READ_XY:
                    if constexpr (shading == Shading::Flat) {
                        if (x.size() != 0) colors.push_back(colors[0]);
                    } else {
                        m_state = READ_COLOR;
                    }
                    x.push_back(GPU::signExtend<int, 11>(value & 0xffff));
                    y.push_back(GPU::signExtend<int, 11>(value >> 16));
                    if (buf.isEmpty()) return;
                    value = buf.get();
            }
        }
    } else {
        switch (m_state) {
            for (/* m_count = 0 */; m_count < 2; m_count++) {
                if (shading == Shading::Gouraud) {
                    m_state = READ_COLOR;
                    if (buf.isEmpty()) return;
                    value = buf.get();
                    [[fallthrough]];
            case READ_COLOR:
                    colors[m_count] = value & 0xffffff;
                } else {
                    colors[m_count] = colors[0];
                }
                m_state = READ_XY;
                if (buf.isEmpty()) return;
                value = buf.get();
                [[fallthrough]];
            case READ_XY:
                x[m_count] = GPU::signExtend<int, 11>(value & 0xffff);
                y[m_count] = GPU::signExtend<int, 11>(value >> 16);
            }
        }
    }
    finish(origin, origvalue, length);
}

template <GPU::Shading shading, GPU::LineType lineType, GPU::Blend blend>
void GPU::Line<shading, lineType, blend>::finish(Logged::Origin origin, uint32_t origvalue, uint32_t length) {
    if constexpr (lineType == LineType::Simple) {
        m_count = 0;
    }
    m_state = READ_COLOR;
    offset = m_gpu->m_lastOffset;
    m_gpu->m_defaultProcessor.setActive();
    if ((colors.size() >= 2) && ((colors.size() == x.size()))) {
        m_gpu->m_logger->addNode(*this, origin, origvalue, length);
        // The segments of a cut poly-line were drawn as their vertices came.
        if (m_gpu->drawTiming() && (origin != Logged::Origin::CTRLWRITE)) m_gpu->addDrawCycles(drawCycles());
        m_gpu->write0(this);
    } else {
        g_system->log(LogClass::GPU, "Got an invalid line command...\n");
    }
    if constexpr (lineType == LineType::Poly) {
        colors.clear();
        x.clear();
        y.clear();
    }
}

template <GPU::Size size, GPU::Textured textured, GPU::Blend blend, GPU::Modulation modulation>
void GPU::Rect<size, textured, blend, modulation>::processWrite(Buffer & buf, Logged::Origin origin, uint32_t origvalue, uint32_t length) {
    uint32_t value = buf.get();
    switch (m_state) {
        case READ_COLOR:
            if constexpr ((textured == Textured::No) || (modulation == Modulation::On)) {
                color = value & 0xffffff;
            }
            m_state = READ_XY;
            if (buf.isEmpty()) return;
            value = buf.get();
            [[fallthrough]];
        case READ_XY:
            x = GPU::signExtend<int, 11>(value & 0xffff);
            y = GPU::signExtend<int, 11>(value >> 16);
            if (textured == Textured::Yes) {
                m_state = READ_UV;
                if (buf.isEmpty()) return;
                value = buf.get();
                [[fallthrough]];
        case READ_UV:
                if constexpr (textured == Textured::Yes) {
                    u = value & 0xff;
                    v = (value >> 8) & 0xff;
                    value >>= 16;
                    clutraw = value;
                }
            }
            if constexpr (size == Size::S1) {
                h = 1;
                w = 1;
            } else if constexpr (size == Size::S8) {
                h = 8;
                w = 8;
            } else if constexpr (size == Size::S16) {
                h = 16;
                w = 16;
            }

            if (size == Size::Variable) {
                m_state = READ_HW;
                if (buf.isEmpty()) return;
                value = buf.get();
                [[fallthrough]];
        case READ_HW:
                w = value & 0xffff;
                h = value >> 16;
            }
    }
    m_state = READ_COLOR;
    if constexpr (textured == Textured::Yes) {
        tpage = TPage(m_gpu->m_lastTPage.raw);
        twindow = TWindow(m_gpu->m_lastTWindow.raw);
    }
    offset = m_gpu->m_lastOffset;
    m_gpu->m_defaultProcessor.setActive();
    m_gpu->m_logger->addNode(*this, origin, origvalue, length);
    if (m_gpu->drawTiming()) m_gpu->addDrawCycles(drawCycles());
    m_gpu->write0(this);
}
// clang-format on

template <GPU::Shading shading, GPU::LineType lineType, GPU::Blend blend>
uint32_t GPU::Line<shading, lineType, blend>::drawCycles() const {
    // Per pixel along the major axis: 1.02 horizontal (0.95 semi-transparent), 3.09 (4.35) at a
    // 1:2 slope, about 4.9 (7.6 to 8.2) once the line changes row on every pixel. Gouraud adds
    // 40 to 90 to the setup of 60.
    constexpr bool semi = blend == Blend::Semi;
    constexpr float horizontal = semi ? 0.95f : 1.02f;
    constexpr float halfSlope = semi ? 4.35f : 3.09f;
    constexpr float steep = semi ? 7.9f : 4.9f;
    float total = shading == Shading::Gouraud ? 125.0f : 60.0f;
    const int skipParity = m_gpu->fieldSkipParity();
    for (size_t i = 1; i < x.size(); i++) {
        const int dx = std::abs(x[i] - x[i - 1]), dy = std::abs(y[i] - y[i - 1]);
        if ((dx >= 1024) || (dy >= 512)) continue;
        const float perPixel = dy >= dx ? steep : horizontal + (halfSlope - horizontal) * 2.0f * float(dy) / float(dx);
        // A field skip leaves out the pixels on skipped rows: a horizontal line there costs its setup only.
        const int top = std::min(y[i], y[i - 1]) + offset.y;
        const float drawn = float(drawnRows(top, top + dy + 1, skipParity)) / float(dy + 1);
        total += perPixel * float(std::max(dx, dy) + 1) * drawn;
    }
    return uint32_t(total);
}

template <GPU::Size size, GPU::Textured textured, GPU::Blend blend, GPU::Modulation modulation>
uint32_t GPU::Rect<size, textured, blend, modulation>::drawCycles() const {
    constexpr bool semi = blend == Blend::Semi;
    // Untextured and cached-textured rectangles cost the same.
    DrawCost cost = semi ? DrawCost{50, 8, 0.78f} : DrawCost{50, 2, 0.53f};
    const int width = drawnWidth(), height = drawnHeight();
    if constexpr (textured == Textured::Yes) {
        if (!fitsTextureCache(tpage.texDepth, std::min(width, 256), std::min(height, 256))) {
            cost = uncachedCost(tpage.texDepth, semi, 2);
        }
    }
    uint32_t rows;
    const uint32_t pixels = m_gpu->clipToDrawingArea(x + offset.x, y + offset.y, x + offset.x + width,
                                                     y + offset.y + height, &rows, m_gpu->fieldSkipParity());
    return cost.setup + uint32_t(cost.perRow * rows + cost.perPixel * pixels);
}

namespace {

template <size_t Index>
auto *polyCommand() {
    // One instance per GPU: the commands hold a pointer back to the GPU that owns them.
    return new GPU::Poly < (Index & 0x10) ? GPU::Shading::Gouraud : GPU::Shading::Flat,
           (Index & 0x08) ? GPU::Shape::Quad : GPU::Shape::Tri, (Index & 0x04) ? GPU::Textured::Yes : GPU::Textured::No,
           (Index & 0x02) ? GPU::Blend::Semi : GPU::Blend::Off,
           (Index & 0x01) ? GPU::Modulation::Off : GPU::Modulation::On > ();
}

template <size_t Index>
auto *lineCommand() {
    // One instance per GPU: the commands hold a pointer back to the GPU that owns them.
    return new GPU::Line < (Index & 0x10) ? GPU::Shading::Gouraud : GPU::Shading::Flat,
           (Index & 0x08) ? GPU::LineType::Poly : GPU::LineType::Simple,
           (Index & 0x02) ? GPU::Blend::Semi : GPU::Blend::Off > ();
}

template <size_t Index>
consteval GPU::Size rectSize() {
    if constexpr (((Index >> 3) & 3) == 0) {
        return GPU::Size::Variable;
    } else if constexpr (((Index >> 3) & 3) == 1) {
        return GPU::Size::S1;
    } else if constexpr (((Index >> 3) & 3) == 2) {
        return GPU::Size::S8;
    } else {
        return GPU::Size::S16;
    }
}

template <size_t Index>
auto *rectCommand() {
    // One instance per GPU: the commands hold a pointer back to the GPU that owns them.
    return new GPU::Rect < rectSize<Index>(), (Index & 0x04) ? GPU::Textured::Yes : GPU::Textured::No,
           (Index & 0x02) ? GPU::Blend::Semi : GPU::Blend::Off,
           (Index & 0x01) ? GPU::Modulation::Off : GPU::Modulation::On > ();
}

}  // namespace

}  // namespace PCSX

PCSX::GPU::~GPU() {
    for (auto poly : m_polygons) delete poly;
    for (auto line : m_lines) delete line;
    for (auto rect : m_rects) delete rect;
}

PCSX::GPU::GPU() {
    for (unsigned i = 0; i < 256; i++) m_statusControl[i] = i << 24;
    m_statusControl[3] = 0x03000001;
    m_statusControl[7] = kDefaultVerticalRange;
    m_statusControl[6] = kDefaultHorizontalRange;
    for (unsigned i = 0; i < 7; i++) m_envRaw[i] = (0xe0 + i) << 24;
    [&]<size_t... Is>(std::index_sequence<Is...>) {
        ((m_polygons[Is] = polyCommand<Is>()), ...);
    }(std::make_index_sequence<32>{});
    [&]<size_t... Is>(std::index_sequence<Is...>) {
        ((m_lines[Is] = lineCommand<Is>()), ...);
    }(std::make_index_sequence<32>{});
    [&]<size_t... Is>(std::index_sequence<Is...>) {
        ((m_rects[Is] = rectCommand<Is>()), ...);
    }(std::make_index_sequence<32>{});
}

int PCSX::GPU::init(UI *ui) {
    if (!m_logger) m_logger = g_emulator->m_gpuLogger.get();
    for (auto poly : m_polygons) poly->setGPU(this);
    for (auto line : m_lines) line->setGPU(this);
    for (auto rect : m_rects) rect->setGPU(this);
    m_textureWindowRaw = 0;
    m_drawingStartRaw = 0;
    m_drawingEndRaw = 0;
    m_drawingOffsetRaw = 0;
    m_dataRet = 0x400;
    return initBackend(ui);
}

inline bool PCSX::GPU::CheckForEndlessLoop(uint32_t laddr) {
    if (laddr == s_usedAddr[1]) return true;
    if (laddr == s_usedAddr[2]) return true;

    if (laddr < s_usedAddr[0]) {
        s_usedAddr[1] = laddr;
    } else {
        s_usedAddr[2] = laddr;
    }

    s_usedAddr[0] = laddr;

    return false;
}

uint32_t PCSX::GPU::gpuDmaChainSize(uint32_t addr, bool oneNode) {
    uint32_t size;
    uint32_t DMACommandCounter = 0;
    bool usingMsan = g_emulator->m_mem->msanInitialized();

    s_usedAddr[0] = s_usedAddr[1] = s_usedAddr[2] = 0xffffff;

    // initial linked list s_ptr (word)
    size = 1;

    do {
        uint32_t header;
        if (usingMsan && PCSX::Memory::inMsanRange(addr)) {
            addr &= 0xfffffffc;
            switch (g_emulator->m_mem->msanGetStatus<4>(addr)) {
                case PCSX::MsanStatus::UNINITIALIZED:
                    g_system->log(LogClass::GPU, _("GPU DMA went into usable but uninitialized msan memory: %8.8lx\n"),
                                  addr);
                    g_system->testQuit(PCSX::Memory::c_msanExitCode);
                    return size;
                case PCSX::MsanStatus::UNUSABLE:
                    g_system->log(LogClass::GPU, _("GPU DMA went into unusable msan memory: %8.8lx\n"), addr);
                    g_system->testQuit(PCSX::Memory::c_msanExitCode);
                    return size;
                case PCSX::MsanStatus::OK:
                    header = *(uint32_t *)(g_emulator->m_mem->m_msanRAM + (addr - PCSX::Memory::c_msanStart));
                    break;
            }
        } else if (g_emulator->m_mem->inMissingBank(addr)) {
            header = 0xffffffff;
        } else {
            addr &= g_emulator->getRamMask<4>();
            const uint32_t *headerPtr = g_emulator->m_mem->getPointer<uint32_t>(addr);
            if (!headerPtr) return size;
            header = SWAP_LEu32(*headerPtr);
        }

        if (DMACommandCounter++ > 2000000) break;
        if (CheckForEndlessLoop(addr)) break;

        // # 32-bit blocks to transfer
        size += (header >> 24) + 1;

        // next 32-bit pointer
        uint32_t nextAddr = header & 0xffffff;
        if (usingMsan && nextAddr == PCSX::Memory::c_msanChainMarker) {
            addr = g_emulator->m_mem->msanGetChainPtr(addr);
            continue;
        }
        addr = nextAddr;
    } while (!oneNode && !g_emulator->m_mem->dmaListEnds(addr));
    return size;
}

uint32_t PCSX::GPU::readStatus() {
    // Bits 0-12: GP0(E1h) and GP0(E6h). A textured polygon loads bits 0-8, even when the size limit culls it;
    // bits 9 and 10 (dither, drawing to the display area) keep their GP0(E1h) values (measured on v0 and v2).
    // Bit 13 stays set here; readStatusFromBus() replaces it.
    uint32_t ret = GPUSTATUS_READYFORCOMMANDS | GPUSTATUS_IDLE | 0x2000;
    ret |= m_envRaw[1] & 0x7ff;
    ret |= (m_envRaw[6] & 3) << 11;
    // Bits 16-22: the display mode. Bit 23: display disabled. Bits 29-30: the DMA direction.
    const uint32_t mode = m_statusControl[8];
    ret |= (mode & 0x40) << 10;
    ret |= (mode & 0x3f) << 17;
    // Bit 14: GP1(08h) bit 7. Bit 15: GP0(E1h) bit 11, only while GP1(09h) bit 0 is set, whether the second
    // megabyte is there or not. Both are 0 on a v0 GPU.
    ret |= (mode & 0x80) << 7;
    if (m_vram2MBGateOpen) ret |= (m_envRaw[1] & 0x800) << 4;
    ret |= (m_statusControl[3] & 1) << 23;
    ret |= m_dmaDirection << 29;

// Gameshark Lite - wants to see VRAM busy
// - Must enable GPU 'Fake Busy States' hack
#if 0
    if ((ret & GPUSTATUS_IDLE) == 0) ret &= ~GPUSTATUS_READYFORVRAM;
#endif
    if (m_readFifo->size() != 0) ret |= GPUSTATUS_READYFORVRAM;
    // Bit 26 stays clear from a multi-word command's first word until its last one, and for
    // GP0(C0h) until the last word of the readout has been read.
    // It also stays clear while the GPU is still drawing the commands it has finished receiving.
    if (!isIdle() || (m_readFifo->size() != 0) || drawing()) ret &= ~GPUSTATUS_IDLE;
    if (int64_t(m_copyBusyUntil - g_emulator->m_cpu->m_regs.cycle) > 0) ret &= ~GPUSTATUS_IDLE;
    if (m_irq1Flag) ret |= GPUSTATUS_IRQ1;
    if (dmaBlockRequestLow()) ret &= ~GPUSTATUS_READYFORCOMMANDS;
    // Bit 25 is the DMA request, picked by the GP1(04h) direction. With 1 it means the GP0 FIFO is not
    // full, and Redux's FIFO never fills. With 2 it follows bit 28, so it is set whenever bit 28 is:
    // after a command, during an unfinished GP0(A0h), and after a DMA2 list (SCPH-1001,
    // gpu-transfer-edges). With 3 it is bit 27 (SCPH-1000 and 5501, gpustat-cmd-ready).
    switch ((ret >> 29) & 3) {
        case 1:
            ret |= GPUSTATUS_MODE;
            break;
        case 2:
            ret &= ~GPUSTATUS_MODE;
            if (ret & GPUSTATUS_READYFORCOMMANDS) ret |= GPUSTATUS_MODE;
            break;
        case 3:
            if (ret & GPUSTATUS_READYFORVRAM) ret |= GPUSTATUS_MODE;
            break;
    }
    return ret;
}

bool PCSX::GPU::deinterlace() {
    if (m_neverDeinterlace || (m_dumper && m_dumper->armed())) return false;
    return g_emulator->settings.get<Emulator::SettingDeinterlace>();
}

PCSX::GPU::BeamPosition PCSX::GPU::beamPosition() {
    BeamPosition ret;
    ret.line = g_emulator->m_counters->scanline();
    ret.field = m_fieldFlag;
    const auto [y1, y2] = verticalRange();
    ret.active = (ret.line >= y1) && (ret.line < y2);
    return ret;
}

uint32_t PCSX::GPU::readStatusFromBus() {
    uint32_t ret = readStatus() & ~0x80002000;
    // Right after GP1(00h), bit 23 still reads its value from before the reset (SCPH-5501, 7001,
    // 9002); two hblanks later it reads the new one. The hold length is a model choice, and the rest
    // of the word is read live.
    if (m_resetHoldUntil) {
        if (g_emulator->m_cpu->m_regs.cycle < m_resetHoldUntil) {
            ret = (ret & ~0x00800000) | (m_resetHoldStatus & 0x00800000);
        } else {
            m_resetHoldUntil = 0;
        }
    }
    const uint32_t mode = m_statusControl[8];
    // In 480i (GP1(08h) bits 5 and 2), bit 31 is 1 on the displayed lines of the frame that follows
    // a long one; in every other mode it is the parity of the VRAM row being shown, GP1(05h) Y plus
    // the line, on displayed lines. Outside the display range it is GP1(05h) Y's parity, 480i too.
    // Same on v0 and v2. Bit 13 is the field flag on v2 and stays clear in
    // 480i on v0; there is no GPU revision setting, so this models v2.
    if (is480i() && (m_fieldOverride >= 0)) return ret | (uint32_t(m_fieldOverride) << 31);
    // A detached GPU (the dump player's) is not on the emulated machine's beam; reading the live
    // counters would advance them. It reports the held flag and no displayed line.
    if (m_detached) return ret | (m_fieldFlag ? 0x00002000 : 0);
    const auto beam = beamPosition();
    const uint32_t y = m_statusControl[5] >> 10;
    if (beam.field) ret |= 0x00002000;
    bool b31 = y & 1;
    if (beam.active) b31 = is480i() ? !beam.field : ((y + beam.line) & 1);
    if (b31) ret |= 0x80000000;
    return ret;
}

// How long DMA2 takes to move blocks to and from VRAM (nugget's tests/gpu/dma-rates, up to 16 words per block). An
// upload costs the same on all GPUs, and so does a download in small blocks. Larger ones wait for the GPU, here the v2
// one. A v0 GPU needs up to 45% more for them.
uint32_t PCSX::GPU::dmaUploadCycles(uint64_t blocks, uint32_t blockSize) {
    const uint64_t cycles = (blocks * 1040 + blocks * blockSize * 105) / 100;
    return std::clamp<uint64_t>(cycles, 1, INT32_MAX);
}

uint32_t PCSX::GPU::dmaDownloadCycles(uint64_t blocks, uint32_t blockSize) {
    const int64_t words = blocks * blockSize;
    const int64_t cycles = std::max<int64_t>(blocks * 810 + words * 104, words * 238 - int64_t(blocks) * 300) / 100;
    return std::clamp<int64_t>(cycles, 1, INT32_MAX);
}

// How many of these cycles the CPU can't get at the bus. The rest of the time the DMA waits for the GPU, and the CPU
// gets in between (SCPH-1000 and 5501, blocks of 1 to 16 words).
static uint32_t dmaBusCycles(uint64_t blocks, uint32_t blockSize) {
    return std::min<uint64_t>((blocks * 150 + blocks * blockSize * 106) / 100, INT32_MAX);
}

bool PCSX::GPU::dma(uint32_t madr, uint32_t bcr, uint32_t chcr) {  // GPU
    uint32_t *ptr;
    uint32_t bs;
    uint64_t size;
    // What a transfer that runs off the window can have moved, for the completion delay.
    auto busyBlocks = [](uint64_t words, uint32_t bs) {
        return (std::min<uint64_t>(words, Memory::c_dmaWindow / 4) + bs - 1) / bs;
    };

    // The end of a transfer that this one replaces must not end this one.
    g_emulator->m_cpu->unschedule(Schedule::GPUDMA);
    // With GP1(04h)=0 the GPU has no DREQ, and a transfer to it waits: before the burst, or before each
    // block or list node. CHCR bit 28 sends the next of these anyway. A CHCR write that keeps
    // bit 24 while the channel waits does not start a new transfer: what is left takes its direction and
    // step.
    const bool toGpu = chcr & 1;
    const bool noRequest = m_dmaDirection == 0;
    const bool special =
        m_dma2Waiting || (toGpu ? ((chcr & 0x30000000) || noRequest) : ((chcr & 0x30000000) && !noRequest));
    switch ((chcr >> 9) & 3) {
        case 0:
            return dmaBurst(chcr);
        case 1:
            if (special || ((chcr & 3) == 3)) return dmaSync1(chcr);
            break;
        case 2:
            if (special && toGpu) return dmaList(chcr);
            break;
    }
    if (m_dma2Waiting && noRequest) return true;
    m_dma2Waiting = false;

    switch (chcr) {
        case 0x01000200:  // vram2mem
            ptr = g_emulator->m_mem->getPointer<uint32_t>(madr);
            if (ptr == nullptr) {
                break;
            }
            g_emulator->m_hw->dmaServed(2);
            // BA blocks * BS words (word = 32-bits)
            bs = Memory::dmaCount(bcr & 0xffff);
            size = uint64_t(Memory::dmaCount(bcr >> 16)) * bs;
            g_emulator->m_mem->forEachDMARun(madr, size, [this](uint32_t *p, uint32_t addr, uint32_t words) {
                directDMARead(p, words, addr);
                g_emulator->m_cpu->Clear(addr, words);
            });
            g_emulator->m_mem->msanDmaWrite(madr, size * 4);
            if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
                g_emulator->m_debug->checkDMA(2, madr, size * 4, true);
            }
            scheduleGPUDMAIRQ(dmaDownloadCycles(busyBlocks(size, bs), bs));
            g_emulator->m_cpu->startDMA(dmaBusCycles(busyBlocks(size, bs), bs));
            return false;

        case 0x01000201:  // mem2vram
            bs = Memory::dmaCount(bcr & 0xffff);
            size = uint64_t(Memory::dmaCount(bcr >> 16)) * bs;  // BA blocks * BS words (word = 32-bits)
            ptr = g_emulator->m_mem->getPointer<uint32_t>(madr);
            if (ptr == nullptr) {
                break;
            }
            if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
                g_emulator->m_debug->checkDMA(2, madr, size * 4, false);
            }
            pgxpMemory(PGXP_ConvertAddress(madr), PGXP_GetMem());
            // Each block waits for GPUSTAT.28. With GP1(04h)=2 it stays low while a polygon or line
            // command is partially received, and only DMA could deliver the rest, so a block boundary
            // inside one stops the channel: CHCR stays busy and no IRQ is raised until a GP1 write ends the command.
            for (uint64_t done = 0; done < size; done += bs) {
                if (dmaBlockRequestLow()) {
                    auto &mem = g_emulator->m_mem;
                    mem->setMADR<2>(madr + done * 4);
                    mem->setBCR<2>((uint32_t((size - done) / bs) << 16) | (bcr & 0xffff));
                    m_dma2Waiting = true;
                    return true;
                }
                if (done == 0) g_emulator->m_hw->dmaServed(2);
                if (!g_emulator->m_mem->forEachDMARun(
                        madr + done * 4, bs,
                        [this](uint32_t *p, uint32_t addr, uint32_t words) { directDMAWrite(p, words, addr); })) {
                    break;
                }
            }

            scheduleGPUDMAIRQ(dmaUploadCycles(busyBlocks(size, bs), bs));
            g_emulator->m_cpu->startDMA(dmaBusCycles(busyBlocks(size, bs), bs));
            return false;

        case 0x00000401:  // Vampire Hunter D: title screen linked list update (see psxhw.c)
        case 0x01000401:  // dma chain
            g_emulator->m_hw->dmaServed(2);
            size = gpuDmaChainSize(madr);
            finishList(chainedDMAWrite(madr));

            // Tekken 3 = use 1.0 only (not 1.5x)

            // Einhander = parse linked list in pieces (todo)
            // Final Fantasy 4 = internal vram time (todo)
            // Rebel Assault 2 = parse linked list in pieces (todo)
            // Vampire Hunter D = allow edits to linked list (todo)
            scheduleGPUDMAIRQ(size);
            return true;

        default:
            break;
    }

    gpuInterrupt();
    return false;
}

bool PCSX::GPU::dmaBlockRequestLow() const {
    if (m_dmaDirection != 2) return false;
    for (auto *c : m_polygons) {
        if (m_processor == c) return true;
    }
    for (auto *c : m_lines) {
        if (m_processor == c) return true;
    }
    return false;
}

// Sync 0: the words of BCR's low half in one go. Bit 28 starts it without a DREQ, bit 29 holds such a
// forced one back until it is cleared, and does nothing to one that has its DREQ. Only a chopped burst
// moves MADR and BCR (SCPH-1000, 5501, 7001, nugget tests/dma/edges and tests/dma/chopping).
bool PCSX::GPU::dmaBurst(uint32_t chcr) {
    auto &mem = g_emulator->m_mem;
    const bool forced = chcr & 0x10000000;
    m_dma2Waiting = forced ? (chcr & 0x20000000) != 0 : (m_dmaDirection == 0) || dmaBlockRequestLow();
    if (m_dma2Waiting) return true;
    g_emulator->m_hw->dmaServed(2);

    mem->setCHCR<2>(chcr & ~0x10000000);
    const uint32_t start = dmaPhysical(mem->getMADR<2>());
    const uint32_t bcr = mem->getBCR<2>();
    const uint32_t words = Memory::dmaCount(bcr & 0xffff);
    const uint32_t step = (chcr & 2) ? uint32_t(-4) : 4u;
    const bool toGpu = chcr & 1;
    const bool chopped = chcr & 0x100;
    uint32_t moved = 0;
    for (; moved < words; moved++) {
        const uint32_t addr = start + moved * step;
        if (!mem->dmaReaches(addr)) break;
        dmaWord(addr, toGpu, m_dmaDirection == 0);
    }
    if (moved && g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
        g_emulator->m_debug->checkDMA(2, (chcr & 2) ? start - (moved - 1) * 4 : start, moved * 4, !toGpu);
    }
    if (moved != words) {
        mem->dmaInterruptError();
    } else if (chopped) {
        mem->setMADR<2>(start + words * step);
        mem->setBCR<2>(bcr & 0xffff0000);
    }
    // 1024 words take about 1103 cycles. Chopped, each run of 1 << N words takes 6 more, and the cycles the
    // CPU gets after it (SCPH-5501 and 7001, nugget tests/dma/chopping).
    uint32_t cycles = moved + moved / 13 + 1;
    if (chopped) {
        const uint32_t run = 1 << ((chcr >> 16) & 7);
        cycles = (moved + run - 1) / run * (run + 6 + (1 << ((chcr >> 20) & 7))) + 1;
    }
    scheduleGPUDMAIRQ(cycles);
    if (!chopped) g_emulator->m_cpu->startDMA(cycles);
    return true;
}

// A linked list that is forced, or that starts without a DREQ and so waits at its first header. Without a
// DREQ bit 28 sends one node, and bits 28 and 29 together send the rest of the list.
bool PCSX::GPU::dmaList(uint32_t chcr) {
    auto &mem = g_emulator->m_mem;
    const bool forced = chcr & 0x10000000;
    const bool paced = m_dmaDirection != 0;
    m_dma2Waiting = !paced && !forced;
    if (m_dma2Waiting) return true;
    g_emulator->m_hw->dmaServed(2);

    mem->setCHCR<2>(chcr & ~0x10000000);
    const bool one = !paced && !(chcr & 0x20000000);
    uint32_t madr = mem->getMADR<2>();
    if (mem->inMissingBank(madr) && mem->dmaListEnds(madr)) madr &= 0x7ffffc;
    const uint32_t size = gpuDmaChainSize(madr, one);
    const uint32_t next = chainedDMAWrite(madr, one);
    if (one && !mem->dmaListEnds(next)) {
        mem->setMADR<2>(next);
        m_dma2Waiting = true;
        // As for a block below: DICR bit n asks for the interrupt after every node.
        if (mem->readHardwareRegister<Memory::DMA_ICR>() & (1 << 2)) mem->dmaSetFlag<2>();
        return true;
    }
    finishList(next);
    scheduleGPUDMAIRQ(size);
    return true;
}

// Goes on with a DMA2 that waited for the GPU's request.
void PCSX::GPU::resumeDMA() {
    auto &mem = g_emulator->m_mem;
    const uint32_t chcr = mem->getCHCR<2>();
    // A busy channel that DPCR has disabled keeps waiting for the next GP1(04h).
    if (!(chcr & 0x01000000)) {
        m_dma2Waiting = false;
    } else if (mem->isDMAEnabled<2>()) {
        dma(mem->getMADR<2>(), mem->getBCR<2>(), chcr);
    }
}

// Leaves the address the list stopped at in MADR.
void PCSX::GPU::finishList(uint32_t end) {
    auto &mem = g_emulator->m_mem;
    mem->setMADR<2>(end);
    // A list that loops forever, which chainedDMAWrite gives up on, raises no error on hardware (nugget
    // tests/gpu/dma-loop, SCPH-1000 and SCPH-1001).
    if (mem->dmaListEnds(end) && (end != 0xffffff)) mem->dmaInterruptError();
    endOfList();
}

// MSAN addresses stay as they are, anything else has 24 bits.
uint32_t PCSX::GPU::dmaPhysical(uint32_t addr) {
    auto &mem = g_emulator->m_mem;
    return (mem->msanInitialized() && PCSX::Memory::inMsanRange(addr)) ? (addr & 0xfffffffc) : (addr & 0xfffffc);
}

// Without a DREQ, only the words at addresses with bit 2 set reach the GPU (SCPH-1000, 1001, 5501, 7001).
void PCSX::GPU::dmaWord(uint32_t addr, bool toGpu, bool noRequest) {
    if (noRequest && !(addr & 4)) return;
    auto &mem = g_emulator->m_mem;
    uint32_t *p = mem->getPointer<uint32_t>(addr);
    if (!p) return;
    if (toGpu) {
        directDMAWrite(p, 1, addr);
    } else {
        directDMARead(p, 1, addr);
        mem->msanDmaWrite(addr, 4);
        g_emulator->m_cpu->Clear(addr, 1);
    }
}

// Moves the blocks left in BCR from MADR one at a time, re-reading direction and step from CHCR,
// so registers rewritten while the channel waited between blocks take effect. With GP1(04h)=0
// there is no DREQ: a forced block (CHCR bit 28) still goes, or with bit 29 as well all of them, and MADR
// moves past the words the GPU does not take.
bool PCSX::GPU::dmaSync1(uint32_t chcr) {
    auto &mem = g_emulator->m_mem;
    uint32_t madr = dmaPhysical(mem->getMADR<2>());
    const uint32_t bcr = mem->getBCR<2>();
    const uint32_t bs = Memory::dmaCount(bcr & 0xffff);
    uint32_t blocks = Memory::dmaCount(bcr >> 16);
    const uint32_t step = (chcr & 2) ? uint32_t(-4) : 4u;
    const bool toVram = chcr & 1;
    uint32_t moved = 0;
    m_dma2Waiting = false;

    // Returns false if the block runs out of the window, which stops the channel at that block.
    auto block = [&](bool forced) {
        g_emulator->m_hw->dmaServed(2);
        for (uint32_t i = 0; i < bs; i++) {
            const uint32_t addr = madr + i * step;
            if (!mem->dmaReaches(addr)) return false;
            dmaWord(addr, toVram, forced);
        }
        if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>()) {
            g_emulator->m_debug->checkDMA(2, (chcr & 2) ? madr - (bs - 1) * 4 : madr, bs * 4, !toVram);
        }
        madr += bs * step;
        blocks--;
        moved++;
        return true;
    };
    auto end = [&]() {
        scheduleGPUDMAIRQ(toVram ? dmaUploadCycles(moved, bs) : dmaDownloadCycles(moved, bs));
        g_emulator->m_cpu->startDMA(dmaBusCycles(moved, bs));
        return true;
    };
    auto stop = [&]() {
        mem->setMADR<2>(madr);
        mem->setBCR<2>((blocks << 16) | (bcr & 0xffff));
        mem->dmaInterruptError();
        return end();
    };

    if (chcr & 0x10000000) {
        mem->setCHCR<2>(chcr & ~0x10000000);
        if (m_dmaDirection == 0) {
            do {
                if (!block(true)) return stop();
            } while (blocks && (chcr & 0x20000000));
        }
    }
    while (blocks) {
        if (m_dmaDirection == 0) {
            mem->setMADR<2>(madr);
            mem->setBCR<2>((blocks << 16) | (bcr & 0xffff));
            m_dma2Waiting = true;
            // DICR bit n asks for the channel's interrupt after every block. Blocks that run without a
            // pause here all end at the same cycle, so only a wait raises it before the last one.
            if (moved && (mem->readHardwareRegister<Memory::DMA_ICR>() & (1 << 2))) mem->dmaSetFlag<2>();
            return true;
        }
        if (dmaBlockRequestLow()) {
            mem->setMADR<2>(madr);
            mem->setBCR<2>((blocks << 16) | (bcr & 0xffff));
            m_dma2Waiting = true;
            return true;
        }
        if (!block(false)) return stop();
    }
    mem->setMADR<2>(madr);
    mem->setBCR<2>(bcr & 0xffff);
    return end();
}

void PCSX::GPU::gpuInterrupt() {
    auto &mem = g_emulator->m_mem;
    mem->clearDMABusy<2>();
    mem->dmaInterrupt<2>();
}

// The copies of GP0(E1h), GP0(E2h) and GP0(E5h) that primitives take when they are decoded.
void PCSX::GPU::resetDrawState() {
    m_lastTPage = TPage(m_envRaw[1]);
    m_lastTWindow = TWindow(m_envRaw[2]);
    m_lastOffset = DrawingOffset(m_envRaw[5]);
}

void PCSX::GPU::clearLog() {
    if (m_logger) m_logger->clearFrameLog();
}

bool PCSX::GPU::vram2MBFitted() const { return g_emulator->settings.get<Emulator::Setting2MBVRAM>(); }

unsigned PCSX::GPU::resolveVramY(unsigned y) const {
    // Gate closed: Y wraps within the 1MB region (9-bit), regardless of fitment.
    // This is retail-identical, and is the default for every existing game.
    if (!m_vram2MBGateOpen) return y & 0x1ff;
    // Gate open: full 10-bit Y honored.
    return y & 0x3ff;
}

// The rows go from top to bottom, and each row from left to right in pieces, counted from
// the left edge of the rectangle. The GPU reads a whole piece before it writes it, so a copy that overlaps
// itself towards the right is only wrong from the second piece on.
void PCSX::GPU::copyVramRect(uint16_t *vram, const BlitVramVram &copy, uint16_t setMask, bool checkMask) const {
    static constexpr unsigned c_width = 1024;
    const unsigned width = copy.w, height = copy.h;
    const unsigned srcX = copy.sX, dstX = copy.dX;
    const bool plain = !setMask && !checkMask && (srcX + width <= c_width) && (dstX + width <= c_width);
    uint16_t piece[c_vramCopyPiece];
    for (unsigned j = 0; j < height; j++) {
        // Rows written to an open but unpopulated upper bank are lost.
        if (vramOpenBus(copy.dY + j)) continue;
        const uint16_t *src = vram + c_width * resolveVramY(copy.sY + j);
        uint16_t *dst = vram + c_width * resolveVramY(copy.dY + j);
        for (unsigned x = 0; x < width; x += c_vramCopyPiece) {
            const unsigned count = std::min(width - x, c_vramCopyPiece);
            if (plain) {
                memmove(dst + dstX + x, src + srcX + x, count * sizeof(uint16_t));
                continue;
            }
            for (unsigned i = 0; i < count; i++) piece[i] = src[(srcX + x + i) % c_width] | setMask;
            for (unsigned i = 0; i < count; i++) {
                uint16_t &pixel = dst[(dstX + x + i) % c_width];
                if (!checkMask || !(pixel & 0x8000)) pixel = piece[i];
            }
        }
    }
}

bool PCSX::GPU::vramOpenBus(unsigned y) const {
    // Gate open but only 1MB fitted: an upper-half (Y>=512) access reads open
    // bus where the second chip would be. This is the real mechanism behind the
    // historical "texture disable" mislabel. Hardware-measured (retail 1MB,
    // SCPH-1001 + SCPH-5501): the bus floats high, returning a constant 0xFFFF,
    // independent of prior reads/writes; writes are dropped with no lower-bank
    // aliasing. See kVramOpenBusValue.
    return m_vram2MBGateOpen && !vram2MBFitted() && (y & 0x200);
}

void PCSX::GPU::writeStatus(uint32_t value) {
    uint32_t cmd = (value >> 24) & 0xff;
    bool gotUnknown = false;

    // A detached GPU, like the one replaying a dump, is not the emulated machine's.
    auto &events = *g_emulator->m_hwEvents;
    if (!m_detached && events.armed(HWEvents::Source::GPU)) [[unlikely]] {
        events.record(HWEvents::GPUControl, value);
    }
    // Can start a frame, which the dumper has to see before the write.
    if ((cmd == 8) && !m_detached && !m_replayingGP1) g_emulator->m_counters->displayModeWritten(value);
    if (m_dumper) m_dumper->gp1(value);
    m_statusControl[cmd] = value;
    // GP1(11h..1Fh) act as GP1(10h), and so do GP1(50h), GP1(90h) and GP1(D0h).
    if (((cmd & 0xf0) == 0x10) || ((cmd & 0x3f) == 0x10)) cmd = 0x10;

    switch (cmd) {
        case 0: {
            m_readFifo->reset();
            if (m_processor == &m_blitRamVram) m_blitRamVram.endEarly(value, false);
            m_processor->cut(value);
            m_defaultProcessor.setActive();
            m_dmaDirection = 0;
            if (!m_detached && !m_replayingGP1) {
                g_emulator->m_debug->releaseGPUChains();
                m_resetHoldStatus = readStatusFromBus();
                g_emulator->m_counters->gpuReset();
                m_resetHoldUntil = g_emulator->m_cpu->m_regs.cycle + 2 * g_emulator->m_counters->cyclesPerLine();
            }
            m_drawBusyUntil = 0;
            m_copyDrawUntil = 0;
            m_copyDrawCycles = 0;
            // GP1(00h) also resets the display mode, which readStatusFromBus() keys on, sets the
            // field flag, and puts the vertical range back to Y1=10h, Y2=100h: after a range of 10h-80h
            // or 10h-108h, the next vblank IRQs come at line 100h (measured on v2).
            m_statusControl[8] = 0x08000000;
            // The display is off after it, and the DMA direction is 0.
            m_statusControl[3] = 0x03000001;
            m_statusControl[4] = 0x04000000;
            m_statusControl[7] = kDefaultVerticalRange;
            m_statusControl[6] = kDefaultHorizontalRange;
            // And display Y, which GPUSTAT.31 follows: after GP1(05h) Y=1, bit 31 reads 0 in the
            // vblank lines that follow GP1(00h) (measured on v2), as the backends' display origin.
            m_statusControl[5] = 0x05000000;
            m_fieldFlag = true;
            CtrlReset ctrl;
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
            m_textureWindowRaw = 0;
            m_drawingStartRaw = 0;
            m_drawingEndRaw = 0;
            m_drawingOffsetRaw = 0;
            for (unsigned i = 0; i < 7; i++) m_envRaw[i] = (0xe0 + i) << 24;
            resetDrawState();
            // GPUREAD keeps its value across GP1(00h), but the next GP1(10h) answer keeps no high bits.
            m_readLatchPending = false;
            m_queryKeep = 0;
            // GP1(00h) and GP1(01h) both end a running GP0(80h) copy: bit 26 sets on the next read.
            m_copyBusyUntil = 0;
        } break;
        case 1: {
            // GP1(01h) drops a command whose words haven't all come yet (nugget's tests/gpu/cache-flush), and ends an
            // unfinished GP0(A0h) upload; a v2 GPU writes the row it was holding.
            if (m_processor == &m_blitRamVram) m_blitRamVram.endEarly(value, true);
            m_processor->cut(value);
            m_defaultProcessor.setActive();
            // It also ends a GP0(C0h) with words left to read; bit 27 clears (SCPH-1000, 5501, 7001).
            m_readFifo->reset();
            m_readLatchPending = false;
            m_copyBusyUntil = 0;
            cancelCopyDrawCycles();
            CtrlClearFifo ctrl;
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
            // GPUSTAT.28 comes back, and a DMA2 that a block ending inside the command has stopped sends the
            // rest (nugget tests/gpu/dma-dreq, SCPH-1000, 5501 and 7001).
            if (m_dma2Waiting && (m_dmaDirection != 0)) resumeDMA();
        } break;
        case 2: {
            CtrlIrqAck ctrl;
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
        } break;
        case 3: {
            m_resetHoldUntil = 0;
            CtrlDisplayEnable ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
        } break;
        case 4: {
            m_dmaDirection = value & 3;
            CtrlDmaSetting ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
            if (m_dma2Waiting && (m_dmaDirection != 0)) resumeDMA();
        } break;
        case 5: {
            if (!m_detached && !m_replayingGP1) g_emulator->m_debug->releaseGPUChains();
            CtrlDisplayStart ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
        } break;
        case 6: {
            CtrlHorizontalDisplayRange ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
        } break;
        case 7: {
            CtrlVerticalDisplayRange ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
        } break;
        case 8: {
            CtrlDisplayMode ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
        } break;
        case 9: {
            // GP1(09h) - VRAM size / second-bank gate. Bit 0 = 1 opens the upper
            // 1MB bank for full 10-bit Y addressing; bit 0 = 0 is the retail
            // default (all Y wraps within 1MB, regardless of fitment). Always
            // present in the 208-pin GPU silicon; retail boards just leave the
            // second 1MB chip unpopulated.
            CtrlVramSize ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            drainRenderer();
            flushBatch();
            m_vram2MBGateOpen = value & 1;
            vramConfigChanged();
        } break;
        case 16: {
            CtrlQuery ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
            write1(&ctrl);
        } break;
        default: {
            gotUnknown = true;
            CtrlUnknown ctrl(value);
            m_logger->addNode(ctrl, Logged::Origin::CTRLWRITE, value, 1);
        } break;
    }

    if (gotUnknown) {
        g_system->log(LogClass::GPU, "Got an unknown GPU control word: %08x\n", value);
    }
}

uint32_t PCSX::GPU::readData() {
    if (m_dumper) m_dumper->read(1);
    if (m_readFifo->size() == 0) {
        return m_dataRet;
    }
    uint32_t ret = m_readFifo.asA<File>()->read<uint32_t>();
    drainReadLatch();
    return ret;
}

void PCSX::GPU::write1(CtrlQuery *ctrl) {
    // A v2 GPU writes only the answer's own field and keeps the bits above it from the last value
    // GPUREAD was loaded with (a drained VRAM read or a previous answer); GP1(00h) clears those.
    // Indices 7 and 8 write the whole word. A v0 GPU keeps bits 19-31 instead, not modelled.
    uint32_t value, mask;
    switch (ctrl->type()) {
        case CtrlQuery::TextureWindow:
            value = m_textureWindowRaw;
            mask = 0xfffff;
            break;
        case CtrlQuery::DrawAreaStart:
            value = m_drawingStartRaw;
            mask = 0xfffff;
            break;
        case CtrlQuery::DrawAreaEnd:
            value = m_drawingEndRaw;
            mask = 0xfffff;
            break;
        case CtrlQuery::DrawOffset:
            value = m_drawingOffsetRaw;
            mask = 0x3fffff;
            break;
        // Index 7 answers 2 on a v2 GPU; a v0 GPU leaves GPUREAD unchanged.
        case CtrlQuery::GpuType:
            value = 2;
            mask = 0xffffffff;
            break;
        case CtrlQuery::Zero:
            value = 0;
            mask = 0xffffffff;
            break;
        default:
            return;
    }
    m_dataRet = (m_queryKeep & ~mask) | (value & mask);
    m_queryKeep = m_dataRet;
}

void PCSX::GPU::dumpField() {
    if (m_dumper->recording() && is480i()) m_dumper->field(readStatusFromBus() >> 31);
}

void PCSX::GPU::writeData(uint32_t value) {
    if (m_dumper) {
        dumpField();
        m_dumper->gp0(value);
    }
    Buffer buf(value);
    m_processor->processWrite(buf, Logged::Origin::DATAWRITE, value, 1);
}

void PCSX::GPU::directDMAWrite(const uint32_t *feed, int transferSize, uint32_t hwAddr) {
    if (m_dumper) {
        dumpField();
        m_dumper->gp0LE(feed, transferSize);
    }
    Buffer buf(feed, transferSize);
    while (!buf.isEmpty()) {
        m_processor->processWrite(buf, Logged::Origin::DIRECT_DMA, hwAddr, transferSize);
    }
}

void PCSX::GPU::directDMARead(uint32_t *dest, int transferSize, uint32_t hwAddr) {
    if (m_dumper) m_dumper->read(transferSize);
    auto got = m_readFifo->read(dest, transferSize * 4);
    if (got < 0) got = 0;
    transferSize -= got / 4;
    dest += got / 4;
    drainReadLatch();
    while (transferSize != 0) {
        *dest++ = m_dataRet;
        transferSize--;
    }
}

// Returns the address the list goes on at, or its end marker.
uint32_t PCSX::GPU::chainedDMAWrite(uint32_t hwAddr, bool oneNode) {
    const bool noRequest = m_dmaDirection == 0;
    uint32_t addr = hwAddr;
    uint32_t DMACommandCounter = 0;
    const bool protect = g_emulator->m_debug->protectsGPUChains();
    bool usingMsan = g_emulator->m_mem->msanInitialized();

    s_usedAddr[0] = s_usedAddr[1] = s_usedAddr[2] = 0xffffff;

    do {
        uint32_t header;
        const bool missing = g_emulator->m_mem->inMissingBank(addr);
        if (usingMsan && PCSX::Memory::inMsanRange(addr)) {
            addr &= 0xfffffffc;
            const uint32_t *headerPtr = (uint32_t *)(g_emulator->m_mem->m_msanRAM + (addr - PCSX::Memory::c_msanStart));
            switch (g_emulator->m_mem->msanGetStatus<4>(addr)) {
                case PCSX::MsanStatus::UNINITIALIZED:
                    g_system->log(LogClass::GPU, _("GPU DMA went into usable but uninitialized msan memory: %8.8lx\n"),
                                  addr);
                    g_system->testQuit(PCSX::Memory::c_msanExitCode);
                    return addr;
                case PCSX::MsanStatus::UNUSABLE:
                    g_system->log(LogClass::GPU, _("GPU DMA went into unusable msan memory: %8.8lx\n"), addr);
                    g_system->testQuit(PCSX::Memory::c_msanExitCode);
                    return addr;
                case PCSX::MsanStatus::OK:
                    break;
            }
            header = *headerPtr;
        } else if (missing) {
            header = 0xffffffff;
        } else {
            addr &= g_emulator->getRamMask<4>();
            const uint32_t *headerPtr = g_emulator->m_mem->getPointer<uint32_t>(addr);
            if (!headerPtr) return addr;
            header = SWAP_LEu32(*headerPtr);
        }

        if (DMACommandCounter++ > 2000000) break;
        if (CheckForEndlessLoop(addr)) break;

        // # 32-bit blocks to transfer
        uint32_t transferWords = header >> 24;
        if (m_dumper && transferWords) dumpField();
        if (protect && !missing) g_emulator->m_debug->protectChainNode(addr, transferWords);
        auto send = [&](const uint32_t *feed, uint32_t words) {
            if (m_dumper) m_dumper->gp0LE(feed, words);
            Buffer buf(feed, words);
            while (!buf.isEmpty()) {
                m_processor->processWrite(buf, Logged::Origin::CHAIN_DMA, addr, transferWords);
            }
        };
        auto run = [&](const uint32_t *feed, uint32_t from, uint32_t words) {
            if (!noRequest) return send(feed, words);
            // As in dmaWord.
            for (uint32_t i = 0; i < words; i++) {
                if ((from + i * 4) & 4) send(feed + i, 1);
            }
        };
        if (missing) {
            static const auto ones = [] {
                std::array<uint32_t, 255> ret;
                ret.fill(0xffffffff);
                return ret;
            }();
            run(ones.data(), addr + 4, transferWords);
        } else {
            g_emulator->m_mem->forEachDMARun(addr + 4, transferWords, run);
        }

        // next 32-bit pointer
        uint32_t nextAddr = header & 0xffffff;
        if (usingMsan && nextAddr == PCSX::Memory::c_msanChainMarker) {
            addr = g_emulator->m_mem->msanGetChainPtr(addr);
        } else {
            addr = nextAddr;
        }
    } while (!oneNode && !g_emulator->m_mem->dmaListEnds(addr));
    return addr;
}

void PCSX::GPU::Command::processWrite(Buffer &buf, Logged::Origin origin, uint32_t originValue, uint32_t length) {
    while (!buf.isEmpty()) {
        uint32_t value = buf.get();
        auto &events = *g_emulator->m_hwEvents;
        if (!m_gpu->isDetached() && events.armed(HWEvents::Source::GPU)) [[unlikely]] {
            events.record(HWEvents::GPUCommand, value, static_cast<uint32_t>(origin), originValue, length);
        }
        bool gotUnknown = false;
        const uint8_t cmdType = value >> 29;           // 3 topmost bits = command "type"
        const uint8_t command = (value >> 24) & 0x1f;  // 5 next bits = "command", which may be a bitfield

        const uint32_t packetInfo = value & c_PacketInfoMask;

        switch (cmdType) {
            case 0:  // GPU command
                switch (command) {
                    case 0x01: {  // clear cache
                        ClearCache prim{};
                        m_gpu->write0(&prim);
                        m_gpu->m_logger->addNode(prim, origin, originValue, length);
                    } break;
                    case 0x02: {  // fast fill
                        buf.rewind();
                        m_gpu->m_fastFill.setActive();
                        m_gpu->m_fastFill.processWrite(buf, origin, originValue, length);
                    } break;
                    case 0x1f: {  // interrupt request (IRQ1)
                        Irq1Request prim;
                        m_gpu->m_logger->addNode(prim, origin, originValue, length);
                        m_gpu->requestIRQ1();
                    } break;
                    default: {
                        gotUnknown = true;
                    } break;
                }
                break;
            case 1: {  // Polygon primitive
                buf.rewind();
                m_gpu->m_polygons[command]->setActive();
                m_gpu->m_processor->processWrite(buf, origin, originValue, length);
            } break;
            case 2: {  // Line primitive
                buf.rewind();
                m_gpu->m_lines[command]->setActive();
                m_gpu->m_processor->processWrite(buf, origin, originValue, length);
            } break;
            case 3: {  // Rectangle primitive
                buf.rewind();
                m_gpu->m_rects[command]->setActive();
                m_gpu->m_processor->processWrite(buf, origin, originValue, length);
            } break;
            case 4: {  // Move data in VRAM
                m_gpu->m_blitVramVram.setActive();
                m_gpu->m_processor->processWrite(buf, origin, originValue, length);
            } break;
            case 5: {  // Write data to VRAM
                m_gpu->m_blitRamVram.setActive();
                m_gpu->m_processor->processWrite(buf, origin, originValue, length);
            } break;
            case 6: {  // Read data from VRAM
                m_gpu->m_blitVramRam.setActive();
                m_gpu->m_processor->processWrite(buf, origin, originValue, length);
            } break;
            case 7: {  // Environment command
                if (command >= 1 && command <= 6) m_gpu->m_envRaw[command] = value;
                switch (command) {
                    case 1: {  // tpage
                        TPage prim(packetInfo);
                        m_gpu->m_lastTPage = TPage(packetInfo);
                        m_gpu->m_logger->addNode(prim, origin, originValue, length);
                        m_gpu->write0(&prim);
                    } break;
                    case 2: {  // twindow
                        TWindow prim(packetInfo);
                        m_gpu->m_lastTWindow = TWindow(packetInfo);
                        m_gpu->m_logger->addNode(prim, origin, originValue, length);
                        m_gpu->write0(&prim);
                        m_gpu->m_textureWindowRaw = packetInfo & 0xfffff;
                    } break;
                    case 3: {  // drawing area top left
                        DrawingAreaStart prim(packetInfo);
                        m_gpu->m_logger->addNode(prim, origin, originValue, length);
                        m_gpu->write0(&prim);
                        m_gpu->m_drawingStartRaw = packetInfo & 0xfffff;
                    } break;
                    case 4: {  // drawing area bottom right
                        DrawingAreaEnd prim(packetInfo);
                        m_gpu->m_logger->addNode(prim, origin, originValue, length);
                        m_gpu->write0(&prim);
                        m_gpu->m_drawingEndRaw = packetInfo & 0xfffff;
                    } break;
                    case 5: {  // drawing offset
                        DrawingOffset prim(packetInfo);
                        m_gpu->m_lastOffset = DrawingOffset(packetInfo);
                        m_gpu->m_logger->addNode(prim, origin, originValue, length);
                        m_gpu->write0(&prim);
                        m_gpu->m_drawingOffsetRaw = packetInfo & 0x3fffff;
                    } break;
                    case 6: {  // mask bit
                        MaskBit prim(packetInfo);
                        m_gpu->m_logger->addNode(prim, origin, originValue, length);
                        m_gpu->write0(&prim);
                    } break;
                    default: {
                        gotUnknown = true;
                    } break;
                }
            } break;
        }
        if (gotUnknown) {
            Nop prim(value);
            m_gpu->m_logger->addNode(prim, origin, originValue, length);
        }
        if (gotUnknown && (value != 0)) {
            g_system->log(LogClass::GPU, "Got an unknown GPU data word: %08x (cmdType: %hhu, command: %hhu)\n", value,
                          cmdType, command);
        }
    }
}

void PCSX::GPU::FastFill::processWrite(Buffer &buf, Logged::Origin origin, uint32_t origvalue, uint32_t length) {
    uint32_t value = buf.get();
    switch (m_state) {
        case READ_COLOR:
            color = value & 0xffffff;
            m_state = READ_XY;
            if (buf.isEmpty()) return;
            value = buf.get();
            [[fallthrough]];
        case READ_XY:
            x = value & 0xffff;
            y = value >> 16;
            m_state = READ_WH;
            if (buf.isEmpty()) return;
            value = buf.get();
            [[fallthrough]];
        case READ_WH:
            w = value & 0xffff;
            h = value >> 16;
            wrapHeight = m_gpu->vram2MBGateOpen() ? 1024 : 512;
            m_state = READ_COLOR;
            m_gpu->m_defaultProcessor.setActive();
            // Logged with the parameters as sent; draw() decodes them, and a fill that decodes to
            // nothing is still logged.
            m_gpu->m_logger->addNode(*this, origin, origvalue, length);
            {
                const Rect r = decoded();
                if (r.w == 0 || r.h == 0) return;  // Xsiz=0 or Ysiz=0: no fill
                // 10 cycles, 5 per row and 0.08 per pixel, over the rows a field skip leaves drawn.
                if (m_gpu->drawTiming()) {
                    const uint32_t rows = drawnRows(r.y, r.y + r.h, m_gpu->fieldSkipParity());
                    m_gpu->addDrawCycles(10 + rows * 5 + (r.w * rows * 8) / 100);
                }
            }
            clipped = draw(m_gpu);
            return;
    }
}

PCSX::GPU::FastFill::Rect PCSX::GPU::FastFill::decoded() const {
    // GP0(02h) parameter masking (psx-spx): Xpos ignores its low 4 bits, Xsiz rounds UP to the
    // next multiple of 16 within 0..400h, Ysiz is masked to 9 bits. A fill whose effective Xsiz or
    // Ysiz is 0 does nothing at all - so a Ysiz that is a multiple of 512 (e.g. 512 -> 0) is
    // silently rejected, and Param=400h is treated as Xsiz=0. This is pure command decode,
    // independent of the bank gate / VRAM fitment; the 2MB Y reach is resolved downstream by
    // resolveVramY, never masked away here.
    return {x & 0x3f0, y, ((w & 0x3ff) + 0xf) & ~0xfu, h & 0x1ff};
}

unsigned PCSX::GPU::FastFill::rects(Rect out[4]) const {
    // The row counter wraps at the addressable height: 512 rows with the bank gate closed,
    // 1024 with it open, where the soft fillArea still drops the upper bank unless 2MB is
    // fitted. Measured on retail SCPH-1000/1001/5501/7001 with the gate closed: a fill at
    // y=256 h=480 writes rows 256-511 then 0-223. The upper bank wraps the same way mod 1024.
    Rect r = decoded();
    if ((r.w == 0) || (r.h == 0)) return 0;  // Xsiz=0 or Ysiz=0: no fill
    r.y %= wrapHeight;
    // The columns wrap at 1024 (SCPH-5501 and 7001: a fill at X=3FFh goes on at X=0, on the same rows).
    const unsigned columns = std::min(r.w, 1024 - r.x);
    const unsigned rows = std::min(r.h, wrapHeight - r.y);
    unsigned n = 0;
    out[n++] = {r.x, r.y, columns, rows};
    if (columns < r.w) out[n++] = {0, r.y, r.w - columns, rows};
    if (rows < r.h) {
        out[n++] = {r.x, 0, columns, r.h - rows};
        if (columns < r.w) out[n++] = {0, 0, r.w - columns, r.h - rows};
    }
    return n;
}

bool PCSX::GPU::FastFill::draw(GPU *gpu) const {
    Rect r[4];
    unsigned n = rects(r);
    if (n == 0) return false;
    FastFill part = *this;
    for (unsigned i = 0; i < n; i++) {
        part.x = r[i].x;
        part.y = r[i].y;
        part.w = r[i].w;
        part.h = r[i].h;
        gpu->write0(&part);
    }
    return n > 1;
}

unsigned PCSX::GPU::TransferRows::spans(unsigned y, unsigned h, Span out[2]) const {
    y &= wrap - 1;
    unsigned n = 0;
    auto add = [&](unsigned from, unsigned to) {
        to = std::min(to, present);
        if (from < to) out[n++] = {from, to - from};
    };
    add(y, std::min(y + h, wrap));
    if (y + h > wrap) add(0, y + h - wrap);
    return n;
}

unsigned PCSX::GPU::TransferRows::count(unsigned y, unsigned h) const {
    Span s[2];
    unsigned total = 0;
    for (unsigned i = 0, n = spans(y, h, s); i < n; i++) total += s[i].h;
    return total;
}

void PCSX::GPU::BlitVramVram::processWrite(Buffer &buf, Logged::Origin origin, uint32_t origvalue, uint32_t length) {
    uint32_t value;
    switch (m_state) {
        case READ_COMMAND:
            m_state = READ_SRC_XY;
            if (buf.isEmpty()) return;
            [[fallthrough]];
        case READ_SRC_XY:
            value = buf.get();
            sX = value & 0xffff;
            sY = value >> 16;
            m_state = READ_DST_XY;
            if (buf.isEmpty()) return;
            [[fallthrough]];
        case READ_DST_XY:
            value = buf.get();
            dX = value & 0xffff;
            dY = value >> 16;
            m_state = READ_HW;
            if (buf.isEmpty()) return;
            [[fallthrough]];
        case READ_HW:
            value = buf.get();
            w = value & 0xffff;
            h = value >> 16;
            m_state = READ_COMMAND;
            m_gpu->m_defaultProcessor.setActive();
            rows = m_gpu->transferRows();
            // Logged with the parameters as sent; the copy runs on the decoded rectangles.
            m_gpu->m_logger->addNode(*this, origin, origvalue, length);
            auto copy = resolved();
            // The copy runs at about 19 + 2.42 * ceil(w / 2) CPU cycles per row, measured on SCPH-1001
            // and SCPH-7001 over w 1..1023, h 1..64 (within 8% from h = 4 up; 1023x511 takes 688k
            // cycles, 7% more than this). Redux copies at once, so only bit 26 waits that long.
            // A copy queued behind one still running starts when that one ends.
            const uint64_t now = g_emulator->m_cpu->m_regs.cycle;
            const uint64_t start = int64_t(m_gpu->m_copyBusyUntil - now) > 0 ? m_gpu->m_copyBusyUntil : now;
            m_gpu->m_copyBusyUntil = start + uint64_t(copy.h) * (228 + 29 * ((copy.w + 1) / 2)) / 12;
            // 50 cycles, 21 per row and 1.26 per pixel.
            if (m_gpu->drawTiming()) m_gpu->addCopyDrawCycles(50 + copy.h * 21 + (copy.w * copy.h * 126) / 100);
            m_gpu->write0(&copy);
            return;
    }
}

PCSX::GPU::BlitVramVram PCSX::GPU::BlitVramVram::resolved() const {
    // Source and destination wrap per pixel: X at 1024, Y through resolveVramY in write0.
    const auto src = decodeTransfer(sX, sY, w, h);
    const auto dst = decodeTransfer(dX, dY, w, h);
    BlitVramVram copy = *this;
    copy.sX = src.x;
    copy.sY = src.y;
    copy.dX = dst.x;
    copy.dY = dst.y;
    copy.w = src.w;
    copy.h = src.h;
    copy.clipped = src.wraps || dst.wraps;
    return copy;
}

void PCSX::GPU::BlitRamVram::writeRow(GPU *gpu, const TransferRows &bank, unsigned row, const uint16_t *src,
                                      unsigned count, PartialUpdateVram mode) {
    const auto a = decoded();
    const unsigned vramY = (a.y + row) & (bank.wrap - 1);
    // Drop writes to an opened-but-unpopulated upper bank (1MB fitment): they hit floating bus and are lost.
    if (vramY >= bank.present) return;
    src += row * m_stride;
    // Columns past 1023 wrap to the start of the same row.
    const unsigned first = std::min(count, 1024 - a.x);
    gpu->uploadVRAM(a.x, vramY, first, 1, src, mode);
    if (first < count) gpu->uploadVRAM(0, vramY, count - first, 1, src + first, mode);
}

// A v2 GPU writes GP0(A0h) data to VRAM one complete row at a time, as each row completes, so an
// upload that never finishes still leaves its complete rows in VRAM. A v0 GPU (SCPH-1000, early
// SCPH-1001) writes every word as it arrives instead; that is not modelled.
void PCSX::GPU::BlitRamVram::landRows(const uint16_t *src, size_t pixels) {
    const auto a = decoded();
    unsigned rows = std::min<size_t>(a.h, pixels / m_stride);
    if (m_rowsLanded == 0) m_landedInBank = false;
    if (m_rowsLanded < rows) m_landedInBank |= m_gpu->vram2MBGateOpen();
    for (; m_rowsLanded < rows; m_rowsLanded++) writeRow(m_gpu, m_gpu->transferRows(), m_rowsLanded, src, a.w);
}

void PCSX::GPU::BlitRamVram::landRowsAgain() {
    const unsigned width = m_rowsLanded ? decoded().w : 0;
    for (unsigned row = 0; row < m_rowsLanded; row++) {
        writeRow(m_gpu, m_gpu->transferRows(), row, reinterpret_cast<const uint16_t *>(m_data.data()), width);
    }
}

void PCSX::GPU::BlitRamVram::reset() {
    m_gpu->m_logger->uploadEnded();
    m_state = READ_COMMAND;
    m_data.clear();
    m_rowsLanded = 0;
}

void PCSX::GPU::BlitRamVram::logPart(unsigned row, unsigned width, unsigned height, uint32_t value) {
    if ((height == 0) || !m_gpu->m_logger->isLogging()) return;
    BlitRamVram part(m_gpu);
    part.x = x;
    part.y = y + row;
    part.w = width;
    part.h = height;
    part.rows = rows;
    part.m_stride = width;
    // The rows follow each other without padding, and the last word is filled up.
    std::string pixels = m_data.substr(size_t(row) * m_stride * 2, size_t(width) * height * 2);
    pixels.resize((pixels.size() + 3) & ~size_t(3));
    part.data.acquire(std::move(pixels));
    m_gpu->m_logger->addNode(part, Logged::Origin::CTRLWRITE, value, 1);
}

void PCSX::GPU::BlitRamVram::endEarly(uint32_t value, bool writeHeldRow) {
    if (m_state != READ_PIXELS) return;
    const uint16_t *src = reinterpret_cast<const uint16_t *>(m_data.data());
    size_t pixels = m_data.size() / 2;
    logPart(0, m_stride, m_rowsLanded, value);
    if (!writeHeldRow) return;
    const auto a = decoded();
    size_t held = pixels - size_t(m_rowsLanded) * m_stride;
    // A row starting in the upper halfword of a word that ended the previous row keeps that lone
    // halfword until the next word arrives; GP1(01h) does not write it.
    if (held < 2) return;
    // Logged first: a frame that starts with it starts from the VRAM before it.
    logPart(m_rowsLanded, held, 1, value);
    writeRow(m_gpu, m_gpu->transferRows(), m_rowsLanded, src, held);
}

void PCSX::GPU::BlitRamVram::processWrite(Buffer &buf, Logged::Origin origin, uint32_t origvalue, uint32_t length) {
    uint32_t value;
    size_t size = (m_stride * decoded().h + 1) / 2;
    bool done = false;
    switch (m_state) {
        case READ_COMMAND:
            m_state = READ_XY;
            if (buf.isEmpty()) return;
            [[fallthrough]];
        case READ_XY:
            value = buf.get();
            x = value & 0xffff;
            y = value >> 16;
            m_state = READ_HW;
            if (buf.isEmpty()) return;
            [[fallthrough]];
        case READ_HW:
            value = buf.get();
            w = value & 0xffff;
            h = value >> 16;
            // The node keeps x, y, w, h as sent; decoded() applies psx-spx "Masking for COPY
            // Commands": the GPU transfers Xsiz_eff = ((Xsiz-1) AND 3FFh)+1 columns (1..1024) and
            // Ysiz_eff = ((Ysiz-1) AND 1FFh)+1 rows (1..512). Inputs outside
            // those ranges wrap, so the FIFO handshake (and the destination
            // row loop) must use the effective counts. Using the raw value
            // desyncs the transfer: too few words sent stalls the GPU forever
            // waiting for the rest, too many corrupts the command stream.
            rows = m_gpu->transferRows();
            m_stride = decoded().w;
            size = (m_stride * decoded().h + 1) / 2;
            m_rowsLanded = 0;
            m_data.clear();
            m_data.reserve(size * 4);
            m_state = READ_PIXELS;
            if (buf.isEmpty()) return;
            [[fallthrough]];
        case READ_PIXELS:
            if ((buf.size() >= size) && (m_data.empty())) {
                data.borrow(buf.data(), size * 4);
                buf.consume(size);
                done = true;
            } else {
                size_t toConsume = std::min(buf.size(), size - m_data.size() / 4);
                m_data.append(reinterpret_cast<const char *>(buf.data()), toConsume * 4);
                done = m_data.size() == size * 4;
                buf.consume(toConsume);
                if (done) {
                    data.acquire(std::move(m_data));
                    m_data.clear();
                } else {
                    if ((m_rowsLanded == 0) && (m_data.size() / 2 >= m_stride)) m_gpu->m_logger->uploadSplit();
                    landRows(reinterpret_cast<const uint16_t *>(m_data.data()), m_data.size() / 2);
                }
            }
            break;
    }
    if (done) {
        m_state = READ_COMMAND;
        m_gpu->m_defaultProcessor.setActive();
        m_gpu->m_logger->addNode(*this, origin, origvalue, length);
        m_gpu->m_logger->uploadEnded();
        landRows(data.data<uint16_t>(), size_t(m_stride) * decoded().h);
        m_rowsLanded = 0;
    }
}

void PCSX::GPU::BlitRamVram::execute(GPU *gpu) {
    const uint16_t *src = data.data<uint16_t>();
    const auto a = decoded();
    // The gate may have moved since the upload.
    for (unsigned row = 0; row < a.h; row++) writeRow(gpu, rows, row, src, a.w, PartialUpdateVram::Asynchronous);
}

void PCSX::GPU::BlitVramRam::processWrite(Buffer &buf, Logged::Origin origin, uint32_t origvalue, uint32_t length) {
    uint32_t value;
    switch (m_state) {
        case READ_COMMAND:
            m_gpu->m_readFifo->reset();
            m_gpu->m_readLatchPending = false;
            m_state = READ_XY;
            if (buf.isEmpty()) return;
            [[fallthrough]];
        case READ_XY:
            value = buf.get();
            x = value & 0xffff;
            y = value >> 16;
            m_state = READ_HW;
            if (buf.isEmpty()) return;
            [[fallthrough]];
        case READ_HW:
            value = buf.get();
            w = value & 0xffff;
            h = value >> 16;
            m_state = READ_COMMAND;
            m_gpu->m_defaultProcessor.setActive();
            rows = m_gpu->transferRows();
            // Logged with the parameters as sent; the readback below runs on the decoded rectangle.
            m_gpu->m_logger->addNode(*this, origin, origvalue, length);
            const auto area = decoded();
            const unsigned x = area.x, y = area.y, w = area.w, h = area.h;
            // The read's words are copied now: on silicon a VRAM write issued before the CPU has read
            // them all waits for the read to drain, so the read never returns the new data.
            const Slice vram = m_gpu->peekVRAM();
            // Silicon: a read of two words or more leaves its first word in GPUREAD once drained.
            // A one-word read leaves an older word there instead, which is not modelled.
            uint8_t first[4];
            unsigned firstLen = 0;
            auto push = [&](Slice &&slice) {
                auto take = std::min<size_t>(4 - firstLen, slice.size());
                memcpy(first + firstLen, slice.data<uint8_t>(), take);
                firstLen += take;
                m_gpu->m_readFifo->pushSlice(std::move(slice));
            };
            for (auto l = y; l < y + h; l++) {
                Slice slice;
                if (m_gpu->vramOpenBus(l)) {
                    // Not every backend keeps the unpopulated bank prefilled, so
                    // produce the floating-bus words here.
                    static const std::array<uint16_t, 1024> openBus = [] {
                        std::array<uint16_t, 1024> a;
                        a.fill(kVramOpenBusValue);
                        return a;
                    }();
                    slice.borrow(openBus.data(), w * 2);
                    push(std::move(slice));
                    continue;
                }
                // Columns past 1023 wrap to the start of the same row.
                const size_t row = size_t(m_gpu->resolveVramY(l)) * 1024;
                const unsigned cols = std::min(w, 1024 - x);
                slice.copy(vram.data<uint8_t>() + (row + x) * 2, cols * 2);
                push(std::move(slice));
                if (cols < w) {
                    Slice rest;
                    rest.copy(vram.data<uint8_t>() + row * 2, (w - cols) * 2);
                    push(std::move(rest));
                }
            }
            // An odd pixel count still ends on a whole GPUREAD word. Its upper halfword is the next
            // pixel of the last row, at column (x + w) & 1023 (SCPH-1001, gpu-transfer-edges and
            // gpu-transfer-ffff).
            if ((w * h) & 1) {
                const unsigned l = y + h - 1;
                Slice pad;
                if (m_gpu->vramOpenBus(l)) {
                    const uint16_t openBus = kVramOpenBusValue;
                    pad.copy(&openBus, sizeof(openBus));
                } else {
                    const size_t at = size_t(m_gpu->resolveVramY(l)) * 1024 + ((x + w) & c_Coord10Mask);
                    pad.copy(vram.data<uint8_t>() + at * 2, 2);
                }
                push(std::move(pad));
            }
            if (w * h >= 3) {
                memcpy(&m_gpu->m_readLatchNext, first, 4);
                m_gpu->m_readLatchPending = true;
            }
            return;
    }
}

PCSX::GPU::TPage::TPage(uint32_t value) {
    raw = value;
    tx = value & 0x0f;
    blendFunction = magic_enum::enum_cast<BlendFunction>((value >> 5) & 3).value();
    auto depth = (value >> 7) & 3;
    texDepth = magic_enum::enum_cast<TexDepth>(depth == 3 ? 2 : depth).value();
    dither = (value >> 9) & 1;
    drawToDisplay = (value >> 10) & 1;
    xflip = (value >> 12) & 1;
    yflip = (value >> 13) & 1;
    // Texture-page Y base. Retail uses a single bit (bit 4 -> page row 0 or
    // 256). With a 2MB bank fitted, bit 11 - the historical, inert "texture
    // disable" bit - becomes the high bit of a 2-bit page selector, so the base
    // can be 0/256/512/768 and texture pages can live in the upper bank. On 1MB
    // that bit stays the (unused) texDisable flag and ty stays a single bit.
    if (g_emulator->settings.get<Emulator::Setting2MBVRAM>().value) {
        ty = ((value >> 4) & 1) | (((value >> 11) & 1) << 1);
        texDisable = false;
    } else {
        ty = (value >> 4) & 1;
        texDisable = (value >> 11) & 1;
    }
}

PCSX::GPU::DrawEnvironment PCSX::GPU::drawEnvironment() const {
    // A textured primitive sets the texture page as well, so it comes from the decoder, not GP0(E1h).
    DrawEnvironment env = {m_lastTPage.raw & c_PacketInfoMask, m_envRaw[2] & c_PacketInfoMask,
                           m_envRaw[3] & c_PacketInfoMask,     m_envRaw[4] & c_PacketInfoMask,
                           m_envRaw[5] & c_PacketInfoMask,     m_envRaw[6] & c_PacketInfoMask};
    for (unsigned i = 0; i < 6; i++) env.display[i] = m_statusControl[DrawEnvironment::c_displayCommands[i]];
    env.bankOpen = m_vram2MBGateOpen;
    env.irq1 = m_irq1Flag;
    return env;
}

void PCSX::GPU::restoreDrawEnvironment(const DrawEnvironment &env) {
    TPage tpage(env.tpage);
    write0(&tpage);
    TWindow twindow(env.twindow);
    write0(&twindow);
    DrawingAreaStart start(env.areaStart);
    write0(&start);
    DrawingAreaEnd end(env.areaEnd);
    write0(&end);
    DrawingOffset offset(env.offset);
    write0(&offset);
    MaskBit mask(env.mask);
    write0(&mask);
}

void PCSX::GPU::endReplay(const DrawEnvironment &live, bool display) {
    restoreDrawEnvironment(live);
    setReplayDisplayMode(live.displayMode());
    if (display) {
        CtrlDisplayEnable enable(live.display[0]);
        write1(&enable);
        CtrlDisplayMode mode(live.display[1]);
        write1(&mode);
        CtrlHorizontalDisplayRange horizontal(live.display[2]);
        write1(&horizontal);
        CtrlVerticalDisplayRange vertical(live.display[3]);
        write1(&vertical);
        CtrlDisplayStart start(live.display[4]);
        write1(&start);
    }
    m_irq1Flag = live.irq1;
    m_blitRamVram.landRowsAgain();
}

PCSX::GPU::TWindow::TWindow(uint32_t value) {
    x = value & c_TWindowFieldMask;
    y = (value >> 5) & c_TWindowFieldMask;
    w = (value >> 10) & c_TWindowFieldMask;
    h = (value >> 15) & c_TWindowFieldMask;

    raw = value;
}

PCSX::GPU::DrawingAreaStart::DrawingAreaStart(uint32_t value) {
    x = value & c_Coord10Mask;
    // Decode the full 10-bit Y the command carries (bit 19 is the upper-bank
    // bit). The gate/fitment semantics are applied downstream via resolveVramY,
    // not baked in here; on retail this bit is 0 so the value is unchanged.
    y = (value >> c_DrawingAreaYShift) & c_Coord10Mask;

    raw = value;
}

PCSX::GPU::DrawingAreaEnd::DrawingAreaEnd(uint32_t value) {
    x = value & c_Coord10Mask;
    y = (value >> c_DrawingAreaYShift) & c_Coord10Mask;

    raw = value;
}

PCSX::GPU::DrawingOffset::DrawingOffset(uint32_t value) {
    int ux = value & c_Coord11Mask;
    int uy = (value >> c_DrawingOffsetYShift) & c_Coord11Mask;
    x = signExtend<int, 11>(ux);
    y = signExtend<int, 11>(uy);

    raw = value;
}

PCSX::GPU::MaskBit::MaskBit(uint32_t value) {
    set = value & 1;
    check = (value >> 1) & 1;

    raw = value;
}

void PCSX::GPU::write0(BlitVramVram *prim) {
    const unsigned sX = prim->sX;
    const unsigned sY = prim->sY;
    const unsigned dX = prim->dX;
    const unsigned dY = prim->dY;
    const unsigned w = prim->w;
    const unsigned h = prim->h;
    if ((w == 0) || (h == 0)) return;

    // Every pixel wraps: X at 1024, and source and destination rows through resolveVramY
    // (mod 1024 with the bank gate open, as measured on 573 silicon by transfer-wrap-y). The
    // source is snapshotted first so an overlapping copy stays correct. Destination rows on an
    // unpopulated upper bank (open bus on a 1MB fitment) are dropped; source reads there land
    // on the 0xFFFF prefill.
    auto inSlice = getVRAM();
    const uint16_t *vram = inSlice.data<uint16_t>();
    std::vector<uint16_t> rect((size_t)h * w);
    for (unsigned l = 0; l < h; l++) {
        const uint16_t *row = vram + (size_t)resolveVramY(sY + l) * 1024;
        for (unsigned i = 0; i < w; i++) rect[(size_t)l * w + i] = row[(sX + i) & c_Coord10Mask];
    }
    const unsigned first = std::min(w, 1024 - dX);
    for (unsigned l = 0; l < h; l++) {
        if (vramOpenBus(dY + l)) continue;
        const unsigned y = resolveVramY(dY + l);
        const uint16_t *src = rect.data() + (size_t)l * w;
        partialUpdateVRAM(dX, y, first, 1, src, PartialUpdateVram::Synchronous);
        if (first < w) partialUpdateVRAM(0, y, w - first, 1, src + first, PartialUpdateVram::Synchronous);
    }
}

// These technically belong to gpulogger.cc, but due to the template instanciation, they need to be here

void PCSX::GPU::Logged::drawColorBox(uint32_t color, unsigned itemIndex, unsigned colorIndex,
                                     const DrawLogSettings &settings) {
    auto R = (color >> 0) & 0xff;
    auto G = (color >> 8) & 0xff;
    auto B = (color >> 16) & 0xff;
    ImGui::ColorButton(fmt::format("##ColorBox%i%i", itemIndex, colorIndex).c_str(),
                       ImVec4{R / 255.0f, G / 255.0f, B / 255.0f, 1.0f}, ImGuiColorEditFlags_NoAlpha);

    switch (settings.colorFormat) {
        case DrawLogSettings::ColorFormat::None:
            break;
        case DrawLogSettings::ColorFormat::Expanded:
            ImGui::SameLine();
            ImGui::Text(" R: %i, G: %i, B: %i", R, G, B);
            break;
        case DrawLogSettings::ColorFormat::HTML: {
            ImGui::SameLine();
            ImGui::TextUnformatted(" ");
            ImGui::SameLine();
            std::string label = fmt::format("#{:02X}{:02X}{:02X}###ColorBox%i%i", R, G, B, itemIndex, colorIndex);
            if (ImGui::Button(label.c_str())) {
                ImGui::SetClipboardText(fmt::format("{:02X}{:02X}{:02X}", R, G, B).c_str());
            }
        } break;
    }
}

void PCSX::GPU::Logged::editColor(Overlay &overlay, unsigned i, uint32_t current) {
    // The colour word is 0x00BBGGRR.
    const uint32_t color = overlay.colors[i].value_or(current);
    float rgb[3] = {float(color & 0xff) / 255.0f, float((color >> 8) & 0xff) / 255.0f,
                    float((color >> 16) & 0xff) / 255.0f};
    if (ImGui::ColorEdit3(_("Color"), rgb)) {
        auto channel = [](float c) { return uint32_t(std::clamp(c, 0.0f, 1.0f) * 255.0f + 0.5f); };
        overlay.colors[i] = channel(rgb[0]) | (channel(rgb[1]) << 8) | (channel(rgb[2]) << 16);
    }
}

void PCSX::GPU::Logged::editXY(Overlay &overlay, unsigned i, int currentX, int currentY) {
    int x = overlay.x[i].value_or(currentX);
    int y = overlay.y[i].value_or(currentY);
    // A GP0 vertex carries a signed 11-bit coordinate, so an edit cannot leave that range.
    if (ImGui::InputInt("X", &x)) overlay.x[i] = std::clamp(x, -1024, 1023);
    if (ImGui::InputInt("Y", &y)) overlay.y[i] = std::clamp(y, -1024, 1023);
}

void PCSX::GPU::Logged::editBlendFunction(Overlay &overlay, BlendFunction current) {
    const char *names[] = {_("50% Back + 50% Front"), _("100% Back + 100% Front"), _("100% Back - 100% Front"),
                           _("100% Back + 25% Front")};
    int function = int(overlay.blendFunction.value_or(current));
    if (ImGui::Combo(_("Blending"), &function, names, 4)) overlay.blendFunction = BlendFunction(function);
}

// The type edits store a value only while it differs from the logged one, so setting it back is a revert.
void PCSX::GPU::Logged::editBlend(Overlay &overlay, Blend current) {
    bool semi = overlay.blend.value_or(current) == Blend::Semi;
    if (ImGui::Checkbox(_("Semi-transparent"), &semi)) {
        const Blend edited = semi ? Blend::Semi : Blend::Off;
        if (edited == current) {
            overlay.blend.reset();
        } else {
            overlay.blend = edited;
        }
    }
}

void PCSX::GPU::Logged::editShading(Overlay &overlay, Shading current) {
    bool gouraud = overlay.shading.value_or(current) == Shading::Gouraud;
    if (ImGui::Checkbox(_("Gouraud shading"), &gouraud)) {
        const Shading edited = gouraud ? Shading::Gouraud : Shading::Flat;
        if (edited == current) {
            overlay.shading.reset();
        } else {
            overlay.shading = edited;
        }
    }
}

void PCSX::GPU::Logged::editTexture(Overlay &overlay) {
    bool on = overlay.textured != Textured::No;
    if (ImGui::Checkbox(_("Texture"), &on)) {
        if (on) {
            overlay.textured.reset();
            overlay.doubleColors = false;
        } else {
            overlay.textured = Textured::No;
        }
    }
    if (on) return;
    ImGui::Checkbox(_("Double the colours"), &overlay.doubleColors);
    ImGuiHelpers::ShowHelpMarker(
        _("A textured colour of 0x80 is full brightness, while an untextured colour is drawn as is. Without "
          "doubling, the colours of a node drawn without its texture show at half brightness. Untextured "
          "semi-transparency takes its blend mode from the draw mode (GP0(E1h)), not from the node."));
}

void PCSX::GPU::Logged::editModulation(Overlay &overlay, Modulation current) {
    bool raw = overlay.modulation.value_or(current) == Modulation::Off;
    if (ImGui::Checkbox(_("Raw texture"), &raw)) {
        const Modulation edited = raw ? Modulation::Off : Modulation::On;
        if (edited == current) {
            overlay.modulation.reset();
        } else {
            overlay.modulation = edited;
        }
    }
}

template <PCSX::GPU::Shading shading, PCSX::GPU::Shape shape, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend,
          PCSX::GPU::Modulation modulation>
void PCSX::GPU::Poly<shading, shape, textured, blend, modulation>::drawLogNode(unsigned itemIndex,
                                                                               const DrawLogSettings &settings) {
    if constexpr ((textured == Textured::No) || (modulation == Modulation::On)) {
        if constexpr (shading == Shading::Flat) {
            ImGui::TextUnformatted(_("Shading: Flat"));
            drawColorBox(colors[0], itemIndex, 0, settings);
        } else if constexpr (shading == Shading::Gouraud) {
            ImGui::TextUnformatted(_("Shading: Gouraud"));
        }
    }
    if constexpr (textured == Textured::Yes) {
        ImGui::TextUnformatted(_("Textured"));
    }
    if constexpr (blend == Blend::Semi) {
        ImGui::TextUnformatted(_("Semi-transparency blending"));
    }
    if constexpr (textured == Textured::Yes) {
        ImGui::Separator();
        tpage.drawLogNodeCommon();
        if (tpage.texDepth != TexDepth::Tex16Bits) {
            std::string label = fmt::format("  ClutX: {}, ClutY: {}", clutX(), clutY());
            if (ImGui::Button(label.c_str())) {
                g_system->m_eventBus->signal(Events::GUI::SelectClut{clutX(), clutY()});
            }
        }
    }
    int minX = 2048, minY = 1024, maxX = -1024, maxY = -512;
    int minU = 2048, minV = 1024, maxU = -1024, maxV = -512;
    for (unsigned i = 0; i < count; i++) {
        ImGui::PushID(i);
        ImGui::Separator();
        ImGui::Text(_("Vertex %i"), i);
        ImGui::Text("  X: %i + %i = %i, Y: %i + %i = %i", x[i], offset.x, x[i] + offset.x, y[i], offset.y,
                    y[i] + offset.y);
        minX = std::min(minX, x[i] + offset.x);
        minY = std::min(minY, y[i] + offset.y);
        maxX = std::max(maxX, x[i] + offset.x);
        maxY = std::max(maxY, y[i] + offset.y);
        if constexpr ((shading == Shading::Gouraud) && ((textured == Textured::No) || (modulation == Modulation::On))) {
            drawColorBox(colors[i], itemIndex, i, settings);
        }
        if constexpr (textured == Textured::Yes) {
            unsigned tx = tpage.tx * 64;
            unsigned ty = tpage.ty * 256;
            unsigned shift = tpage.texDepth == TexDepth::Tex4Bits ? 2 : tpage.texDepth == TexDepth::Tex8Bits ? 1 : 0;
            ImGui::Text("  U: %i >> %i + %i = %i, V: %i + %i = %i", u[i], shift, tx, (u[i] >> shift) + tx, v[i], ty,
                        v[i] + ty);
            minU = std::min(minU, int(u[i] >> shift));
            minV = std::min(minV, int(v[i]));
            maxU = std::max(maxU, int(u[i] >> shift));
            maxV = std::max(maxV, int(v[i]));
        }
        ImGui::PopID();
    }
    ImGui::Separator();
    std::string label = fmt::format(f_("Go to primitive##{}"), itemIndex);
    if (ImGui::Button(label.c_str())) {
        g_system->m_eventBus->signal(Events::GUI::VRAMFocus{minX, minY, maxX, maxY});
    }
    if constexpr (textured == Textured::Yes) {
        unsigned tx = tpage.tx * 64;
        unsigned ty = tpage.ty * 256;
        ImGui::SameLine();
        std::string label = fmt::format(f_("Go to texture##{}"), itemIndex);
        if (ImGui::Button(label.c_str())) {
            const auto mode = tpage.texDepth == TexDepth::Tex16Bits  ? Events::GUI::VRAM_16BITS
                              : tpage.texDepth == TexDepth::Tex8Bits ? Events::GUI::VRAM_8BITS
                                                                     : Events::GUI::VRAM_4BITS;
            g_system->m_eventBus->signal(Events::GUI::SelectClut{clutX(), clutY()});
            g_system->m_eventBus->signal(
                Events::GUI::VRAMFocus{int(minU + tx), int(minV + ty), int(maxU + tx), int(maxV + ty), mode});
        }
        if (tpage.texDepth != TexDepth::Tex16Bits) {
            ImGui::SameLine();
            std::string label = fmt::format(f_("Go to CLUT##{}"), itemIndex);
            if (ImGui::Button(label.c_str())) {
                int depth = tpage.texDepth == TexDepth::Tex4Bits ? 16 : 256;
                g_system->m_eventBus->signal(
                    Events::GUI::VRAMFocus{int(clutX()), int(clutY()), int(clutX() + depth), int(clutY() + 1)});
            }
        }
    }
}

template <PCSX::GPU::Shading shading, PCSX::GPU::Shape shape, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend,
          PCSX::GPU::Modulation modulation>
void PCSX::GPU::Poly<shading, shape, textured, blend, modulation>::drawEditor(Overlay &overlay) {
    // A flat polygon made Gouraud starts every vertex at the flat colour.
    const uint32_t flat = overlay.colors[0].value_or(baseColor(0, overlay));
    for (unsigned i = 0; i < count; i++) {
        ImGui::PushID(i);
        ImGui::Separator();
        ImGui::Text(_("Vertex %i"), i);
        if (colorEditable(i, &overlay)) {
            editColor(overlay, i, shading == Shading::Flat ? flat : baseColor(i, overlay));
        }
        editXY(overlay, i, x[i], y[i]);
        ImGui::PopID();
    }
    ImGui::Separator();
    editShading(overlay, shading);
    editBlend(overlay, blend);
    if constexpr (textured == Textured::Yes) {
        editTexture(overlay);
        if (overlay.textured != Textured::No) {
            editModulation(overlay, modulation);
            editBlendFunction(overlay, tpage.blendFunction);
        }
    }
}

template <PCSX::GPU::Shading shading, PCSX::GPU::LineType lineType, PCSX::GPU::Blend blend>
void PCSX::GPU::Line<shading, lineType, blend>::drawLogNode(unsigned itemIndex, const DrawLogSettings &settings) {
    int minX = x[0], minY = y[0], maxX = x[0], maxY = y[0];
    if constexpr (shading == Shading::Flat) {
        ImGui::TextUnformatted(_("Shading: Flat"));
        drawColorBox(colors[0], itemIndex, 0, settings);
    } else if constexpr (shading == Shading::Gouraud) {
        ImGui::TextUnformatted(_("Shading: Gouraud"));
    }
    if constexpr (blend == Blend::Semi) {
        ImGui::TextUnformatted(_("Semi-transparency blending"));
    }
    for (unsigned i = 1; i < colors.size(); i++) {
        ImGui::PushID(i);
        ImGui::Separator();
        if constexpr (lineType == LineType::Poly) {
            ImGui::Text(_("Line %i"), i);
        }
        ImGui::Text("  X0: %i + %i = %i, Y0: %i + %i = %i", x[i - 1], offset.x, x[i - 1] + offset.x, y[i - 1], offset.y,
                    y[i - 1] + offset.y);
        if constexpr (shading == Shading::Gouraud) {
            drawColorBox(colors[i - 1], itemIndex, i * 2, settings);
        }
        ImGui::Text("  X1: %i + %i = %i, Y1: %i + %i = %i", x[i], offset.x, x[i] + offset.x, y[i], offset.y,
                    y[i] + offset.y);
        if constexpr (shading == Shading::Gouraud) {
            drawColorBox(colors[i], itemIndex, i * 2 + 1, settings);
        }
        minX = std::min(minX, x[i] + offset.x);
        minY = std::min(minY, y[i] + offset.y);
        maxX = std::max(maxX, x[i] + offset.x);
        maxY = std::max(maxY, y[i] + offset.y);
        ImGui::PopID();
    }
    ImGui::Separator();
    std::string label = fmt::format(f_("Go to primitive##{}"), itemIndex);
    if (ImGui::Button(label.c_str())) {
        g_system->m_eventBus->signal(Events::GUI::VRAMFocus{minX, minY, maxX, maxY});
    }
}

template <PCSX::GPU::Shading shading, PCSX::GPU::LineType lineType, PCSX::GPU::Blend blend>
void PCSX::GPU::Line<shading, lineType, blend>::drawEditor(Overlay &overlay) {
    // A flat line made Gouraud starts every vertex at the flat colour.
    const uint32_t flat = overlay.colors[0].value_or(colors[0]);
    for (unsigned i = 0; i < editableCount(); i++) {
        ImGui::PushID(i);
        ImGui::Separator();
        ImGui::Text(_("Vertex %i"), i);
        if (colorEditable(i, &overlay)) editColor(overlay, i, shading == Shading::Flat ? flat : colors[i]);
        editXY(overlay, i, x[i], y[i]);
        ImGui::PopID();
    }
    ImGui::Separator();
    editShading(overlay, shading);
    editBlend(overlay, blend);
}

template <PCSX::GPU::Size size, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend, PCSX::GPU::Modulation modulation>
void PCSX::GPU::Rect<size, textured, blend, modulation>::drawLogNode(unsigned itemIndex,
                                                                     const DrawLogSettings &settings) {
    ImGui::Text("  X0: %i + %i = %i, Y0: %i + %i = %i", x, offset.x, x + offset.x, y, offset.y, y + offset.y);
    ImGui::Text("  X1: %i + %i = %i, Y1: %i + %i = %i", x + w, offset.x, x + w + offset.x, y + h, offset.y,
                y + h + offset.y);
    ImGui::Text("  W: %i, H: %i", w, h);
    if constexpr ((textured == Textured::No) || (modulation == Modulation::On)) {
        drawColorBox(color, itemIndex, 0, settings);
    }
    if constexpr (blend == Blend::Semi) {
        ImGui::TextUnformatted(_("Semi-transparency blending"));
    }
    if constexpr (textured == Textured::Yes) {
        unsigned tx = tpage.tx * 64;
        unsigned ty = tpage.ty * 256;
        unsigned shift = tpage.texDepth == TexDepth::Tex4Bits ? 2 : tpage.texDepth == TexDepth::Tex8Bits ? 1 : 0;
        ImGui::Text("  U: %i >> %i + %i = %i, V: %i + %i = %i", u, shift, tx, (u >> shift) + tx, v, ty, v + ty);
        std::string label = fmt::format("  ClutX: {}, ClutY: {}", clutX(), clutY());
        if (ImGui::Button(label.c_str())) {
            g_system->m_eventBus->signal(Events::GUI::SelectClut{clutX(), clutY()});
        }
    }
    ImGui::Separator();
    std::string label = fmt::format(f_("Go to primitive##{}"), itemIndex);
    if (ImGui::Button(label.c_str())) {
        g_system->m_eventBus->signal(
            Events::GUI::VRAMFocus{x + offset.x, y + offset.y, x + w + offset.x, y + h + offset.y});
    }
    if constexpr (textured == Textured::Yes) {
        unsigned tx = tpage.tx * 64;
        unsigned ty = tpage.ty * 256;
        unsigned shift = tpage.texDepth == TexDepth::Tex4Bits ? 2 : tpage.texDepth == TexDepth::Tex8Bits ? 1 : 0;
        ImGui::SameLine();
        std::string label = fmt::format(f_("Go to texture##{}"), itemIndex);
        if (ImGui::Button(label.c_str())) {
            const auto mode = tpage.texDepth == TexDepth::Tex16Bits  ? Events::GUI::VRAM_16BITS
                              : tpage.texDepth == TexDepth::Tex8Bits ? Events::GUI::VRAM_8BITS
                                                                     : Events::GUI::VRAM_4BITS;
            g_system->m_eventBus->signal(Events::GUI::SelectClut{clutX(), clutY()});
            g_system->m_eventBus->signal(Events::GUI::VRAMFocus{int((u >> shift) + tx), int(v + ty),
                                                                int(((u + w) >> shift) + tx), int(v + h + ty), mode});
        }
        if (tpage.texDepth != TexDepth::Tex16Bits) {
            ImGui::SameLine();
            std::string label = fmt::format(f_("Go to CLUT##{}"), itemIndex);
            if (ImGui::Button(label.c_str())) {
                g_system->m_eventBus->signal(
                    Events::GUI::VRAMFocus{int(clutX()), int(clutY()), int(clutX() + 256), int(clutY() + 1)});
            }
        }
    }
}

template <PCSX::GPU::Size size, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend, PCSX::GPU::Modulation modulation>
void PCSX::GPU::Rect<size, textured, blend, modulation>::drawEditor(Overlay &overlay) {
    // A textured rectangle without modulation has no colour field, and starts neutral with the texture off.
    uint32_t current = 0x808080;
    if constexpr ((textured == Textured::No) || (modulation == Modulation::On)) current = color;
    if (colorEditable(0, &overlay)) editColor(overlay, 0, current);
    editXY(overlay, 0, x, y);
    ImGui::Separator();
    editBlend(overlay, blend);
    if constexpr (textured == Textured::Yes) editTexture(overlay);
}

static float triangleArea(float x1, float x2, float x3, float y1, float y2, float y3) {
    float adx = x1 - x2;
    float ady = y1 - y2;
    float bdx = x1 - x3;
    float bdy = y1 - y3;
    float cdx = x2 - x3;
    float cdy = y2 - y3;
    float a = sqrtf(adx * adx + ady * ady);
    float b = sqrtf(bdx * bdx + bdy * bdy);
    float c = sqrtf(cdx * cdx + cdy * cdy);
    float s = (a + b + c) / 2;
    return sqrtf(s * (s - a) * (s - b) * (s - c));
}

template <PCSX::GPU::Shading shading, PCSX::GPU::Shape shape, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend,
          PCSX::GPU::Modulation modulation>
void PCSX::GPU::Poly<shading, shape, textured, blend, modulation>::generateStatsInfo() {
    float pixelArea = 0.0f;
    float textureArea = 0.0f;
    unsigned triangles = 0;

    forEachDrawnTriangle([&](unsigned a, unsigned b, unsigned c) {
        triangles++;
        pixelArea += triangleArea(x[a], x[b], x[c], y[a], y[b], y[c]);
        if constexpr (textured == Textured::Yes) {
            unsigned shift = tpage.texDepth == TexDepth::Tex4Bits ? 2 : tpage.texDepth == TexDepth::Tex8Bits ? 1 : 0;
            textureArea += triangleArea(u[a] >> shift, u[b] >> shift, u[c] >> shift, v[a], v[b], v[c]);
        }
    });

    if constexpr (textured == Textured::Yes) {
        stats.texturedTriangles = triangles;
    } else {
        stats.triangles = triangles;
    }
    stats.pixelWrites = pixelArea;
    if constexpr (blend == Blend::Semi) {
        stats.pixelReads = pixelArea;
    }
    stats.texelReads = textureArea;
}

template <PCSX::GPU::Shading shading, PCSX::GPU::LineType lineType, PCSX::GPU::Blend blend>
void PCSX::GPU::Line<shading, lineType, blend>::generateStatsInfo() {
    unsigned pixels = 0;
    for (unsigned i = 1; i < colors.size(); i++) {
        if (lineOverLimit(x[i - 1], y[i - 1], x[i], y[i])) continue;
        auto dx = std::abs(x[i] - x[i - 1]);
        auto dy = std::abs(y[i] - y[i - 1]);
        if (dx > dy) {
            pixels += dx;
        } else {
            pixels += dy;
        }
    }

    stats.pixelWrites += pixels;
    if constexpr (blend == Blend::Semi) {
        stats.pixelReads += pixels;
    }
}

template <PCSX::GPU::Shading shading, PCSX::GPU::Shape shape, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend,
          PCSX::GPU::Modulation modulation>
void PCSX::GPU::Poly<shading, shape, textured, blend, modulation>::cumulateStats(GPUStats *accum) {
    *accum += stats;
}

template <PCSX::GPU::Shading shading, PCSX::GPU::LineType lineType, PCSX::GPU::Blend blend>
void PCSX::GPU::Line<shading, lineType, blend>::cumulateStats(GPUStats *accum) {
    *accum += stats;
}

template <PCSX::GPU::Size size, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend, PCSX::GPU::Modulation modulation>
void PCSX::GPU::Rect<size, textured, blend, modulation>::cumulateStats(GPUStats *stats) {
    if (drawsNothing()) return;
    auto s = drawnHeight() * drawnWidth();
    stats->pixelWrites += s;
    if constexpr (textured == Textured::Yes) {
        unsigned shift = tpage.texDepth == TexDepth::Tex4Bits ? 2 : tpage.texDepth == TexDepth::Tex8Bits ? 1 : 0;
        stats->texelReads += s >> shift;
        stats->sprites++;
    } else {
        stats->rectangles++;
    }
    if constexpr (blend == Blend::Semi) {
        stats->pixelReads += s;
    }
}

// The GPU does not wrap the vertex plus drawing offset sum. It wraps the pixel address modulo 2048 on both axes
// before the drawing-area clip (gpu-raster-phase23 W0..W5), so a primitive reaching below -1024 also covers the
// same pixels shifted by 2048. The logger emits that copy too, or its picture of what a primitive touched is not
// what was drawn.
static inline int wrapCoord(int v, int off) { return v + off; }

static void addWrapped(const PCSX::GPU::Logged::AddTri &add, PCSX::OpenGL::ivec2 a, PCSX::OpenGL::ivec2 b,
                       PCSX::OpenGL::ivec2 c) {
    const bool wrapX = std::min({a.x(), b.x(), c.x()}) < -1024;
    const bool wrapY = std::min({a.y(), b.y(), c.y()}) < -1024;
    auto shifted = [&](int dx, int dy) {
        add(PCSX::OpenGL::ivec2(a.x() + dx, a.y() + dy), PCSX::OpenGL::ivec2(b.x() + dx, b.y() + dy),
            PCSX::OpenGL::ivec2(c.x() + dx, c.y() + dy));
    };
    shifted(0, 0);
    if (wrapX) shifted(2048, 0);
    if (wrapY) shifted(0, 2048);
    if (wrapX && wrapY) shifted(2048, 2048);
}

template <PCSX::GPU::Shading shading, PCSX::GPU::Shape shape, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend,
          PCSX::GPU::Modulation modulation>
void PCSX::GPU::Poly<shading, shape, textured, blend, modulation>::getVertices(AddTri &&add, PixelOp op) {
    if (drawnVertices().empty()) return;
    auto addDrawn = [&]() {
        forEachDrawnTriangle([&](unsigned a, unsigned b, unsigned c) {
            addWrapped(add, {wrapCoord(x[a], offset.x), wrapCoord(y[a], offset.y)},
                       {wrapCoord(x[b], offset.x), wrapCoord(y[b], offset.y)},
                       {wrapCoord(x[c], offset.x), wrapCoord(y[c], offset.y)});
        });
    };
    if (op == PixelOp::WRITE) {
        addDrawn();
    } else if (op == PixelOp::READ) {
        if constexpr (blend == Blend::Semi) addDrawn();
        if constexpr (textured == Textured::Yes) {
            unsigned tx = tpage.tx * 64;
            unsigned ty = tpage.ty * 256;
            unsigned shift = tpage.texDepth == TexDepth::Tex4Bits ? 2 : tpage.texDepth == TexDepth::Tex8Bits ? 1 : 0;
            forEachDrawnTriangle([&](unsigned a, unsigned b, unsigned c) {
                add({int((u[a] >> shift) + tx), int(v[a] + ty)}, {int((u[b] >> shift) + tx), int(v[b] + ty)},
                    {int((u[c] >> shift) + tx), int(v[c] + ty)});
            });
            if (tpage.texDepth == TexDepth::Tex4Bits) {
                addLine(std::move(add), clutX(), clutY(), clutX() + 16, clutY());
            } else if (tpage.texDepth == TexDepth::Tex8Bits) {
                addLine(std::move(add), clutX(), clutY(), clutX() + 256, clutY());
            }
        }
    }
}

template <PCSX::GPU::Shading shading, PCSX::GPU::LineType lineType, PCSX::GPU::Blend blend>
void PCSX::GPU::Line<shading, lineType, blend>::getVertices(AddTri &&add, PixelOp op) {
    if constexpr (blend == Blend::Off) {
        if (op == PixelOp::READ) return;
    }
    auto count = colors.size();
    for (unsigned i = 1; i < count; i++) {
        auto x0 = x[i - 1];
        auto x1 = x[i];
        auto y0 = y[i - 1];
        auto y1 = y[i];

        if (lineOverLimit(x0, y0, x1, y1)) continue;
        addLine([&add](auto v1, auto v2, auto v3) { addWrapped(add, v1, v2, v3); }, wrapCoord(x0, offset.x),
                wrapCoord(y0, offset.y), wrapCoord(x1, offset.x), wrapCoord(y1, offset.y));
    }
}

template <PCSX::GPU::Size size, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend, PCSX::GPU::Modulation modulation>
void PCSX::GPU::Rect<size, textured, blend, modulation>::getVertices(AddTri &&add, PixelOp op) {
    if (drawsNothing()) return;
    const int w = drawnWidth(), h = drawnHeight();
    if (op == PixelOp::WRITE) {
        const int rx = wrapCoord(x, offset.x), ry = wrapCoord(y, offset.y);
        addWrapped(add, {rx, ry}, {rx + w, ry}, {rx + w, ry + h});
        addWrapped(add, {rx + w, ry + h}, {rx, ry + h}, {rx, ry});
    } else if (op == PixelOp::READ) {
        if constexpr (blend == Blend::Semi) {
            const int rx = wrapCoord(x, offset.x), ry = wrapCoord(y, offset.y);
            addWrapped(add, {rx, ry}, {rx + w, ry}, {rx + w, ry + h});
            addWrapped(add, {rx + w, ry + h}, {rx, ry + h}, {rx, ry});
        }
        if constexpr (textured == Textured::Yes) {
            unsigned tx = tpage.tx * 64;
            unsigned ty = tpage.ty * 256;
            unsigned shift = tpage.texDepth == TexDepth::Tex4Bits ? 2 : tpage.texDepth == TexDepth::Tex8Bits ? 1 : 0;
            // The flips count down from U | 1 and from V.
            const unsigned firstU = tpage.xflip ? ((u | 1) + 1 - w) & 0xff : u;
            const unsigned firstV = tpage.yflip ? (v + 1 - h) & 0xff : v;
            // Both are 8 bits, so past 255 they go on from 0.
            auto spans = [](unsigned first, unsigned count, auto &&f) {
                if (count == 0) return;
                if (count >= 256) {
                    f(0u, 256u);
                } else {
                    f(first, std::min(first + count, 256u));
                    if (first + count > 256) f(0u, first + count - 256);
                }
            };
            spans(firstV, h, [&](unsigned minV, unsigned maxV) {
                spans(firstU, w, [&](unsigned minU, unsigned maxU) {
                    const unsigned roundUp = (1 << shift) - 1;
                    const int x0 = (minU >> shift) + tx, x1 = ((maxU + roundUp) >> shift) + tx, y0 = minV + ty,
                              y1 = maxV + ty;
                    add({x0, y0}, {x1, y0}, {x1, y1});
                    add({x1, y1}, {x0, y1}, {x0, y0});
                });
            });
        }
    }
}

// Polygons fill a span from the left edge inclusive to the right edge exclusive, and rows from the top
// inclusive to the bottom exclusive. That is the same as testing the point x + e, y + e * e for a tiny e
// strictly inside the triangle: when the pixel sits exactly on an edge, the edge's slope decides.
bool PCSX::GPU::Logged::isInsideTriangle(int x, int y, int x1, int y1, int x2, int y2, int x3, int y3) {
    auto side = [x, y](int ax, int ay, int bx, int by) {
        int e = (bx - ax) * (y - ay) - (by - ay) * (x - ax);
        if (e == 0) e = ay - by;
        if (e == 0) e = bx - ax;
        return e;
    };
    int s1 = side(x1, y1, x2, y2);
    int s2 = side(x2, y2, x3, y3);
    int s3 = side(x3, y3, x1, y1);
    return (s1 > 0 && s2 > 0 && s3 > 0) || (s1 < 0 && s2 < 0 && s3 < 0);
}

// Walks the same pixels as the soft renderer's line rasterizer (gpu/soft/lines.cc), including the
// size cull that drops a segment with |dx| >= 1024 or |dy| >= 512.
bool PCSX::GPU::Logged::isInsideLine(int x, int y, int x1, int y1, int x2, int y2) {
    if (lineOverLimit(x1, y1, x2, y2)) return false;
    if (x2 < x1) {
        std::swap(x1, x2);
        std::swap(y1, y2);
    }
    if ((x < x1) || (x > x2) || (y < std::min(y1, y2)) || (y > std::max(y1, y2))) return false;
    const int dx = x2 - x1;
    const int dy = y2 - y1;
    if ((dx == 0) || (dy == 0)) return true;
    const int ady = std::abs(dy);
    const int step = dy > 0 ? 1 : -1;
    int px = x1, py = y1;
    if (ady > dx) {
        // Y-major: midpoint bias, x nudges right.
        int d = 2 * dx - ady;
        while (true) {
            if ((px == x) && (py == y)) return true;
            if (py == y2) return false;
            if (d <= 0) {
                d += 2 * dx;
            } else {
                d += 2 * (dx - ady);
                px++;
            }
            py += step;
        }
    }
    // X-major: pixel-centre bias, y nudges toward y2.
    int d = 3 * ady - dx;
    while (true) {
        if ((px == x) && (py == y)) return true;
        if (px == x2) return false;
        if (d <= 0) {
            d += 2 * ady;
        } else {
            d += 2 * (ady - dx);
            py += step;
        }
        px++;
    }
}

void PCSX::GPU::LoggedControl::encode(GPUDumper &out) const { out.gp1(value); }

void PCSX::GPU::ClearCache::encode(GPUDumper &out) const { out.gp0(0x01000000); }
void PCSX::GPU::Irq1Request::encode(GPUDumper &out) const { out.gp0(0x1f000000); }
void PCSX::GPU::Nop::encode(GPUDumper &out) const { out.gp0(raw); }
void PCSX::GPU::TPage::encode(GPUDumper &out) const { out.gp0(0xe1000000 | raw); }
void PCSX::GPU::TWindow::encode(GPUDumper &out) const { out.gp0(0xe2000000 | raw); }
void PCSX::GPU::DrawingAreaStart::encode(GPUDumper &out) const { out.gp0(0xe3000000 | raw); }
void PCSX::GPU::DrawingAreaEnd::encode(GPUDumper &out) const { out.gp0(0xe4000000 | raw); }
void PCSX::GPU::DrawingOffset::encode(GPUDumper &out) const { out.gp0(0xe5000000 | raw); }
void PCSX::GPU::MaskBit::encode(GPUDumper &out) const { out.gp0(0xe6000000 | raw); }

static uint32_t halves(unsigned low, unsigned high) { return (low & 0xffff) | (high << 16); }

void PCSX::GPU::FastFill::encode(GPUDumper &out) const {
    out.gp0(0x02000000 | color);
    out.gp0(halves(x, y));
    out.gp0(halves(w, h));
}

void PCSX::GPU::BlitVramVram::encode(GPUDumper &out) const {
    out.gp0(0x80000000);
    out.gp0(halves(sX, sY));
    out.gp0(halves(dX, dY));
    out.gp0(halves(w, h));
}

void PCSX::GPU::BlitRamVram::encode(GPUDumper &out) const {
    out.gp0(0xa0000000);
    out.gp0(halves(x, y));
    out.gp0(halves(w, h));
    out.gp0LE(data.data<uint32_t>(), data.size() / 4);
}

void PCSX::GPU::BlitRamVram::encodeLandedRows(GPUDumper &out, uint32_t mask) const {
    if (m_rowsLanded == 0) return;
    // The dump may lack the last GP0(E6h), which the upload obeys.
    out.gp0(mask);
    out.gp0(0xa0000000);
    out.gp0(halves(x, y));
    out.gp0(halves(w, m_rowsLanded));
    out.gp0LE(reinterpret_cast<const uint32_t *>(m_data.data()), (m_stride * m_rowsLanded + 1) / 2);
}

void PCSX::GPU::encodeUnfinishedUpload(GPUDumper &out) const { m_blitRamVram.encodeLandedRows(out, m_envRaw[6]); }

void PCSX::GPU::BlitVramRam::encode(GPUDumper &out) const {
    out.gp0(0xc0000000);
    out.gp0(halves(x, y));
    out.gp0(halves(w, h));
    const auto a = decoded();
    out.read((a.w * a.h + 1) / 2);
}

template <PCSX::GPU::Shading shading, PCSX::GPU::Shape shape, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend,
          PCSX::GPU::Modulation modulation>
void PCSX::GPU::Poly<shading, shape, textured, blend, modulation>::encode(GPUDumper &out) const {
    uint32_t command = 0x20;
    if constexpr (shading == Shading::Gouraud) command |= 0x10;
    if constexpr (shape == Shape::Quad) command |= 0x08;
    if constexpr (textured == Textured::Yes) command |= 0x04;
    if constexpr (blend == Blend::Semi) command |= 0x02;
    if constexpr (modulation == Modulation::Off) command |= 0x01;
    for (unsigned i = 0; i < count; i++) {
        if (i == 0) {
            out.gp0((command << 24) | colors[0]);
        } else if constexpr (shading == Shading::Gouraud) {
            out.gp0(colors[i]);
        }
        out.gp0(encodeXY(x[i], y[i]));
        if constexpr (textured == Textured::Yes) {
            const uint32_t attribute = i == 0 ? clutraw : i == 1 ? tpage.raw : 0;
            out.gp0(u[i] | (v[i] << 8) | (attribute << 16));
        }
    }
}

template <PCSX::GPU::Shading shading, PCSX::GPU::LineType lineType, PCSX::GPU::Blend blend>
void PCSX::GPU::Line<shading, lineType, blend>::encode(GPUDumper &out) const {
    uint32_t command = 0x40;
    if constexpr (shading == Shading::Gouraud) command |= 0x10;
    if constexpr (lineType == LineType::Poly) command |= 0x08;
    if constexpr (blend == Blend::Semi) command |= 0x02;
    for (unsigned i = 0; i < x.size(); i++) {
        if (i == 0) {
            out.gp0((command << 24) | colors[0]);
        } else if constexpr (shading == Shading::Gouraud) {
            out.gp0(colors[i]);
        }
        out.gp0(encodeXY(x[i], y[i]));
    }
    // No vertex or colour written above matches the terminator: the bits it tests are clear in them.
    if constexpr (lineType == LineType::Poly) out.gp0(0x55555555);
}

template <PCSX::GPU::Size size, PCSX::GPU::Textured textured, PCSX::GPU::Blend blend, PCSX::GPU::Modulation modulation>
void PCSX::GPU::Rect<size, textured, blend, modulation>::encode(GPUDumper &out) const {
    uint32_t command = 0x60;
    if constexpr (size == Size::S1) command |= 0x08;
    if constexpr (size == Size::S8) command |= 0x10;
    if constexpr (size == Size::S16) command |= 0x18;
    if constexpr (textured == Textured::Yes) command |= 0x04;
    if constexpr (blend == Blend::Semi) command |= 0x02;
    if constexpr (modulation == Modulation::Off) command |= 0x01;
    uint32_t rgb = 0;
    if constexpr ((textured == Textured::No) || (modulation == Modulation::On)) rgb = color;
    out.gp0((command << 24) | rgb);
    out.gp0(encodeXY(x, y));
    if constexpr (textured == Textured::Yes) out.gp0(u | (v << 8) | (uint32_t(clutraw) << 16));
    if constexpr (size == Size::Variable) out.gp0(halves(w, h));
}

PCSX::GPU::ScreenShot PCSX::GPU::takeScreenShot(bool rgb24) {
    constexpr int c_rowBytes = 2048;
    Slice vram = getVRAM();
    const int rows = vram.size() / c_rowBytes;
    const int bytesPerPixel = rgb24 ? 3 : 2;
    // The display range, not the mode's nominal width. Each row is kept inside its VRAM line.
    const int startX = m_display.start.x() * 2;
    const int startY = m_display.start.y();
    const int width = std::clamp<int>(m_display.size.x(), 0, std::max(0, (c_rowBytes - startX) / bytesPerPixel));
    const int height = std::clamp<int>(m_display.size.y(), 0, std::max(0, rows - startY));

    ScreenShot ss;
    ss.width = width;
    ss.height = height;
    ss.bpp = rgb24 ? ScreenShot::BPP_24 : ScreenShot::BPP_16;
    std::string pixels;
    pixels.reserve(width * height * bytesPerPixel);
    for (int y = 0; y < height; y++) {
        pixels.append(vram.data<char>() + (startY + y) * c_rowBytes + startX, width * bytesPerPixel);
    }
    ss.data.acquire(std::move(pixels));
    return ss;
}
