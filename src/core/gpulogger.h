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

#pragma once

#include <stdint.h>

#include <array>
#include <deque>
#include <filesystem>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/gpu.h"
#include "support/eventbus.h"
#include "support/opengl.h"
#include "support/slice.h"

namespace PCSX {

namespace Widgets {
class GPULogger;
}

class GPULogger {
  public:
    // A rectangle of VRAM to watch. Any logged command whose read or write footprint intersects an
    // enabled breakpoint pauses the emulator. The footprints come straight from Logged::getVertices,
    // so this covers primitives, blits, and the palette rows of paletted textures alike.
    struct VramBreakpoint {
        union {
            int raw[4];
            struct {
                int x, y, w, h;
            };
        } area = {0, 0, 64, 64};
        bool onRead = false;
        bool onWrite = true;
        bool enabled = true;
    };

    // Per-pixel touch counts of one complete frame, reduced from the heatmap accumulation buffers.
    // Buckets are pixels touched 1, 2, 3-4, 5-8 and 9+ times.
    struct OverdrawCounts {
        uint64_t total = 0;
        unsigned pixels = 0;
        unsigned max = 0;
        std::array<unsigned, 5> buckets{};
        float mean() const { return pixels ? float(total) / float(pixels) : 0.0f; }
        void add(unsigned count);
    };
    // Which kind of command touched the pixels. Fills and transfers are GP0(02h) fills and the VRAM
    // copies and uploads (writes), and the VRAM downloads (reads).
    enum class OverdrawKind : unsigned { Polygons, Rectangles, Lines, Transfers, Count };
    static constexpr unsigned c_overdrawKinds = unsigned(OverdrawKind::Count);
    // The counts of all commands, and the counts of each kind of command on its own.
    struct OverdrawStats : OverdrawCounts {
        std::array<OverdrawCounts, c_overdrawKinds> byKind{};
    };
    // The statistics of one past frame, kept so two frames can be compared.
    struct OverdrawFrame {
        uint64_t frame = 0;
        OverdrawStats written, read;
    };
    static constexpr size_t c_overdrawHistorySize = 600;

