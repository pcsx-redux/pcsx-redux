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

#include "supportpsx/vaglua.h"

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "lua/luafile.h"
#include "support/wav.h"
#include "supportpsx/vag.h"

namespace {

struct LuaVagOptions {
    uint32_t sampleRate;
    const char* name;
    bool hasLoop;
    uint32_t loopStart;
    uint32_t loopEnd;
    bool fileLoop;
    bool header;
    bool unrollLoop;
};

struct LuaVagResult {
    uint32_t size;
    uint32_t sampleRate;
    uint32_t pad;
    uint32_t unroll;
    bool exact;
    bool hasLoop;
    uint32_t loopStart;
    uint32_t loopEnd;
    uint32_t loopOffset;
};

void setError(char* error, uint32_t errorSize, const char* message) {
    if (!error || (errorSize == 0)) return;
    strncpy(error, message, errorSize - 1);
    error[errorSize - 1] = 0;
}

// Throws on any error; the two entry points below turn exceptions into an error message, since they
// can't cross the ffi boundary.
void encode(std::span<const int16_t> samples, const LuaVagOptions* opts, std::optional<PCSX::VAG::Loop> loop,
            uint32_t sampleRate, PCSX::LuaFFI::LuaFile* dest, LuaVagResult* res) {
    PCSX::VAG::Options options;
    options.sampleRate = sampleRate;
    options.name = opts->name ? opts->name : "";
    options.header = opts->header;
    options.unrollLoop = opts->unrollLoop;
    options.loop = loop;
    const auto result = PCSX::VAG::encode(samples, options);
    if (dest->file->write(result.data.data(), result.data.size()) != ssize_t(result.data.size())) {
        throw std::runtime_error("Unable to write the output file");
    }
    res->size = result.data.size();
    res->sampleRate = sampleRate;
    res->pad = result.pad;
    res->unroll = result.unroll;
    res->exact = result.exact;
    res->hasLoop = loop.has_value();
    res->loopStart = loop ? loop->start : 0;
    res->loopEnd = loop ? loop->end : 0;
    res->loopOffset = result.loopOffset;
}

std::optional<PCSX::VAG::Loop> optionLoop(const LuaVagOptions* opts) {
    if (!opts->hasLoop) return std::nullopt;
    return PCSX::VAG::Loop{opts->loopStart, opts->loopEnd};
}

// A RIFF WAVE file gives its own sample rate and, through its smpl chunk, its loop. Anything else is
// read as raw 16-bit little endian mono samples.
void encodeFile(PCSX::IO<PCSX::File> file, const LuaVagOptions* opts, PCSX::LuaFFI::LuaFile* dest, LuaVagResult* res) {
    if (file->failed()) throw std::runtime_error("Unable to read the input file");
    const size_t size = file->size();
    uint8_t magic[4] = {};
    if (size >= 4) file->readAt(magic, 4, 0);
    if (memcmp(magic, "RIFF", 4) == 0) {
        std::string why;
        const auto info = PCSX::WAV::parse(file, &why);
        if (!info) throw std::runtime_error(why);
        if (opts->sampleRate && (opts->sampleRate != info->sampleRate)) {
            throw std::runtime_error("The WAV file has a different sample rate; resample it first");
        }
        const auto samples = PCSX::WAV::readMono16(file, *info);
        if (samples.empty() && (info->frames() != 0)) throw std::runtime_error("Unsupported WAV sample format");
        auto loop = optionLoop(opts);
        if (!loop && opts->fileLoop && info->loop) {
            // The SPU only plays loops forward.
            if (info->loop->type != 0) {
                throw std::runtime_error("The WAV loop isn't a forward loop; set noFileLoop, or give the loop");
            }
            loop = PCSX::VAG::Loop{info->loop->start, std::min<uint32_t>(info->loop->end, samples.size())};
        }
        encode(samples, opts, loop, info->sampleRate, dest, res);
        return;
    }
    std::vector<uint8_t> raw(size & ~size_t(1));
    if (!raw.empty() && (file->readAt(raw.data(), raw.size(), 0) != ssize_t(raw.size()))) {
        throw std::runtime_error("Unable to read the input file");
    }
    std::vector<int16_t> samples(raw.size() / 2);
    for (size_t i = 0; i < samples.size(); i++) samples[i] = int16_t(raw[i * 2] | (raw[i * 2 + 1] << 8));
    encode(samples, opts, optionLoop(opts), opts->sampleRate ? opts->sampleRate : 44100, dest, res);
}

bool vagEncodeSamples(const int16_t* samples, uint32_t count, const LuaVagOptions* opts, PCSX::LuaFFI::LuaFile* dest,
                      LuaVagResult* res, char* error, uint32_t errorSize) {
    try {
        encode({samples, count}, opts, optionLoop(opts), opts->sampleRate ? opts->sampleRate : 44100, dest, res);
    } catch (const std::exception& e) {
        setError(error, errorSize, e.what());
        return false;
    }
    return true;
}

bool vagEncodeFile(PCSX::LuaFFI::LuaFile* src, const LuaVagOptions* opts, PCSX::LuaFFI::LuaFile* dest,
                   LuaVagResult* res, char* error, uint32_t errorSize) {
    try {
        encodeFile(src->file, opts, dest, res);
    } catch (const std::exception& e) {
        setError(error, errorSize, e.what());
        return false;
    }
    return true;
}

template <typename T, size_t S>
void registerSymbol(PCSX::Lua L, const char (&name)[S], const T ptr) {
    L.push<S>(name);
    L.push((void*)ptr);
    L.settable();
}

#define REGISTER(L, s) registerSymbol(L, #s, s)

void registerAllSymbols(PCSX::Lua L) {
    L.getfieldtable("_CLIBS", LUA_REGISTRYINDEX);
    L.push("SUPPORTPSX_VAG");
    L.newtable();
    REGISTER(L, vagEncodeSamples);
    REGISTER(L, vagEncodeFile);
    L.settable();
    L.pop();
}

}  // namespace

void PCSX::LuaSupportPSX::open_vag(Lua L) {
    static int lualoader = 1;
    static const char* vagffi = (
#include "supportpsx/vagffi.lua"
    );
    registerAllSymbols(L);
    L.load(vagffi, "src:supportpsx/vagffi.lua");
}
