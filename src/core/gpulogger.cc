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

#include "core/gpulogger.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "core/cdrom.h"
#include "core/gpu.h"
#include "core/gpudump.h"
#include "core/gte.h"
#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "imgui/imgui.h"
#include "support/file.h"

namespace {

// Separating axis test between a triangle and an axis aligned rectangle. Logged::getVertices hands
// out triangles for everything, including lines and palette rows, so this single test covers every
// command's footprint. Degenerate triangles project down to a segment or a point on the edge
// normals, which the interval overlap below still handles correctly.
bool triangleIntersectsRect(PCSX::OpenGL::ivec2 v1, PCSX::OpenGL::ivec2 v2, PCSX::OpenGL::ivec2 v3, int rx, int ry,
                            int rw, int rh) {
    const int rx2 = rx + rw;
    const int ry2 = ry + rh;
    const int tx[3] = {v1.x(), v2.x(), v3.x()};
    const int ty[3] = {v1.y(), v2.y(), v3.y()};

    if (std::max({tx[0], tx[1], tx[2]}) < rx || std::min({tx[0], tx[1], tx[2]}) > rx2) return false;
    if (std::max({ty[0], ty[1], ty[2]}) < ry || std::min({ty[0], ty[1], ty[2]}) > ry2) return false;

    for (unsigned i = 0; i < 3; i++) {
        const unsigned j = (i + 1) % 3;
        const int nx = ty[j] - ty[i];
        const int ny = tx[i] - tx[j];
        if ((nx == 0) && (ny == 0)) continue;
        int triMin = std::numeric_limits<int>::max();
        int triMax = std::numeric_limits<int>::min();
        for (unsigned k = 0; k < 3; k++) {
            const int p = nx * tx[k] + ny * ty[k];
            triMin = std::min(triMin, p);
            triMax = std::max(triMax, p);
        }
        int rectMin = std::numeric_limits<int>::max();
        int rectMax = std::numeric_limits<int>::min();
        for (unsigned k = 0; k < 4; k++) {
            const int p = nx * ((k & 1) ? rx2 : rx) + ny * ((k & 2) ? ry2 : ry);
            rectMin = std::min(rectMin, p);
            rectMax = std::max(rectMax, p);
        }
        if ((triMax < rectMin) || (rectMax < triMin)) return false;
    }

    return true;
}

}  // namespace

static const char* const c_vtx = R"(
#version 330 core

// inPos: The vertex position.

layout (location = 0) in ivec2 inPos;

// The PS1 tests coverage at the integer pixel coordinate, top and left edges inclusive. OpenGL samples at the
// pixel center, so shift the geometry by just under half a pixel: each pixel is then sampled a hair to the
// right of and below its integer corner, which keeps the inclusive edges and drops the right and bottom ones.
const vec2 vertexOffsets = vec2(0.5 - 1.0 / 64.0, 0.5 - 1.0 / 64.0);

void main() {
    // Normalize coords to [0, 2]
    float x = float(inPos.x);
    float y = float(inPos.y);
    float xx = (x + vertexOffsets.x) / 512.0;
    float yy = (y + vertexOffsets.y) / 512.0;

    // Normalize to [-1, 1]
    xx -= 1.0;
    yy -= 1.0;

    gl_Position = vec4(xx, yy, 1.0, 1.0);
}
)";

static const char* const c_frg = R"(
#version 330 core

out vec4 outColor;

void main() {
    outColor = vec4(1.0f, 1.0f, 1.0f, 1.0f);
}
)";

PCSX::GPULogger::GPULogger(bool followEmulator) : m_listener(g_system->m_eventBus), m_followEmulator(followEmulator) {
    if (!followEmulator) return;
    m_listener.listen<Events::GPU::VSync>([this](auto event) {
        setFrame(m_frameCounter + 1);
        const unsigned rate = g_emulator->settings.get<Emulator::SettingVideo>() == Emulator::PSX_TYPE_PAL ? 50 : 60;
        if (m_drawEnvFrameThisVSync) {
            m_drawEnvFrameThisVSync = false;
            m_drawEnvFrames++;
        }
        if (++m_fpsVSyncs >= rate) {
            const bool sameBuffer = m_displayStartChanges == 0 && m_interlaced480;
            const unsigned frames = sameBuffer ? m_drawEnvFrames : m_displayStartChanges;
            m_guestFPS = float(frames) * rate / m_fpsVSyncs;
            m_displayStartChanges = 0;
            m_drawEnvFrames = 0;
            m_fpsVSyncs = 0;
        }
        if (m_breakOnVSync) {
            g_system->pause();
        }
    });
}

