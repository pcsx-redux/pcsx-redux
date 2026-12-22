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

#include "core/spumidi.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

#include "fmt/format.h"

namespace {

using namespace PCSX::SPUMidi;
using Kind = PCSX::SPULogger::Kind;

constexpr unsigned c_ticksPerBeat = 960;
constexpr int c_bendRange = 24;  // semitones each way
constexpr double c_fullVolume = 0x3fff;

enum : uint8_t {
    ControllerBank = 0,
    ControllerDataEntry = 6,
    ControllerPan = 10,
    ControllerExpression = 11,
    ControllerDataEntryLSB = 38,
    ControllerRPNLSB = 100,
    ControllerRPNMSB = 101,
};

struct Volume {
    double left = 1.0;
    double right = 1.0;
    double level() const { return std::max(left, right); }
    // 0 to 127, with 64 in the center.
    int pan() const {
        if (left + right <= 0.0) return 64;
        return std::clamp(int(std::lround(64.0 + 64.0 * (right - left) / (left + right))), 0, 127);
    }
};

// A register write in sweep mode sets no level of its own, so the last fixed one stands.
void setVolume(double& volume, uint16_t value) {
    if (value & 0x8000) return;
    volume = std::min(1.0, std::abs(int(int16_t(value << 1)) / 2) / c_fullVolume);
}

struct Change {
    uint64_t cycle;
    double bend;  // semitones from the note's key
    Volume volume;
};

struct Note {
    uint64_t start = 0;
    uint64_t end = 0;
    unsigned voice = 0;
    uint16_t program = 0;
    int key = 0;
    // The first one is the state at the key-on.
    std::vector<Change> changes;
};

double pitchOffset(uint16_t pitch) { return 12.0 * std::log2(std::min<double>(pitch, 0x4000) / 0x1000); }

// Follows the writes of a capture and collects the notes, in order of their start.
class Collector {
  public:
    Collector(const Options& options, Result& result) : m_options(options), m_result(result) {
        for (unsigned v = 0; v < c_voices; v++) {
            setVolume(m_voices[v].volume.left, options.registers[v * 8]);
            setVolume(m_voices[v].volume.right, options.registers[v * 8 + 1]);
            m_voices[v].pitch = options.registers[v * 8 + 2];
        }
        m_noise = options.registers[0x194 / 2] | uint32_t(options.registers[0x196 / 2]) << 16;
    }

    void event(const PCSX::SPULogger::Event& ev) {
        switch (ev.kind) {
            case Kind::KeyOn:
                if (ev.voice < c_voices) keyOn(ev);
                break;
            case Kind::KeyOff:
                if (ev.voice < c_voices) end(m_voices[ev.voice], ev.cycle);
                break;
            case Kind::RegWrite:
                write(ev.address, uint16_t(ev.value), ev.cycle);
                break;
            default:
                break;
        }
    }

    std::vector<Note> finish(uint64_t cycle) {
        for (auto& voice : m_voices) end(voice, cycle);
        return std::move(m_notes);
    }

  private:
    struct Voice {
        Volume volume;
        uint16_t pitch = 0;
        const Instrument* instrument = nullptr;  // while a sample is playing
        std::optional<size_t> note;              // in m_notes
        double left = 0.0;                       // of a one-shot, the samples left as of `since`
        uint64_t since = 0;
    };

    // Output samples per cycle at this pitch.
    double samplesPerCycle(uint16_t pitch) const {
        return std::min<int>(pitch, 0x4000) / 4096.0 * 44100.0 / m_options.clock;
    }
    // The cycle a one-shot runs out at, given its pitch now; never for a looping sample or pitch 0.
    uint64_t limit(const Voice& voice) const {
        if (!voice.instrument || voice.instrument->length == 0 || voice.pitch == 0) return UINT64_MAX;
        return voice.since + uint64_t(voice.left / samplesPerCycle(voice.pitch));
    }
    void setPitch(Voice& voice, uint16_t pitch, uint64_t cycle) {
        voice.left -= double(cycle - voice.since) * samplesPerCycle(voice.pitch);
        voice.since = cycle;
        voice.pitch = pitch;
    }

