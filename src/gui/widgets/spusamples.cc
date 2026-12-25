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

#include "gui/widgets/spusamples.h"

#include <algorithm>
#include <array>
#include <string_view>

#include "core/spu.h"
#include "core/system.h"
#include "imgui.h"
#include "implot/implot.h"
#include "supportpsx/adpcm.h"
#include "spu/overlay.h"
#include "spu/samplepitch.h"
#include "support/file.h"
#include "support/imgui-helpers.h"
#include "supportpsx/sf2.h"

namespace {

using PCSX::SPUSample::c_blockSize;
using PCSX::SPUSample::c_samplesPerBlock;

}  // namespace

PCSX::Widgets::SPUSamples::SPUSamples(bool& show, std::vector<std::string>& favorites)
    : m_show(show),
      m_exportDialog(l_("Export SoundFont"), favorites),
      m_midiDialog(l_("Export MIDI"), favorites),
      m_overlayDialog(l_("Load replacement SoundFont"), favorites) {
    m_playheads.fill(-1.0);
}

void PCSX::Widgets::SPUSamples::decode(const uint8_t* spuRam, const Sample& sample, std::vector<float>& out) {
    out.clear();
    std::array<int32_t, 2> history = {};
    float samples[c_samplesPerBlock];
    for (uint32_t addr = sample.start; addr + c_blockSize <= sample.end; addr += c_blockSize) {
        ADPCM::Decoder::decodeSPUSamples(spuRam + addr, history, samples);
        out.insert(out.end(), std::begin(samples), std::end(samples));
    }
}

PCSX::Widgets::SPUSamples::~SPUSamples() = default;

void PCSX::Widgets::SPUSamples::clear(const PCSX::SPULogger* logger) {
    stopPreview();
    m_previewError.clear();
    m_samples.clear();
    m_waveform.clear();
    m_selected = false;
    m_exportStatus.clear();
    m_lastSeen = m_clearedAt = logger->seen();
    m_lastClears = logger->clears();
}

void PCSX::Widgets::SPUSamples::stopPreview() { m_preview.reset(); }

void PCSX::Widgets::SPUSamples::previewButton(const Sample& sample, PreviewKind kind) {
    const bool playing = m_preview && m_previewStart == sample.start && m_previewKind == kind;
    ImGui::PushID(int(sample.start));
    ImGui::PushID(int(kind));
    if (ImGui::SmallButton(playing ? _("Stop") : _("Play"))) {
        stopPreview();
        m_previewError.clear();
        if (!playing) {
            m_preview = kind == PreviewKind::Original
                            ? g_emulator->m_spu->previewSample(sample, m_previewError)
                            : g_emulator->m_spu->previewReplacement(sample.signature, sample.end - sample.start,
                                                                    m_previewError);
            m_previewStart = sample.start;
            m_previewKind = kind;
        }
    }
    ImGui::PopID();
    ImGui::PopID();
}

void PCSX::Widgets::SPUSamples::drawPlayheads(const Sample& sample) {
    for (unsigned voice = 0; voice < m_playheads.size(); voice++) {
        double& playhead = m_playheads[voice];
        if (m_autoRefresh) {
            const auto position = g_emulator->m_spu->getVoicePosition(voice);
            const bool here = position && position->block >= sample.start && position->block < sample.end;
            playhead =
                here ? double((position->block - sample.start) / c_blockSize * c_samplesPerBlock + position->sample)
                     : -1.0;
        }
        const bool playing = playhead >= 0.0;
        // The voices that keyed it on stay in the legend, so it holds still between their notes.
        if (!playing && !(sample.voiceMask & (1u << voice))) continue;
        ImPlotSpec spec;
        spec.LineColor = ImColor::HSV(float(voice) / float(m_playheads.size()), 0.75f, 0.95f);
        spec.LineWeight = 2.0f;
        ImPlot::PlotInfLines(fmt::format(f_("Voice {}"), voice).c_str(), &playhead, playing ? 1 : 0, spec);
    }
}