void PCSX::GPULogger::enable() {
    // Without the GUI, such as with -no-ui, nothing loaded the OpenGL entry points.
    if (!glGetIntegerv) return;
    GLint textureUnits;
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &textureUnits);
    if (textureUnits < 5) return;

    if (!m_vbo.exists()) {
        m_vbo.createFixedSize(sizeof(OpenGL::ivec2) * m_vertices.size(), GL_STREAM_DRAW);
    }
    m_vbo.bind();
    if (!m_vao.exists()) {
        m_vao.create();
    }
    m_vao.bind();
    m_vao.setAttributeInt<GLint>(0, 2, sizeof(OpenGL::ivec2), size_t(0));
    m_vao.enableAttribute(0);

    if (!m_program.exists()) {
        m_writtenHeatmapTex.create(1024, 1024, GL_R32F);
        m_readHeatmapTex.create(1024, 1024, GL_R32F);
        m_writtenHighlightTex.create(1024, 1024, GL_R32F);
        m_readHighlightTex.create(1024, 1024, GL_R32F);
        m_writtenAccumTex.create(1024, 1024, GL_R32F);
        m_readAccumTex.create(1024, 1024, GL_R32F);
        m_writtenKindsTex.create(1024, 1024, GL_RGBA32F);
        m_readKindsTex.create(1024, 1024, GL_RGBA32F);
        if (!m_writtenKindsTex.exists()) return;
        if (!m_readKindsTex.exists()) return;
        m_writtenKindsFB.createWithTexture(m_writtenKindsTex);
        m_readKindsFB.createWithTexture(m_readKindsTex);
        if (!m_writtenKindsFB.exists()) return;
        if (!m_readKindsFB.exists()) return;
        if (!m_writtenAccumTex.exists()) return;
        if (!m_readAccumTex.exists()) return;
        m_writtenAccumFB.createWithTexture(m_writtenAccumTex);
        m_readAccumFB.createWithTexture(m_readAccumTex);
        if (!m_writtenAccumFB.exists()) return;
        if (!m_readAccumFB.exists()) return;
        if (!m_writtenHeatmapTex.exists()) return;
        if (!m_readHeatmapTex.exists()) return;
        if (!m_writtenHighlightTex.exists()) return;
        if (!m_readHighlightTex.exists()) return;
        m_writtenHeatmapFB.createWithTexture(m_writtenHeatmapTex);
        m_readHeatmapFB.createWithTexture(m_readHeatmapTex);
        m_writtenHighlightFB.createWithTexture(m_writtenHighlightTex);
        m_readHighlightFB.createWithTexture(m_readHighlightTex);
        if (!m_writtenHeatmapFB.exists()) return;
        if (!m_readHeatmapFB.exists()) return;
        if (!m_writtenHighlightFB.exists()) return;
        if (!m_readHighlightFB.exists()) return;

        OpenGL::Shader vs, ps;
        auto status = vs.create(c_vtx, OpenGL::Vertex);
        if (!status.isOk()) return;
        status = ps.create(c_frg, OpenGL::Fragment);
        if (!status.isOk()) return;

        status = m_program.create({vs, ps});
        if (!status.isOk()) return;
    }

    m_hasFramebuffers = true;
}

void PCSX::GPULogger::disable() {
    m_hasFramebuffers = false;
    m_vram.reset();
}

void PCSX::GPULogger::addTri(OpenGL::ivec2& v1, OpenGL::ivec2& v2, OpenGL::ivec2& v3) {
    if ((m_verticesCount + 3) >= m_vertices.size()) flush();
    m_vertices[m_verticesCount++] = v1;
    m_vertices[m_verticesCount++] = v2;
    m_vertices[m_verticesCount++] = v3;
}

void PCSX::GPULogger::flush() {
    if (m_verticesCount == 0) return;
    m_vbo.bufferVertsSub(&m_vertices[0], m_verticesCount);
    OpenGL::draw(OpenGL::Triangles, m_verticesCount);
    m_verticesCount = 0;
}

void PCSX::GPULogger::checkVramBreakpoints(GPU::Logged* node) {
    bool watchingReads = false;
    bool watchingWrites = false;
    for (auto& bp : m_vramBreakpoints) {
        if (!bp.enabled) continue;
        watchingReads |= bp.onRead;
        watchingWrites |= bp.onWrite;
    }
    if (!watchingReads && !watchingWrites) return;

    unsigned hit = m_vramBreakpoints.size();
    const char* what = _("write");
    if (watchingWrites) hit = scanVramBreakpoints(node, GPU::Logged::PixelOp::WRITE);
    if ((hit == m_vramBreakpoints.size()) && watchingReads) {
        what = _("read");
        hit = scanVramBreakpoints(node, GPU::Logged::PixelOp::READ);
    }
    if (hit == m_vramBreakpoints.size()) return;

    triggerVramBreakpoint(node, hit, what);
}

unsigned PCSX::GPULogger::scanVramBreakpoints(GPU::Logged* node, GPU::Logged::PixelOp op) {
    unsigned hit = m_vramBreakpoints.size();
    node->getVertices(
        [this, &hit, op](auto v1, auto v2, auto v3) {
            if (hit != m_vramBreakpoints.size()) return;
            for (unsigned i = 0; i < m_vramBreakpoints.size(); i++) {
                auto& bp = m_vramBreakpoints[i];
                if (!bp.enabled) continue;
                if (!(op == GPU::Logged::PixelOp::READ ? bp.onRead : bp.onWrite)) continue;
                if (triangleIntersectsRect(v1, v2, v3, bp.area.x, bp.area.y, bp.area.w, bp.area.h)) {
                    hit = i;
                    return;
                }
            }
        },
        op);
    return hit;
}

void PCSX::GPULogger::triggerVramBreakpoint(GPU::Logged* node, unsigned hit, const char* what) {
    const auto& bp = m_vramBreakpoints[hit];
    const auto name = node->getName();
    node->highlight = true;
    g_system->log(LogClass::GPU,
                  _("VRAM breakpoint %i triggered: %.*s did a %s intersecting %ix%i at %i,%i - PC = 0x%08x\n"), hit,
                  int(name.size()), name.data(), what, bp.area.w, bp.area.h, bp.area.x, bp.area.y, node->pc);
    if (!m_followEmulator) return;
    g_system->m_eventBus->signal(Events::GUI::JumpToPC{node->pc});
    g_system->pause();
}

