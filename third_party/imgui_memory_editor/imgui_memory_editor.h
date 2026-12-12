// Mini memory editor for Dear ImGui (to embed in your game/tools)
// Get latest version at http://www.github.com/ocornut/imgui_club
//
// Right-click anywhere to access the Options menu!
// You can adjust the keyboard repeat delay/rate in ImGuiIO.
// The code assume a mono-space font for simplicity!
// If you don't use the default font, use ImGui::PushFont()/PopFont() to switch to a mono-space font before calling this.
//
// Usage:
//   // Create a window and draw memory editor inside it:
//   static bool show = true;
//   static size_t goto_addr = 0;
//   static MemoryEditor mem_edit_1(show, 0, goto_addr);
//   mem_edit_1.ReadFn = [](size_t off) -> ImU8 { return my_data[off]; };
//   mem_edit_1.WriteFn = [](size_t off, ImU8 d) { my_data[off] = d; };
//   mem_edit_1.DrawWindow("Memory Editor", data_size);
//
// Usage:
//   // If you already have a window, use DrawContents() instead:
//   static bool show = true;
//   static size_t goto_addr = 0;
//   static MemoryEditor mem_edit_2(show, 0, goto_addr);
//   mem_edit_2.ReadFn = [](size_t off) -> ImU8 { return ((uint8_t*)ptr)[off]; };
//   ImGui::Begin("MyWindow")
//   mem_edit_2.DrawContents(mem_size);
//   ImGui::End();
//
// Changelog:
// - v0.10: initial version
// - v0.23 (2017/08/17): added to github. fixed right-arrow triggering a byte write.
// - v0.24 (2018/06/02): changed DragInt("Rows" to use a %d data format (which is desirable since imgui 1.61).
// - v0.25 (2018/07/11): fixed wording: all occurrences of "Rows" renamed to "Columns".
// - v0.26 (2018/08/02): fixed clicking on hex region
// - v0.30 (2018/08/02): added data preview for common data types
// - v0.31 (2018/10/10): added OptUpperCaseHex option to select lower/upper casing display [@samhocevar]
// - v0.32 (2018/10/10): changed signatures to use void* instead of unsigned char*
// - v0.33 (2018/10/10): added OptShowOptions option to hide all the interactive option setting.
// - v0.34 (2019/05/07): binary preview now applies endianness setting [@nicolasnoble]
// - v0.35 (2020/01/29): using ImGuiDataType available since Dear ImGui 1.69.
// - v0.36 (2020/05/05): minor tweaks, minor refactor.
// - v0.40 (2020/10/04): fix misuse of ImGuiListClipper API, broke with Dear ImGui 1.79. made cursor position appears on left-side of edit box. option popup appears on mouse release. fix MSVC warnings where _CRT_SECURE_NO_WARNINGS wasn't working in recent versions.
// - v0.41 (2020/10/05): fix when using with keyboard/gamepad navigation enabled.
// - v0.42 (2020/10/14): fix for . character in ASCII view always being greyed out.
// - v0.43 (2021/03/12): added OptFooterExtraHeight to allow for custom drawing at the bottom of the editor [@leiradel]
// - v0.44 (2021/03/12): use ImGuiInputTextFlags_AlwaysOverwrite in 1.82 + fix hardcoded width.
// - v0.50 (2021/11/12): various fixes for recent dear imgui versions (fixed misuse of clipper, relying on SetKeyboardFocusHere() handling scrolling from 1.85). added default size.
// - PCSX-Redux: mouse drag selection of bytes, CTRL-C copies the selection as hex dump text (address, bytes, ASCII), CTRL-V pastes hex text at the selection.
//
// Todo/Bugs:
// - This is generally old/crappy code, it should work but isn't very good.. to be rewritten some day.
// - PageUp/PageDown are supported because we use _NoNav. This is a good test scenario for working out idioms of how to mix natural nav and our own...
// - Arrows are being sent to the InputText() about to disappear which for LeftArrow makes the text cursor appear at position 1 for one frame.
// - Using InputText() is awkward and maybe overkill here, consider implementing something custom.

#pragma once

#include <stdlib.h>
#include <stdint.h>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#include "imgui.h"

struct MemoryEditor
{
    enum DataFormat
    {
        DataFormat_Bin = 0,
        DataFormat_Dec = 1,
        DataFormat_Hex = 2,
        DataFormat_COUNT
    };

    // Settings
    bool&           Open;                                       // = referenced from PCSX-Redux Settings // set to false when DrawWindow() was closed. ignore if not using DrawWindow().
    bool            ReadOnly;                                   // = false  // disable any editing.
    int             Cols;                                       // = 16     // number of columns to display.
    bool            OptShowOptions;                             // = true   // display options button/context menu. when disabled, options will be locked unless you provide your own UI for them.
    bool            OptShowDataPreview;                         // = false  // display a footer previewing the decimal/binary/hex/float representation of the currently selected bytes.
    bool            OptShowHexII;                               // = false  // display values in HexII representation instead of regular hexadecimal: hide null/zero bytes, ascii values as ".X".
    bool            OptShowAscii;                               // = true   // display ASCII representation on the right side.
    bool            OptGreyOutZeroes;                           // = true   // display null/zero bytes using the TextDisabled color.
    bool            OptUpperCaseHex;                            // = true   // display hexadecimal values as "FF" instead of "ff".
    int             OptMidColsCount;                            // = 8      // set to 0 to disable extra spacing between every mid-cols.
    int             OptAddrDigitsCount;                         // = 0      // number of addr digits to display (default calculated based on maximum displayed addr).
    float           OptFooterExtraHeight;                       // = 0      // space to reserve at the bottom of the widget to add custom widgets
    ImU32           HighlightColor;                             //          // background color of highlighted bytes.
    bool            (*HighlightFn)(size_t off);                 // = 0      // optional handler to return Highlight property (to support non-contiguous highlighting).
    std::function<ImU32(size_t off)> BgColorFn = nullptr;       // optional handler to return custom background color of individual bytes.
    std::function<void()> PushMonoFont = nullptr;
    size_t&          OffsetAddr; // referenced from PCSX-Redux Settings