namespace {

// A sample that repeats with no loop-start flag jumps, at its end, to whatever loop address the
// voice holds. When the voice held an address inside the sample at its key-ons, the most
// frequent such address is its loop, the lowest one on a tie. Anything else
// stays a one-shot.
void applyGameLoop(PCSX::Widgets::SPUSamples::Sample& s) {
    s.gameLoop = false;
    if (s.truncated || !s.repeats || s.hasLoop) return;
    uint32_t best = 0, bestCount = 0;
    // keyOnLoops is ordered by address, so the first of several equal counts is the lowest.
    for (auto [address, count] : s.keyOnLoops) {
        if (address < s.start || address >= s.end) continue;
        if (count > bestCount) {
            best = address;
            bestCount = count;
        }
    }
    if (bestCount == 0) return;
    s.loop = best;
    s.hasLoop = true;
    s.gameLoop = true;
}

}  // namespace

namespace {

// The samples a bank holds, in the order of its presets.
struct Unique {
    std::vector<PCSX::Widgets::SPUSamples::Sample> samples;
    std::map<uint32_t, size_t> where;  // in `samples`, by start address
    std::string conflict;              // two copies that a bank can't hold as one, if there are any
};

Unique findUnique(const uint8_t* spuRam, const std::map<uint32_t, PCSX::Widgets::SPUSamples::Sample>& samples) {
    using namespace PCSX;
    using Sample = Widgets::SPUSamples::Sample;
    Unique ret;
    auto& [unique, where, error] = ret;
    std::unordered_map<uint64_t, size_t> bySignature;
    // A pack holds one replacement per signature, so copies of the same data at several
    // addresses are exported once. Their flags are the same, so only a loop taken from the loop
    // register can differ between them.
    std::vector<bool> loopKnown;
    // The copy each kept loop was observed at, which is the kept copy unless it had none.
    std::vector<uint32_t> loopFrom;
    auto loopOffset = [](const Sample& s) { return s.repeats && s.hasLoop ? int64_t(s.loop - s.start) : -1; };
    // The loop as the copy at `address` has it.
    auto describe = [&](const Sample& s, uint32_t address) {
        const int64_t offset = loopOffset(s);
        return offset < 0 ? std::string("no loop") : fmt::format("loop at {:05x}", address + offset);
    };
    for (auto& [start, cached] : samples) {
        // Sound RAM may have changed since the map was last rebuilt.
        Sample s = cached;
        static_cast<SPUSample::Extent&>(s) = SPUSample::walk(spuRam, start);
        if (s.truncated || SPU::isSilentSample(spuRam, s)) continue;
        s.signature = SPUSample::signature(spuRam, s);
        // Key-ons logged against other content at this address say nothing about this sample.
        if (s.signature != cached.pitchesSignature) {
            s.keyOnLoops.clear();
            s.pitches.clear();
        }
        // A sample that repeats with no loop-start flag, and no loop address logged at any of its
        // key-ons, loops somewhere this copy cannot tell.
        const bool known = !s.repeats || s.hasLoop || !s.keyOnLoops.empty();
        applyGameLoop(s);
        auto [it, added] = bySignature.try_emplace(s.signature, unique.size());
        where[start] = it->second;
        if (added) {
            loopFrom.push_back(s.start);
            unique.push_back(std::move(s));
            loopKnown.push_back(known);
            continue;
        }
        Sample& kept = unique[it->second];
        if (!loopKnown[it->second] && known) {
            kept.hasLoop = s.hasLoop;
            kept.gameLoop = s.gameLoop;
            kept.loop = kept.start + (s.loop - s.start);
            loopKnown[it->second] = true;
            loopFrom[it->second] = s.start;
        } else if (known && loopOffset(kept) != loopOffset(s)) {
            const uint32_t from = loopFrom[it->second];
            if (!error.empty()) continue;
            error = fmt::format(f_("The samples at {:05x} ({}) and {:05x} ({}) have the same signature, "
                                   "{:016x}, but different loops; a SoundFont can only replace both with one."),
                                from, describe(kept, from), s.start, describe(s, s.start), s.signature);
        }
        for (auto [pitch, n] : s.pitches) {
            auto& count = kept.pitches[pitch];
            count = n > UINT32_MAX - count ? UINT32_MAX : count + n;
        }
    }
    return ret;
}

}  // namespace