// The list shows the frame that just completed. Anything older goes when the next frame starts,
// so a frame that sent no commands shows as empty.
void PCSX::GPULogger::setFrame(uint64_t frame) {
    // Read the counts back at the end of the frame, not when the next frame starts drawing, so the
    // last frame before the GPU goes idle is still reported.
    // A frame during which the statistics were turned on is not counted in full, and is not published.
    bool published = false;
    if (m_overdrawStats && m_overdrawDirty && m_hasFramebuffers && m_kindsComplete) {
        GLint oldReadFBO;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &oldReadFBO);
        readOverdraw(m_writtenKindsFB, m_writtenOverdraw, m_writtenOverdrawPixels);
        readOverdraw(m_readKindsFB, m_readOverdraw, m_readOverdrawPixels);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, oldReadFBO);
        m_hasOverdrawStats = true;
        published = true;
    } else if (m_overdrawStats && m_hasOverdrawStats && (!m_overdrawDirty || !m_hasFramebuffers)) {
        // Nothing was drawn this frame.
        m_writtenOverdraw = {};
        m_readOverdraw = {};
        m_writtenOverdrawPixels.clear();
        m_readOverdrawPixels.clear();
        published = true;
    }
    // Keep the published frames for the comparisons. Going backwards starts them over.
    if (frame <= m_frameCounter) clearOverdrawHistory();
    if (published && frame == m_frameCounter + 1) {
        if (m_overdrawHistory.size() >= c_overdrawHistorySize) m_overdrawHistory.pop_front();
        m_overdrawHistory.push_back({m_frameCounter, m_writtenOverdraw, m_readOverdraw});
    }
    m_overdrawDirty = false;
    m_frameCounter = frame;
    if (gpu()) {
        m_frameEnvironment = gpu()->drawEnvironment();
        m_frameEnvironmentValid = true;
    }
    if (frame > 0) dropFramesBefore(frame - 1);
}

void PCSX::GPULogger::dropFramesBefore(uint64_t frame) {
    bool dropped = false;
    for (auto i = m_list.begin(); (i != m_list.end()) && (i->frame < frame); i = m_list.begin()) {
        retire(&*i);
        dropped = true;
    }
    if (!dropped) return;
    // The next command starts a new frame for the heatmaps even though nothing is left to compare it to.
    m_pendingNewFrame = true;
    // An empty frame replays from the VRAM it started with, not from the snapshot of the dropped frame.
    if (m_list.empty()) startNewFrame();
}

void PCSX::GPULogger::startNewPicture(bool reset) {
    // A move with nothing drawn since the last one, such as a shaking screen, still shows the same picture. After a
    // reset, it is the one at the start of VRAM.
    if (!reset && m_keepEarlier && (m_pictureFrames == 0)) return;
    m_picture++;
    m_pictureFrames = 0;
    m_shownComplete = m_keepEarlier;
    m_keepEarlier = true;
    // The picture that was on screen is gone.
    for (auto i = m_earlier.begin(); (i != m_earlier.end()) && (i->picture + 1 != m_picture); i = m_earlier.begin()) {
        delete &*i;
    }
}

void PCSX::GPULogger::retire(GPU::Logged* node) {
    if (m_keepEarlier && node->draws && (node->picture + 1 >= m_picture)) {
        // A highlight lasts for the logged frame.
        node->highlight = false;
        m_earlier.push_back(node);
    } else {
        delete node;
    }
}

bool PCSX::GPULogger::hasPictureOnScreen() {
    if (!m_shownComplete) return false;
    auto& display = gpu()->m_display;
    const bool depth24 = display.info.depth == GPU::CtrlDisplayMode::CD_24BITS;
    const int x = display.start.x(), y = display.start.y();
    const int right = x + (depth24 ? display.size.x() * 3 / 2 : display.size.x()), bottom = y + display.size.y();
    // Whether the pixels from x0, y0 up to x1, y1, without these, are on the display. It wraps around the right edge of
    // VRAM.
    const auto shown = [&](int x0, int y0, int x1, int y1) {
        const auto overlaps = [&](int dx) { return (x0 < right + dx) && (x + dx < x1); };
        return (overlaps(0) || overlaps(-1024)) && (y0 < bottom) && (y < y1);
    };
    bool found = false;
    for (auto list : {&m_earlier, &m_list}) {
        for (auto& node : *list) {
            if (isOnScreen(node)) found = true;
            if (!node.draws || (node.picture != m_picture)) continue;
            bool over = false;
            if (node.area.unclipped()) {
                // Fills and transfers have no drawing area, only the pixels they write.
                node.getVertices(
                    [&](auto v1, auto v2, auto v3) {
                        over = over || shown(std::min({v1.x(), v2.x(), v3.x()}), std::min({v1.y(), v2.y(), v3.y()}),
                                             std::max({v1.x(), v2.x(), v3.x()}), std::max({v1.y(), v2.y(), v3.y()}));
                    },
                    GPU::Logged::PixelOp::WRITE);
            } else {
                over = shown(node.area.x0, node.area.y0, node.area.x1 + 1, node.area.y1 + 1);
            }
            if (over) return false;
        }
    }
    return found;
}

void PCSX::GPULogger::addNodeInternal(GPU::Logged* node, GPU::Logged::Origin origin, uint32_t value, uint32_t length,
                                      OverdrawKind kind) {
    auto frame = m_frameCounter;

    bool gotNewFrame = std::exchange(m_pendingNewFrame, false);
    for (auto i = m_list.begin(); (i != m_list.end()) && (i->frame != frame); i = m_list.begin()) {
        retire(&*i);
        gotNewFrame = true;
    }
    node->picture = m_picture;
    if (node->draws && ((m_pictureFrames == 0) || (m_lastPictureFrame != frame))) {
        m_lastPictureFrame = frame;
        if (++m_pictureFrames > c_maxPictureFrames) {
            m_keepEarlier = false;
            m_earlier.destroyAll();
        }
    }
    // An empty list is a cleared log, which has no snapshot of its own frame yet.
    if (gotNewFrame || m_list.empty()) startNewFrame();

    node->origin = origin;
    node->value = value;
    node->length = length;
    node->pc = m_followEmulator ? g_emulator->m_cpu->m_regs.pc : 0;
    node->frame = frame;
    // A dump without field packets does not say which field it was in, and is drawn without skipping rows.
    const bool unknownField = gpu()->isDetached() && (gpu()->m_fieldOverride < 0);
    if (gpu()->is480i() && !unknownField) node->field = gpu()->readStatusFromBus() >> 31;
    node->generateStatsInfo();
    m_list.push_back(node);
    // GP1(09h) is logged before it applies, so a frame that closes the gate still counts as having it open.
    m_secondBankOpen |= gpu()->vram2MBGateOpen();
    checkVramBreakpoints(node);

    if (!m_hasFramebuffers) return;
    m_overdrawDirty = true;

    const auto oldFBO = OpenGL::getDrawFramebuffer();

    m_vbo.bind();
    m_vao.bind();
    m_program.use();
    OpenGL::disableScissor();

    // The heatmaps count how many times each pixel is touched during the current frame.
    if (gotNewFrame) publishHeatmaps();

    accumulateOverdraw(node, kind);

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, oldFBO);
    g_emulator->m_gpu->setOpenGLContext();
}

