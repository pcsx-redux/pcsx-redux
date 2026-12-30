/*

MIT License

Copyright (c) 2026 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#include "supportpsx/it-convert.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <memory>
#include <numbers>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "fmt/format.h"
#include "supportpsx/adpcm.h"
#include "supportpsx/it-module.h"
#include "supportpsx/reverb-presets.h"

namespace {

using PCSX::ITModule::Module;

constexpr unsigned c_formatVersion = 1;
constexpr unsigned c_headerSize = 216;
constexpr unsigned c_instrumentSize = 500;
constexpr unsigned c_sampleSize = 48;
constexpr unsigned c_spuMemory = 512 * 1024 - 0x1010;
constexpr unsigned c_maxVoices = 24;
// A song repeats itself long before this. One that does not is refused: the rest of it could play anything.
constexpr unsigned c_maxPlayedRows = 1000000;
constexpr unsigned c_maxRateShift = 4;
// The SPU pitch register saturates at 0x3fff, a little under 4 times 44100 Hz.
constexpr double c_maxFrequency = 0x3fff * 44100.0 / 4096.0;
// How far a sample can be stretched to bring its loop to whole blocks, and how many blocks a loop that already
// is one after a few periods can take instead.
constexpr double c_maxStretch = 0.02;
constexpr unsigned c_exactBlocks = 36;
// The same for a loop that has to follow the stretch another one set: how far off its period can be, under a
// cent.
constexpr double c_loopTolerance = 0.0005;  // up to ten times that for long loops
// The player has to write the address of a tail's loop while the voice is in the tail, which it can only
// time to a tick: the tail lasts at least two, at the song's tempo, for the highest note.
constexpr double c_minRunInTicks = 2;
constexpr unsigned c_minRunIn = 2048, c_maxRunIn = 28672;

// PCM as the SPU plays it: `pcm`, looping on its last `loop` samples if that isn't 0. Both are whole
// blocks when there is a loop.
struct Stream {
    std::vector<int16_t> pcm;
    unsigned loop = 0;
};

// Something that gives a source sample for any position, negative ones included.
using Source = std::function<int(int64_t)>;

// Resamples `count` samples from position `start` on, `step` source samples apart, with a windowed sinc
// that cuts what the lower rate can't hold.
void resample(const Source& at, double start, double step, unsigned count, std::vector<int16_t>& out) {
    if (step == 1.0 && start == ::floor(start)) {
        for (unsigned i = 0; i < count; i++) out.push_back(int16_t(at(int64_t(start) + i)));
        return;
    }
    const double cutoff = step > 1.0 ? 1.0 / step : 1.0;
    const int taps = int(::ceil(8 / cutoff));
    constexpr double pi = std::numbers::pi;
    for (unsigned o = 0; o < count; o++) {
        const double src = start + o * step;
        const int64_t base = int64_t(::floor(src));
        const double frac = src - base;
        double acc = 0, sum = 0;
        for (int i = -taps + 1; i <= taps; i++) {
            const double x = i - frac;
            const double sinc = ::fabs(x) < 1e-9 ? 1.0 : ::sin(pi * x * cutoff) / (pi * x * cutoff);
            const double t = x / taps;
            const double window = ::fabs(t) >= 1 ? 0.0 : 0.42 + 0.5 * ::cos(pi * t) + 0.08 * ::cos(2 * pi * t);
            acc += at(base + i) * sinc * window;
            sum += sinc * window;
        }
        out.push_back(int16_t(std::clamp(::lround(acc / sum), -32768l, 32767l)));
    }
}

// The SPU only loops on whole 28-sample blocks. Finds how many blocks to loop on, and how many periods of
// `period` samples they hold, for them to be within `tolerance` of each other.
struct LoopFit {
    unsigned blocks = 0;
    double periods = 0;
};
LoopFit fitLoop(double period, double tolerance, unsigned minimumBlocks = 1, bool relax = false) {
    LoopFit fit;
    for (unsigned i = 1; fit.blocks == 0; i++) {
        const double exact = period * i / 28;
        const unsigned blocks = unsigned(::lround(exact));
        if (blocks < minimumBlocks) continue;
        // a loop that already takes a lot of blocks is not worth many more for the last cents
        const double wanted = !relax || blocks < minimumBlocks + 64 ? 1 : blocks < minimumBlocks + 128 ? 4 : 10;
        if (::fabs(blocks / exact - 1.0) <= tolerance * wanted) fit = {blocks, double(i)};
    }
    return fit;
}

// The distance between two of the samples to store, in source samples, for a loop to take whole blocks.
// `octaves` is how much the rate drops by.
double loopStep(int64_t period, unsigned octaves) {
    const double step = double(1 << octaves);
    const LoopFit exact = fitLoop(period / step, 1e-9), close = fitLoop(period / step, c_maxStretch);
    if (exact.blocks <= c_exactBlocks) return step;
    return period * close.periods / (close.blocks * 28.0);
}

// Lays out a source for the SPU, `step` source samples per stored one. `lead` source samples come before the
// loop, whose period is `period`, 0 for none. The SPU's loop starts on the first block boundary after the
// source's. If a number of periods doesn't take whole blocks at that step, the loop alone is resampled to
// the closest, so there is no seam. The stream then has at least `minimum` samples.
Stream layOut(const Source& at, double from, int64_t lead, int64_t period, int64_t length, double step,
              unsigned minimum = 0) {
    Stream s;
    if (period == 0) {
        resample(at, from, step, unsigned(::ceil(std::max(1.0, (length - from) / step) - 1e-6)), s.pcm);
        return s;
    }
    const unsigned leadBlocks = unsigned(::ceil(std::max(0.0, (lead - from) / step) / 28 - 1e-6));
    const unsigned needed = (minimum + 27) / 28;
    const LoopFit fit = fitLoop(period / step, c_loopTolerance, needed > leadBlocks ? needed - leadBlocks : 1, true);
    resample(at, from, step, leadBlocks * 28, s.pcm);
    s.loop = fit.blocks * 28;
    double loopStepped = period * fit.periods / s.loop;
    if (::fabs(loopStepped / step - 1.0) < 1e-9) loopStepped = step;
    resample(at, from + leadBlocks * 28 * step, loopStepped, s.loop, s.pcm);
    return s;
}

struct Sample {
    std::vector<int16_t> pcm;
    // [start, end), 0 and 0 for none
    int64_t loopStart = 0, loopEnd = 0, sustainStart = 0, sustainEnd = 0;
    bool loopPingPong = false, sustainPingPong = false;
    double frequency = 0;  // of the highest note played on it, 0 when there are none
    // filled during conversion
    unsigned octaves = 0;  // how much its rate drops by
    double tick = 0.02;    // seconds
    double step = 1.0;     // original samples per stored one
    Stream head;
    std::optional<Stream> tail;
    double tailStart = 0;
    unsigned spuOffset = 0, tailOffset = 0, spuLength = 0;

    static int64_t period(int64_t length, bool pingPong) { return pingPong && length ? 2 * length - 1 : length; }
    // The position in the sample after `p` samples of playing a loop forever.
    static int64_t loopPosition(int64_t p, int64_t start, int64_t end, bool pingPong) {
        if (end == 0 || p < end) return p;
        const int64_t length = end - start;
        if (!pingPong) return start + (p - start) % length;
        // the last sample repeats and the first one doesn't, so the period is one short of twice the length
        const int64_t q = (p - start) % period(length, true);
        return q < length ? start + q : end - 1 - (q - length);
    }
    int value(int64_t p) const { return p < 0 || p >= int64_t(pcm.size()) ? 0 : pcm[p]; }
    unsigned stored(double position) const { return unsigned(::lround(position / step)); }

    void layOut() {
        const int64_t length = pcm.size();
        head = {};
        tail.reset();
        step = double(1 << octaves);
        if (length == 0) return;
        const bool sustained = sustainEnd != 0;
        const int64_t start = sustained ? sustainStart : loopStart, end = sustained ? sustainEnd : loopEnd;
        const bool pingPong = sustained ? sustainPingPong : loopPingPong;
        const int64_t loop = period(end - start, pingPong);
        const Source playing = [&](int64_t p) { return p < 0 ? 0 : value(loopPosition(p, start, end, pingPong)); };
        if (loop) step = loopStep(loop, octaves);
        head = ::layOut(playing, 0, start, loop, length, step);
        if (!sustained) return;
        // The tail goes on from the point of the sustain loop where the SPU's own loop ends, which is as
        // far into it as the SPU's loop starts after the sample's.
        const double headEnd = head.pcm.size() * step;
        const double into = ::fmod((head.pcm.size() - head.loop) * step - start, double(loop));
        if (!pingPong) {
            tailStart = into < 1e-6 ? end : start + into;
        } else {
            tailStart = into < end - start ? start + into : end - 1 - (into - (end - start));
        }
        tailStart = std::max(tailStart, 0.0);
        const int64_t origin = int64_t(::floor(tailStart));
        const int64_t loopLength = loopEnd - loopStart;
        const Source leaving = [&](int64_t p) {
            return p < 0 ? playing(int64_t(::floor(headEnd)) + p)
                         : value(loopPosition(origin + p, loopStart, loopEnd, loopPingPong));
        };
        const int64_t lead = std::max<int64_t>(0, loopStart - origin);
        const unsigned runIn =
            unsigned(std::clamp(c_minRunInTicks * tick * frequency / step, double(c_minRunIn), double(c_maxRunIn)));
        const int64_t tailPeriod = period(loopLength, loopPingPong);
        tail = ::layOut(leaving, tailStart - origin, lead, tailPeriod, std::max<int64_t>(1, length - origin), step,
                        lead ? runIn : 0);
    }

    unsigned encodedLength() const {
        if (pcm.empty()) return 0;
        unsigned blocks = unsigned((head.pcm.size() + 27) / 28) + (head.loop ? 0 : 1);
        if (tail) blocks += unsigned((tail->pcm.size() + 27) / 28);
        return blocks * 16;
    }
};

// Encodes a stream. A one-shot ends with a silent block that loops on itself, so the voice keeps running,
// or, for a tail, with a block that turns the voice off: the repeat address is not the block's there.
unsigned encode(PCSX::ADPCM::Encoder& encoder, const Stream& s, bool isTail, PCSX::IO<PCSX::File>& out) {
    constexpr uint8_t silentLoopBlock[16] = {0, 7};
    const unsigned blocks = unsigned((s.pcm.size() + 27) / 28);
    const unsigned loopBlock = s.loop ? unsigned(s.pcm.size() - s.loop) / 28 : blocks;
    for (unsigned b = 0; b < blocks; b++) {
        int16_t input[28] = {};
        uint8_t spuBlock[16];
        std::copy_n(s.pcm.begin() + b * 28, std::min<size_t>(28, s.pcm.size() - b * 28), input);
        // The loop start is forced to filter 0, so it decodes the same from the block before it and from
        // the end of the loop.
        encoder.processSPUBlock(input, spuBlock, PCSX::ADPCM::Encoder::BlockAttribute::OneShot, b == loopBlock);
        spuBlock[1] = 0;
        if (b >= loopBlock) spuBlock[1] = b == loopBlock ? 6 : 2;
        if (b == blocks - 1 && (s.loop || isTail)) spuBlock[1] |= 1;
        out->write(spuBlock, 16);
    }
    if (s.loop || isTail) return blocks * 16;
    out->write(silentLoopBlock, 16);
    return (blocks + 1) * 16;
}

// Song and sample names are in whatever encoding the tracker ran with.
std::string printable(std::string s) {
    for (auto& c : s) {
        if (c < 32 || c > 126) c = '.';
    }
    return s;
}

// SPU commands in MIDI macros: "F07D", MIDI's prefix for non-commercial use, then commands and their
// parameters in hexadecimal, "z" being the effect's parameter, then optionally "F7". A list of struct
// ITMacros commands comes out, empty if the macro isn't one of these. Command and parameter count are
// checked.
constexpr uint8_t c_macroPmod = 2;
constexpr uint8_t c_macroMaximum[] = {0, 0x40, 1, 1, 0x7f, 1, 0x7f, 0x0f, 0x0f, 0x7f, 0x1f, 0x0f};
bool compileMacro(const std::string& text, std::vector<uint8_t>& out, std::string& error) {
    std::string t;
    for (char c : text) {
        if (c != ' ') t += c;
    }
    out.clear();
    if (t.compare(0, 4, "F07D") != 0) return true;
    auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    size_t p = 4;
    auto byte = [&]() -> int {
        if (p + 2 > t.size()) return -1;
        const int h = hex(t[p]), l = hex(t[p + 1]);
        if (h < 0 || l < 0) return -1;
        p += 2;
        return h * 16 + l;
    };
    while (p < t.size()) {
        const int command = byte();
        if (command == 0xf7) break;
        if (command < 1 || command >= int(std::size(c_macroMaximum))) {
            error = fmt::format("no such command at character {}", p);
            return false;
        }
        if (p < t.size() && t[p] == 'z') {
            p++;
            out.push_back(uint8_t(command | 0x80));
            continue;
        }
        const int value = byte();
        if (value < 0 || value > c_macroMaximum[command]) {
            error = fmt::format("command {:02X} needs a parameter from 00 to {:02X}, or z", command,
                                c_macroMaximum[command]);
            return false;
        }
        out.push_back(uint8_t(command));
        out.push_back(uint8_t(value));
    }
    return true;
}

bool macroUsesPmod(const std::vector<uint8_t>& commands, unsigned parameter) {
    for (size_t i = 0; i < commands.size();) {
        const bool hasValue = !(commands[i] & 0x80);
        if ((commands[i] & 0x7f) == c_macroPmod && (hasValue ? commands[i + 1] : parameter & 127)) return true;
        i += hasValue ? 2 : 1;
    }
    return false;
}

}  // namespace

bool PCSX::ITConvert::convert(IO<File> input, IO<File> song, IO<File> samplesOut, const Options& options) {
    auto log = [&](std::string_view text) {
        if (options.log) options.log(text);
    };
    std::vector<uint8_t> data(input->size());
    input->rSeek(0);
    if (input->read(data.data(), data.size()) != ssize_t(data.size())) {
        log("Unable to read the file.\n");
        return false;
    }
    Module it;
    if (!ITModule::load(data.data(), data.size(), it)) {
        log(fmt::format("Invalid IT file: {}.\n", it.error));
        return false;
    }
    const bool sampleMode = !(it.flags & 4);
    if (sampleMode) {
        // one instrument per sample, which plays all notes as they are
        if (it.samples.size() > 254) {
            log("Too many samples.\n");
            return false;
        }
        for (unsigned i = 0; i < it.samples.size(); i++) {
            ITModule::Instrument ins;
            for (unsigned n = 0; n < 120; n++) {
                ins.keymap[n][0] = n;
                ins.keymap[n][1] = i + 1;
            }
            it.instruments.push_back(ins);
        }
    }
    if (it.samples.size() > 255 || it.instruments.size() > 255) {
        log("Too many samples or instruments.\n");
        return false;
    }

    std::vector<uint8_t> orders;
    // An end marker restarts the song, but a jump can go past it. Only the ones at the end are dropped.
    while (!it.orders.empty() && it.orders.back() == 255) it.orders.pop_back();
    for (auto o : it.orders) {
        if (o < 254 && o >= it.patterns.size()) {
            // the tracker plays an order past the pattern table as an empty pattern
            if (it.patterns.size() >= 254) {
                log("An order is past the end of a full pattern table.\n");
                return false;
            }
            ITModule::Pattern empty;
            empty.cells.resize(64 * 64);
            const unsigned index = it.patterns.size();
            for (auto& other : it.orders) {
                if (other != 255 && other != 254 && other >= index) other = index;
            }
            o = index;
            it.patterns.push_back(std::move(empty));
        }
        orders.push_back(o);
    }
    if (std::all_of(orders.begin(), orders.end(), [](uint8_t o) { return o >= 254; })) {
        log("The song has no orders.\n");
        return false;
    }

    unsigned channels = 1;
    for (auto& p : it.patterns) {
        for (unsigned i = 0; i < p.cells.size(); i++) {
            auto& c = p.cells[i];
            if (c.hasNote || c.instrument || c.volume != 0xff || c.effect || c.param) {
                channels = std::max(channels, i % 64 + 1);
            }
        }
    }

    log(fmt::format("Title:       {}\n", printable(it.title)));
    log(fmt::format("Channels:    {}\n", channels));
    log(fmt::format("Orders:      {}\n", orders.size()));
    log(fmt::format("Patterns:    {}\n", it.patterns.size()));
    log(fmt::format("Instruments: {}\n", sampleMode ? 0 : it.instruments.size()));
    log(fmt::format("Samples:     {}\n", it.samples.size()));
    log(fmt::format("Slides:      {}\n", it.flags & 8 ? "linear" : "amiga"));

    // Macros. A file that doesn't carry its own has the tracker's, which only drive its filters.
    std::vector<std::vector<uint8_t>> macros(144);
    std::vector<std::string> macroErrors(144);
    for (unsigned i = 0; i < it.macros.size(); i++) {
        if (compileMacro(it.macros[i], macros[i], macroErrors[i])) continue;
        macros[i].clear();
    }

    // What the notes play, and what the player needs to know about the song beforehand. An instrument number
    // holds until the next one, through jumps and loops too, so this goes through the song the way the player
    // does, until it repeats itself. Orders that are never reached are then played on their own.
    std::vector<Sample> samples(it.samples.size());
    std::vector<bool> filtered(it.instruments.size()), usedInstrument(it.instruments.size());
    uint32_t pmodChannels[2] = {};
    bool keyOffs = false;
    unsigned droppedMacros = 0, midiPan = 0, budget = c_maxPlayedRows;
    struct Channel {
        uint8_t instrument = 0, sample = 0, macro = 0, special = 0, loopRow = 0, loopCount = 0;
        int16_t lastNote = -1;
        bool operator==(const Channel&) const = default;
    };
    struct Position {
        unsigned order, row = 0;
        std::vector<Channel> channels;
        bool operator==(const Position&) const = default;
    };
    std::vector<std::vector<bool>> played(orders.size());  // the rows of each order

    // The same as the player's setPosition.
    auto move = [&](Position& at, unsigned order, unsigned row) {
        for (unsigned guard = 0; guard <= orders.size(); guard++) {
            if (order >= orders.size() || orders[order] == 255) order = 0;
            if (orders[order] < 254) break;
            order++;
        }
        if (orders[order] >= 254) {
            for (order = 0; orders[order] >= 254; order++);
        }
        at.order = order;
        at.row = row < it.patterns[orders[order]].rows ? row : 0;
    };
    auto playCell = [&](const ITModule::Cell& cell, Channel& ch, unsigned c, bool firstTime) {
        if (cell.effect == 19) {
            if (cell.param) ch.special = cell.param;
            if ((ch.special >> 4) == 0xf) ch.macro = ch.special & 15;
            if (ch.special == 0x71 || ch.special == 0x75) keyOffs = true;
            if ((ch.special >> 4) == 9 && ch.special != 0x91 && firstTime) midiPan++;
        }
        if (cell.effect == 26) {
            const unsigned slot = cell.param < 128 ? ch.macro : cell.param - 112;
            auto& m = macros[slot];
            if (!macroErrors[slot].empty()) {
                log(fmt::format("Macro {} \"{}\": {}.\n",
                                slot < 16 ? fmt::format("SF{:X}", slot) : fmt::format("Z{:02X}", slot + 112),
                                printable(it.macros[slot]), macroErrors[slot]));
                return false;
            }
            if (m.empty() && firstTime) droppedMacros++;
            if (macroUsesPmod(m, cell.param)) {
                if (c == 0) {
                    log("Channel 1 asks for pitch modulation, which comes from the channel on the left: "
                        "it has none.\n");
                    return false;
                }
                pmodChannels[c / 32] |= 1u << (c % 32);
            }
        }
        if (cell.instrument) ch.instrument = cell.instrument;
        if (cell.hasNote && cell.note == 255) keyOffs = true;
        if (cell.hasNote && cell.note < 120) ch.lastNote = cell.note;
        // an instrument number alone can start the last note again, and with old effects also next to a key off or a
        // note fade
        const bool again = cell.instrument && (!cell.hasNote || (cell.note != 254 && (it.flags & 0x10)));
        if (!(cell.hasNote && cell.note < 120) && !again) return true;
        if (ch.lastNote < 0) return true;
        if (!ch.instrument || ch.instrument > it.instruments.size()) return true;
        auto& ins = it.instruments[ch.instrument - 1];
        usedInstrument[ch.instrument - 1] = true;
        if (ins.nna == 2 || (ins.dct && ins.dca == 1)) keyOffs = true;
        auto& km = ins.keymap[ch.lastNote];
        if (!km[1] || km[1] > samples.size()) return true;
        const auto plays = [&](unsigned sample) {
            auto& s = samples[sample - 1];
            s.frequency = std::max(
                s.frequency, it.samples[sample - 1].c5speed * ::pow(2.0, (std::min<int>(km[0], 119) - 60) / 12.0));
        };
        plays(km[1]);
        // tone portamento can take the sample that plays to the note
        const bool porta = cell.effect == 7 || cell.effect == 12 || (cell.volume >= 193 && cell.volume <= 202);
        if (porta && ch.sample) plays(ch.sample);
        if (!porta || !ch.sample || (cell.instrument && !(it.flags & 0x20))) ch.sample = km[1];
        return true;
    };
    for (unsigned start = 0; start < orders.size(); start++) {
        // the first round starts where the player does
        if (start && (orders[start] >= 254 || !played[start].empty())) continue;
        Position at{start, 0, std::vector<Channel>(channels)};
        move(at, start, 0);
        std::optional<Position> earlier;
        unsigned jumps = 0, nextSave = 1;
        while (true) {
            if (budget-- == 0) {
                log("The song has too many nested pattern loops to go through.\n");
                return false;
            }
            auto& p = it.patterns[orders[at.order]];
            auto& rows = played[at.order];
            rows.resize(p.rows);
            const bool firstTime = !rows[at.row];
            rows[at.row] = true;
            int jumpTo = -1, breakTo = -1, loopTo = -1, delay = -1;
            for (unsigned c = 0; c < channels; c++) {
                auto& ch = at.channels[c];
                auto cell = p.cells[at.row * 64 + c];
                if (cell.hasNote && cell.note < 120) {
                    // a note its instrument has no sample for: it isn't played, and if the instrument is in the
                    // cell, nothing in the cell is
                    const unsigned ins =
                        cell.instrument && cell.instrument <= it.instruments.size() ? cell.instrument : ch.instrument;
                    if (ins && ins <= it.instruments.size()) {
                        const unsigned sample = it.instruments[ins - 1].keymap[cell.note][1];
                        if (!sample || sample > samples.size()) {
                            if (cell.instrument) {
                                cell = {};
                            } else {
                                cell.hasNote = false;
                            }
                        }
                    }
                }
                if (!playCell(cell, ch, c, firstTime)) return false;
                if (cell.effect == 2) jumpTo = cell.param, loopTo = -1;
                if (cell.effect == 3) breakTo = cell.param;
                if (cell.effect == 19 && (ch.special >> 4) == 0xe && delay < 0) delay = ch.special & 15;
                if (cell.effect != 19 || (ch.special >> 4) != 0xb) continue;
                const unsigned x = ch.special & 15;
                if (x == 0) {
                    ch.loopRow = at.row;
                } else if (ch.loopCount == 0) {
                    ch.loopCount = x;
                    loopTo = ch.loopRow;
                } else if (--ch.loopCount) {
                    loopTo = ch.loopRow;
                } else {
                    ch.loopRow = at.row + 1;
                }
            }
            // a jump runs again when the row does, a loop doesn't
            if (delay > 0 && jumpTo >= 0) loopTo = -1;
            if (loopTo < 0 && jumpTo < 0 && breakTo < 0 && ++at.row < p.rows) continue;
            if (loopTo >= 0) {
                // the start can be from an earlier, longer pattern
                const bool inside = unsigned(loopTo) < p.rows;
                move(at, inside ? at.order : at.order + 1, inside ? loopTo : 0);
            } else {
                move(at, jumpTo >= 0 ? jumpTo : at.order + 1, std::max(breakTo, 0));
            }
            // An order that was only reached on its own ends where the song goes on.
            if (start && !played[at.order].empty() && loopTo < 0) break;
            // The song has come full circle when it's back in an earlier state. Comparing with one at a time,
            // a later one each time the count of jumps doubles, always gets there.
            if (earlier == at) break;
            if (++jumps == nextSave) {
                earlier = at;
                nextSave *= 2;
            }
        }
    }
    unsigned ownedVoices = 0;
    for (unsigned c = 0; c < 64; c++) {
        const auto modulated = [&](unsigned i) { return i < 64 && ((pmodChannels[i / 32] >> (i % 32)) & 1); };
        if (modulated(c) || modulated(c + 1)) ownedVoices++;
    }
    if (ownedVoices > c_maxVoices) {
        log(fmt::format("The pitch modulated channels need {} voices, the SPU has {}.\n", ownedVoices, c_maxVoices));
        return false;
    }

    for (unsigned i = 0; i < samples.size(); i++) {
        auto& in = it.samples[i];
        auto& s = samples[i];
        if (options.dropUnused && s.frequency == 0) continue;
        s.pcm = std::move(in.pcm);
        s.tick = 2.5 / std::clamp<int>(it.tempo, 32, 125);
        for (auto& v : s.pcm) {
            v = int16_t(std::clamp<int64_t>(int64_t(v) * options.amplification / 256, -32768, 32767));
        }
        const int64_t length = s.pcm.size();
        if ((in.flags & 0x10) && in.loopStart < in.loopEnd && in.loopStart < length) {
            s.loopStart = in.loopStart;
            s.loopEnd = std::min<int64_t>(in.loopEnd, length);
            s.loopPingPong = in.flags & 0x40;
        }
        if ((in.flags & 0x20) && in.sustainStart < in.sustainEnd && in.sustainStart < length) {
            s.sustainStart = in.sustainStart;
            s.sustainEnd = std::min<int64_t>(in.sustainEnd, length);
            s.sustainPingPong = in.flags & 0x80;
            if (!keyOffs) {
                // nothing ever leaves the sustain loop
                s.loopStart = s.sustainStart;
                s.loopEnd = s.sustainEnd;
                s.loopPingPong = s.sustainPingPong;
                s.sustainStart = s.sustainEnd = 0;
            }
        }
        // with a margin for the stretch a loop can get
        while (s.frequency * (1 + c_maxStretch) / (1 << s.octaves) > c_maxFrequency && s.octaves < c_maxRateShift) {
            s.octaves++;
        }
        s.layOut();
    }

    const unsigned reverbSize =
        options.reverb > 0 && options.reverb < c_reverbPresetCount ? c_reverbPresets[options.reverb].bufferSize : 0;
    const unsigned available = c_spuMemory - reverbSize;
    auto total = [&]() {
        unsigned t = 0;
        for (auto& s : samples) t += s.encodedLength();
        return t;
    };
    while (options.fit && total() > available) {
        Sample* biggest = nullptr;
        for (auto& s : samples) {
            if (s.pcm.empty() || s.octaves >= c_maxRateShift) continue;
            if (!biggest || s.encodedLength() > biggest->encodedLength()) biggest = &s;
        }
        if (!biggest) break;
        biggest->octaves++;
        biggest->layOut();
    }

    log("Converting samples...\n");
    auto encoder = std::make_unique<ADPCM::Encoder>();
    // Looping samples force their loop start block to filter 0, which clips the next block without this.
    encoder->setCarryCompensation(true);
    unsigned spuOffset = 0;
    for (unsigned i = 0; i < samples.size(); i++) {
        auto& s = samples[i];
        log(fmt::format("Sample {:3} [{:26}] - ", i + 1, printable(it.samples[i].name)));
        if (s.pcm.empty()) {
            log(options.dropUnused && s.frequency == 0 && it.samples[i].length ? "Unused, dropped\n" : "Empty\n");
            continue;
        }
        encoder->reset();
        s.spuOffset = spuOffset;
        spuOffset += encode(*encoder, s.head, false, samplesOut);
        if (s.tail) {
            // the encoder goes on from the state the SPU's decoder is in at the end of the sustain loop
            s.tailOffset = spuOffset;
            spuOffset += encode(*encoder, *s.tail, true, samplesOut);
        }
        s.spuLength = spuOffset - s.spuOffset;
        log(fmt::format("{} samples -> {} bytes", s.pcm.size(), s.spuLength));
        if (s.octaves) log(fmt::format(", rate / {}", 1 << s.octaves));
        if (s.loopEnd) log(s.loopPingPong ? ", ping-pong loop" : ", loop");
        if (s.sustainEnd) log(s.sustainPingPong ? ", ping-pong sustain loop" : ", sustain loop");
        log("\n");
    }
    if (spuOffset > available) {
        log(fmt::format("Not enough SPU memory to store all samples; {} bytes required but only {} available.{}\n",
                        spuOffset, available, options.fit ? "" : " Try to fit them."));
        return false;
    }
    log(fmt::format("Used {} bytes of SPU memory, {} still available.\n", spuOffset, available - spuOffset));

    // Song file.
    IO<File> out(new BufferFile(FileOps::READWRITE));
    auto align = [&]() {
        while (out->wTell() & 3) out->write<uint8_t>(0);
    };
    out->write("PSIT", 4);
    out->write<uint16_t>(c_formatVersion);
    out->write<uint16_t>(c_headerSize);
    out->write<uint8_t>(channels);
    out->write<uint8_t>(((it.flags >> 3) & 7));
    out->write<uint8_t>(std::max<uint8_t>(it.speed, 1));
    out->write<uint8_t>(std::max<uint8_t>(it.tempo, 32));
    out->write<uint8_t>(std::min<uint8_t>(it.globalVolume, 128));
    out->write<uint8_t>(std::min<uint8_t>(it.mixVolume, 128));
    // without the stereo flag, the song is mono
    out->write<uint8_t>(it.flags & 1 ? std::min<uint8_t>(it.separation, 128) : 0);
    out->write<uint8_t>(0);
    out->write<uint16_t>(orders.size());
    out->write<uint16_t>(it.patterns.size());
    out->write<uint16_t>(it.instruments.size());
    out->write<uint16_t>(samples.size());
    out->write<uint32_t>(spuOffset);
    const size_t offsetsAt = out->wTell();
    for (unsigned i = 0; i < 6; i++) out->write<uint32_t>(0);  // orders, patterns, instruments, samples, macros, reverb
    out->write<uint32_t>(pmodChannels[0]);
    out->write<uint32_t>(pmodChannels[1]);
    out->write(it.channelPan, 64);
    for (auto v : it.channelVolume) out->write<uint8_t>(std::min<uint8_t>(v, 64));
    {
        char t[28] = {};
        std::copy_n(it.title.begin(), std::min<size_t>(it.title.size(), 25), t);
        out->write(t, 28);
    }
    if (out->wTell() != c_headerSize) throw std::runtime_error("header size");
    out->writeAt<uint32_t>(out->wTell(), offsetsAt);
    for (auto o : orders) out->write<uint8_t>(o);
    align();
    const unsigned patternTableOffset = out->wTell();
    out->writeAt<uint32_t>(patternTableOffset, offsetsAt + 4);
    for (unsigned i = 0; i < it.patterns.size() * 2; i++) out->write<uint32_t>(0);
    for (unsigned i = 0; i < it.patterns.size(); i++) {
        auto& p = it.patterns[i];
        const unsigned start = out->wTell();
        for (unsigned r = 0; r < p.rows; r++) {
            for (unsigned c = 0; c < channels; c++) {
                auto& cell = p.cells[r * 64 + c];
                const uint8_t mask = (cell.hasNote ? 1 : 0) | (cell.instrument ? 2 : 0) |
                                     (cell.volume != 0xff ? 4 : 0) | (cell.effect ? 8 : 0);
                if (!mask) continue;
                out->write<uint8_t>(0x80 | (c + 1));
                out->write<uint8_t>(mask);
                if (cell.hasNote) out->write<uint8_t>(cell.note);
                if (cell.instrument) out->write<uint8_t>(cell.instrument);
                if (cell.volume != 0xff) out->write<uint8_t>(cell.volume);
                if (cell.effect) {
                    out->write<uint8_t>(cell.effect);
                    out->write<uint8_t>(cell.param);
                }
            }
            out->write<uint8_t>(0);
        }
        out->writeAt<uint32_t>(start, patternTableOffset + i * 8);
        out->writeAt<uint16_t>(p.rows, patternTableOffset + i * 8 + 4);
    }
    align();
    out->writeAt<uint32_t>(out->wTell(), offsetsAt + 8);
    for (unsigned i = 0; i < it.instruments.size(); i++) {
        auto& ins = it.instruments[i];
        const size_t start = out->wTell();
        out->write<uint8_t>(ins.nna & 3);
        out->write<uint8_t>(ins.dct & 3);
        out->write<uint8_t>(std::min<uint8_t>(ins.dca, 2));
        out->write<uint8_t>(std::min<uint8_t>(ins.globalVolume, 128));
        out->write<uint16_t>(ins.fadeout);
        out->write<int8_t>(ins.pitchPanSeparation);
        out->write<uint8_t>(ins.pitchPanCenter);
        out->write<uint8_t>((ins.defaultPan & 127) > 64 ? 128 : ins.defaultPan);
        out->write<uint8_t>(std::min<uint8_t>(ins.randomVolume, 100));
        out->write<uint8_t>(std::min<uint8_t>(ins.randomPan, 64));
        out->write<uint8_t>(0);
        for (unsigned n = 0; n < 120; n++) {
            out->write<uint8_t>(std::min<uint8_t>(ins.keymap[n][0], 119));
            out->write<uint8_t>(ins.keymap[n][1] <= samples.size() ? ins.keymap[n][1] : 0);
        }
        for (auto* e : {&ins.vol, &ins.pan, &ins.pitch}) {
            uint8_t flags = e->flags & 15;
            if (e == &ins.pitch && (e->flags & 0x80)) {
                if ((flags & 1) && usedInstrument[i]) filtered[i] = true;
                flags = 0;
            }
            if (e->count == 0) flags = 0;
            if (e->loopStart > e->loopEnd || e->loopEnd >= e->count) flags &= ~2;
            if (e->sustainStart > e->sustainEnd || e->sustainEnd >= e->count) flags &= ~4;
            out->write<uint8_t>(flags);
            out->write<uint8_t>(e->count);
            out->write<uint8_t>(flags & 2 ? e->loopStart : 0);
            out->write<uint8_t>(flags & 2 ? e->loopEnd : 0);
            out->write<uint8_t>(flags & 4 ? e->sustainStart : 0);
            out->write<uint8_t>(flags & 4 ? e->sustainEnd : 0);
            for (auto& n : e->nodes) {
                out->write<int8_t>(e == &ins.vol ? std::clamp<int8_t>(n.value, 0, 64)
                                                 : std::clamp<int8_t>(n.value, -32, 32));
            }
            out->write<uint8_t>(0);
            for (auto& n : e->nodes) out->write<uint16_t>(n.tick);
        }
        out->write<uint16_t>(0);
        // a filter that is all the way open, without resonance, does nothing
        const bool cutoff = (ins.filterCutoff & 0x80) && ins.filterCutoff != 0xff;
        const bool resonance = (ins.filterResonance & 0x80) && ins.filterResonance != 0x80;
        if ((cutoff || resonance) && usedInstrument[i]) filtered[i] = true;
        if (out->wTell() - start != c_instrumentSize) throw std::runtime_error("instrument record size");
    }
    out->writeAt<uint32_t>(out->wTell(), offsetsAt + 12);
    for (unsigned i = 0; i < samples.size(); i++) {
        auto& s = samples[i];
        auto& in = it.samples[i];
        const size_t start = out->wTell();
        const unsigned headSamples = s.head.pcm.size();
        out->write<uint32_t>(s.spuOffset);
        out->write<uint32_t>(s.spuLength);
        out->write<uint32_t>(s.stored(double(s.sustainEnd ? s.sustainEnd : s.loopEnd ? s.loopEnd : s.pcm.size())));
        out->write<uint32_t>(headSamples - s.head.loop);
        out->write<uint32_t>(s.head.loop);
        out->write<uint32_t>(in.c5speed);
        out->write<uint32_t>(s.tail ? s.tailOffset : 0);
        out->write<uint32_t>(s.tail && s.tail->loop ? s.tailOffset + (s.tail->pcm.size() - s.tail->loop) / 28 * 16 : 0);
        out->write<uint32_t>(headSamples);
        out->write<uint32_t>(uint32_t(::lround(65536.0 / s.step)));
        out->write<uint8_t>(s.tail ? 4 : s.head.loop ? 1 : 0);
        out->write<uint8_t>(std::min<uint8_t>(in.globalVolume, 64));
        out->write<uint8_t>(std::min<uint8_t>(in.volume, 64));
        out->write<uint8_t>((in.defaultPan & 127) > 64 ? 0 : in.defaultPan);
        out->write<uint8_t>(in.vibSpeed);
        out->write<uint8_t>(in.vibDepth);
        out->write<uint8_t>(in.vibRate);
        out->write<uint8_t>(in.vibType & 3);
        if (out->wTell() - start != c_sampleSize) throw std::runtime_error("sample record size");
    }
    if (std::any_of(macros.begin(), macros.end(), [](auto& m) { return !m.empty(); })) {
        out->writeAt<uint32_t>(out->wTell(), offsetsAt + 16);
        const size_t start = out->wTell();
        for (unsigned i = 0; i < 144; i++) out->write<uint16_t>(0);
        for (unsigned i = 0; i < 144; i++) {
            if (macros[i].empty()) continue;
            out->writeAt<uint16_t>(out->wTell() - start, start + i * 2);
            for (auto b : macros[i]) out->write<uint8_t>(b);
            out->write<uint8_t>(0);
        }
        align();
    }
    if (reverbSize) {
        auto& preset = c_reverbPresets[options.reverb];
        out->writeAt<uint32_t>(out->wTell(), offsetsAt + 20);
        for (auto r : preset.regs) out->write<uint16_t>(r);
        out->write<uint16_t>((512 * 1024 - preset.bufferSize) / 8);
        out->write<uint16_t>(preset.outVolL);
        out->write<uint16_t>(preset.outVolR);
        out->write<uint16_t>(0);
    }

    // What doesn't make it.
    for (unsigned i = 0; i < it.instruments.size(); i++) {
        if (filtered[i]) {
            log(fmt::format("Dropped: instrument {} uses the resonant filter, which the SPU doesn't have.\n", i + 1));
        }
    }
    if (droppedMacros) {
        log(fmt::format("Dropped: {} Zxx effects whose macro is not an SPU command.\n", droppedMacros));
    }
    if (midiPan) log(fmt::format("Dropped: {} S9x effects other than surround.\n", midiPan));

    const size_t songSize = out->size();
    song->write(std::move(out.asA<BufferFile>()->borrow()));
    log(fmt::format("Song file is {} bytes.\n", songSize));
    return true;
}