    // The emulator's logger follows the emulator: its frames are the emulator's vsyncs and it records
    // the guest pc. A logger owned by a detached GPU (the dump player's) is told which frame it is on
    // with setFrame() instead, and snapshots and replays that GPU.
    explicit GPULogger(bool followEmulator = true);
    void setOwner(GPU* gpu) { m_owner = gpu; }
    GPU* gpu() const;
    bool followsEmulator() const { return m_followEmulator; }
    void setFrame(uint64_t frame);
    // Logging without the VRAM heatmaps, which need an OpenGL context; enable() sets those up.
    void setLogging(bool enabled) {
        if (enabled && !m_enabled) clearFrameLog();
        m_enabled = enabled;
    }
    bool isLogging() const { return m_enabled; }
    size_t loggedCount() const { return m_list.size(); }
    GPU::LoggedList& frameLog() { return m_list; }
    // The commands of the frames before the logged one that drew the picture on screen, and those that have drawn
    // part of the next one, oldest first. A double buffered game shows one buffer and draws in the other, so the
    // commands behind what it shows are here, and not in the logged frame.
    GPU::LoggedList& earlierLog() { return m_earlier; }
    // Whether the command was sent between the last two moves of the display start, so for the picture the last one
    // brought on screen.
    bool isOnScreen(const GPU::Logged& node) const { return node.draws && (node.picture + 1 == m_picture); }
    // Whether the log has all the commands of the picture on screen, and the game hasn't drawn over it since.
    bool hasPictureOnScreen();
    void clearFrameLog() {
        m_list.destroyAll();
        m_earlier.destroyAll();
        m_keepEarlier = false;
        m_shownComplete = false;
        m_pictureFrames = 0;
        // The next command starts a new frame for the heatmaps, so nothing drawn before the clear is counted
        // or published by the next setFrame().
        m_pendingNewFrame = true;
        m_overdrawDirty = false;
        m_vram.reset();
        // Commands since the last frame boundary have run, so the log restarts from the state at its next one.
        m_frameEnvironmentValid = false;
    }
    template <typename T>
    void addNode(const T& data, GPU::Logged::Origin origin, uint32_t value, uint32_t length) {
        if constexpr (std::is_same_v<T, GPU::CtrlDisplayStart>) {
            // A game flips buffers by moving the display start, so counting the moves gives its framerate.
            // 480i games that keep displaying the same buffer are counted from the draw environment below.
            moveDisplayStart(data.x | (gpu()->resolveVramY(data.y) << 16));
        }
        // A 480i game can keep displaying the buffer it draws into, so its display start never moves. It still
        // sets up its draw environment at the start of each frame, so a drawing area or offset write that follows
        // some primitives marks a finished frame. At most one is counted per vsync, so a game switching draw
        // environments several times in a frame counts once, and a field that redraws the same frame without
        // touching the draw environment does not count.
        if constexpr (std::is_same_v<T, GPU::CtrlDisplayMode>) {
            m_interlaced480 = data.interlace && data.vres == GPU::CtrlDisplayMode::VR_480;
        } else if constexpr (std::is_same_v<T, GPU::DrawingAreaStart> || std::is_same_v<T, GPU::DrawingAreaEnd> ||
                             std::is_same_v<T, GPU::DrawingOffset>) {
            if (m_primitivesSinceDrawEnv) {
                m_primitivesSinceDrawEnv = false;
                // The first draw environment of a frame: its drawing area is the frame being built.
                if (!m_drawEnvFrameThisVSync) m_frameStartPending = true;
                m_drawEnvFrameThisVSync = true;
            }
        } else if constexpr (requires { data.offset; }) {
            // The drawing area is complete by the first primitive drawn into it.
            if (std::exchange(m_frameStartPending, false)) clearFrameIfRequested();
            m_primitivesSinceDrawEnv = true;
        }
        if constexpr (std::is_same_v<T, GPU::CtrlReset>) {
            moveDisplayStart(0, true);
            m_interlaced480 = false;
            m_primitivesSinceDrawEnv = false;
            m_frameStartPending = false;
        }
        if (m_enabled) {
            auto node = new T(data);
            node->draws = writesVram<T>();
            // Only primitives are clipped to the drawing area; fills and blits ignore it.
            if constexpr (requires { data.offset; }) node->area = gpu()->drawingArea();
            addNodeInternal(node, origin, value, length, overdrawKindOf<T>());
        }
    }
    // Called when the display start is set, by a command or by a reset.
    void moveDisplayStart(uint32_t start, bool reset = false) {
        if (start == m_lastDisplayStart) return;
        m_lastDisplayStart = start;
        m_displayStartChanges++;
        startNewPicture(reset);
    }
    // Called before the first row of a GP0(A0h) upload is written ahead of its last word. The upload is logged
    // when that word arrives, so a frame starting before then starts from the VRAM as it is now.
    void uploadSplit();
    // Called when an upload has ended and what it wrote is logged.
    void uploadEnded() { m_uploadVram.reset(); }
    float getGuestFPS() const { return m_guestFPS; }
    const OverdrawStats& getWrittenOverdraw() const { return m_writtenOverdraw; }
    const OverdrawStats& getReadOverdraw() const { return m_readOverdraw; }
    bool hasOverdrawStats() const { return m_hasOverdrawStats; }
    // Sum of the touch counts over a VRAM rectangle, from the same frame as the stats above. With a kind, only
    // the touches of that kind of command are summed.
    uint64_t getOverdrawSum(bool read, int x, int y, int w, int h) const;
    uint64_t getOverdrawSum(bool read, int x, int y, int w, int h, OverdrawKind kind) const;
    // The statistics of the last frames, oldest first. It restarts when the frames go backwards, such as when
    // the dump player rewinds or seeks.
    const std::deque<OverdrawFrame>& getOverdrawHistory() const { return m_overdrawHistory; }
    void clearOverdrawHistory() {
        m_overdrawHistory.clear();
        m_overdrawGeneration++;
    }
    // Changes each time the history starts over, since frame numbers repeat after that.
    unsigned getOverdrawGeneration() const { return m_overdrawGeneration; }
    // Reading the counts back stalls the GL pipeline once per frame, so it only runs when asked for.
    bool m_overdrawStats = false;
    void replay(GPU*);
    // Whether the log holds a frame that saveFrame() can write.
    bool canSaveFrame() const;
    // Writes the logged frame as a one-frame GPU dump: the state the frame started with, then the enabled nodes
    // with their edits. It draws what replay() does, except that a dump never deinterlaces, while replay follows
    // the Deinterlace setting. A dump holds 1MB of VRAM, so a frame that had the second bank open is refused.
    // Returns false if the frame cannot be saved, leaving an existing file alone, or if writing the file fails.
    bool saveFrame(const std::filesystem::path& path);
    void highlight(GPU::Logged* node, bool only = false);
    // Sets up the heatmaps. The log is left alone, so they can be added while logging is on.
    void enable();
    void disable();
    void setEnabled(bool enabled) {
        if (enabled == m_enabled) return;
        m_enabled = enabled;
        if (enabled) {
            // Commands ran unlogged while logging was off, so nothing logged before can be replayed with what
            // follows, and disable() dropped its VRAM snapshot. The log restarts at the next command.
            clearFrameLog();
            enable();
        } else {
            disable();
        }
    }
    void bindWrittenHeatmap() { m_writtenHeatmapTex.bind(); }
    void bindReadHeatmap() { m_readHeatmapTex.bind(); }
    void bindWrittenHighlight() { m_writtenHighlightTex.bind(); }
    void bindReadHighlight() { m_readHighlightTex.bind(); }