void PCSX::GPULogger::publishHeatmaps() {
    GLint oldReadFBO;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &oldReadFBO);
    m_writtenAccumFB.bind(OpenGL::ReadFramebuffer);
    m_writtenHeatmapFB.bind(OpenGL::DrawFramebuffer);
    glBlitFramebuffer(0, 0, 1024, 1024, 0, 0, 1024, 1024, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    m_readAccumFB.bind(OpenGL::ReadFramebuffer);
    m_readHeatmapFB.bind(OpenGL::DrawFramebuffer);
    glBlitFramebuffer(0, 0, 1024, 1024, 0, 0, 1024, 1024, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, oldReadFBO);
    OpenGL::setClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    GLboolean oldMask[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, oldMask);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    m_writtenAccumFB.bind(OpenGL::DrawFramebuffer);
    OpenGL::clearColor();
    m_readAccumFB.bind(OpenGL::DrawFramebuffer);
    OpenGL::clearColor();
    m_writtenKindsFB.bind(OpenGL::DrawFramebuffer);
    OpenGL::clearColor();
    m_readKindsFB.bind(OpenGL::DrawFramebuffer);
    OpenGL::clearColor();
    glColorMask(oldMask[0], oldMask[1], oldMask[2], oldMask[3]);
    m_kindsComplete = m_overdrawStats;
}

void PCSX::GPULogger::drawFootprint(GPU::Logged* node, GPU::Logged::PixelOp op) {
    node->getVertices([this](auto v1, auto v2, auto v3) { addTri(v1, v2, v3); }, op);
    flush();
}

void PCSX::GPULogger::accumulateOverdraw(GPU::Logged* node, OverdrawKind kind) {
    // The OpenGL renderer caches its blend state, so put back exactly what it had set.
    const bool blendWasEnabled = glIsEnabled(GL_BLEND);
    GLint srcRGB, dstRGB, srcAlpha, dstAlpha, eqRGB, eqAlpha;
    glGetIntegerv(GL_BLEND_SRC_RGB, &srcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &dstAlpha);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqRGB);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqAlpha);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE);

    // The counts by kind go to the channel of the command's kind only.
    const bool kinds = m_overdrawStats;
    if (!kinds) m_kindsComplete = false;
    GLboolean oldMask[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, oldMask);
    const unsigned channel = unsigned(kind);
    auto maskKind = [channel]() { glColorMask(channel == 0, channel == 1, channel == 2, channel == 3); };
    auto unmask = []() { glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); };

    OpenGL::setViewport(m_writtenAccumTex.width(), m_writtenAccumTex.height());
    const auto& area = node->area;
    OpenGL::enableScissor();
    OpenGL::setScissor(area.x0, area.y0, std::max(area.x1 - area.x0 + 1, 0), std::max(area.y1 - area.y0 + 1, 0));
    m_writtenAccumFB.bind(OpenGL::DrawFramebuffer);
    unmask();
    drawFootprint(node, GPU::Logged::PixelOp::WRITE);
    if (kinds) {
        m_writtenKindsFB.bind(OpenGL::DrawFramebuffer);
        maskKind();
        drawFootprint(node, GPU::Logged::PixelOp::WRITE);
    }
    OpenGL::disableScissor();

    OpenGL::setViewport(m_readAccumTex.width(), m_readAccumTex.height());
    m_readAccumFB.bind(OpenGL::DrawFramebuffer);
    unmask();
    drawFootprint(node, GPU::Logged::PixelOp::READ);
    if (kinds) {
        m_readKindsFB.bind(OpenGL::DrawFramebuffer);
        maskKind();
        drawFootprint(node, GPU::Logged::PixelOp::READ);
    }
    glColorMask(oldMask[0], oldMask[1], oldMask[2], oldMask[3]);

    glBlendFuncSeparate(srcRGB, dstRGB, srcAlpha, dstAlpha);
    glBlendEquationSeparate(eqRGB, eqAlpha);
    if (!blendWasEnabled) glDisable(GL_BLEND);
}

void PCSX::GPULogger::OverdrawCounts::add(unsigned count) {
    if (count == 0) return;
    total += count;
    pixels++;
    if (count > max) max = count;
    unsigned bucket = count == 1 ? 0 : count == 2 ? 1 : count <= 4 ? 2 : count <= 8 ? 3 : 4;
    buckets[bucket]++;
}

void PCSX::GPULogger::readOverdraw(OpenGL::Framebuffer& fb, OverdrawStats& stats, std::vector<float>& pixels) {
    pixels.resize(1024 * 1024 * c_overdrawKinds);
    fb.bind(OpenGL::ReadFramebuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, 1024, 1024, GL_RGBA, GL_FLOAT, pixels.data());
    stats = {};
    for (size_t i = 0; i < pixels.size(); i += c_overdrawKinds) {
        unsigned all = 0;
        for (unsigned k = 0; k < c_overdrawKinds; k++) {
            unsigned count = unsigned(pixels[i + k] + 0.5f);
            stats.byKind[k].add(count);
            all += count;
        }
        stats.add(all);
    }
}