std::vector<uint8_t> PCSX::Widgets::SPUSamples::exportSF2(const uint8_t* spuRam,
                                                          const std::map<uint32_t, Sample>& samples,
                                                          std::string* error) {
    if (error) error->clear();
    auto fail = [error](std::string why) {
        if (error) *error = std::move(why);
        return std::vector<uint8_t>{};
    };
    const auto found = findUnique(spuRam, samples);
    if (!found.conflict.empty()) return fail(found.conflict);

    std::vector<SF2::Sample> out;
    std::vector<std::string> unpitched, unconfirmed, disagrees, records;
    auto note = [](std::vector<std::string>& list, const std::string& name) { list.push_back(name); };
    for (auto& s : found.samples) {
        SF2::Sample& o = out.emplace_back();
        o.name = fmt::format("{:016x}", s.signature);
        o.pcm = SPU::decodeSample(spuRam, s);
        o.sampleRate = 44100;
        const auto root = RootKey::combineCounts(SPU::sampleFundamental(spuRam, s), s.pitches);
        o.rootKey = root.key;
        o.correction = root.correction;
        records.push_back(SPUSample::recordLine(s.signature, s.end - s.start, root.note));
        switch (root.status) {
            case RootKey::Status::Unpitched:
                note(unpitched, o.name);
                break;
            case RootKey::Status::Unconfirmed:
                note(unconfirmed, o.name);
                break;
            case RootKey::Status::Disagrees:
                note(disagrees, o.name);
                break;
            case RootKey::Status::Agrees:
                break;
        }
        if (s.repeats && s.hasLoop) {
            o.loops = true;
            o.loopStart = (s.loop - s.start) / c_blockSize * c_samplesPerBlock;
            o.loopEnd = uint32_t(o.pcm.size());
        }
    }
    if (out.empty()) return {};
    std::string comment =
        "Sample names are the SPU sample signatures. Each root key and pitch correction come from the sample's "
        "fundamental frequency at its stored rate, which is SPU pitch 1000h (44100 Hz). Note numbers follow MIDI: "
        "note 69 is 440 Hz, A4 in scientific pitch notation (A3 where middle C is C3). Unpitched samples have "
        "root key 255 and play on note 60 at their stored rate. Each pitched sample's fundamental was checked "
        "against the pitches the game keyed it on with, which land on whole notes when the game is tuned to A440; "
        "an octave error is not caught by this check. Loops come from the ADPCM loop flags; a sample that repeats "
        "with no loop-start flag loops to the loop address its voice most often held at its key-ons, when that "
        "address is inside the sample. Each spu-sample line records a sample's size in sound "
        "RAM and its note at pitch 1000h as measured here, which its replacement is tuned against; keep these lines "
        "when editing the bank.";
    // ICMT is limited to 65536 bytes, terminator included. The lists stop at a whole name, with
    // room left to say so.
    constexpr std::string_view cut = "\n(list truncated)";
    constexpr size_t limit = 65535 - cut.size();
    bool truncated = false;
    auto list = [&](std::string_view heading, const std::vector<std::string>& names) {
        if (names.empty() || truncated) return;
        std::string line = fmt::format("\n{}:", heading);
        for (auto& name : names) {
            if (comment.size() + line.size() + 1 + name.size() > limit) {
                truncated = true;
                break;
            }
            line += ' ';
            line += name;
        }
        if (line.find(' ', heading.size() + 1) != std::string::npos) comment += line;
    };
    // A sample without its record is skipped on import, so the records all fit or the export fails.
    // The lists after them only inform, and lose their tail instead.
    for (auto& record : records) {
        if (comment.size() + 1 + record.size() > limit) {
            return fail(fmt::format(f_("The {} samples need more spu-sample lines than a SoundFont comment holds. "
                                       "Clear the SPU logger and capture a shorter span."),
                                    out.size()));
        }
        comment += '\n';
        comment += record;
    }
    list("Key-on pitches disagree, check by ear", disagrees);
    list("No key-on pitch to check against", unconfirmed);
    list("Unpitched", unpitched);
    if (truncated) comment += cut;
    return SF2::write(out, "PCSX-Redux SPU samples", comment);
}