    void keyOn(const PCSX::SPULogger::Event& ev) {
        Voice& voice = m_voices[ev.voice];
        end(voice, ev.cycle);
        if (m_noise & (1u << ev.voice)) {
            m_result.noise++;
            return;
        }
        auto instrument = m_options.instruments.find(ev.address);
        if (instrument == m_options.instruments.end()) {
            m_result.unknown++;
            return;
        }
        voice.pitch = uint16_t(ev.value);
        voice.instrument = &instrument->second;
        voice.left = instrument->second.length;
        voice.since = ev.cycle;
        begin(voice, ev.cycle);
    }

    void begin(Voice& voice, uint64_t cycle) {
        if (voice.pitch == 0) return;  // The sample stands still until it gets a pitch.
        const double played = voice.instrument->note + pitchOffset(voice.pitch);
        Note note;
        note.start = cycle;
        note.voice = unsigned(&voice - m_voices.data());
        note.program = voice.instrument->program;
        note.key = std::clamp(int(std::lround(played)), 0, 127);
        note.changes.push_back({cycle, played - note.key, voice.volume});
        voice.note = m_notes.size();
        m_notes.push_back(std::move(note));
    }

    void end(Voice& voice, uint64_t cycle) {
        if (voice.note) m_notes[*voice.note].end = std::min(cycle, limit(voice));
        voice.note.reset();
        voice.instrument = nullptr;
    }

    void write(uint32_t reg, uint16_t value, uint64_t cycle) {
        if (reg == 0x194) m_noise = (m_noise & 0xffff0000) | value;
        if (reg == 0x196) m_noise = (m_noise & 0x0000ffff) | uint32_t(value) << 16;
        if (reg >= c_voices * 16) return;
        Voice& voice = m_voices[reg / 16];
        switch (reg % 16) {
            case 0:
                setVolume(voice.volume.left, value);
                break;
            case 2:
                setVolume(voice.volume.right, value);
                break;
            case 4:
                // Once it has run out, only a key-on starts a one-shot again.
                if (voice.instrument && cycle >= limit(voice)) end(voice, cycle);
                setPitch(voice, value, cycle);
                break;
            default:
                return;
        }
        if (!voice.instrument || cycle >= limit(voice)) return;
        if (!voice.note) {
            begin(voice, cycle);
            return;
        }
        Note& note = m_notes[*voice.note];
        const double bend =
            voice.pitch == 0 ? note.changes.back().bend : voice.instrument->note + pitchOffset(voice.pitch) - note.key;
        const int key = std::clamp(int(std::lround(note.key + bend)), 0, 127);
        if (std::abs(bend) > c_bendRange && key != note.key) {
            // Out of the bend's reach, so it goes on as another note.
            note.end = cycle;
            begin(voice, cycle);
            return;
        }
        if (note.changes.back().cycle == cycle) {
            note.changes.back() = {cycle, bend, voice.volume};
        } else {
            note.changes.push_back({cycle, bend, voice.volume});
        }
    }

    const Options& m_options;
    Result& m_result;
    std::array<Voice, c_voices> m_voices;
    uint32_t m_noise = 0;
    std::vector<Note> m_notes;
};

class Track {
  public:
    // At the same tick, lower orders come first.
    enum Order { NoteOff, Control, NoteOn };

    void message(uint32_t tick, Order order, std::initializer_list<uint8_t> bytes) {
        m_events.push_back({tick, order, bytes});
    }
    void control(uint32_t tick, uint8_t channel, uint8_t controller, int value) {
        message(tick, Control, {uint8_t(0xb0 | channel), controller, uint8_t(value)});
    }
    void meta(uint32_t tick, uint8_t type, std::string_view payload) {
        std::vector<uint8_t> bytes = {0xff, type};
        appendLength(bytes, uint32_t(payload.size()));
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        m_events.push_back({tick, Control, std::move(bytes)});
    }

    void appendTo(std::vector<uint8_t>& out) {
        std::stable_sort(m_events.begin(), m_events.end(), [](const Event& a, const Event& b) {
            return a.tick != b.tick ? a.tick < b.tick : a.order < b.order;
        });
        std::vector<uint8_t> body;
        uint32_t tick = 0;
        for (auto& event : m_events) {
            appendLength(body, std::min(event.tick - tick, 0x0fffffffu));
            tick = event.tick;
            body.insert(body.end(), event.bytes.begin(), event.bytes.end());
        }
        body.insert(body.end(), {0x00, 0xff, 0x2f, 0x00});
        out.insert(out.end(), {'M', 'T', 'r', 'k'});
        for (int shift = 24; shift >= 0; shift -= 8) out.push_back(uint8_t(body.size() >> shift));
        out.insert(out.end(), body.begin(), body.end());
    }

