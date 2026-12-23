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

#include <functional>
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

class VRAMViewer : public ZoomableImage {
  public:
    enum VRAMMode : int {
        VRAM_4BITS,
        VRAM_8BITS,
        VRAM_16BITS,
        VRAM_24BITS,
    };

    typedef Setting<VRAMMode, TYPESTRING("Mode"), VRAM_16BITS> Mode;
    typedef Setting<int, TYPESTRING("Shift24"), 0> Shift24;
    typedef Setting<bool, TYPESTRING("Alpha"), false> Alpha;
    typedef Setting<bool, TYPESTRING("Greyscale"), false> Greyscale;
    typedef Setting<int, TYPESTRING("Heatmap"), 0> Heatmap;
    typedef Setting<bool, TYPESTRING("Grid"), true> Grid;
    typedef SettingColor<TYPESTRING("PixelGridColor"), 0x808080cc> PixelGridColor;
    typedef SettingColor<TYPESTRING("TPageGridColor"), 0xe6e6e6cc> TPageGridColor;
    typedef SettingFloat<TYPESTRING("MagnifyAmount"), 5, 1> MagnifyAmount;
    typedef SettingFloat<TYPESTRING("MagnifyRadius"), 150, 1> MagnifyRadius;
    typedef SettingColor<TYPESTRING("ReadColor"), 0x00ff0060> ReadColor;
    typedef SettingColor<TYPESTRING("WrittenColor"), 0xff000060> WrittenColor;
    typedef Settings<Mode, Shift24, Alpha, Greyscale, Heatmap, Grid, PixelGridColor, TPageGridColor, MagnifyAmount,
                     MagnifyRadius, ReadColor, WrittenColor>
        ViewSettings;

    VRAMViewer(bool &show, ViewSettings &view);
    void setMain() { m_isMain = true; }
    void setTitle(std::function<std::string()> title) { m_title = title; }
    void setClutDestination(VRAMViewer *destination) {
        m_clutDestination = destination;
        destination->m_hasClut = true;
    }
    void resetView() override;
    void focusOn(ImVec2 topLeft, ImVec2 bottomRight);

    ImVec2 defaultViewSize() const override;

    void draw(GUI *gui, GLuint VRAMTexture);

  private:
    void drawEditor(GUI *gui);
    void moveTo(ImVec2 pos);
    static inline const float RATIOS[] = {0.125f, 0.25f, 0.5f, 0.75f};
    void drawVRAM(GUI *gui, GLuint textureID);
    void compileShader(GUI *gui);
    void modeChanged();
    void imguiCB(const ImDrawList *parentList, const ImDrawCmd *cmd);

    bool m_isMain = false;

    GLuint m_shaderProgram = 0;

    int m_attribLocation24shift;
    int m_attribLocationAlpha;
    int m_attribLocationClut;
    int m_attribLocationCornerBR;
    int m_attribLocationCornerTL;
    int m_attribLocationPixelScale;
    int m_attribLocationGreyscale;
    int m_attribLocationHovered;
    int m_attribLocationMagnify;
    int m_attribLocationMagnifyAmount;
    int m_attribLocationMagnifyRadius;
    int m_attribLocationDrawGrid;
    int m_attribLocationPixelGridColor;
    int m_attribLocationTPageGridColor;
    int m_attribLocationMode;
    int m_attribLocationMonitorDPI;
    int m_attribLocationMonitorPosition;
    int m_attribLocationMonitorResolution;
    int m_attribLocationMousePos;
    int m_attribLocationMouseUV;
    int m_attribLocationOrigin;
    int m_attribLocationProjMtx;
    int m_attribLocationReadColor;
    int m_attribLocationReadHeatmap;
    int m_attribLocationReadHighlight;
    int m_attribLocationResolution;
    int m_attribLocationTex;
    int m_attribLocationVtxPos;
    int m_attribLocationVtxUV;
    int m_attribLocationWrittenColor;
    int m_attribLocationWrittenHeatmap;
    int m_attribLocationHeatmapMode;
    int m_attribLocationWrittenHighlight;

    GLuint m_textureID;

    bool m_selectingClut = false;

    ViewSettings &m_view;

    int &m_24shift = m_view.get<Shift24>().value;
    bool &m_alpha = m_view.get<Alpha>().value;
    ImVec2 m_clut;
    bool &m_drawGrid = m_view.get<Grid>().value;
    PixelGridColor::type &m_pixelGridColor = m_view.get<PixelGridColor>().value;
    TPageGridColor::type &m_tpageGridColor = m_view.get<TPageGridColor>().value;
    bool &m_greyscale = m_view.get<Greyscale>().value;
    int &m_heatmapMode = m_view.get<Heatmap>().value;
    bool m_magnify = false;
    float &m_magnifyAmount = m_view.get<MagnifyAmount>().value;
    // Before DPI scaling.
    float &m_magnifyRadius = m_view.get<MagnifyRadius>().value;
    VRAMMode &m_vramMode = m_view.get<Mode>().value;
    // The one the view was last laid out for. Lua can change the other.
    VRAMMode m_viewMode = VRAM_16BITS;
    float m_monitorDPI;
    ImVec2 m_monitorPosition;
    ImVec2 m_monitorResolution;
    ReadColor::type &m_readColor = m_view.get<ReadColor>().value;
    WrittenColor::type &m_writtenColor = m_view.get<WrittenColor>().value;

  private:
    std::function<std::string()> m_title;

    bool m_hasClut = false;
    VRAMViewer *m_clutDestination = nullptr;

    ShaderEditor m_editor = {"vram-viewer"};

    EventBus::Listener m_listener;
};

}  // namespace Widgets
}  // namespace PCSX