std::map<uint32_t, PCSX::SPUMidi::Instrument> PCSX::Widgets::SPUSamples::instruments(
    const uint8_t* spuRam, const std::map<uint32_t, Sample>& samples) {
    std::map<uint32_t, SPUMidi::Instrument> ret;
    const auto found = findUnique(spuRam, samples);
    std::vector<SPUMidi::Instrument> presets;
    for (auto& s : found.samples) {
        auto& preset = presets.emplace_back();
        preset.program = uint16_t(presets.size() - 1);
        preset.note = RootKey::fromFundamental(SPU::sampleFundamental(spuRam, s)).note;
        preset.length = s.repeats ? 0 : s.blocks() * c_samplesPerBlock;
    }
    for (auto [start, index] : found.where) ret[start] = presets[index];
    return ret;
}

void PCSX::Widgets::SPUSamples::exportMidi(PCSX::SPULogger* logger, const uint8_t* spuRam, const PCSX::u8string& path) {
    rebuild(logger, spuRam);
    const auto span = logger->lastSpan();
    SPUMidi::Options options;
    options.instruments = instruments(spuRam, m_samples);
    options.registers = span.registers;
    std::vector<PCSX::SPULogger::Event> events;
    events.reserve(logger->size() - span.first);
    const uint64_t oldest = logger->seen() - logger->size();
    for (size_t i = span.first; i < logger->size(); i++) {
        auto event = (*logger)[i];
        // The writes from before the list was cleared still set the voices up, but their notes are gone.
        if (oldest + i < m_clearedAt && event.kind != PCSX::SPULogger::Kind::RegWrite) continue;
        if (event.kind == PCSX::SPULogger::Kind::KeyOn) {
            // Another sample may have been there then, and that one is gone.
            const auto sample = m_samples.find(event.address);
            if (sample == m_samples.end() || oldest + i < sample->second.since) event.address = UINT32_MAX;
        }
        events.push_back(event);
    }
    const auto midi = SPUMidi::write(events, options);
    if (midi.data.empty()) {
        m_exportStatus = _("The SPU logger holds no note of these samples.");
        return;
    }
    IO<File> file = new PosixFile(path, FileOps::TRUNCATE);
    if (file->failed()) {
        m_exportStatus = _("Unable to open the file for writing.");
    } else if (file->write(midi.data.data(), midi.data.size()) != ssize_t(midi.data.size())) {
        m_exportStatus = _("Writing the file failed.");
    } else {
        m_exportStatus =
            fmt::format(f_("Exported {} notes. Left out: {} in noise mode, {} of samples that are silent or gone."),
                        midi.notes, midi.noise, midi.unknown);
        if (span.first) m_exportStatus += _(" The notes start where the logger was last resumed, or a state loaded.");
    }
}