static uint64_t sumOverdraw(const std::vector<float>& pixels, int x, int y, int w, int h, unsigned first,
                            unsigned last) {
    constexpr unsigned kinds = PCSX::GPULogger::c_overdrawKinds;
    if (pixels.size() != 1024 * 1024 * kinds) return 0;
    int x0 = std::max(x, 0), y0 = std::max(y, 0);
    int x1 = int(std::min<int64_t>(int64_t(x) + w, 1024)), y1 = int(std::min<int64_t>(int64_t(y) + h, 1024));
    uint64_t sum = 0;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            const float* p = &pixels[(py * 1024 + px) * kinds];
            for (unsigned k = first; k <= last; k++) sum += unsigned(p[k] + 0.5f);
        }
    }
    return sum;
}

uint64_t PCSX::GPULogger::getOverdrawSum(bool read, int x, int y, int w, int h) const {
    return sumOverdraw(read ? m_readOverdrawPixels : m_writtenOverdrawPixels, x, y, w, h, 0, c_overdrawKinds - 1);
}

uint64_t PCSX::GPULogger::getOverdrawSum(bool read, int x, int y, int w, int h, OverdrawKind kind) const {
    if (unsigned(kind) >= c_overdrawKinds) return 0;
    return sumOverdraw(read ? m_readOverdrawPixels : m_writtenOverdrawPixels, x, y, w, h, unsigned(kind),
                       unsigned(kind));
}

PCSX::GPU* PCSX::GPULogger::gpu() const { return m_owner ? m_owner : g_emulator->m_gpu.get(); }

void PCSX::GPULogger::clearFrameIfRequested() {
    const auto& cam = g_emulator->m_gte->m_freeCamera;
    if (!m_followEmulator || !cam.enabled || !cam.clearFrame) return;
    const auto area = gpu()->drawingArea();
    if (area.empty()) return;
    GPU::FastFill fill(gpu());
    auto channel = [](float c) { return uint32_t(std::clamp(c, 0.0f, 1.0f) * 255.0f + 0.5f); };
    const auto& rgb = cam.clearColor;
    fill.color = channel(rgb[0]) | (channel(rgb[1]) << 8) | (channel(rgb[2]) << 16);
    fill.x = area.x0;
    fill.y = area.y0;
    fill.wrapHeight = gpu()->vram2MBGateOpen() ? 1024 : 512;
    // A fill rounds its width up to 16 pixels, so round down to stay inside the drawing area.
    fill.w = (area.x1 - area.x0 + 1) & ~15u;
    // Primitives stop at the last row of the drawable VRAM, so the clear must not wrap past it either.
    if (fill.y >= fill.wrapHeight) return;
    fill.h = std::min<unsigned>(area.y1 - area.y0 + 1, fill.wrapHeight - fill.y);
    if (fill.w == 0) return;
    // This clear is not a GP0(02h) the game sent: its rectangle is already resolved and never wraps.
    // The soft renderer widens a 1023-row fill to 1024 rows, so a 1023-row area is cleared in two fills.
    if (fill.h == 1023) {
        fill.h = 1022;
        fill.drawResolved(gpu());
        fill.y += 1022;
        fill.h = 1;
    }
    fill.drawResolved(gpu());
}

void PCSX::GPULogger::uploadSplit() {
    if (m_enabled) m_uploadVram = gpu()->getVRAM(GPU::Ownership::ACQUIRE);
}

void PCSX::GPULogger::startNewFrame() {
    m_vram = m_uploadVram.data() ? m_uploadVram : gpu()->getVRAM(GPU::Ownership::ACQUIRE);
    m_secondBankOpen = false;
    // By the time a frame's first command is logged, the decoder has already applied its state change. A
    // log started or cleared mid-frame has no boundary yet, and starts from the state at its first command,
    // that command's own change included.
    m_environment = m_frameEnvironmentValid ? m_frameEnvironment : gpu()->drawEnvironment();
}

void PCSX::GPULogger::replay(GPU* gpu) {
    // The commands leave the drawing environment and the display mode of the frame behind. The GPU goes on with
    // the ones it has now.
    const auto live = gpu->drawEnvironment();
    // The snapshot holds every row getVRAM() returned, which includes the 2MB bank.
    if (m_vram.data()) {
        const int rows = m_vram.size() / (1024 * sizeof(uint16_t));
        gpu->partialUpdateVRAM(0, 0, 1024, rows, m_vram.data<uint16_t>());
        // The last pass may have left another texture page or drawing area behind, through an edit or a
        // disabled node, and a sprite drawn before the frame sets its own would use it.
        gpu->restoreDrawEnvironment(m_environment);
        gpu->setReplayDisplayMode(m_environment.displayMode());
    }
    // Each command draws in the field it was logged in, not in the one the GPU is in now.
    const int8_t oldField = gpu->m_fieldOverride;
    bool display = false;
    for (auto& node : m_list) {
        if (!node.enabled) continue;
        if (node.field >= 0) gpu->m_fieldOverride = node.field;
        if (dynamic_cast<GPU::LoggedControl*>(&node)) display = true;
        if (dynamic_cast<GPU::CtrlDisplayMode*>(&node)) gpu->setReplayDisplayMode(node.value);
        if (dynamic_cast<GPU::CtrlReset*>(&node)) gpu->setReplayDisplayMode(0x08000000);
        if (node.overlay && !node.overlay->empty()) {
            node.executeEdited(gpu, *node.overlay);
        } else {
            node.execute(gpu);
        }
    }
    gpu->m_fieldOverride = oldField;
    gpu->endReplay(live, display);
    gpu->vblank(true);
}

bool PCSX::GPULogger::canSaveFrame() const {
    if (!m_vram.data() || m_list.empty() || m_secondBankOpen) return false;
    // The rows of an unfinished upload aren't logged yet, so m_secondBankOpen doesn't know about them.
    return !gpu()->unfinishedUploadNeedsBank();
}