  private:
    struct Event {
        uint32_t tick;
        Order order;
        std::vector<uint8_t> bytes;
    };

    static void appendLength(std::vector<uint8_t>& out, uint32_t value) {
        for (int shift = 28; shift > 0; shift -= 7) {
            if (value >> shift) out.push_back(uint8_t(0x80 | ((value >> shift) & 0x7f)));
        }
        out.push_back(uint8_t(value & 0x7f));
    }

    std::vector<Event> m_events;
};

class TempoMap {
  public:
    explicit TempoMap(std::vector<Beat> beats) : m_beats(std::move(beats)) {
        if (!valid()) m_beats = {{0.0, 0.0}, {0.5, 1.0}};
    }

    double beatAt(double seconds) const {
        size_t i = 1;
        while (i + 1 < m_beats.size() && seconds >= m_beats[i].seconds) i++;
        const Beat &a = m_beats[i - 1], &b = m_beats[i];
        return a.beat + (seconds - a.seconds) * (b.beat - a.beat) / (b.seconds - a.seconds);
    }

    void write(Track& track) const {
        for (size_t i = 1; i < m_beats.size(); i++) {
            const Beat &a = m_beats[i - 1], &b = m_beats[i];
            const double perBeat = (b.seconds - a.seconds) / (b.beat - a.beat) * 1000000.0;
            const uint32_t tempo = uint32_t(std::clamp(perBeat, 1.0, double(0xffffff)));
            const char payload[3] = {char(tempo >> 16), char(tempo >> 8), char(tempo)};
            track.meta(i == 1 ? 0 : tickAt(a.beat), 0x51, std::string_view(payload, 3));
        }
    }

    static uint32_t tickAt(double beat) { return uint32_t(std::max(0.0, std::round(beat * c_ticksPerBeat))); }

  private:
    bool valid() const {
        if (m_beats.size() < 2) return false;
        for (size_t i = 1; i < m_beats.size(); i++) {
            if (!(m_beats[i].seconds > m_beats[i - 1].seconds) || !(m_beats[i].beat > m_beats[i - 1].beat))
                return false;
        }
        return true;
    }
    std::vector<Beat> m_beats;
};

// Loudness to a 7-bit value: synthesizers square velocity and expression to get the amplitude.
int toSevenBits(double amplitude) { return std::clamp(int(std::lround(127.0 * std::sqrt(amplitude))), 0, 127); }

class VoiceTrack {
  public:
    explicit VoiceTrack(unsigned voice) : m_channel(uint8_t(channelOf(voice))) {
        m_track.meta(0, 0x03, fmt::format("Voice {}", voice));
        // 24 voices bend on their own, so they need a channel each, on two ports of 16.
        const char port = voice < c_perPort ? 0 : 1;
        m_track.meta(0, 0x21, std::string_view(&port, 1));
        m_track.control(0, m_channel, ControllerRPNMSB, 0);
        m_track.control(0, m_channel, ControllerRPNLSB, 0);
        m_track.control(0, m_channel, ControllerDataEntry, c_bendRange);
        m_track.control(0, m_channel, ControllerDataEntryLSB, 0);
    }

    template <typename TickAt>
    void add(const Note& note, uint32_t start, uint32_t end, TickAt&& tickAt) {
        if (m_program != note.program) {
            m_program = note.program;
            m_track.control(start, m_channel, ControllerBank, (note.program >> 7) & 0x7f);
            m_track.message(start, Track::Control, {uint8_t(0xc0 | m_channel), uint8_t(note.program & 0x7f)});
        }
        // The velocity is the loudest the note gets, so that expression has room for all of it.
        double loudest = 0.0;
        for (auto& change : note.changes) loudest = std::max(loudest, change.volume.level());
        for (auto& change : note.changes) {
            const uint32_t tick = std::clamp(tickAt(change.cycle), start, end);
            set(tick, m_pan, ControllerPan, change.volume.pan());
            set(tick, m_expression, ControllerExpression,
                loudest > 0.0 ? toSevenBits(change.volume.level() / loudest) : 0);
            const int bend = std::clamp(int(std::lround(8192.0 + change.bend * 8192.0 / c_bendRange)), 0, 16383);
            if (bend != m_bend) {
                m_bend = bend;
                m_track.message(tick, Track::Control,
                                {uint8_t(0xe0 | m_channel), uint8_t(bend & 0x7f), uint8_t(bend >> 7)});
            }
        }
        const uint8_t velocity = uint8_t(std::max(1, toSevenBits(loudest)));
        m_track.message(start, Track::NoteOn, {uint8_t(0x90 | m_channel), uint8_t(note.key), velocity});
        m_track.message(end, Track::NoteOff, {uint8_t(0x80 | m_channel), uint8_t(note.key), 64});
    }