void PCSX::Widgets::SPUSamples::rebuild(PCSX::SPULogger* logger, const uint8_t* spuRam) {
    const uint64_t seen = logger->seen();
    const size_t count = logger->size();
    // A clear restarts the count; anything else is new entries at the tail of the ring.
    if (m_lastSeen == ~uint64_t(0) || logger->clears() != m_lastClears) {
        m_samples.clear();
        m_lastSeen = m_clearedAt = 0;
        m_lastClears = logger->clears();
    }
    const size_t fresh = size_t(std::min<uint64_t>(seen - m_lastSeen, count));
    // Events dropped by the ring since the last refresh hide any content swaps they covered.
    const bool gap = seen - m_lastSeen > count;
    // The first time an address shows up, its content may be younger than its key-ons. The ones before the last
    // write there belong to another sample.
    std::map<uint32_t, uint64_t> firstSeen;
    for (size_t i = count - fresh; i < count; i++) {
        const auto& ev = (*logger)[i];
        if (ev.kind != PCSX::SPULogger::Kind::KeyOn || firstSeen.contains(ev.address)) continue;
        const auto known = m_samples.find(ev.address);
        if (known != m_samples.end() && known->second.pitchesSignature != 0) continue;
        firstSeen[ev.address] = logger->writtenAt(ev.address, SPUSample::walk(spuRam, ev.address).end);
    }
    std::map<uint32_t, RootKey::PitchCounts> freshPitches;
    std::map<uint32_t, std::map<uint32_t, uint32_t>> freshLoops;
    for (size_t i = count - fresh; i < count; i++) {
        const auto& ev = (*logger)[i];
        if (ev.kind != PCSX::SPULogger::Kind::KeyOn) continue;
        auto& s = m_samples[ev.address];
        s.keyOns++;
        if (ev.voice < 32) s.voiceMask |= 1u << ev.voice;
        if (const auto first = firstSeen.find(ev.address); first != firstSeen.end()) {
            s.since = std::max(s.since, first->second);
            if (seen - count + i < first->second) {
                s.pitchesDropped = true;
                continue;
            }
        }
        freshPitches[ev.address][uint16_t(ev.value)]++;
        if (ev.loop != PCSX::SPULogger::c_noLoop) freshLoops[ev.address][ev.loop]++;
    }
    m_lastSeen = seen;

    // Sound RAM may have been rewritten under any of them, so every sample is walked again.
    for (auto& [start, s] : m_samples) {
        static_cast<SPUSample::Extent&>(s) = SPUSample::walk(spuRam, start);
        s.signature = s.truncated ? 0 : SPUSample::signature(spuRam, s);
        s.silent = SPU::isSilentSample(spuRam, s);
        if (s.truncated) {
            s.root = {};
            continue;
        }
        // New content at this address restarts the pitch history. The key-ons logged since the
        // last refresh may have played either the old content or the new one, so they are dropped
        // rather than credited to the wrong sample. After a gap in the log, every address may have
        // changed and changed back, so all histories restart.
        // One that had no end before is new content too.
        const bool swapped = s.pitchesSignature != s.signature && !firstSeen.contains(start);
        const bool replaced = gap || swapped;
        if (swapped) {
            s.since = seen;
        } else if (gap) {
            s.since = std::max(s.since, logger->writtenAt(start, s.end));
        }
        if (gap || s.pitchesSignature != s.signature) {
            s.pitches.clear();
            s.keyOnLoops.clear();
            s.pitchesSignature = s.signature;
        }
        if (auto p = freshPitches.find(start); p != freshPitches.end()) {
            if (replaced) {
                s.pitchesDropped = true;
            } else {
                for (auto [pitch, n] : p->second) {
                    auto& count = s.pitches[pitch];
                    count = n > UINT32_MAX - count ? UINT32_MAX : count + n;
                }
                s.pitchesDropped = false;
            }
        }
        if (auto l = freshLoops.find(start); l != freshLoops.end() && !replaced) {
            for (auto [address, n] : l->second) {
                auto& count = s.keyOnLoops[address];
                count = n > UINT32_MAX - count ? UINT32_MAX : count + n;
            }
        }
        applyGameLoop(s);
        const std::pair<uint64_t, uint32_t> key{s.signature, s.hasLoop ? s.loop - s.start : ~0u};
        auto f = m_fundamentals.find(key);
        if (f == m_fundamentals.end()) f = m_fundamentals.emplace(key, SPU::sampleFundamental(spuRam, s)).first;
        s.root = RootKey::combineCounts(f->second, s.pitches);
    }

    if (m_selected) {
        auto it = m_samples.find(m_selectedStart);
        if (it == m_samples.end()) {
            m_selected = false;
            m_waveform.clear();
        } else {
            decode(spuRam, it->second, m_waveform);
        }
    }
}