bool PCSX::GPULogger::saveFrame(const std::filesystem::path& path) {
    if (!canSaveFrame()) return false;
    auto posix = new PosixFile(path, FileOps::TRUNCATE);
    IO<File> file = posix;
    if (file->failed()) return false;
    GPUDumper out;
    out.beginFrame(file, m_vram.data<uint16_t>(), m_environment,
                   m_followEmulator ? g_emulator->m_cdrom->getCDRomID() : g_emulator->m_gpuDumpPlayer->gameID());
    for (auto& node : m_list) {
        if (!node.enabled) continue;
        if (node.field >= 0) out.field(node.field);
        if (node.overlay && !node.overlay->empty()) {
            node.encodeEdited(out, *node.overlay);
        } else {
            node.encode(out);
        }
    }
    gpu()->encodeUnfinishedUpload(out);
    // Data still buffered can fail to be written at the close.
    const bool written = out.endFrame();
    return (posix->closeChecked() == 0) && written;
}

void PCSX::GPULogger::addHighlighted(GPU::Logged::PixelOp op) {
    for (auto list : {&m_earlier, &m_list}) {
        for (auto& node : *list) {
            if (!node.highlight) continue;
            node.getVertices([this](auto v1, auto v2, auto v3) { addTri(v1, v2, v3); }, op);
        }
    }
}

void PCSX::GPULogger::highlight(GPU::Logged* node, bool only) {
    if (!m_hasFramebuffers) return;

    const auto oldFBO = OpenGL::getDrawFramebuffer();

    m_vbo.bind();
    m_vao.bind();
    m_program.use();
    OpenGL::disableScissor();

    OpenGL::setViewport(m_writtenHighlightTex.width(), m_writtenHighlightTex.height());
    m_writtenHighlightFB.bind(OpenGL::DrawFramebuffer);
    OpenGL::setClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    OpenGL::clearColor();
    if (node) {
        node->getVertices([this](auto v1, auto v2, auto v3) { addTri(v1, v2, v3); }, GPU::Logged::PixelOp::WRITE);
    }
    if (!only) addHighlighted(GPU::Logged::PixelOp::WRITE);
    flush();

    OpenGL::setViewport(m_readHighlightTex.width(), m_readHighlightTex.height());
    m_readHighlightFB.bind(OpenGL::DrawFramebuffer);
    OpenGL::setClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    OpenGL::clearColor();
    if (node) {
        node->getVertices([this](auto v1, auto v2, auto v3) { addTri(v1, v2, v3); }, GPU::Logged::PixelOp::READ);
    }
    if (!only) addHighlighted(GPU::Logged::PixelOp::READ);
    flush();

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, oldFBO);
    g_emulator->m_gpu->setOpenGLContext();
}

PCSX::GPU::CtrlDisplayMode::CtrlDisplayMode(uint32_t value) {
    // Bit 6 gives 7 video clocks per dot whatever bits 0 and 1 say.
    if ((value >> 6) & 1) {
        switch (value & 3) {
            case 0:
            case 2:
                hres = HR_368;
                break;
            case 1:
            case 3:
                hres = HR_384;
                break;
        }
    } else {
        hres = magic_enum::enum_cast<decltype(hres)>(value & 3).value();
    }
    vres = magic_enum::enum_cast<decltype(vres)>((value >> 2) & 1).value();
    mode = magic_enum::enum_cast<decltype(mode)>((value >> 3) & 1).value();
    depth = magic_enum::enum_cast<decltype(depth)>((value >> 4) & 1).value();
    interlace = (value >> 5) & 1;
    widthRaw = ((value >> 6) & 1) | ((value & 3) << 1);
}

void PCSX::GPU::ClearCache::drawLogNode(unsigned, const DrawLogSettings&) {}

void PCSX::GPU::FastFill::drawLogNode(unsigned itemIndex, const DrawLogSettings& settings) {
    drawColorBox(color, itemIndex, 0, settings);
    ImGui::Separator();
    ImGui::Text("  Sent X: %i, Y: %i, W: %i, H: %i", x, y, w, h);
    const auto r = decoded();
    if ((r.w == 0) || (r.h == 0)) {
        ImGui::TextUnformatted(_("  Decodes to an empty fill: nothing written"));
        return;
    }
    ImGui::Text("  X0: %i, Y0: %i", r.x, r.y);
    ImGui::Text("  X1: %i, Y1: %i", r.x + r.w, r.y + r.h);
    ImGui::Text("  W: %i, H: %i", r.w, r.h);
}

void PCSX::GPU::BlitVramVram::drawLogNode(unsigned, const DrawLogSettings&) {
    ImGui::Text("  Sent from X: %i, Y: %i, to X: %i, Y: %i, W: %i, H: %i", sX, sY, dX, dY, w, h);
    const auto r = resolved();
    ImGui::Text("  From X: %i, Y: %i", r.sX, r.sY & (rows.wrap - 1));
    ImGui::Text("  To X: %i, Y: %i", r.dX, r.dY & (rows.wrap - 1));
    ImGui::Text("  W: %i, H: %i", r.w, r.h);
}

template <typename Transfer>
static void drawTransfer(const Transfer& t) {
    ImGui::Text("  Sent X: %i, Y: %i, W: %i, H: %i", t.x, t.y, t.w, t.h);
    const auto a = t.decoded();
    ImGui::Text("  X: %i, Y: %i", a.x, a.y & (t.rows.wrap - 1));
    ImGui::Text("  W: %i, H: %i", a.w, a.h);
}

void PCSX::GPU::BlitRamVram::drawLogNode(unsigned, const DrawLogSettings&) { drawTransfer(*this); }