    // Data source callbacks - these replace the old void* data pointer approach.
    // ReadFn is required; WriteFn is optional (if null, editor is read-only for writes).
    // ExportFn is optional, provides an "Export Memory" button.
    std::function<ImU8(size_t off)> ReadFn = nullptr;
    std::function<void(size_t off, ImU8 d)> WriteFn = nullptr;
    std::function<void(size_t len, size_t base)> ExportFn = nullptr;

    // Read-ahead cache for performance. Batches individual byte reads into bulk reads.
    struct ReadCache {
        static constexpr size_t c_pageSize = 4096;
        std::function<void(void* dest, size_t off, size_t len)> BulkReadFn = nullptr;

        ImU8 read(size_t off) {
            if (!BulkReadFn || off >= m_totalSize) return 0;
            if (off < m_base || off >= m_base + m_len) fill(off);
            return m_buf[off - m_base];
        }

        void invalidate() { m_base = SIZE_MAX; m_len = 0; }

        void setSize(size_t total) { m_totalSize = total; }

    private:
        void fill(size_t off) {
            m_base = off & ~(c_pageSize - 1);
            if (m_base >= m_totalSize) {
                m_len = 0;
                m_buf.clear();
                return;
            }
            m_len = std::min(c_pageSize, m_totalSize - m_base);
            m_buf.resize(m_len);
            BulkReadFn(m_buf.data(), m_base, m_len);
        }

        std::vector<ImU8> m_buf;
        size_t m_base = SIZE_MAX;
        size_t m_len = 0;
        size_t m_totalSize = 0;
    };

    mutable ReadCache Cache;

    // Public read-only data
    bool            MouseHovered;                               // set when mouse is hovering a value.
    size_t          MouseHoveredAddr;                           // the address currently being hovered if MouseHovered is set.

private:
    // [Internal State]
    bool            ContentsWidthChanged;
    size_t          DataPreviewAddr;
    size_t          DataEditingAddr;
    bool            DataEditingTakeFocus;
    std::string     DataInputBuf;
    std::string     AddrInputBuf;
    size_t          GotoAddr;
    size_t          HighlightMin, HighlightMax;
    int             PreviewEndianness;
    bool            RestoreOffset;
    const size_t    BaseAddr;
    size_t          SelAnchor;                                  // byte where the mouse selection started (-1 if none).
    size_t          SelCursor;                                  // byte where the mouse selection currently ends (-1 if none).
    bool            Selecting;                                  // set while the user is dragging a selection.

public:
    ImGuiDataType   PreviewDataType;

    MemoryEditor(bool& show, size_t base_addr, size_t &goto_addr);
    void GotoAddrAndHighlight(size_t addr_min, size_t addr_max);

    struct Sizes
    {
        int     AddrDigitsCount;            // Number of digits required to represent maximum address.
        float   LineHeight;                 // Height of each line (no spacing), measured with the mono font.
        float   GlyphWidth;                 // Glyph width (assume mono-space).
        float   ByteWidth;                  // Width of a single byte "FF" ~2.0f * GlyphWidth.
        float   ByteSpacingWidth;           // Spacing after each preview-type group of bytes ~0.5f * GlyphWidth.
        float   HexCellWidth;               // Width of a hex edit cell (one preview-type group of bytes plus trailing spacing).
        float   SpacingBetweenMidCols;      // Spacing between each columns section (OptMidColsCount).
        float   OffsetHexMinX;
        float   OffsetHexMaxX;
        float   OffsetAsciiMinX;
        float   OffsetAsciiMaxX;
        float   WindowWidth;                // Ideal window width.

        Sizes() { memset(this, 0, sizeof(*this)); }
    };

    void CalcSizes(Sizes& s, size_t mem_size);
    // Standalone Memory Editor window
    void DrawWindow(const char* title, size_t mem_size);
    // Memory Editor contents only
    void DrawContents(size_t mem_size);
    void DrawOptionsLine(const Sizes& s, size_t mem_size);
    void DrawPreviewLine(const Sizes& s, size_t mem_size);
    // Utilities for Data Preview
    const char* DataTypeGetDesc(ImGuiDataType data_type) const;
    size_t DataTypeGetSize(ImGuiDataType data_type) const;
    const char* DataFormatGetDesc(DataFormat data_format) const;
    bool IsBigEndian() const;
    static void* EndiannessCopyBigEndian(void* _dst, void* _src, size_t s, int is_little_endian);
    static void* EndiannessCopyLittleEndian(void* _dst, void* _src, size_t s, int is_little_endian);
    void* EndiannessCopy(void* dst, void* src, size_t size) const;
    const char* FormatBinary(const ImU8* buf, int width) const;

private:
    // [Internal]
    ImU8 ReadByte(size_t addr) const;
    size_t AddrFromPoint(const Sizes& s, const ImVec2& origin, const ImVec2& point, size_t mem_size) const;
    void CopySelection(size_t mem_size) const;
    std::string GetSelectionAsText(size_t mem_size) const;
    bool PasteClipboard(size_t mem_size);
    void DrawPreviewData(size_t addr, size_t mem_size, ImGuiDataType data_type, DataFormat data_format, char* out_buf, size_t out_buf_size) const;
};
