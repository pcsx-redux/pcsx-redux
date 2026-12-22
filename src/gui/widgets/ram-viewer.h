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

#pragma once

#include <string>

#include "GL/gl3w.h"
#include "gui/widgets/shader-editor.h"
#include "gui/widgets/zoomable-image.h"
#include "imgui.h"
#include "support/eventbus.h"
#include "support/settings.h"

namespace PCSX {

class GUI;

namespace Widgets {

class RAMViewer : public ZoomableImage {
  public:
    typedef Setting<bool, TYPESTRING("Hex"), true> Hex;
    typedef Setting<bool, TYPESTRING("Greyscale"), true> Greyscale;
    typedef Setting<bool, TYPESTRING("Grid"), true> Grid;
    typedef Setting<bool, TYPESTRING("Reads"), true> Reads;
    typedef Setting<bool, TYPESTRING("Writes"), true> Writes;
    typedef Setting<bool, TYPESTRING("Execution"), true> Execution;
    typedef SettingColor<TYPESTRING("ReadColor"), 0x00ff00bf> ReadColor;
    typedef SettingColor<TYPESTRING("WriteColor"), 0xff0000bf> WriteColor;
    typedef SettingColor<TYPESTRING("ExecColor"), 0x4d80ffbf> ExecColor;
    typedef SettingColor<TYPESTRING("GridColor"), 0x808080cc> GridColor;
    typedef SettingFloat<TYPESTRING("DecayHalfLife"), 1000, 1> DecayHalfLife;
    typedef Settings<Hex, Greyscale, Grid, Reads, Writes, Execution, ReadColor, WriteColor, ExecColor, GridColor,
                     DecayHalfLife>
        ViewSettings;

    RAMViewer(bool &show, ViewSettings &view);
    void draw(GUI *gui);
    void focusOn(uint32_t address, uint32_t size);

    ImVec2 defaultViewSize() const override;

  private:
    void drawRAM(GUI *gui);
    void compileShader(GUI *gui);
    void imguiCB(const ImDrawList *parentList, const ImDrawCmd *cmd);

    GLuint m_shaderProgram = 0;

    // Uniform locations
    int m_locProjMtx;
    int m_locVtxPos;
    int m_locVtxUV;
    int m_locRAMTexture;
    int m_locReadHeatmap;
    int m_locWriteHeatmap;
    int m_locExecHeatmap;
    int m_locReadColor;
    int m_locWriteColor;
    int m_locExecColor;
    int m_locCornerTL;
    int m_locCornerBR;
    int m_locResolution;
    int m_locOrigin;
    int m_locMousePos;
    int m_locMouseUV;
    int m_locHovered;
    int m_locRAMHeight;
    int m_locCurrentCycle;
    int m_locDecayHalfLife;
    int m_locShowRead;
    int m_locShowWrite;
    int m_locShowExec;
    int m_locPixelScale;
    int m_locDrawGrid;
    int m_locGridColor;
    int m_locFontAtlas;
    int m_locGlyphUVs;
    int m_locGlyphAspect;

    // Cached hex-glyph atlas state, populated during drawRAM() (which runs
    // before the ImGui render pass), then consumed inside imguiCB() during
    // the actual draw. Pulling glyphs out of ImFontBaked from inside the
    // render callback could grow the atlas after the backend has already
    // staged its texture upload for the frame, leaving us sampling with
    // stale UVs; pre-fetching avoids that race.
    float m_glyphUVs[16 * 4] = {0};
    float m_glyphAspect = 0.5f;
    GLuint m_fontTexID = 0;
    int m_locShowHex;
    int m_locShowGreyscale;

    ViewSettings &m_view;

    // Hex display
    bool &m_showHex = m_view.get<Hex>().value;

    // Greyscale base
    bool &m_showGreyscale = m_view.get<Greyscale>().value;

    // Channel colors
    ReadColor::type &m_readColor = m_view.get<ReadColor>().value;
    WriteColor::type &m_writeColor = m_view.get<WriteColor>().value;
    ExecColor::type &m_execColor = m_view.get<ExecColor>().value;

    // Channel visibility
    bool &m_showRead = m_view.get<Reads>().value;
    bool &m_showWrite = m_view.get<Writes>().value;
    bool &m_showExec = m_view.get<Execution>().value;

    // Grid
    bool &m_drawGrid = m_view.get<Grid>().value;
    GridColor::type &m_gridColor = m_view.get<GridColor>().value;

    // In milliseconds
    float &m_decayHalfLife = m_view.get<DecayHalfLife>().value;

    ShaderEditor m_editor = {"ram-viewer"};

    EventBus::Listener m_listener;
};

}  // namespace Widgets
}  // namespace PCSX
