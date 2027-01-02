/***************************************************************************
 *   Copyright (C) 2019 PCSX-Redux authors                                 *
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

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <magic_enum/magic_enum_all.hpp>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "support/eventbus.h"
#include "support/file.h"
#include "support/list.h"
#include "support/opengl.h"
#include "support/polyfills.h"
#include "support/slice.h"

namespace PCSX {
class UI;
class GPUDumper;
class GPULogger;
struct SaveStateWrapper;

// GP0 / GP1 packet-layout constants. Each constant names the bit-field
// width that the PSX protocol assigns to a particular packet payload
// slot. The packet constructors and the GP0 command dispatcher decode
// these slots with `value & mask` / `(value >> shift) & mask` shapes;
// the constants below give those expressions hardware-anchored names
// without changing the constructor logic. The raw env-packet preserve
// sites (m_textureWindowRaw, m_drawingStartRaw, m_drawingEndRaw,
// m_drawingOffsetRaw) keep their inline literals because they are
// protocol-visible logging fields rather than decoded math.

// GP0 command words carry the command byte in bits 24..28 and the
// payload in bits 0..23. The 24-bit payload mask is the wire shape
// shared by every env-class packet constructor.
static constexpr uint32_t c_PacketInfoMask = 0x00ffffff;

// Coordinate field widths. PSX vertex coordinates pack as 11-bit
// signed values (sign-extended after extraction); draw-area positions
// pack as 10-bit X / 9-bit Y; horizontal display range as 12-bit X
// pairs; CLUT selectors as 6-bit X / 9-bit Y; texture-window fields
// as 5-bit selectors. With a second VRAM bank the drawing-area,
// display-start and CLUT Y fields carry a 10th bit (the upper-bank bit);
// they are decoded full-width and the gate/fitment is resolved downstream
// via resolveVramY rather than masked away at decode.
static constexpr uint32_t c_Coord9Mask = 0x1ff;
static constexpr uint32_t c_Coord10Mask = 0x3ff;
static constexpr uint32_t c_Coord11Mask = 0x7ff;
static constexpr uint32_t c_Coord12Mask = 0xfff;
static constexpr uint32_t c_ClutXFieldMask = 0x3f;
static constexpr uint32_t c_ClutYFieldMask = c_Coord10Mask;
static constexpr uint32_t c_TWindowFieldMask = 0x1f;

// Field shifts. The CLUT half-word packs X at bits 0..5 and Y at bits
// 6..14. The DrawingOffset packs X at bits 0..10 and Y at bits 11..21.
// The DrawingArea positions pack X at bits 0..9 and Y at bits 10..18.
// The horizontal display range packs x0 at bits 0..11 and x1 at bits
// 12..23.
static constexpr int c_ClutYShift = 6;
static constexpr int c_DrawingOffsetYShift = 11;
static constexpr int c_DrawingAreaYShift = 10;
static constexpr int c_HorizDisplayRangeX1Shift = 12;

class GPU {
  public:
    template <typename T, unsigned bits>
    static constexpr T signExtend(const T value) {
        struct {
            T value : bits;
        } t;
        return t.value = value;
    }

    uint32_t readStatus();
    // GPUSTAT as the CPU reads it from 1F801814h: readStatus() plus the bits that follow the
    // beam position.
    uint32_t readStatusFromBus();
    struct BeamPosition {
        uint32_t line;  // scanline in the frame, 0 at the top of the frame
        bool field;     // the interlace field flag, GPUSTAT.13 on a v2 GPU
        bool active;    // between the GP1(07h) Y1 and Y2 lines
    };
    BeamPosition beamPosition();
    // GP1(07h) Y1 and Y2. Before the first GP1(07h) and after GP1(00h) they are Y1=10h, Y2=100h
    // (kDefaultVerticalRange). With Y1 == Y2 no line is displayed and no vblank IRQ comes.
    std::pair<uint32_t, uint32_t> verticalRange() const {
        return {m_statusControl[7] & 0x3ff, (m_statusControl[7] >> 10) & 0x3ff};
    }
    // GP1(06h) X1 and X2, in video cycles. GP1(00h) sets X1=200h, X2=C00h.
    std::pair<uint32_t, uint32_t> horizontalRange() const {
        return {m_statusControl[6] & 0xfff, (m_statusControl[6] >> 12) & 0xfff};
    }
    static constexpr uint32_t kDefaultHorizontalRange = 0x06000000 | (0xc00 << 12) | 0x200;
    static constexpr uint32_t kDefaultVerticalRange = 0x07000000 | (0x100 << 10) | 0x10;
    // GP1(08h) bits 2 and 5. PAL skips rows the same way as NTSC (nugget tests/gpu/dfe-modes: SCPH-1000,
    // SCPH-5501 and SCPH-7001).
    bool is480i() const { return (m_statusControl[8] & 0x24) == 0x24; }
    // When 0 or 1, readStatusFromBus() reports this as GPUSTAT.31 in 480i instead of following the
    // emulated beam, and leaves GPUSTAT.13 clear. Set by the GPU dump player.
    int8_t m_fieldOverride = -1;
    // The interlace field flag a v2 GPU reports as GPUSTAT.13. While GP1(08h).5 is set the counters
    // toggle it on the last scanline of every frame, and the frame it is set in is the long one;
    // while GP1(08h).5 is clear it holds. GP1(00h) sets it.
    bool m_fieldFlag = true;
    // A GPUSTAT read in the two hblanks after GP1(00h) returns bit 23 from before it (measured on v0
    // and v2 straight after the write, and the new value two hblanks later). GP1(03h) ends the hold.
    uint64_t m_resetHoldUntil = 0;
    uint32_t m_resetHoldStatus = 0;
    // Set while restoreState() replays the GP1 bank: the counters may not be restored yet, and
    // reading them would advance them, so the replay leaves the field flag alone.
    bool m_replayingGP1 = false;
    // True when the Deinterlace setting draws both fields of a 480i frame. GPU dumps record the
    // accurate path: the dump player's GPU sets m_neverDeinterlace, and the emulated GPU draws one
    // field at a time while a dump is armed, so the dump's initial VRAM upload holds accurate fields.
    bool deinterlace();
    bool m_neverDeinterlace = false;
    // How many rows of [y0, y1) are drawn when rows of parity skipParity are skipped (-1: none).
    static uint32_t drawnRows(int y0, int y1, int skipParity);
    // Returns true when MADR and BCR are already set.
    bool dma(uint32_t madr, uint32_t bcr, uint32_t chcr);
    static void gpuInterrupt();

    // 2MB VRAM addressing. Two independent axes decide how an access resolves:
    // the GP1(09h).0 bank gate (runtime, below) and the emulated VRAM fitment
    // (1MB retail vs 2MB, a setting). resolveVramY() is the single chokepoint
    // every VRAM Y-addressing site should route through.
    bool vram2MBGateOpen() const { return m_vram2MBGateOpen; }
    bool vram2MBFitted() const;
    unsigned resolveVramY(unsigned y) const;
    bool vramOpenBus(unsigned y) const;
    // Value the GPU data bus floats to for an open-bus (unpopulated upper bank)
    // read. Hardware-measured on retail 1MB boards (SCPH-1001, SCPH-5501).
    static constexpr uint16_t kVramOpenBusValue = 0xFFFF;
    struct BlitVramVram;
    // GP0(80h) copies each row in pieces of this many pixels.
    static constexpr unsigned c_vramCopyPiece = 128;
    // GP0(80h) on a CPU copy of VRAM, with the settings of GP0(E6h).
    void copyVramRect(uint16_t *vram, const BlitVramVram &copy, uint16_t setMask, bool checkMask) const;

    // Called whenever the bank gate or fitment changes, so a backend can resync
    // any derived state (e.g. the soft renderer's effective drawable height).
    virtual void vramConfigChanged() {}
    // Called before the bank gate changes. A backend rasterizing off-thread must finish the
    // primitives already queued, which were issued under the old gate.
    virtual void drainRenderer() {}
    // Draws the primitives that are still batched, before a register they depend on changes.
    virtual void flushBatch() {}

    // These set and clear the IRQ1 flag, which readStatus mirrors into GPUSTAT.24. The interrupt is raised by
    // the flag going up, and clearing the flag leaves I_STAT alone (nugget tests/gpu/irq).
    void requestIRQ1() {
        if (!m_irq1Flag && !m_detached) g_emulator->m_mem->setIRQ(2);
        m_irq1Flag = true;
    }
    void acknowledgeIRQ1() { m_irq1Flag = false; }

    // A detached GPU is an extra instance that is not wired to the emulated machine, such as the one
    // used to play back GPU dumps. It raises no interrupts, touches no emulator settings, and logs
    // into its own GPULogger instead of the global one.
    void detach(GPULogger *logger) {
        m_detached = true;
        m_logger = logger;
    }
    bool isDetached() const { return m_detached; }
    void setDumper(GPUDumper *dumper) { m_dumper = dumper; }
    // True when no GP0 command is partially received, so a dump can start cleanly.
    bool isIdle() const { return m_processor == &m_defaultProcessor; }
    // True while VRAM-to-CPU words are queued for readData(). Not part of a save state.
    bool hasPendingReadback() { return m_readFifo->size() != 0; }
    // The last word written for a given GP1 command.
    uint32_t getStatusControl(uint8_t cmd) const { return m_statusControl[cmd]; }
    // The logger's replay sets the display mode its commands were sent in, which decides whether they skip rows.
    void setReplayDisplayMode(uint32_t value) { m_statusControl[8] = value; }
    // The last GP0(E3h), GP0(E4h) and GP0(E5h) words, low 24 bits.
    uint32_t getDrawingStartRaw() const { return m_drawingStartRaw; }
    uint32_t getDrawingEndRaw() const { return m_drawingEndRaw; }
    uint32_t getDrawingOffsetRaw() const { return m_drawingOffsetRaw; }

    // Polygons, lines and rectangles are clipped to this area, set with GP0(E3h) and GP0(E4h). Both corners are
    // inside it, and it's empty if it ends before it starts.
    struct DrawingArea {
        uint16_t x0 = 0, y0 = 0, x1 = 1023, y1 = 1023;
        bool empty() const { return (x1 < x0) || (y1 < y0); }
        // What a command that ignores the drawing area has.
        bool unclipped() const { return (x0 == 0) && (y0 == 0) && (x1 == 1023) && (y1 == 1023); }
        bool contains(unsigned x, unsigned y) const { return (x >= x0) && (x <= x1) && (y >= y0) && (y <= y1); }
    };
    DrawingArea drawingArea() const {
        const auto x = [](uint32_t raw) { return uint16_t(raw & c_Coord10Mask); };
        const auto y = [](uint32_t raw) { return uint16_t((raw >> c_DrawingAreaYShift) & c_Coord10Mask); };
        return {x(m_envRaw[3]), y(m_envRaw[3]), x(m_envRaw[4]), y(m_envRaw[4])};
    }

    bool m_showCfg = false;
    bool m_showDebug = false;
    virtual bool configure() = 0;
    virtual void debug() = 0;
    virtual ~GPU();

    void serialize(SaveStateWrapper *);
    void deserialize(const SaveStateWrapper *);
    void restoreEnvironment(const uint8_t *env, uint32_t status);

    // The GPU half of a save state, kept in memory: what serialize() writes, without the protobuf.
    struct Snapshot {
        uint32_t status;
        uint32_t control[256];
        uint8_t env[24];
        std::vector<uint16_t> vram;
        uint32_t dataRet = 0;
        uint32_t queryKeep = 0;
    };
    void snapshot(Snapshot &);
    void restore(const Snapshot &);

    // The texture page, texture window, drawing area, offset and mask setting a frame starts from, so the
    // GPU logger can replay a frame from its own start rather than from wherever the last pass left them.
    struct DrawEnvironment {
        uint32_t tpage, twindow, areaStart, areaEnd, offset, mask;
        // The GP1 words for the display, in the order a dump sends them.
        static constexpr unsigned c_displayCommands[6] = {3, 8, 6, 7, 5, 4};
        uint32_t display[6];
        uint32_t displayMode() const { return display[1]; }
        // Whether the GP1(09h) gate to the second bank of VRAM is open.
        bool bankOpen = false;
        bool irq1 = false;
    };
    DrawEnvironment drawEnvironment() const;
    void restoreDrawEnvironment(const DrawEnvironment &);
    // Puts back what a replay changed. display is false when none of its GP1 commands ran, which leaves the
    // display alone. The rows of an unfinished GP0(A0h) aren't in the log, so they are written again.
    void endReplay(const DrawEnvironment &live, bool display);
    // Writes the rows of an unfinished GP0(A0h) to a dump as an upload of their own.
    void encodeUnfinishedUpload(GPUDumper &) const;
    // Whether an unfinished GP0(A0h), whose rows aren't in the log yet, has written any that need the second bank.
    bool unfinishedUploadNeedsBank() const { return m_blitRamVram.landedRowsNeedBank(); }

  private:
    // A reset isn't logged, so nothing logged before it can be replayed.
    void clearLog();
    void restoreState(uint32_t status, const uint16_t *vram, unsigned vramRows, const uint8_t *env);
    uint32_t s_usedAddr[3];
    bool CheckForEndlessLoop(uint32_t laddr);
    uint32_t gpuDmaChainSize(uint32_t addr, bool oneNode = false);
    static uint32_t dmaUploadCycles(uint64_t blocks, uint32_t blockSize);
    static uint32_t dmaDownloadCycles(uint64_t blocks, uint32_t blockSize);
    virtual void resetBackend() = 0;

  public:
    GPU();
    int init(UI *);
    virtual int initBackend(UI *) = 0;
    virtual int shutdown() = 0;
    uint32_t readData();
    void writeData(uint32_t gdata);
    void directDMAWrite(const uint32_t *feed, int transferSize, uint32_t hwAddr);
    void directDMARead(uint32_t *dest, int transferSize, uint32_t hwAddr);
    uint32_t chainedDMAWrite(uint32_t hwAddr, bool oneNode = false);
    void finishList(uint32_t end);
    void resumeDMA();
    void writeStatus(uint32_t gdata);
    virtual void setOpenGLContext() {}

    virtual void vblank(bool fromGui = false) = 0;
    // Draws the current display into the GUI's offscreen target without stepping any
    // emulated state, unlike vblank(). The GUI flips afterwards.
    virtual void presentFromGui() = 0;
    virtual void addVertex(short sx, short sy, int64_t fx, int64_t fy, int64_t fz) {
        throw std::runtime_error("Not yet implemented");
    }
    virtual void pgxpMemory(unsigned int addr, unsigned char *pVRAM) {}
    virtual void pgxpCacheVertex(short sx, short sy, const unsigned char *_pVertex) {
        throw std::runtime_error("Not yet implemented");
    }

    virtual void setDither(int setting) = 0;
    void reset() {
        clearLog();
        resetBackend();
        m_irq1Flag = false;
        drainRenderer();
        m_vram2MBGateOpen = false;
        m_dmaDirection = 0;
        m_dma2Waiting = false;
        m_drawBusyUntil = 0;
        m_copyDrawUntil = 0;
        m_copyDrawCycles = 0;
        m_copyBusyUntil = 0;
        vramConfigChanged();
        m_dataRet = 0;
        m_queryKeep = 0;
        m_readLatchPending = false;
        m_readFifo->reset();
        m_processor->reset();
        m_defaultProcessor.setActive();
        m_fieldFlag = true;
        m_resetHoldUntil = 0;
        m_statusControl[7] = kDefaultVerticalRange;
        m_statusControl[6] = kDefaultHorizontalRange;
        m_statusControl[5] = 0x05000000;
        m_statusControl[3] = 0x03000001;
        m_statusControl[4] = 0x04000000;
        m_statusControl[8] = 0x08000000;
        for (unsigned i = 0; i < 7; i++) m_envRaw[i] = (0xe0 + i) << 24;
        resetDrawState();
    }
    virtual void clearVRAM() = 0;
    virtual GLuint getVRAMTexture() = 0;
    virtual void setLinearFiltering() = 0;
    virtual void setCachedDithering(bool value) = 0;

    static std::unique_ptr<GPU> getSoft();
    static std::unique_ptr<GPU> getOpenGL();

    enum class Ownership { BORROW, ACQUIRE };
    virtual Slice getVRAM(Ownership = Ownership::BORROW) = 0;
    // The same for a caller that is done with it before the GPU gets anything else to do.
    virtual Slice peekVRAM() { return getVRAM(); }
    // A DMA brought a list of commands, and this was the last of them. More may take a while.
    virtual void endOfList() {}
    enum class PartialUpdateVram : bool { Synchronous, Asynchronous };
    virtual void partialUpdateVRAM(int x, int y, int w, int h, const uint16_t *pixels,
                                   PartialUpdateVram = PartialUpdateVram::Asynchronous) = 0;
    // GP0(A0h) CPU-to-VRAM upload. Unlike partialUpdateVRAM, it obeys the GP0(E6h) mask setting.
    virtual void uploadVRAM(int x, int y, int w, int h, const uint16_t *pixels,
                            PartialUpdateVram = PartialUpdateVram::Asynchronous) = 0;

    struct ScreenShot {
        Slice data;
        uint16_t width, height;
        enum { BPP_16, BPP_24 } bpp;
    };
    // The displayed part of VRAM.
    virtual ScreenShot takeScreenShot() { return takeScreenShot(m_display.info.depth == CtrlDisplayMode::CD_24BITS); }

    struct GPUStats {
        unsigned triangles = 0;
        unsigned texturedTriangles = 0;
        unsigned rectangles = 0;
        unsigned sprites = 0;
        unsigned pixelWrites = 0;
        unsigned pixelReads = 0;
        unsigned texelReads = 0;
        GPUStats &operator+=(const GPUStats &stats) {
            triangles += stats.triangles;
            texturedTriangles += stats.texturedTriangles;
            rectangles += stats.rectangles;
            sprites += stats.sprites;
            pixelWrites += stats.pixelWrites;
            pixelReads += stats.pixelReads;
            texelReads += stats.texelReads;
            return *this;
        }
    };

    enum class BlendFunction;
    enum class Shading;
    enum class Textured;
    enum class Blend;
    enum class Modulation;

    struct Logged;
    typedef Intrusive::List<Logged> LoggedList;
    struct Logged : public LoggedList::Node {
        enum class Origin { DATAWRITE, CTRLWRITE, DIRECT_DMA, CHAIN_DMA, REPLAY };
        enum class PixelOp { READ, WRITE };
        struct DrawLogSettings {
            enum class ColorFormat { Expanded, HTML, None };
            ColorFormat colorFormat = ColorFormat::Expanded;
        };

        typedef std::function<void(OpenGL::ivec2, OpenGL::ivec2, OpenGL::ivec2)> AddTri;

        // Sparse edits of a node's decoded fields. Replay draws an edited copy; the node is left alone.
        struct Overlay {
            std::optional<uint32_t> colors[4];
            std::optional<int> x[4], y[4];
            std::optional<BlendFunction> blendFunction;
            // Type changes that keep the data layout: replay draws the node as its sibling instantiation.
            std::optional<Blend> blend;
            std::optional<Shading> shading;
            std::optional<Modulation> modulation;
            // Texture off drops the UV, CLUT and texture page fields: replay draws the untextured type.
            std::optional<Textured> textured;
            // A textured colour of 0x80 is 1.0 and an untextured one is direct, so an untextured copy of a
            // textured node shows at half brightness unless its colours are doubled.
            bool doubleColors = false;
            bool empty() const {
                for (unsigned i = 0; i < 4; i++) {
                    if (colors[i] || x[i] || y[i]) return false;
                }
                return !blendFunction && !blend && !shading && !modulation && !textured && !doubleColors;
            }
            static uint32_t doubled(uint32_t color) {
                uint32_t ret = 0;
                for (unsigned shift = 0; shift < 24; shift += 8) {
                    ret |= std::min<uint32_t>(((color >> shift) & 0xff) * 2, 0xff) << shift;
                }
                return ret;
            }
        };

        Logged() = default;
        // Copies start without an overlay.
        Logged(const Logged &other)
            : LoggedList::Node(other),
              frame(other.frame),
              picture(other.picture),
              draws(other.draws),
              value(other.value),
              length(other.length),
              pc(other.pc),
              origin(other.origin),
              field(other.field),
              area(other.area),
              enabled(other.enabled),
              highlight(other.highlight) {}
        Logged &operator=(const Logged &other) {
            LoggedList::Node::operator=(other);
            frame = other.frame;
            picture = other.picture;
            draws = other.draws;
            value = other.value;
            length = other.length;
            pc = other.pc;
            origin = other.origin;
            field = other.field;
            area = other.area;
            enabled = other.enabled;
            highlight = other.highlight;
            overlay.reset();
            return *this;
        }
        virtual ~Logged() {}
        virtual std::string_view getName() = 0;
        virtual void drawLogNode(unsigned itemIndex, const DrawLogSettings &) = 0;
        void drawColorBox(uint32_t color, unsigned itemIndex, unsigned colorIndex, const DrawLogSettings &settings);
        virtual void execute(GPU *) = 0;
        virtual void generateStatsInfo() = 0;
        virtual void cumulateStats(GPUStats *) = 0;
        virtual void getVertices(AddTri &&, PixelOp) = 0;
        virtual bool isInside(unsigned x, unsigned y) { return false; }
        virtual bool editable() const { return false; }
        // Whether replay reads an edited colour in this slot, once the edits' type changes apply.
        virtual bool colorEditable(unsigned slot, const Overlay *edits) const { return false; }
        // The type parameters an edit can change; unset where the node has no such parameter, or where
        // changing it would change the data layout.
        virtual std::optional<Blend> blendType() const { return {}; }
        virtual std::optional<Shading> shadingType() const { return {}; }
        virtual std::optional<Modulation> modulationType() const { return {}; }
        // Set on textured nodes only: an untextured node has no texture fields to turn on.
        virtual std::optional<Textured> texturedType() const { return {}; }
        // Calls sink with an edited copy of the node, of the type the edits ask for, or with the node itself if it
        // can't be edited.
        using EditedSink = std::function<void(Logged &)>;
        virtual void withEdits(const Overlay &, const EditedSink &sink) { sink(*this); }
        void executeEdited(GPU *gpu, const Overlay &edits) {
            withEdits(edits, [gpu](Logged &node) { node.execute(gpu); });
        }
        // Writes the node to a GPU dump, as the GP0 or GP1 words that decode to it.
        virtual void encode(GPUDumper &) const = 0;
        void encodeEdited(GPUDumper &out, const Overlay &edits) {
            withEdits(edits, [&out](Logged &node) { node.encode(out); });
        }
        virtual void drawEditor(Overlay &) {}
        // Calls f with the shading and the blending the edits ask for, for the nodes that can change both.
        template <Shading shading, Blend blend, typename F>
        static void withEditedShading(const Overlay &edits, F &&f) {
            const auto withBlend = [&]<Shading s>() {
                if (edits.blend.value_or(blend) == Blend::Off) {
                    f.template operator()<s, Blend::Off>();
                } else {
                    f.template operator()<s, Blend::Semi>();
                }
            };
            if (edits.shading.value_or(shading) == Shading::Flat) {
                withBlend.template operator()<Shading::Flat>();
            } else {
                withBlend.template operator()<Shading::Gouraud>();
            }
        }
        void addLine(AddTri &&, int x1, int y1, int x2, int y2);
        static uint32_t encodeXY(int x, int y) { return (uint32_t(x) & 0x7ff) | ((uint32_t(y) & 0x7ff) << 16); }

        uint64_t frame;
        // Counts the moves of the display start: what is drawn between two of them is one picture.
        uint32_t picture = 0;
        // Whether the command can write VRAM.
        bool draws = false;
        uint32_t value, length;
        uint32_t pc;

        Origin origin;
        // GPUSTAT.31 when the command was logged in NTSC 480i, where the renderers skip the rows of that field.
        // -1 in the other modes.
        int8_t field = -1;
        // The drawing area a polygon, line or rectangle was sent with. The other commands ignore it, and keep all of
        // VRAM here.
        DrawingArea area;

        bool enabled = true;
        bool highlight = false;
        std::unique_ptr<Overlay> overlay;

      protected:
        static void editColor(Overlay &, unsigned i, uint32_t current);
        static void editXY(Overlay &, unsigned i, int currentX, int currentY);
        static void editBlendFunction(Overlay &, BlendFunction current);
        static void editBlend(Overlay &, Blend current);
        static void editShading(Overlay &, Shading current);
        static void editModulation(Overlay &, Modulation current);
        static void editTexture(Overlay &);
        static bool isInsideTriangle(int x, int y, int x1, int y1, int x2, int y2, int x3, int y3);
        static bool isInsideLine(int x, int y, int x1, int y1, int x2, int y2);
        // The GPU drops a line segment that spans 1024 or more columns or 512 or more rows (SCPH-5501,
        // gpu-raster-phase14).
        static bool lineOverLimit(int x1, int y1, int x2, int y2) {
            return (std::abs(x2 - x1) >= 1024) || (std::abs(y2 - y1) >= 512);
        }
        // The pixel address wraps modulo 2048 on both axes, and vertex plus offset sums range over
        // -2048..2046, so VRAM pixel x, y is also reached by a primitive covering x - 2048 or y - 2048. The clip to
        // the drawing area comes after the wrap.
        template <typename Test>
        bool isInsideWrapped(unsigned x, unsigned y, Test &&test) const {
            if (!area.contains(x, y)) return false;
            const int ix = int(x), iy = int(y);
            return test(ix, iy) || test(ix - 2048, iy) || test(ix, iy - 2048) || test(ix - 2048, iy - 2048);
        }
    };

  private:
    uint32_t m_statusControl[256];
    bool m_irq1Flag = false;
    uint32_t m_envRaw[7];
    bool m_detached = false;
    GPULogger *m_logger = nullptr;
    GPUDumper *m_dumper = nullptr;

    class Buffer {
      public:
        Buffer(uint32_t value) : m_value(SWAP_LE32(value)) {
            m_data = &m_value;
            m_size = 1;
        }
        Buffer(const uint32_t *ptr, size_t size) : m_size(size), m_data(ptr) {}
        Buffer(const Buffer &other) = delete;
        Buffer(Buffer &&other) = delete;
        Buffer &operator=(const Buffer &other) = delete;
        Buffer &operator=(Buffer &&other) = delete;
        bool isEmpty() const { return m_size == 0; }
        void rewind() {
            m_data--;
            m_size++;
        }
        void consume(size_t size) {
            m_data += size;
            m_size -= size;
        }
        uint32_t get() {
            if (isEmpty()) return 0;
            m_size--;
            return SWAP_LE32(*m_data++);
        }
        size_t size() { return m_size; }
        const uint32_t *data() { return m_data; }

      private:
        uint32_t m_value;
        size_t m_size;
        const uint32_t *m_data;
    };

    class Command {
      public:
        Command() : m_gpu(nullptr) {}
        Command(GPU *parent) : m_gpu(parent) {}
        virtual ~Command() {}
        virtual void processWrite(Buffer &, Logged::Origin, uint32_t value, uint32_t length);
        virtual void reset() {}
        // GP1(00h) and GP1(01h) end a command whose words haven't all come. value is the GP1 word.
        virtual void cut(uint32_t value) { reset(); }
        void setActive() { m_gpu->m_processor = this; }

      protected:
        GPU *m_gpu;

      private:
        void setGPU(GPU *gpu) { m_gpu = gpu; }

        friend class GPU;
    };

  public:
    // GP0(80h), A0h and C0h address every pixel modulo the VRAM size: the column wraps at 1024 and
    // each row goes through resolveVramY, so a rectangle running past an edge carries on at the
    // opposite one. Measured on v2 silicon (SCPH-1001, gpu-transfer-ffff): a 1024 wide upload at
    // x=256 writes columns 256..1023 then 0..255 of the same rows. Returns whether the rectangle
    // runs past the right edge.
    static bool wrapTransferOrigin(unsigned &x, unsigned &y, unsigned w) {
        x &= c_Coord10Mask;
        y &= c_Coord10Mask;
        return x + w > 1024;
    }

    // A GP0(80h), A0h or C0h rectangle as the GPU decodes it from the parameters as sent.
    struct TransferArea {
        unsigned x, y, w, h;
        bool wraps;
    };
    static TransferArea decodeTransfer(unsigned x, unsigned y, unsigned w, unsigned h) {
        // psx-spx "Masking for COPY Commands": effective transfer size is
        // Xsiz_eff = ((Xsiz-1) AND 3FFh)+1, Ysiz_eff = ((Ysiz-1) AND 1FFh)+1.
        TransferArea a = {x, y, ((w - 1) & 0x3ff) + 1, ((h - 1) & 0x1ff) + 1, false};
        a.wraps = wrapTransferOrigin(a.x, a.y, a.w);
        return a;
    }

    // The rows the transfers address, taken from the bank gate and the fitted VRAM when a command is
    // received, so a logged transfer keeps the rows it touched if the gate moves later. Rows wrap at
    // wrap, and nothing is written to or read from the ones at present and above.
    struct TransferRows {
        unsigned wrap = 512, present = 512;
        struct Span {
            unsigned y, h;
        };
        // The spans of rows covered by h rows (512 at most) starting at y. Returns how many, 0 to 2.
        unsigned spans(unsigned y, unsigned h, Span out[2]) const;
        unsigned count(unsigned y, unsigned h) const;
        bool contains(unsigned py, unsigned y, unsigned h) const {
            return (py < present) && (((py - y) & (wrap - 1)) < h);
        }
    };
    TransferRows transferRows() const {
        if (!vram2MBGateOpen()) return {512, 512};
        return {1024, vram2MBFitted() ? 1024u : 512u};
    }

    // Whether column px lies in the w columns starting at x, counting the wrap at 1024.
    static bool inTransferColumns(unsigned px, unsigned x, unsigned w) { return ((px - x) & c_Coord10Mask) < w; }

    enum class Shading { Flat, Gouraud };
    enum class Shape { Tri, Quad };
    enum class Textured { No, Yes };
    enum class Blend { Off, Semi };
    enum class Modulation { On, Off };
    enum class LineType { Simple, Poly };
    enum class Size { Variable, S1, S8, S16 };

    enum class BlendFunction {
        HalfBackAndHalfFront,
        FullBackAndFullFront,
        FullBackSubFullFront,
        FullBackAndQuarterFront
    };
    enum class TexDepth { Tex4Bits, Tex8Bits, Tex16Bits };

    struct EmptyColor {};

    struct ClearCache final : public Logged {
        std::string_view getName() override { return "Clear Cache"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
    };

    struct FastFill final : public Command, public Logged {
        std::string_view getName() override { return "Fast Fill"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { draw(gpu); }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override;
        void getVertices(AddTri &&, PixelOp) override;
        FastFill(GPU *parent) : Command(parent) {}
        // Sends the fill to the GPU, split where it runs past the last column or the last addressable
        // row, since both wrap. Returns whether it wrapped.
        bool draw(GPU *gpu) const;
        // Sends x, y, w, h to the GPU as they are, without the GP0(02h) decode or the wrap: for a
        // fill the emulator makes up itself, whose rectangle is already resolved.
        void drawResolved(GPU *gpu) { gpu->write0(this); }
        void processWrite(Buffer &, Logged::Origin, uint32_t value, uint32_t length) override;
        void reset() override { m_state = READ_COLOR; }
        bool isInside(unsigned x, unsigned y) override {
            Rect r[4];
            unsigned n = rects(r);
            for (unsigned i = 0; i < n; i++) {
                if ((x >= r[i].x) && (y >= r[i].y) && (x < r[i].x + r[i].w) && (y < r[i].y + r[i].h)) return true;
            }
            return false;
        }

        struct Rect {
            unsigned x, y, w, h;
        };
        // The rectangle the GPU decodes from the parameters as sent (x, y, w, h below).
        Rect decoded() const;
        // The rectangles the fill writes: none when the decoded width or height is 0, else one, and two or
        // four where the columns run past 1024 or the rows past wrapHeight.
        unsigned rects(Rect out[4]) const;

        uint32_t color;
        // The parameters as sent: the 16-bit halves of the second and third words. The copies
        // draw() hands to write0() hold one resolved rectangle here instead.
        unsigned x, y, w, h;
        // Row count the fill wraps at, taken from the bank gate when the command is received
        // (512 closed, 1024 open), so a logged fill replays and hit-tests like the live one.
        unsigned wrapHeight = 512;

        bool clipped = false;

      private:
        enum { READ_COLOR, READ_XY, READ_WH } m_state = READ_COLOR;
    };

    struct BlitVramVram final : public Command, public Logged {
        std::string_view getName() override { return "VRAM to VRAM blit"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override {
            auto copy = resolved();
            gpu->write0(&copy);
        }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override;
        void getVertices(AddTri &&, PixelOp) override;
        BlitVramVram(GPU *parent) : Command(parent) {}
        void processWrite(Buffer &, Logged::Origin, uint32_t value, uint32_t length) override;
        void reset() override { m_state = READ_COMMAND; }
        bool isInside(unsigned x, unsigned y) override {
            const auto r = resolved();
            return inTransferColumns(x, r.dX, r.w) && rows.contains(y, r.dY, r.h);
        }
        // A copy holding the decoded rectangles, the form write0() takes.
        BlitVramVram resolved() const;

        // The parameters as sent: the 16-bit halves of the three words. Decoded by resolved().
        unsigned sX, sY, dX, dY, w, h;
        TransferRows rows;

        // Set on the resolved copy: the source or destination runs past column 1023.
        bool clipped = false;

      private:
        enum { READ_COMMAND, READ_SRC_XY, READ_DST_XY, READ_HW } m_state = READ_COMMAND;
    };

    struct BlitRamVram final : public Command, public Logged {
        std::string_view getName() override { return "RAM to VRAM blit"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override;
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override;
        void getVertices(AddTri &&, PixelOp) override;
        BlitRamVram() {}
        BlitRamVram(GPU *parent) : Command(parent) {}
        BlitRamVram(const BlitRamVram &other) {
            x = other.x;
            y = other.y;
            w = other.w;
            h = other.h;
            rows = other.rows;
            m_stride = other.m_stride;
            data.copy(other.data);
        }
        BlitRamVram(BlitRamVram &&) = delete;
        void processWrite(Buffer &, Logged::Origin, uint32_t value, uint32_t length) override;
        void reset() override;
        // GP1(00h) or GP1(01h), the word in value, ends an unfinished upload. What it wrote is logged as uploads
        // of their own. With GP1(01h) that includes the partial row, which is written here.
        void endEarly(uint32_t value, bool writeHeldRow);
        bool landedRowsNeedBank() const { return (m_rowsLanded != 0) && (m_landedInBank || m_gpu->vram2MBGateOpen()); }
        // Writes the rows an unfinished upload has completed once more.
        void landRowsAgain();
        void encodeLandedRows(GPUDumper &, uint32_t mask) const;
        bool isInside(unsigned x, unsigned y) override {
            const auto a = decoded();
            return inTransferColumns(x, a.x, a.w) && rows.contains(y, a.y, a.h);
        }
        TransferArea decoded() const { return decodeTransfer(x, y, w, h); }

        // The parameters as sent: the 16-bit halves of the two words. Decoded by decoded().
        unsigned x, y, w, h;
        TransferRows rows;
        Slice data;

      private:
        enum { READ_COMMAND, READ_XY, READ_HW, READ_PIXELS } m_state = READ_COMMAND;
        std::string m_data;
        // Pixels per row in the data stream: the effective width before any X clip.
        unsigned m_stride = 0;
        unsigned m_rowsLanded = 0;
        // Whether one of them came while the gate to the second bank was open.
        bool m_landedInBank = false;
        void writeRow(GPU *gpu, const TransferRows &bank, unsigned row, const uint16_t *src, unsigned count,
                      PartialUpdateVram = PartialUpdateVram::Synchronous);
        void landRows(const uint16_t *src, size_t pixels);
        void logPart(unsigned row, unsigned width, unsigned height, uint32_t value);
    };

    struct BlitVramRam final : public Command, public Logged {
        std::string_view getName() override { return "VRAM to RAM blit"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override {}
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override;
        void getVertices(AddTri &&, PixelOp) override;
        BlitVramRam(GPU *parent) : Command(parent) {}
        void processWrite(Buffer &, Logged::Origin, uint32_t value, uint32_t length) override;
        void reset() override { m_state = READ_COMMAND; }
        TransferArea decoded() const { return decodeTransfer(x, y, w, h); }

        // The parameters as sent: the 16-bit halves of the two words. Decoded by decoded().
        unsigned x, y, w, h;
        TransferRows rows;

      private:
        enum { READ_COMMAND, READ_XY, READ_HW } m_state = READ_COMMAND;
    };

    struct TPage : public Logged {
        std::string_view getName() override { return "Texture Page"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void drawLogNodeCommon();
        void execute(GPU *gpu) override { gpu->write0(this); }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        TPage() {}
        TPage(uint32_t value);
        TPage(const TPage &other) = default;
        TPage(TPage &&other) = default;
        TPage &operator=(const TPage &other) = default;
        void setBlendFunction(BlendFunction function) {
            blendFunction = function;
            raw = (raw & ~0x60u) | (uint32_t(function) << 5);
        }
        uint32_t raw;
        unsigned tx, ty;
        BlendFunction blendFunction;
        TexDepth texDepth;
        bool dither;
        bool drawToDisplay;
        bool texDisable;
        bool xflip;
        bool yflip;
    };

    struct TWindow : public Logged {
        std::string_view getName() override { return "Texture Window"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        TWindow() {}
        TWindow(uint32_t value);
        TWindow(const TWindow &other) = default;
        TWindow(TWindow &&other) = default;
        TWindow &operator=(const TWindow &other) = default;
        unsigned x, y, w, h;
        uint32_t raw;
    };

    struct DrawingAreaStart : public Logged {
        std::string_view getName() override { return "Drawing Area Start"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        DrawingAreaStart(uint32_t value);
        DrawingAreaStart(const DrawingAreaStart &other) = default;
        DrawingAreaStart(DrawingAreaStart &&other) = default;
        DrawingAreaStart &operator=(const DrawingAreaStart &other) = default;
        unsigned x, y;
        uint32_t raw;
    };

    struct DrawingAreaEnd : public Logged {
        std::string_view getName() override { return "Drawing Area End"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        DrawingAreaEnd(uint32_t value);
        DrawingAreaEnd(const DrawingAreaEnd &other) = default;
        DrawingAreaEnd(DrawingAreaEnd &&other) = default;
        DrawingAreaEnd &operator=(const DrawingAreaEnd &other) = default;
        unsigned x, y;
        uint32_t raw;
    };

    struct DrawingOffset : public Logged {
        std::string_view getName() override { return "Drawing Offset"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        DrawingOffset() {}
        DrawingOffset(uint32_t value);
        DrawingOffset(const DrawingOffset &other) = default;
        DrawingOffset(DrawingOffset &&other) = default;
        DrawingOffset &operator=(const DrawingOffset &other) = default;
        int x, y;
        uint32_t raw;
    };

    struct MaskBit : public Logged {
        std::string_view getName() override { return "Mask Bit"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        MaskBit(uint32_t value);
        MaskBit(const MaskBit &other) = default;
        MaskBit(MaskBit &&other) = default;
        MaskBit &operator=(const MaskBit &other) = default;
        bool set, check;
        uint32_t raw;
    };

    template <Shading shading, Shape shape, Textured textured, Blend blend, Modulation modulation>
    struct Poly final : public Command, public Logged {
        static constexpr unsigned count = shape == Shape::Tri ? 3 : 4;

        std::string_view getName() override { return "Polygon"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        bool editable() const override { return true; }
        bool colorEditable(unsigned slot, const Overlay *edits) const override {
            if constexpr (textured == Textured::Yes) {
                const bool textureOff = edits && (edits->textured == Textured::No);
                if (!textureOff &&
                    (((edits && edits->modulation) ? *edits->modulation : modulation) == Modulation::Off)) {
                    return false;
                }
            }
            const Shading s = (edits && edits->shading) ? *edits->shading : shading;
            return s == Shading::Gouraud ? slot < count : slot == 0;
        }
        std::optional<Blend> blendType() const override { return blend; }
        std::optional<Shading> shadingType() const override { return shading; }
        std::optional<Modulation> modulationType() const override {
            if constexpr (textured == Textured::Yes) return modulation;
            return {};
        }
        std::optional<Textured> texturedType() const override {
            if constexpr (textured == Textured::Yes) return textured;
            return {};
        }
        void encode(GPUDumper &) const override;
        void withEdits(const Overlay &edits, const EditedSink &sink) override {
            withEditedShading<shading, blend>(edits,
                                              [&]<Shading s, Blend b>() { withEditedModulation<s, b>(edits, sink); });
        }
        template <Shading s, Blend b>
        void withEditedModulation(const Overlay &edits, const EditedSink &sink) const {
            // The modulation bit only exists in the layout of textured polygons.
            if constexpr (textured == Textured::No) {
                withEditsAs<textured, s, b, modulation>(edits, sink);
            } else if (edits.textured == Textured::No) {
                withEditsAs<Textured::No, s, b, Modulation::Off>(edits, sink);
            } else if (edits.modulation.value_or(modulation) == Modulation::On) {
                withEditsAs<textured, s, b, Modulation::On>(edits, sink);
            } else {
                withEditsAs<textured, s, b, Modulation::Off>(edits, sink);
            }
        }
        // The colour a vertex starts from before its edit: a raw texture decodes with neutral colours, and
        // an untextured copy of a node made raw starts from them too.
        uint32_t baseColor(unsigned i, const Overlay &edits) const {
            if constexpr (textured == Textured::Yes) {
                if (edits.modulation.value_or(modulation) == Modulation::Off) return 0x808080;
            }
            return colors[i];
        }
        // Every instantiation of one shape and texturing holds the same fields, so the edited copy can
        // be any of them. An untextured copy of a textured node takes every field but the texture ones.
        template <Textured t, Shading s, Blend b, Modulation m>
        void withEditsAs(const Overlay &edits, const EditedSink &sink) const {
            Poly<s, shape, t, b, m> copy;
            static_cast<Command &>(copy) = *this;
            static_cast<Logged &>(copy) = *this;
            copy.offset = offset;
            if constexpr (t == Textured::Yes) {
                copy.tpage = tpage;
                copy.twindow = twindow;
                copy.clutraw = clutraw;
                if (edits.blendFunction) copy.tpage.setBlendFunction(*edits.blendFunction);
            }
            // A flat primitive's colour is vertex 0's, copied to every vertex at decode. A flat copy reads
            // slot 0 alone, so an edit left on another vertex from a Gouraud setting is not drawn.
            const uint32_t flat = edits.colors[0].value_or(baseColor(0, edits));
            for (unsigned i = 0; i < count; i++) {
                uint32_t color;
                if constexpr (s == Shading::Flat) {
                    color = flat;
                } else if (edits.colors[i]) {
                    color = *edits.colors[i];
                } else if (shading == Shading::Flat) {
                    color = flat;
                } else {
                    color = baseColor(i, edits);
                }
                if constexpr ((textured == Textured::Yes) && (t == Textured::Yes)) {
                    // Drawn raw, the renderers still read the colours, and the edits are not offered.
                    if (edits.modulation.value_or(modulation) == Modulation::Off) color = 0x808080;
                } else if constexpr (textured == Textured::Yes) {
                    if (edits.doubleColors) color = Overlay::doubled(color);
                }
                copy.colors[i] = color;
                copy.x[i] = edits.x[i].value_or(x[i]);
                copy.y[i] = edits.y[i].value_or(y[i]);
                if constexpr (t == Textured::Yes) {
                    copy.u[i] = u[i];
                    copy.v[i] = v[i];
                }
            }
            sink(copy);
        }
        void drawEditor(Overlay &) override;
        void generateStatsInfo() override;
        void cumulateStats(GPUStats *) override;
        void getVertices(AddTri &&, PixelOp) override;
        Poly() {}
        void processWrite(Buffer &, Logged::Origin, uint32_t value, uint32_t length) override;
        // Drawing time in CPU cycles, for GPUSTAT.26.
        uint32_t drawCycles() const;
        // The GPU drops a triangle with an edge spanning 1024 or more columns or 512 or more rows, whether or
        // not any vertex is off-screen (SCPH-5501, gpu-raster-phase14). A quad is the triangles (v0, v1, v2) and
        // (v1, v2, v3), each tested on its own: one can be dropped while the other draws (SCPH-1000, SCPH-1001,
        // SCPH-5501 and SCPH-7001, gpu-tpage-cull). v0-v3 is an edge of neither and is not tested (SCPH-1000,
        // SCPH-5501 and SCPH-7001, gpu-raster-phase23 Q2/Q3). The drawing offset is added to the vertices
        // without wrapping, so it cancels out of the spans.
        //
        // This is the range of vertices the surviving triangles use: 0-2, 1-3, 0-3, or nothing.
        struct DrawnVertices {
            unsigned first = 0, end = 0;
            bool empty() const { return first == end; }
            bool hasVertex(unsigned v) const { return (v >= first) && (v < end); }
            bool hasTriangle(unsigned t) const { return hasVertex(t) && hasVertex(t + 2); }
        };
        DrawnVertices drawnVertices() const {
            const auto overLimit = [this](unsigned a, unsigned b) {
                return (std::abs(x[a] - x[b]) >= 1024) || (std::abs(y[a] - y[b]) >= 512);
            };
            if (overLimit(1, 2)) return {};
            const bool drawFirst = !overLimit(0, 1) && !overLimit(2, 0);
            if constexpr (shape == Shape::Quad) {
                const bool drawSecond = !overLimit(1, 3) && !overLimit(3, 2);
                if (drawSecond) return {drawFirst ? 0u : 1u, 4};
            }
            if (drawFirst) return {0, 3};
            return {};
        }
        // Calls f with the vertices of each triangle the GPU draws.
        template <typename F>
        void forEachDrawnTriangle(F &&f) const {
            const auto drawn = drawnVertices();
            if (drawn.hasTriangle(0)) f(0, 1, 2);
            if constexpr (shape == Shape::Quad) {
                if (drawn.hasTriangle(1)) f(1, 2, 3);
            }
        }
        void reset() override {
            m_state = READ_COLOR;
            m_count = 0;
        }
        bool isInside(unsigned x, unsigned y) override {
            return isInsideWrapped(x, y, [this](int x, int y) {
                bool inside = false;
                forEachDrawnTriangle([&](unsigned a, unsigned b, unsigned c) {
                    inside |=
                        isInsideTriangle(x, y, this->x[a] + offset.x, this->y[a] + offset.y, this->x[b] + offset.x,
                                         this->y[b] + offset.y, this->x[c] + offset.x, this->y[c] + offset.y);
                });
                return inside;
            });
        }
        uint32_t colors[count];
        int x[count], y[count];
        struct Empty {};
        typedef typename std::conditional<textured == Textured::Yes, unsigned, Empty>::type TextureUnitType;
        struct EmptyU {};
        typedef typename std::conditional<textured == Textured::Yes, unsigned, EmptyU>::type TextureUnitTypeU;
        struct EmptyV {};
        typedef typename std::conditional<textured == Textured::Yes, unsigned, EmptyV>::type TextureUnitTypeV;
        POLYFILL_NO_UNIQUE_ADDRESS TextureUnitTypeU u[count];
        POLYFILL_NO_UNIQUE_ADDRESS TextureUnitTypeV v[count];
        struct EmptyTPage {};
        POLYFILL_NO_UNIQUE_ADDRESS typename std::conditional<textured == Textured::Yes, TPage, EmptyTPage>::type tpage;
        struct EmptyTWindow {};
        POLYFILL_NO_UNIQUE_ADDRESS
        typename std::conditional<textured == Textured::Yes, TWindow, EmptyTWindow>::type twindow;
        struct EmptyClutRAW {};
        POLYFILL_NO_UNIQUE_ADDRESS
        typename std::conditional<textured == Textured::Yes, uint16_t, EmptyClutRAW>::type clutraw;
        DrawingOffset offset;
        TextureUnitType clutX() {
            if constexpr (textured == Textured::Yes) {
                return (clutraw & c_ClutXFieldMask) * 16;
            } else {
                return {};
            }
        }
        TextureUnitType clutY() {
            if constexpr (textured == Textured::Yes) {
                return (clutraw >> c_ClutYShift) & c_ClutYFieldMask;
            } else {
                return {};
            }
        }

      private:
        GPUStats stats;
        unsigned m_count = 0;
        enum { READ_COLOR, READ_XY, READ_UV } m_state = READ_COLOR;
    };

    template <Shading shading, LineType lineType, Blend blend>
    struct Line final : public Command, public Logged {
        std::string_view getName() override { return "Line"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        bool editable() const override { return true; }
        // A poly-line only has its first four vertices editable.
        unsigned editableCount() const { return std::min<size_t>(4, x.size()); }
        bool colorEditable(unsigned slot, const Overlay *edits) const override {
            const Shading s = (edits && edits->shading) ? *edits->shading : shading;
            return s == Shading::Gouraud ? slot < std::min<size_t>(editableCount(), colors.size()) : slot == 0;
        }
        std::optional<Blend> blendType() const override { return blend; }
        std::optional<Shading> shadingType() const override { return shading; }
        void encode(GPUDumper &) const override;
        void withEdits(const Overlay &edits, const EditedSink &sink) override {
            withEditedShading<shading, blend>(edits, [&]<Shading s, Blend b>() { withEditsAs<s, b>(edits, sink); });
        }
        template <Shading s, Blend b>
        void withEditsAs(const Overlay &edits, const EditedSink &sink) const {
            Line<s, lineType, b> copy;
            static_cast<Command &>(copy) = *this;
            static_cast<Logged &>(copy) = *this;
            copy.x = x;
            copy.y = y;
            copy.colors = colors;
            copy.offset = offset;
            if constexpr (s == Shading::Flat) {
                // The colour is vertex 0's, copied to every vertex at decode.
                const uint32_t flat = edits.colors[0].value_or(colors.empty() ? 0 : colors[0]);
                std::fill(copy.colors.begin(), copy.colors.end(), flat);
            } else if ((shading == Shading::Flat) && edits.colors[0]) {
                std::fill(copy.colors.begin(), copy.colors.end(), *edits.colors[0]);
            }
            for (unsigned i = 0; i < editableCount(); i++) {
                if constexpr (s == Shading::Gouraud) {
                    if (edits.colors[i] && (i < copy.colors.size())) copy.colors[i] = *edits.colors[i];
                }
                if (edits.x[i]) copy.x[i] = *edits.x[i];
                if (edits.y[i]) copy.y[i] = *edits.y[i];
            }
            sink(copy);
        }
        void drawEditor(Overlay &) override;
        void generateStatsInfo() override;
        void cumulateStats(GPUStats *) override;
        void getVertices(AddTri &&, PixelOp) override;
        Line() {
            if constexpr (lineType == LineType::Simple) m_count = 0;
        }
        void processWrite(Buffer &, Logged::Origin, uint32_t value, uint32_t length) override;
        // Drawing time in CPU cycles, for GPUSTAT.26.
        uint32_t drawCycles() const;
        // The GPU draws a poly-line's segments as their vertices come, so those stay after a GP1(01h) (nugget
        // tests/gpu/dma-dreq, SCPH-1000, 5501 and 7001). GP1(00h) is taken to do the same.
        void cut(uint32_t value) override {
            if constexpr (lineType == LineType::Poly) {
                if (x.size() >= 2) {
                    colors.resize(x.size());
                    finish(Logged::Origin::CTRLWRITE, value, 1);
                }
            }
            reset();
        }
        void reset() override {
            m_state = READ_COLOR;
            if constexpr (lineType == LineType::Simple) {
                m_count = 0;
            } else if constexpr (lineType == LineType::Poly) {
                x.clear();
                y.clear();
                colors.clear();
            }
        }
        bool isInside(unsigned x, unsigned y) override {
            return isInsideWrapped(x, y, [this](int x, int y) {
                for (unsigned i = 1; i < this->x.size(); i++) {
                    if (isInsideLine(x, y, this->x[i - 1] + offset.x, this->y[i - 1] + offset.y, this->x[i] + offset.x,
                                     this->y[i] + offset.y)) {
                        return true;
                    }
                }
                return false;
            });
        }

        template <typename T>
        using Storage = typename std::conditional<lineType == LineType::Poly, std::vector<T>, std::array<T, 2>>::type;

        Storage<int> x, y;
        Storage<uint32_t> colors;
        DrawingOffset offset;

      private:
        void finish(Logged::Origin origin, uint32_t origvalue, uint32_t length);
        GPUStats stats;
        struct Empty {};
        POLYFILL_NO_UNIQUE_ADDRESS
        typename std::conditional<lineType == LineType::Simple, unsigned, Empty>::type m_count;
        enum { READ_COLOR, READ_XY } m_state = READ_COLOR;
    };

    template <Size size, Textured textured, Blend blend, Modulation modulation>
    struct Rect final : public Command, public Logged {
        std::string_view getName() override { return "Rectangle"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write0(this); }
        bool editable() const override { return true; }
        bool colorEditable(unsigned slot, const Overlay *edits) const override {
            const bool textureOff = edits && (edits->textured == Textured::No);
            return ((textured == Textured::No) || (modulation == Modulation::On) || textureOff) && (slot == 0);
        }
        // Modulation is not offered: a raw textured rectangle has no colour field.
        std::optional<Blend> blendType() const override { return blend; }
        std::optional<Textured> texturedType() const override {
            if constexpr (textured == Textured::Yes) return textured;
            return {};
        }
        // No blend function edit: the renderers draw a rectangle with the current texture page, not this one.
        void encode(GPUDumper &) const override;
        void withEdits(const Overlay &edits, const EditedSink &sink) override {
            if ((textured == Textured::Yes) && (edits.textured == Textured::No)) {
                withEditedBlend<Textured::No>(edits, sink);
            } else {
                withEditedBlend<textured>(edits, sink);
            }
        }
        template <Textured t>
        void withEditedBlend(const Overlay &edits, const EditedSink &sink) const {
            if (edits.blend.value_or(blend) == Blend::Off) {
                withEditsAs<t, Blend::Off>(edits, sink);
            } else {
                withEditsAs<t, Blend::Semi>(edits, sink);
            }
        }
        // The untextured rectangles are only instantiated without modulation.
        template <Textured t, Blend b>
        void withEditsAs(const Overlay &edits, const EditedSink &sink) const {
            constexpr Modulation m = t == Textured::No ? Modulation::Off : modulation;
            Rect<size, t, b, m> copy;
            static_cast<Command &>(copy) = *this;
            static_cast<Logged &>(copy) = *this;
            copy.x = edits.x[0].value_or(x);
            copy.y = edits.y[0].value_or(y);
            copy.w = w;
            copy.h = h;
            copy.offset = offset;
            if constexpr ((t == Textured::No) || (m == Modulation::On)) {
                // A raw textured rectangle carries no colour; with the texture off it starts neutral.
                uint32_t logged = 0x808080;
                if constexpr ((textured == Textured::No) || (modulation == Modulation::On)) logged = color;
                copy.color = edits.colors[0].value_or(logged);
                if constexpr ((t == Textured::No) && (textured == Textured::Yes)) {
                    if (edits.doubleColors) copy.color = Overlay::doubled(copy.color);
                }
            }
            if constexpr (t == Textured::Yes) {
                copy.u = u;
                copy.v = v;
                copy.tpage = tpage;
                copy.twindow = twindow;
                copy.clutraw = clutraw;
            }
            sink(copy);
        }
        void drawEditor(Overlay &) override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override;
        void getVertices(AddTri &&, PixelOp) override;
        Rect() {}
        void processWrite(Buffer &, Logged::Origin, uint32_t value, uint32_t length) override;
        // Drawing time in CPU cycles, for GPUSTAT.26.
        uint32_t drawCycles() const;
        void reset() override { m_state = READ_COLOR; }
        bool isInside(unsigned x, unsigned y) override {
            return isInsideWrapped(x, y, [this](int x, int y) {
                const int left = this->x + offset.x, top = this->y + offset.y;
                return (x >= left) && (y >= top) && (x < left + drawnWidth()) && (y < top + drawnHeight());
            });
        }

        int x, y, w, h;
        // The GPU keeps 10 bits of a variable width and 9 of a variable height: 1024 wide draws nothing, 1025
        // wide draws one column (SCPH-5501, gpu-raster-phase14).
        int drawnWidth() const { return w & 0x3ff; }
        int drawnHeight() const { return h & 0x1ff; }
        bool drawsNothing() const { return (drawnWidth() == 0) || (drawnHeight() == 0); }
        struct Empty {};
        typedef typename std::conditional<textured == Textured::Yes, unsigned, Empty>::type TextureUnitType;
        struct EmptyU {};
        typedef typename std::conditional<textured == Textured::Yes, unsigned, EmptyU>::type TextureUnitTypeU;
        struct EmptyV {};
        typedef typename std::conditional<textured == Textured::Yes, unsigned, EmptyV>::type TextureUnitTypeV;
        POLYFILL_NO_UNIQUE_ADDRESS
        typename std::conditional<(textured == Textured::No) || (modulation == Modulation::On), uint32_t,
                                  EmptyColor>::type color;
        POLYFILL_NO_UNIQUE_ADDRESS TextureUnitTypeU u;
        POLYFILL_NO_UNIQUE_ADDRESS TextureUnitTypeV v;
        struct EmptyTPage {};
        POLYFILL_NO_UNIQUE_ADDRESS typename std::conditional<textured == Textured::Yes, TPage, EmptyTPage>::type tpage;
        struct EmptyTWindow {};
        POLYFILL_NO_UNIQUE_ADDRESS
        typename std::conditional<textured == Textured::Yes, TWindow, EmptyTWindow>::type twindow;
        struct EmptyClutRAW {};
        POLYFILL_NO_UNIQUE_ADDRESS
        typename std::conditional<textured == Textured::Yes, uint16_t, EmptyClutRAW>::type clutraw;
        DrawingOffset offset;
        TextureUnitType clutX() {
            if constexpr (textured == Textured::Yes) {
                return (clutraw & c_ClutXFieldMask) * 16;
            } else {
                return {};
            }
        }
        TextureUnitType clutY() {
            if constexpr (textured == Textured::Yes) {
                return (clutraw >> c_ClutYShift) & c_ClutYFieldMask;
            } else {
                return {};
            }
        }

      private:
        enum { READ_COLOR, READ_XY, READ_UV, READ_HW } m_state = READ_COLOR;
    };

    // A GP1 write. The logger keeps the word as sent in value.
    struct LoggedControl : public Logged {
        void encode(GPUDumper &) const override;
    };

    struct CtrlReset : public LoggedControl {
        std::string_view getName() override { return "Reset"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
    };
    struct CtrlClearFifo : public LoggedControl {
        std::string_view getName() override { return "Clear Fifo"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
    };
    // GP0(1Fh): sets GPUSTAT.24. Replay does not raise it again.
    struct Irq1Request : public Logged {
        std::string_view getName() override { return "IRQ Request"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override {}
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
    };
    // A GP0 word that starts no command the GPU acts on (GP0(00h), 03h-1Eh, E0h, E7h), as sent.
    struct Nop : public Logged {
        std::string_view getName() override { return "NOP"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override {}
        void encode(GPUDumper &) const override;
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        explicit Nop(uint32_t value) : raw(value) {}
        Nop(const Nop &other) = default;
        uint32_t raw;
    };
    struct CtrlIrqAck : public LoggedControl {
        std::string_view getName() override { return "IRQ Ack"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override {}
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
    };
    // GP1(09h): opens or closes the upper VRAM bank. Replay keeps the gate the GPU has now.
    struct CtrlVramSize : public LoggedControl {
        std::string_view getName() override { return "VRAM Size"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override {}
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        explicit CtrlVramSize(uint32_t value) : raw(value) {}
        CtrlVramSize(const CtrlVramSize &other) = default;
        uint32_t raw;
    };
    // A GP1 word the emulated GPU does not act on, as sent.
    struct CtrlUnknown : public LoggedControl {
        std::string_view getName() override { return "Unknown Control"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override {}
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        explicit CtrlUnknown(uint32_t value) : raw(value) {}
        CtrlUnknown(const CtrlUnknown &other) = default;
        uint32_t raw;
    };
    struct CtrlDisplayEnable : public LoggedControl {
        std::string_view getName() override { return "Display Enable"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        CtrlDisplayEnable(uint32_t value) : enable((value & 1) == 0) {}
        CtrlDisplayEnable(const CtrlDisplayEnable &other) = default;
        CtrlDisplayEnable(CtrlDisplayEnable &&other) = default;
        CtrlDisplayEnable &operator=(const CtrlDisplayEnable &other) = default;
        bool enable;
    };
    struct CtrlDmaSetting : public LoggedControl {
        std::string_view getName() override { return "DMA Setting"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        CtrlDmaSetting(uint32_t value) : dma(magic_enum::enum_cast<Dma>(value & 3).value()) {}
        CtrlDmaSetting(const CtrlDmaSetting &other) = default;
        CtrlDmaSetting(CtrlDmaSetting &&other) = default;
        CtrlDmaSetting &operator=(const CtrlDmaSetting &other) = default;
        enum class Dma { Off, FifoQuery, Write, Read } dma;
    };
    struct CtrlDisplayStart : public LoggedControl {
        std::string_view getName() override { return "Display Start"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        CtrlDisplayStart(uint32_t value)
            : x(value & c_Coord10Mask), y((value >> c_DrawingAreaYShift) & c_Coord10Mask) {}
        CtrlDisplayStart(const CtrlDisplayStart &other) = default;
        CtrlDisplayStart(CtrlDisplayStart &&other) = default;
        CtrlDisplayStart &operator=(const CtrlDisplayStart &other) = default;
        unsigned x, y;
    };
    struct CtrlHorizontalDisplayRange : public LoggedControl {
        std::string_view getName() override { return "Horizontal Display Range"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        CtrlHorizontalDisplayRange(uint32_t value)
            : x0(value & c_Coord12Mask), x1((value >> c_HorizDisplayRangeX1Shift) & c_Coord12Mask) {}
        CtrlHorizontalDisplayRange(const CtrlHorizontalDisplayRange &other) = default;
        CtrlHorizontalDisplayRange(CtrlHorizontalDisplayRange &&other) = default;
        CtrlHorizontalDisplayRange &operator=(const CtrlHorizontalDisplayRange &other) = default;
        unsigned x0, x1;
    };
    struct CtrlVerticalDisplayRange : public LoggedControl {
        std::string_view getName() override { return "Vertical Display Range"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        CtrlVerticalDisplayRange(uint32_t value)
            : y0(value & c_Coord10Mask), y1((value >> c_DrawingAreaYShift) & c_Coord10Mask) {}
        CtrlVerticalDisplayRange(const CtrlVerticalDisplayRange &other) = default;
        CtrlVerticalDisplayRange(CtrlVerticalDisplayRange &&other) = default;
        CtrlVerticalDisplayRange &operator=(const CtrlVerticalDisplayRange &other) = default;
        unsigned y0, y1;
    };
    struct CtrlDisplayMode : public LoggedControl {
        std::string_view getName() override { return "Display Mode"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        CtrlDisplayMode() : CtrlDisplayMode(0) {}
        CtrlDisplayMode(uint32_t value);
        CtrlDisplayMode(const CtrlDisplayMode &other) = default;
        CtrlDisplayMode(CtrlDisplayMode &&other) = default;
        CtrlDisplayMode &operator=(const CtrlDisplayMode &other) = default;
        bool equals(const CtrlDisplayMode &other) const {
            return (hres == other.hres) && (vres == other.vres) && (mode == other.mode) && (depth == other.depth) &&
                   (interlace == other.interlace);
        }
        uint32_t widthRaw;
        enum { HR_256, HR_320, HR_512, HR_640, HR_368, HR_384 } hres;
        enum { VR_240, VR_480 } vres;
        enum { VM_NTSC, VM_PAL } mode;
        enum { CD_15BITS, CD_24BITS } depth;
        bool interlace;
    };
    struct CtrlQuery : public LoggedControl {
        std::string_view getName() override { return "Query"; }
        void drawLogNode(unsigned itemIndex, const DrawLogSettings &) override;
        void execute(GPU *gpu) override { gpu->write1(this); }
        void generateStatsInfo() override {}
        void cumulateStats(GPUStats *) override {}
        void getVertices(AddTri &&, PixelOp) override {}
        CtrlQuery(uint32_t value) : query(value & 0x0f) {}
        CtrlQuery(const CtrlQuery &other) = default;
        CtrlQuery(CtrlQuery &&other) = default;
        CtrlQuery &operator=(const CtrlQuery &other) = default;
        enum QueryType { TextureWindow, DrawAreaStart, DrawAreaEnd, DrawOffset, GpuType, Zero, Unknown };
        // v2 GPU: 2-5 answer the E2h-E5h fields, 7 the version, 8 zero; 0, 1, 6 and 9-15 answer nothing.
        QueryType type() {
            if (query == 7) return GpuType;
            if (query == 8) return Zero;
            if ((query <= 1) || (query >= 6)) {
                return Unknown;
            }
            return magic_enum::enum_cast<QueryType>((query - 2) & 3).value();
        }
        uint8_t query;
    };
    struct Display {
        using ivec2 = OpenGL::ivec2;
        using vec2 = OpenGL::vec2;

        ivec2 start;           // Starting coords of the display area
        ivec2 size;            // Width and height of the display area
        vec2 startNormalized;  // Starting coords of the display area normalized in the [0, 1] range
        vec2 sizeNormalized;   // Width and height of the display area normalized in the [0, 1] range

        CtrlDisplayMode info;
        bool enabled;

        int x1, x2, y1, y2;  // Display area range variables

        void reset();
        void set(CtrlDisplayStart *);
        void set(CtrlHorizontalDisplayRange *);
        void set(CtrlVerticalDisplayRange *);
        void set(CtrlDisplayMode *);
        void setLinearFiltering();
        void updateDispArea();
    };
    Display m_display;

    ScreenShot takeScreenShot(bool rgb24);

  private:
    Command m_defaultProcessor = {this};

    FastFill m_fastFill = {this};
    Command *m_polygons[32];
    Command *m_lines[32];
    Command *m_rects[32];
    BlitVramVram m_blitVramVram = {this};
    BlitRamVram m_blitRamVram = {this};
    BlitVramRam m_blitVramRam = {this};

    Command *m_processor = &m_defaultProcessor;

    IO<Fifo> m_readFifo = new Fifo();

    TPage m_lastTPage = TPage(0);
    TWindow m_lastTWindow = TWindow(0);
    DrawingOffset m_lastOffset = DrawingOffset(0);
    void resetDrawState();

    uint32_t m_dataRet = 0;
    // The bits a GP1(10h) answer keeps above its own field.
    uint32_t m_queryKeep = 0;
    // Once a VRAM read of two words or more is drained, GPUREAD holds its first word.
    uint32_t m_readLatchNext = 0;
    bool m_readLatchPending = false;
    void drainReadLatch() {
        if (m_readLatchPending && (m_readFifo->size() == 0)) {
            m_dataRet = m_readLatchNext;
            m_queryKeep = m_readLatchNext;
            m_readLatchPending = false;
        }
    }
    uint32_t m_textureWindowRaw = 0;
    uint32_t m_drawingStartRaw = 0;
    uint32_t m_drawingEndRaw = 0;
    uint32_t m_drawingOffsetRaw = 0;
    bool m_vram2MBGateOpen = false;  // GP1(09h).0: 1 opens the upper 1MB bank
    uint32_t m_dmaDirection = 0;     // GP1(04h).0-1
    // DMA2 busy without a DREQ: what is left of it is in MADR and BCR until a GP1 write gives it one.
    bool m_dma2Waiting = false;
    // With SettingGpuDrawTiming on, the CPU cycle at which the GPU finishes drawing what it has
    // been sent. GPUSTAT.26 reads 0 until then. Commands are still executed at once; only the
    // status bit is held.
    uint64_t m_drawBusyUntil = 0;
    bool drawTiming() const;
    void addDrawCycles(uint32_t cycles);
    // GP0(80h) copies also count toward m_drawBusyUntil. m_copyDrawUntil is where the last one ends
    // there and m_copyDrawCycles what pending copies added, so GP1(01h) can take them back out.
    uint64_t m_copyDrawUntil = 0;
    uint64_t m_copyDrawCycles = 0;
    void addCopyDrawCycles(uint32_t cycles);
    void cancelCopyDrawCycles();
    bool drawing();
    // 480i with GP0(E1h).10 clear: drawing primitives and GP0(02h) skip the rows whose
    // (y & 1) is this value, the field not being displayed. -1 otherwise.
    int fieldSkipParity();
    // Clips the half-open box [x0, x1) x [y0, y1) to the drawing area; returns its area. Rows whose
    // parity is skipParity are left out of both the area and *rows.
    uint32_t clipToDrawingArea(int x0, int y0, int x1, int y1, uint32_t *rows, int skipParity = -1) const;
    // CPU cycle at which the last GP0(80h) copy finishes; GPUSTAT bit 26 stays clear until then.
    uint64_t m_copyBusyUntil = 0;

  public:
    // CHCR bit 24 was cleared: a DMA2 waiting for the GPU's request is over.
    void dmaStopped() { m_dma2Waiting = false; }

  private:
    // DMA2 in the three sync modes, from the MADR/BCR and CHCR the registers hold now. They write the
    // registers back themselves, and return true for dma() to say so.
    bool dmaBurst(uint32_t chcr);
    bool dmaSync1(uint32_t chcr);
    bool dmaList(uint32_t chcr);
    static uint32_t dmaPhysical(uint32_t addr);
    void dmaWord(uint32_t addr, bool toGpu, bool noRequest);

    // Writes GPUSTAT.31 to the dump ahead of GP0 traffic, in 480i.
    void dumpField();

    // GPUSTAT.28 with GP1(04h)=2: low while a polygon or line command is partially received.
    bool dmaBlockRequestLow() const;

    virtual void write0(ClearCache *) = 0;
    virtual void write0(FastFill *) = 0;

    virtual void write0(Poly<Shading::Flat, Shape::Tri, Textured::No, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Tri, Textured::No, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Tri, Textured::No, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Tri, Textured::No, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Tri, Textured::Yes, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Tri, Textured::Yes, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Tri, Textured::Yes, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Tri, Textured::Yes, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Quad, Textured::No, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Quad, Textured::No, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Quad, Textured::No, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Quad, Textured::No, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Quad, Textured::Yes, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Quad, Textured::Yes, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Quad, Textured::Yes, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Flat, Shape::Quad, Textured::Yes, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Tri, Textured::No, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Tri, Textured::No, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Tri, Textured::No, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Tri, Textured::No, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Tri, Textured::Yes, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Tri, Textured::Yes, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Tri, Textured::Yes, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Tri, Textured::Yes, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Quad, Textured::No, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Quad, Textured::No, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Quad, Textured::No, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Quad, Textured::No, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Quad, Textured::Yes, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Quad, Textured::Yes, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Quad, Textured::Yes, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Poly<Shading::Gouraud, Shape::Quad, Textured::Yes, Blend::Semi, Modulation::On> *) = 0;

    virtual void write0(Line<Shading::Flat, LineType::Simple, Blend::Off> *) = 0;
    virtual void write0(Line<Shading::Flat, LineType::Simple, Blend::Semi> *) = 0;
    virtual void write0(Line<Shading::Flat, LineType::Poly, Blend::Off> *) = 0;
    virtual void write0(Line<Shading::Flat, LineType::Poly, Blend::Semi> *) = 0;
    virtual void write0(Line<Shading::Gouraud, LineType::Simple, Blend::Off> *) = 0;
    virtual void write0(Line<Shading::Gouraud, LineType::Simple, Blend::Semi> *) = 0;
    virtual void write0(Line<Shading::Gouraud, LineType::Poly, Blend::Off> *) = 0;
    virtual void write0(Line<Shading::Gouraud, LineType::Poly, Blend::Semi> *) = 0;

    virtual void write0(Rect<Size::Variable, Textured::No, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::Variable, Textured::No, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::Variable, Textured::Yes, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::Variable, Textured::Yes, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S1, Textured::No, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S1, Textured::No, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S1, Textured::Yes, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S1, Textured::Yes, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S8, Textured::No, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S8, Textured::No, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S8, Textured::Yes, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S8, Textured::Yes, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S16, Textured::No, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S16, Textured::No, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S16, Textured::Yes, Blend::Off, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::S16, Textured::Yes, Blend::Semi, Modulation::Off> *) = 0;
    virtual void write0(Rect<Size::Variable, Textured::No, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::Variable, Textured::No, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::Variable, Textured::Yes, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::Variable, Textured::Yes, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S1, Textured::No, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S1, Textured::No, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S1, Textured::Yes, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S1, Textured::Yes, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S8, Textured::No, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S8, Textured::No, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S8, Textured::Yes, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S8, Textured::Yes, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S16, Textured::No, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S16, Textured::No, Blend::Semi, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S16, Textured::Yes, Blend::Off, Modulation::On> *) = 0;
    virtual void write0(Rect<Size::S16, Textured::Yes, Blend::Semi, Modulation::On> *) = 0;

    virtual void write0(BlitVramVram *);

    virtual void write0(TPage *) = 0;
    virtual void write0(TWindow *) = 0;
    virtual void write0(DrawingAreaStart *) = 0;
    virtual void write0(DrawingAreaEnd *) = 0;
    virtual void write0(DrawingOffset *) = 0;
    virtual void write0(MaskBit *) = 0;

    virtual void write1(CtrlReset *) = 0;
    virtual void write1(CtrlClearFifo *) = 0;
    virtual void write1(CtrlIrqAck *) = 0;
    virtual void write1(CtrlDisplayEnable *) = 0;
    virtual void write1(CtrlDmaSetting *) = 0;
    virtual void write1(CtrlDisplayStart *) = 0;
    virtual void write1(CtrlHorizontalDisplayRange *) = 0;
    virtual void write1(CtrlVerticalDisplayRange *) = 0;
    virtual void write1(CtrlDisplayMode *) = 0;
    virtual void write1(CtrlQuery *);
};

}  // namespace PCSX