void PCSX::GPU::BlitVramRam::drawLogNode(unsigned, const DrawLogSettings&) { drawTransfer(*this); }

void PCSX::GPU::TPage::drawLogNodeCommon() {
    ImGui::Text(_("Texture Page X: %i, Texture Page Y: %i"), tx, ty);
    ImGui::TextUnformatted(_("Blending:"));
    ImGui::SameLine();
    switch (blendFunction) {
        case BlendFunction::HalfBackAndHalfFront:
            ImGui::TextUnformatted(_("50% Back + 50% Front"));
            break;
        case BlendFunction::FullBackAndFullFront:
            ImGui::TextUnformatted(_("100% Back + 100% Front"));
            break;
        case BlendFunction::FullBackSubFullFront:
            ImGui::TextUnformatted(_("100% Back - 100% Front"));
            break;
        case BlendFunction::FullBackAndQuarterFront:
            ImGui::TextUnformatted(_("100% Back + 25% Front"));
            break;
    }
    ImGui::TextUnformatted(_("Texture depth:"));
    ImGui::SameLine();
    switch (texDepth) {
        case TexDepth::Tex4Bits:
            ImGui::TextUnformatted(_("4 bits"));
            break;
        case TexDepth::Tex8Bits:
            ImGui::TextUnformatted(_("8 bits"));
            break;
        case TexDepth::Tex16Bits:
            ImGui::TextUnformatted(_("16 bits"));
            break;
    }
}

void PCSX::GPU::TPage::drawLogNode(unsigned, const DrawLogSettings&) {
    drawLogNodeCommon();
    ImGui::Text(_("Dithering: %s"), dither ? _("Yes") : _("No"));
}

void PCSX::GPU::TWindow::drawLogNode(unsigned, const DrawLogSettings&) {
    ImGui::Text("  X: %i, Y: %i", x, y);
    ImGui::Text("  W: %i, H: %i", w, h);
}

void PCSX::GPU::DrawingAreaStart::drawLogNode(unsigned, const DrawLogSettings&) { ImGui::Text("  X: %i, Y: %i", x, y); }

void PCSX::GPU::DrawingAreaEnd::drawLogNode(unsigned, const DrawLogSettings&) { ImGui::Text("  X: %i, Y: %i", x, y); }

void PCSX::GPU::DrawingOffset::drawLogNode(unsigned, const DrawLogSettings&) { ImGui::Text("  X: %i, Y: %i", x, y); }

void PCSX::GPU::MaskBit::drawLogNode(unsigned, const DrawLogSettings&) {
    ImGui::Text("  %s",
                fmt::format(f_("Set: {}, Check: {}"), set ? _("Yes") : _("No"), check ? _("Yes") : _("No")).c_str());
}

void PCSX::GPU::CtrlReset::drawLogNode(unsigned, const DrawLogSettings&) {}
void PCSX::GPU::CtrlClearFifo::drawLogNode(unsigned, const DrawLogSettings&) {}
void PCSX::GPU::CtrlIrqAck::drawLogNode(unsigned, const DrawLogSettings&) {}
void PCSX::GPU::Irq1Request::drawLogNode(unsigned, const DrawLogSettings&) {}
void PCSX::GPU::Nop::drawLogNode(unsigned, const DrawLogSettings&) { ImGui::Text("  Word: %08x", raw); }
void PCSX::GPU::CtrlVramSize::drawLogNode(unsigned, const DrawLogSettings&) {
    ImGui::TextUnformatted((raw & 1) ? _("Upper bank open") : _("Upper bank closed"));
}
void PCSX::GPU::CtrlUnknown::drawLogNode(unsigned, const DrawLogSettings&) { ImGui::Text("  Word: %08x", raw); }

void PCSX::GPU::CtrlDisplayEnable::drawLogNode(unsigned, const DrawLogSettings&) {
    if (enable) {
        ImGui::TextUnformatted(_("Display Enabled"));
    } else {
        ImGui::TextUnformatted(_("Display Disabled"));
    }
}

void PCSX::GPU::CtrlDmaSetting::drawLogNode(unsigned, const DrawLogSettings&) {
    switch (dma) {
        case Dma::Off:
            ImGui::TextUnformatted(_("DMA Off"));
            break;
        case Dma::FifoQuery:
            ImGui::TextUnformatted(_("FIFO Query"));
            break;
        case Dma::Read:
            ImGui::TextUnformatted(_("DMA Read"));
            break;
        case Dma::Write:
            ImGui::TextUnformatted(_("DMA Write"));
            break;
    }
}

void PCSX::GPU::CtrlDisplayStart::drawLogNode(unsigned, const DrawLogSettings&) { ImGui::Text("  X: %i, Y: %i", x, y); }
void PCSX::GPU::CtrlHorizontalDisplayRange::drawLogNode(unsigned, const DrawLogSettings&) {
    ImGui::Text("  X0: %i, X1: %i", x0, x1);
}
void PCSX::GPU::CtrlVerticalDisplayRange::drawLogNode(unsigned, const DrawLogSettings&) {
    ImGui::Text("  Y0: %i, Y1: %i", y0, y1);
}

void PCSX::GPU::CtrlDisplayMode::drawLogNode(unsigned, const DrawLogSettings&) {
    ImGui::TextUnformatted(_("Horizontal resolution:"));
    ImGui::SameLine();
    switch (hres) {
        case HR_256:
            ImGui::TextUnformatted("256 pixels");
            break;
        case HR_320:
            ImGui::TextUnformatted("320 pixels");
            break;
        case HR_512:
            ImGui::TextUnformatted("512 pixels");
            break;
        case HR_640:
            ImGui::TextUnformatted("640 pixels");
            break;
        case HR_368:
            ImGui::TextUnformatted("368 pixels");
            break;
        case HR_384:
            ImGui::TextUnformatted("384 pixels");
            break;
    }
    ImGui::Text(_("Extended width mode: %s"), widthRaw & 1 ? _("Yes") : _("No"));
    ImGui::TextUnformatted(_("Vertical resolution:"));
    ImGui::SameLine();
    switch (vres) {
        case VR_240:
            ImGui::TextUnformatted("240 pixels");
            break;
        case VR_480:
            ImGui::TextUnformatted("480 pixels");
            break;
    }
    ImGui::Text(_("Output mode: %s"), mode == VM_NTSC ? "NTSC" : "PAL");
    ImGui::Text(_("Display depth: %s"), depth == CD_15BITS ? _("15 bits") : _("24 bits"));
    ImGui::Text(_("Interlaced: %s"), interlace ? _("Yes") : _("No"));
}

