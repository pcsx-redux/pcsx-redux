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

#include <memory>
#include <string>

#include "GL/gl3w.h"
#include "cdrom/iso9660-index.h"
#include "gui/widgets/shader-editor.h"
#include "gui/widgets/zoomable-image.h"
#include "imgui.h"
#include "support/settings.h"

namespace PCSX {

class CDRIso;
class GUI;

namespace Widgets {

class CDRomViewer : public ZoomableImage {
  public:
    typedef Setting<bool, TYPESTRING("Polar"), false> Polar;
    typedef Setting<bool, TYPESTRING("Data"), true> Data;
    typedef Setting<bool, TYPESTRING("Audio"), true> Audio;
    typedef Setting<bool, TYPESTRING("Seeks"), true> Seeks;
    typedef SettingColor<TYPESTRING("DataColor"), 0x00ff4dd9> DataColor;
    typedef SettingColor<TYPESTRING("AudioColor"), 0xffb300d9> AudioColor;
    typedef SettingColor<TYPESTRING("SeekColor"), 0x4d80ffd9> SeekColor;
    typedef SettingFloat<TYPESTRING("DecayHalfLife"), 5000, 1> DecayHalfLife;
    typedef Setting<bool, TYPESTRING("DriveStatus"), true> DriveStatus;
    typedef Settings<Polar, Data, Audio, Seeks, DataColor, AudioColor, SeekColor, DecayHalfLife, DriveStatus>
        ViewSettings;

    CDRomViewer(bool &show, ViewSettings &view);
    void draw(GUI *gui);

    ImVec2 defaultViewSize() const override;

  private:
    void drawDisc(GUI *gui);
    void drawDriveStatus();
    void compileShader(GUI *gui);
    void imguiCB(const ImDrawList *parentList, const ImDrawCmd *cmd);

    // Convert a UV inside the image into a sector LBA, honoring the current
    // mapping mode. Returns false if the UV falls outside the disc (the inner
    // hole or past the rim in polar mode). Shared by hover readout and shader
    // logic (kept in sync with the GLSL).
    bool uvToLBA(ImVec2 uv, uint32_t &lba) const;

    GLuint m_shaderProgram = 0;

    // Uniform / attribute locations
    int m_locProjMtx;
    int m_locVtxPos;
    int m_locVtxUV;
    int m_locDataHeatmap;
    int m_locAudioHeatmap;
    int m_locSeekHeatmap;
    int m_locDataColor;
    int m_locAudioColor;
    int m_locSeekColor;
    int m_locShowData;
    int m_locShowAudio;
    int m_locShowSeek;
    int m_locCurrentCycle;
    int m_locDecayHalfLife;
    int m_locPolarMode;
    int m_locInnerHole;
    int m_locDiscSectors;
    int m_locSide;
    int m_locDataRing;
    int m_locAudioRing;
    int m_locSeekRing;

    ViewSettings &m_view;

    // Channel colors: data=green, audio=amber, seek=blue
    DataColor::type &m_dataColor = m_view.get<DataColor>().value;
    AudioColor::type &m_audioColor = m_view.get<AudioColor>().value;
    SeekColor::type &m_seekColor = m_view.get<SeekColor>().value;

    // Channel visibility
    bool &m_showData = m_view.get<Data>().value;
    bool &m_showAudio = m_view.get<Audio>().value;
    bool &m_showSeek = m_view.get<Seeks>().value;

    // false = square raster (LBA row-major), true = polar disc (area-law radius)
    bool &m_polarMode = m_view.get<Polar>().value;

    // In milliseconds
    float &m_decayHalfLife = m_view.get<DecayHalfLife>().value;

    bool &m_showDriveStatus = m_view.get<DriveStatus>().value;

    // The files of the mounted disc, to name the one under the head.
    ISO9660Index m_index;
    std::weak_ptr<CDRIso> m_indexedIso;

    ShaderEditor m_editor = {"cdrom-viewer"};
};

}  // namespace Widgets
}  // namespace PCSX