void PCSX::Widgets::SPUSamples::draw(PCSX::SPULogger* logger, const uint8_t* spuRam, const char* title) {
    ImGui::SetNextWindowSize(ImVec2(640, 640), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(title, &m_show)) {
        stopPreview();
        ImGui::End();
        return;
    }

    if (!spuRam) {
        ImGui::TextUnformatted(_("The SPU is not initialized."));
        ImGui::End();
        return;
    }

    bool refresh = ImGui::Button(_("Refresh"));
    ImGui::SameLine();
    ImGui::Checkbox(_("Auto refresh"), &m_autoRefresh);
    ImGui::SameLine();
    ImGui::Checkbox(_("Show silent"), &m_showSilent);
    ImGuiHelpers::ShowHelpMarker(
        _("Also list the samples with no sound in them, such as the block libspu parks idle voices on. They are "
          "never exported."));
    ImGui::SameLine();
    if (ImGui::Button(_("Clear"))) clear(logger);
    if (refresh || (m_autoRefresh && (logger->seen() != m_lastSeen || logger->clears() != m_lastClears))) {
        rebuild(logger, spuRam);
    }

    if (!logger->enabled()) {
        ImGui::TextWrapped("%s", _("Sample starts come from key on events. Enable the SPU logger to collect them."));
    }
    if (m_preview && !m_preview->isPlaying()) stopPreview();
    if (m_preview && !m_samples.contains(m_previewStart)) stopPreview();

    const size_t silent = std::count_if(m_samples.begin(), m_samples.end(), [](auto& s) { return s.second.silent; });
    std::string count = fmt::format(f_("{} samples"), m_samples.size() - silent);
    if (silent) count += fmt::format(f_(", {} silent"), silent);
    ImGui::TextUnformatted(count.c_str());
    ImGui::SameLine();
    if (ImGui::Button(_("Export SoundFont..."))) m_exportDialog.openDialog();
    ImGui::SameLine();
    if (ImGui::Button(_("Export MIDI..."))) m_midiDialog.openDialog();
    ImGuiHelpers::ShowHelpMarker(
        _("Writes the notes in the SPU logger as a MIDI file, one track per voice, at the time they were played. "
          "Programs are numbered like the presets of a SoundFont exported from the same list."));
    ImGui::TextWrapped("%s",
                       _("Root keys come from each sample's fundamental at pitch 1000h (44100 Hz), with note 69 = "
                         "440 Hz = A4. The check column compares it with the pitches the game keyed the sample "
                         "on with; a disagreement needs a human ear."));
    if (!m_exportStatus.empty()) ImGui::TextUnformatted(m_exportStatus.c_str());

    auto overlay = g_emulator->m_spu->getOverlay();
    if (ImGui::Button(_("Load replacements..."))) m_overlayDialog.openDialog();
    ImGui::SameLine();
    ImGui::BeginDisabled(!overlay);
    if (ImGui::Button(_("Clear replacements"))) {
        g_emulator->m_spu->setOverlay(nullptr);
        overlay.reset();
        m_overlayStatus.clear();
    }
    ImGui::EndDisabled();
    ImGuiHelpers::ShowHelpMarker(
        _("Load a SoundFont whose sample names are signatures, such as an edited export. Each key on of a "
          "sample with a matching signature plays the replacement instead; the original keeps running "
          "underneath for everything but the sound. A replacement is tuned from its root key and pitch "
          "correction to sound the same note as the original, whose pitch is measured the same way as "
          "the export measures it."));
    if (m_overlayStatusFor.owner_before(overlay) || overlay.owner_before(m_overlayStatusFor)) m_overlayStatus.clear();
    if (!m_overlayStatus.empty()) ImGui::TextUnformatted(m_overlayStatus.c_str());

    if (!m_previewError.empty()) {
        ImGui::TextUnformatted(fmt::format(f_("Unable to play the sample: {}"), m_previewError).c_str());
    }

    const bool showWaveform = m_selected && !m_waveform.empty();
    const float tableHeight = ImGui::GetContentRegionAvail().y * (showWaveform ? 0.4f : 1.0f);
    if (ImGui::BeginTable(
            "SPUSamples", 11,
            ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit,
            ImVec2(0, tableHeight))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(_("Original"));
        ImGui::TableSetupColumn(_("Replacement"));
        ImGui::TableSetupColumn(_("Start"));
        ImGui::TableSetupColumn(_("End"));
        ImGui::TableSetupColumn(_("Samples"));
        ImGui::TableSetupColumn(_("Loop"));
        ImGui::TableSetupColumn(_("Key ons"));
        ImGui::TableSetupColumn(_("Voices"));
        ImGui::TableSetupColumn(_("Signature"));
        ImGui::TableSetupColumn(_("Root"));
        ImGui::TableSetupColumn(_("Check"));
        ImGui::TableHeadersRow();

        for (auto& [start, s] : m_samples) {
            if (s.silent && !m_showSilent) continue;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (!s.truncated) previewButton(s, PreviewKind::Original);
            ImGui::TableSetColumnIndex(1);
            const bool replaced = overlay && !s.truncated && overlay->find(s.signature, s.end - s.start);
            if (replaced || (m_preview && m_previewStart == start && m_previewKind == PreviewKind::Replacement)) {
                previewButton(s, PreviewKind::Replacement);
            }
            ImGui::TableSetColumnIndex(2);
            const bool isSelected = m_selected && m_selectedStart == start;
            if (ImGui::Selectable(fmt::format("{:05x}", start).c_str(), isSelected,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap)) {
                m_selected = true;
                m_selectedStart = start;
                m_playheads.fill(-1.0);
                decode(spuRam, s, m_waveform);
            }
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(fmt::format("{:05x}{}", s.end, s.truncated ? "+" : "").c_str());
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(fmt::format("{}", (s.end - start) / c_blockSize * 28).c_str());
            ImGui::TableSetColumnIndex(5);
            if (s.repeats && s.hasLoop) {
                ImGui::TextUnformatted(fmt::format("{:05x}{}", s.loop, s.gameLoop ? _(" (register)") : "").c_str());
            } else if (s.repeats) {
                ImGui::TextUnformatted(_("repeat"));
            } else {
                ImGui::TextUnformatted(_("one shot"));
            }
            ImGui::TableSetColumnIndex(6);
            ImGui::TextUnformatted(fmt::format("{}", s.keyOns).c_str());
            ImGui::TableSetColumnIndex(7);
            std::string voices;
            for (unsigned v = 0; v < 24; v++) {
                if (!(s.voiceMask & (1u << v))) continue;
                if (!voices.empty()) voices += ' ';
                voices += fmt::format("{}", v);
            }
            ImGui::TextUnformatted(voices.c_str());
            ImGui::TableSetColumnIndex(8);
            if (s.truncated) {
                ImGui::TextUnformatted(_("no end"));
            } else {
                ImGui::TextUnformatted(fmt::format("{:016x}", s.signature).c_str());
            }
            ImGui::TableSetColumnIndex(9);
            if (!s.truncated && s.root.status != RootKey::Status::Unpitched) {
                ImGui::TextUnformatted(
                    fmt::format("{} {:+}c", RootKey::noteName(s.root.key), int(s.root.correction)).c_str());
            }
            ImGui::TableSetColumnIndex(10);
            if (!s.truncated) {
                switch (s.root.status) {
                    case RootKey::Status::Unpitched:
                        ImGui::TextUnformatted(_("unpitched"));
                        break;
                    case RootKey::Status::Unconfirmed:
                        ImGui::TextUnformatted(s.pitchesDropped ? _("key-ons dropped, content changed")
                                                                : _("no pitch logged"));
                        break;
                    case RootKey::Status::Agrees:
                        ImGui::TextUnformatted(fmt::format(f_("agrees ({:+.0f}c)"), s.root.gridCents).c_str());
                        break;
                    case RootKey::Status::Disagrees:
                        ImGui::TextUnformatted(fmt::format(f_("disagrees ({:+.0f}c)"), s.root.gridCents).c_str());
                        break;
                }
            }
        }
        ImGui::EndTable();
    }

    if (showWaveform) {
        auto it = m_samples.find(m_selectedStart);
        if (ImPlot::BeginPlot("##SPUWaveform", ImVec2(-1, -1))) {
            ImPlot::SetupAxes(_("Sample"), nullptr);
            ImPlot::SetupAxisLimits(ImAxis_Y1, -32768, 32767);
            ImPlot::PlotLine(fmt::format("{:05x}", m_selectedStart).c_str(), m_waveform.data(), int(m_waveform.size()));
            if (it != m_samples.end() && it->second.repeats && it->second.hasLoop) {
                const double loopAt = double((it->second.loop - it->second.start) / c_blockSize * 28);
                ImPlot::PlotInfLines(_("Loop"), &loopAt, 1);
            }
            if (it != m_samples.end()) drawPlayheads(it->second);
            ImPlot::EndPlot();
        }
    }

    ImGui::End();

    if (m_overlayDialog.draw()) {
        auto& selected = m_overlayDialog.selected();
        if (!selected.empty()) {
            IO<File> file = new PosixFile(selected[0]);
            std::vector<uint8_t> data;
            if (!file->failed()) {
                data.resize(file->size());
                if (file->read(data.data(), data.size()) != ssize_t(data.size())) data.clear();
            }
            unsigned skipped = 0;
            auto loaded = data.empty() ? nullptr : SPU::Overlay::fromSF2(data.data(), data.size(), &skipped);
            if (!loaded) {
                m_overlayStatus = _("Not a SoundFont file.");
                m_overlayStatusFor = g_emulator->m_spu->getOverlay();
            } else {
                m_overlayStatus = fmt::format(f_("{} replacements loaded, {} samples skipped for a name that is not a "
                                                 "signature or no spu-sample line."),
                                              loaded->size(), skipped);
                m_overlayStatusFor = loaded;
                g_emulator->m_spu->setOverlay(std::move(loaded));
            }
        }
    }

    if (m_midiDialog.draw()) {
        auto& selected = m_midiDialog.selected();
        if (!selected.empty()) exportMidi(logger, spuRam, selected[0]);
    }

    if (m_exportDialog.draw()) {
        auto& selected = m_exportDialog.selected();
        if (!selected.empty()) {
            std::string error;
            auto data = exportSF2(spuRam, m_samples, &error);
            if (!error.empty()) {
                m_exportStatus = error;
            } else if (data.empty()) {
                m_exportStatus = _("No complete samples to export.");
            } else {
                IO<File> file = new PosixFile(selected[0], FileOps::TRUNCATE);
                if (file->failed()) {
                    m_exportStatus = _("Unable to open the file for writing.");
                } else if (file->write(data.data(), data.size()) != ssize_t(data.size())) {
                    m_exportStatus = _("Writing the file failed.");
                } else {
                    m_exportStatus = fmt::format(f_("Exported {} bytes."), data.size());
                }
            }
        }
    }
}