  private:
    template <typename T>
    struct IsPoly : std::false_type {};
    template <GPU::Shading s, GPU::Shape sh, GPU::Textured t, GPU::Blend b, GPU::Modulation m>
    struct IsPoly<GPU::Poly<s, sh, t, b, m>> : std::true_type {};
    template <typename T>
    struct IsLine : std::false_type {};
    template <GPU::Shading s, GPU::LineType l, GPU::Blend b>
    struct IsLine<GPU::Line<s, l, b>> : std::true_type {};
    template <typename T>
    struct IsRect : std::false_type {};
    template <GPU::Size sz, GPU::Textured t, GPU::Blend b, GPU::Modulation m>
    struct IsRect<GPU::Rect<sz, t, b, m>> : std::true_type {};
    // Commands that touch no pixel are given a kind too; it is never used.
    template <typename T>
    static constexpr OverdrawKind overdrawKindOf() {
        if constexpr (IsPoly<T>::value) return OverdrawKind::Polygons;
        if constexpr (IsRect<T>::value) return OverdrawKind::Rectangles;
        if constexpr (IsLine<T>::value) return OverdrawKind::Lines;
        return OverdrawKind::Transfers;
    }
    template <typename T>
    static constexpr bool writesVram() {
        return IsPoly<T>::value || IsRect<T>::value || IsLine<T>::value || std::is_same_v<T, GPU::FastFill> ||
               std::is_same_v<T, GPU::BlitVramVram> || std::is_same_v<T, GPU::BlitRamVram>;
    }
    // Fills the drawing area with the clear color at the start of a frame when the free camera asks for it, so
    // the parts of the screen the game never draws show that color instead of older frames.
    void clearFrameIfRequested();
    void startNewFrame();
    void dropFramesBefore(uint64_t frame);
    void startNewPicture(bool reset);
    // Takes a command out of the logged frame, and keeps it if it can be part of a picture still to be seen.
    void retire(GPU::Logged* node);
    void addNodeInternal(GPU::Logged* node, GPU::Logged::Origin, uint32_t value, uint32_t length, OverdrawKind kind);
    void checkVramBreakpoints(GPU::Logged* node);
    unsigned scanVramBreakpoints(GPU::Logged* node, GPU::Logged::PixelOp op);
    void triggerVramBreakpoint(GPU::Logged* node, unsigned hit, const char* what);
    void publishHeatmaps();
    void accumulateOverdraw(GPU::Logged* node, OverdrawKind kind);
    void drawFootprint(GPU::Logged* node, GPU::Logged::PixelOp op);
    void readOverdraw(OpenGL::Framebuffer& fb, OverdrawStats& stats, std::vector<float>& pixels);