    Track& track() { return m_track; }

  private:
    static constexpr unsigned c_perPort = 15;
    static unsigned channelOf(unsigned voice) {
        const unsigned channel = voice % c_perPort;
        return channel < 9 ? channel : channel + 1;  // The tenth channel is for drum kits.
    }
    void set(uint32_t tick, int& current, uint8_t controller, int value) {
        if (current == value) return;
        current = value;
        m_track.control(tick, m_channel, controller, value);
    }

    Track m_track;
    uint8_t m_channel;
    int m_program = -1;
    int m_pan = -1;
    int m_expression = -1;
    int m_bend = 8192;
};

}  // namespace

PCSX::SPUMidi::Result PCSX::SPUMidi::write(const std::vector<SPULogger::Event>& events, const Options& options) {
    Result result;
    if (events.empty()) return result;

    // The cycle count restarts with the machine and jumps on a state load; time only moves forward here.
    std::vector<SPULogger::Event> ordered = events;
    uint64_t previous = ordered.front().cycle, now = 0;
    for (auto& event : ordered) {
        if (event.cycle > previous) now += event.cycle - previous;
        previous = event.cycle;
        event.cycle = now;
    }

    Collector collector(options, result);
    for (auto& event : ordered) collector.event(event);
    const auto notes = collector.finish(now);
    if (notes.empty()) return result;

    // The file starts at the first note.
    const uint64_t origin = notes.front().start;
    auto secondsAt = [&](uint64_t cycle) { return double(cycle - origin) / options.clock; };

    Grid grid;
    if (options.quantizer) {
        std::vector<Onset> onsets;
        for (auto& note : notes) onsets.push_back({secondsAt(note.start), note.voice, options.weights[note.voice]});
        grid = options.quantizer->quantize(onsets);
    }
    const TempoMap tempo(grid.beats);
    const bool snapped = grid.snapped.size() == notes.size();
    auto tickAt = [&](uint64_t cycle) { return TempoMap::tickAt(tempo.beatAt(secondsAt(cycle))); };

    std::map<unsigned, VoiceTrack> tracks;
    for (size_t i = 0; i < notes.size(); i++) {
        const Note& note = notes[i];
        const uint32_t start = snapped ? TempoMap::tickAt(grid.snapped[i]) : tickAt(note.start);
        uint32_t end = std::max(tickAt(note.end), start + 1);
        // The voice's next note cuts this one, wherever it was snapped to. Two of them on one tick are one.
        for (size_t j = i + 1; j < notes.size(); j++) {
            if (notes[j].voice != note.voice) continue;
            end = std::min(end, snapped ? TempoMap::tickAt(grid.snapped[j]) : tickAt(notes[j].start));
            break;
        }
        if (end <= start) continue;
        result.notes++;
        tracks.try_emplace(note.voice, note.voice).first->second.add(note, start, end, tickAt);
    }

    Track conductor;
    conductor.meta(0, 0x03, "PCSX-Redux SPU capture");
    tempo.write(conductor);

    auto& out = result.data;
    const uint16_t count = uint16_t(tracks.size() + 1);
    out = {'M',
           'T',
           'h',
           'd',
           0,
           0,
           0,
           6,
           0,
           1,
           uint8_t(count >> 8),
           uint8_t(count),
           c_ticksPerBeat >> 8,
           c_ticksPerBeat & 0xff};
    conductor.appendTo(out);
    for (auto& [voice, track] : tracks) track.track().appendTo(out);
    return result;
}
