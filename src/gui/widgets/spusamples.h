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

#include <stdint.h>

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/spulogger.h"
#include "core/spumidi.h"
#include "gui/widgets/filedialog.h"
#include "supportpsx/fundamental.h"
#include "supportpsx/rootkey.h"
#include "supportpsx/spusample.h"

namespace PCSX {

namespace SPU {
class Overlay;
class Preview;
}  // namespace SPU

namespace Widgets {

// Sample map of sound RAM, and a waveform view of the selected sample. Start addresses come
// from the SPU logger's key-on entries, which are the only ground truth for where a sample
// begins. Everything else is derived from sound RAM: each sample is walked a block at a time
// until a block carries the loop-end flag, noting the loop-start flag on the way. A sample that
// repeats without a loop-start flag loops to the voice's loop address, which the game sets
// through the loop register or a previous sample's loop-start flag leaves there, so for those the
// loop is the address the voice held as they were keyed on.
// Each sample carries a content signature, and the map can be exported as a SoundFont.
class SPUSamples {
  public:
    SPUSamples(bool& show, std::vector<std::string>& favorites);
    ~SPUSamples();
    void draw(PCSX::SPULogger* logger, const uint8_t* spuRam, const char* title);

    bool& m_show;

    struct Sample : SPUSample::Extent {
        uint64_t signature = 0;
        uint32_t keyOns = 0;
        uint32_t voiceMask = 0;        // voices seen keying it on
        RootKey::PitchCounts pitches;  // key-ons by pitch register, for the content in pitchesSignature
        uint64_t pitchesSignature = 0;
        uint64_t since = 0;  // the logger's count when this content got there, if there was something else before
        bool pitchesDropped = false;  // key-ons were discarded as ambiguous since the last kept one
        // Loop address the voice held at each key-on, for the content in pitchesSignature.
        std::map<uint32_t, uint32_t> keyOnLoops;
        bool gameLoop = false;  // the loop comes from keyOnLoops, not from a loop-start flag
        bool silent = false;    // see SPU::isSilentSample
        RootKey::Result root;
    };

    // Decodes a sample from its start, with the filter history cleared as key-on does.
    static void decode(const uint8_t* spuRam, const Sample& sample, std::vector<float>& out);
    // Every sample that ends in sound RAM and isn't silent, decoded, as one preset each. The root key comes
    // from the sample's fundamental at its stored rate (pitch 1000h, 44100 Hz), checked
    // against the key-on pitches in `pitches`; the bank comment names the convention and
    // lists the samples that need a human. Copies of one sample at several addresses are exported
    // once. Returns nothing, with the reason in `error`, when the bank cannot hold the map: two
    // copies of a sample with different loops, or more samples than the comment has room to
    // record.
    static std::vector<uint8_t> exportSF2(const uint8_t* spuRam, const std::map<uint32_t, Sample>& samples,
                                          std::string* error = nullptr);
    // What each start address plays, with the program number of the preset exportSF2 gives it.
    static std::map<uint32_t, SPUMidi::Instrument> instruments(const uint8_t* spuRam,
                                                               const std::map<uint32_t, Sample>& samples);

    // Brings the map up to date with the logger and sound RAM. draw() calls it.
    void rebuild(PCSX::SPULogger* logger, const uint8_t* spuRam);
    const std::map<uint32_t, Sample>& samples() const { return m_samples; }
    // Forgets the samples seen so far. The logger keeps its events, but only the ones after this
    // count from now on.
    void clear(const PCSX::SPULogger* logger);
    void stopPreview();

  private:
    std::map<uint32_t, Sample> m_samples;
    // By signature and loop offset, so a sample is only measured once per loop.
    std::map<std::pair<uint64_t, uint32_t>, std::optional<double>> m_fundamentals;
    uint64_t m_lastSeen = ~uint64_t(0);
    uint64_t m_lastClears = 0;
    uint64_t m_clearedAt = 0;  // the logger's count then
    bool m_autoRefresh = true;
    bool m_showSilent = false;
    enum class PreviewKind { Original, Replacement };
    // A Play button, or a Stop one while that sound is playing.
    void previewButton(const Sample& sample, PreviewKind kind);
    void drawPlayheads(const Sample& sample);
    std::shared_ptr<SPU::Preview> m_preview;
    uint32_t m_previewStart = 0;
    PreviewKind m_previewKind = PreviewKind::Original;
    std::string m_previewError;
    // By voice: where it is in the selected sample, in samples, or -1.
    std::array<double, 24> m_playheads;
    bool m_selected = false;
    uint32_t m_selectedStart = 0;
    std::vector<float> m_waveform;
    FileDialog<FileDialogMode::Save> m_exportDialog;
    FileDialog<FileDialogMode::Save> m_midiDialog;
    void exportMidi(PCSX::SPULogger* logger, const uint8_t* spuRam, const PCSX::u8string& path);
    FileDialog<FileDialogMode::Open> m_overlayDialog;
    std::string m_exportStatus;
    std::string m_overlayStatus;
    // The overlay that was current when m_overlayStatus was written. A drop on the main window can
    // replace it, and then the status describes a pack that is no longer loaded.
    std::weak_ptr<const SPU::Overlay> m_overlayStatusFor;
};

}  // namespace Widgets

}  // namespace PCSX