    EventBus::Listener m_listener;
    const bool m_followEmulator;
    GPU* m_owner = nullptr;
    bool m_enabled = false;
    bool m_breakOnVSync = false;
    std::vector<VramBreakpoint> m_vramBreakpoints;
    bool m_hasFramebuffers = false;
    uint64_t m_frameCounter = 0;
    bool m_pendingNewFrame = false;
    uint32_t m_lastDisplayStart = 0xffffffff;
    unsigned m_displayStartChanges = 0;
    bool m_interlaced480 = false;
    bool m_primitivesSinceDrawEnv = false;
    bool m_drawEnvFrameThisVSync = false;
    bool m_frameStartPending = false;
    unsigned m_drawEnvFrames = 0;
    unsigned m_fpsVSyncs = 0;
    float m_guestFPS = 0.0f;
    OverdrawStats m_writtenOverdraw, m_readOverdraw;
    bool m_hasOverdrawStats = false;
    bool m_overdrawDirty = false;
    // Whether the statistics were on when the frame being drawn started, so its counts by kind are complete.
    bool m_kindsComplete = false;
    // Four counts per pixel, one per kind of command, in the order of OverdrawKind.
    std::vector<float> m_writtenOverdrawPixels, m_readOverdrawPixels;
    std::deque<OverdrawFrame> m_overdrawHistory;
    unsigned m_overdrawGeneration = 0;
    GPU::LoggedList m_list, m_earlier;
    // The picture being drawn.
    uint32_t m_picture = 0;
    // A game that hasn't moved the display start for this many frames with drawing in them draws in the buffer it
    // shows, and nothing is kept until the next move. 16 is a picture every quarter of a second.
    static constexpr unsigned c_maxPictureFrames = 16;
    unsigned m_pictureFrames = 0;
    uint64_t m_lastPictureFrame = 0;
    // Whether everything drawn since the last move is in the log, and the same for the picture on screen.
    bool m_keepEarlier = false;
    bool m_shownComplete = false;
    Slice m_vram;
    // The VRAM before an upload still in progress.
    Slice m_uploadVram;
    GPU::DrawEnvironment m_environment = {};
    // Read at each frame boundary, before the frame's first command changes it.
    GPU::DrawEnvironment m_frameEnvironment = {};
    bool m_frameEnvironmentValid = false;
    // Whether the GP1(09h) gate was open at any point of the logged frame.
    bool m_secondBankOpen = false;
    float m_impact = 1.0f / 256.0f;
    float m_decayRate = 1.0f / 1024.0f;

    std::array<OpenGL::ivec2, 3 * 0x10000> m_vertices;
    unsigned m_verticesCount = 0;

    OpenGL::Framebuffer m_writtenHeatmapFB, m_readHeatmapFB, m_writtenHighlightFB, m_readHighlightFB;
    OpenGL::Texture m_writtenHeatmapTex, m_readHeatmapTex, m_writtenHighlightTex, m_readHighlightTex;
    // The heatmaps accumulate into these during a frame, and are copied to the displayed ones when it ends.
    OpenGL::Framebuffer m_writtenAccumFB, m_readAccumFB;
    OpenGL::Texture m_writtenAccumTex, m_readAccumTex;
    // The same counts split by kind of command, one channel each. Only drawn while the statistics are on.
    OpenGL::Framebuffer m_writtenKindsFB, m_readKindsFB;
    OpenGL::Texture m_writtenKindsTex, m_readKindsTex;
    OpenGL::VertexArray m_vao;
    OpenGL::VertexBuffer m_vbo;
    OpenGL::Program m_program;

    void addHighlighted(GPU::Logged::PixelOp op);
    void addTri(OpenGL::ivec2& v1, OpenGL::ivec2& v2, OpenGL::ivec2& v3);
    void flush();

    friend class Widgets::GPULogger;
};

}  // namespace PCSX