void PCSX::GPU::CtrlQuery::drawLogNode(unsigned, const DrawLogSettings&) {
    switch (type()) {
        case QueryType::TextureWindow:
            ImGui::TextUnformatted(_("Texture Window"));
            break;
        case QueryType::DrawAreaStart:
            ImGui::TextUnformatted(_("Draw Area Start"));
            break;
        case QueryType::DrawAreaEnd:
            ImGui::TextUnformatted(_("Draw Area End"));
            break;
        case QueryType::DrawOffset:
            ImGui::TextUnformatted(_("Draw Offset"));
            break;
        case QueryType::GpuType:
            ImGui::TextUnformatted(_("GPU Type"));
            break;
        default:
            ImGui::TextUnformatted(_("Unknown"));
            break;
    }
}

void PCSX::GPU::FastFill::cumulateStats(GPUStats* stats) {
    const auto r = decoded();
    stats->pixelWrites += r.h * r.w;
}
void PCSX::GPU::BlitVramVram::cumulateStats(GPUStats* stats) {
    const auto r = resolved();
    stats->pixelWrites += rows.count(r.dY, r.h) * r.w;
    stats->pixelReads += rows.count(r.sY, r.h) * r.w;
}
void PCSX::GPU::BlitRamVram::cumulateStats(GPUStats* stats) {
    const auto a = decoded();
    stats->pixelWrites += rows.count(a.y, a.h) * a.w;
}
void PCSX::GPU::BlitVramRam::cumulateStats(GPUStats* stats) {
    const auto a = decoded();
    stats->pixelReads += rows.count(a.y, a.h) * a.w;
}

void PCSX::GPU::FastFill::getVertices(AddTri&& add, PixelOp op) {
    if (op == PixelOp::READ) return;
    Rect r[4];
    unsigned n = rects(r);
    for (unsigned i = 0; i < n; i++) {
        int x0 = r[i].x, y0 = r[i].y, x1 = r[i].x + r[i].w, y1 = r[i].y + r[i].h;
        add({x0, y0}, {x1, y0}, {x1, y1});
        add({x1, y1}, {x0, y1}, {x0, y0});
    }
}
// A transfer rectangle, split where its columns run past 1023 or its rows past the wrap.
static void addTransferRect(PCSX::GPU::Logged::AddTri& add, const PCSX::GPU::TransferRows& rows, unsigned x, unsigned y,
                            unsigned w, unsigned h) {
    const unsigned first = std::min(w, 1024 - x);
    PCSX::GPU::TransferRows::Span spans[2];
    const unsigned n = rows.spans(y, h, spans);
    for (unsigned i = 0; i < n; i++) {
        const int y0 = spans[i].y, y1 = spans[i].y + spans[i].h;
        auto rect = [&](int x0, int x1) {
            add({x0, y0}, {x1, y0}, {x1, y1});
            add({x1, y1}, {x0, y1}, {x0, y0});
        };
        rect(x, x + first);
        if (first < w) rect(0, w - first);
    }
}
void PCSX::GPU::BlitVramVram::getVertices(AddTri&& add, PixelOp op) {
    const auto r = resolved();
    if (op == PixelOp::READ) {
        addTransferRect(add, rows, r.sX, r.sY, r.w, r.h);
    } else if (op == PixelOp::WRITE) {
        addTransferRect(add, rows, r.dX, r.dY, r.w, r.h);
    }
}
void PCSX::GPU::BlitRamVram::getVertices(AddTri&& add, PixelOp op) {
    if (op == PixelOp::READ) return;
    const auto a = decoded();
    addTransferRect(add, rows, a.x, a.y, a.w, a.h);
}
void PCSX::GPU::BlitVramRam::getVertices(AddTri&& add, PixelOp op) {
    if (op == PixelOp::WRITE) return;
    const auto a = decoded();
    addTransferRect(add, rows, a.x, a.y, a.w, a.h);
}

void PCSX::GPU::Logged::addLine(AddTri&& add, int x1, int y1, int x2, int y2) {
    const int32_t dx = x2 - x1;
    const int32_t dy = y2 - y1;

    const auto absDx = std::abs(dx);
    const auto absDy = std::abs(dy);

    // Both vertices coincide, render 1x1 rectangle with the colour and coords of v1
    if (dx == 0 && dy == 0) {
        add({x1, y1}, {x1 + 1, y1}, {x1 + 1, y1 + 1});
        add({x1 + 1, y1 + 1}, {x1, y1 + 1}, {x1, y1});
    } else {
        int xOffset, yOffset;
        if (absDx > absDy) {  // x-major line
            xOffset = 0;
            yOffset = 1;

            // Align line depending on whether dx is positive or not
            dx > 0 ? x2++ : x1++;
        } else {  // y-major line
            xOffset = 1;
            yOffset = 0;

            // Align line depending on whether dy is positive or not
            dy > 0 ? y2++ : y1++;
        }

        add({x1, y1}, {x2, y2}, {x2 + xOffset, y2 + yOffset});
        add({x2 + xOffset, y2 + yOffset}, {x1 + xOffset, y1 + yOffset}, {x1, y1});
    }
}
