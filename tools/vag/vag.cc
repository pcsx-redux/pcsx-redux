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

#include "supportpsx/vag.h"

#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "args/args.hxx"
#include "fmt/format.h"
#include "support/file.h"
#include "support/tool-args.h"
#include "support/wav.h"

#ifndef PCSX_NO_FFMPEG
#include "support/ffmpeg-audio-file.h"
#endif

int main(int argc, char** argv) {
    args::ArgumentParser parser("");
    args::ValueFlag<std::string> outputFlag(parser, "output", "", {"o"});
    args::ValueFlag<unsigned> rateFlag(parser, "rate", "", {"r"});
    args::ValueFlag<std::string> nameFlag(parser, "name", "", {"name"});
    args::ValueFlag<uint32_t> loopStartFlag(parser, "loop-start", "", {"loop-start"});
    args::ValueFlag<uint32_t> loopEndFlag(parser, "loop-end", "", {"loop-end"});
    args::Flag noLoopFlag(parser, "no-loop", "", {"no-loop"});
    args::Flag noUnrollFlag(parser, "no-unroll", "", {"no-unroll"});
    args::Flag rawFlag(parser, "raw", "", {"raw"});
    args::Flag helpFlag(parser, "help", "", {"h"});
    args::PositionalList<std::string> inputsList(parser, "inputs", "");
    PCSX::ToolArgs::parse(parser, argc, argv);

    fmt::print(R"(
vag by the PCSX-Redux authors
https://github.com/pcsx-redux/pcsx-redux/tree/main/tools/vag/

)");

    const auto inputs = args::get(inputsList);
    const auto output = PCSX::ToolArgs::get(outputFlag);
    const auto rate = PCSX::ToolArgs::get(rateFlag);
    const auto loopStart = PCSX::ToolArgs::get(loopStartFlag);
    const auto loopEnd = PCSX::ToolArgs::get(loopEndFlag);
    const bool raw = args::get(rawFlag);
    if (args::get(helpFlag) || (inputs.size() != 1) || (loopStart.has_value() != loopEnd.has_value()) ||
        (rate && ((*rate < 1) || (*rate > 0xffff * 3)))) {
        fmt::print(R"(
Usage: {} input [-h] [-o output.vag] [-r rate] [-name name] [-loop-start n -loop-end n] [-no-loop] [-no-unroll] [-raw]
  input             mandatory: the audio file to convert.
  -o output         optional: name of the output file. Defaults to the input's
                    name, with the .vag extension, or .spu with -raw.
  -h                displays this help information and exit.
  -r rate           optional: sample rate of the output, in Hz. Defaults to the
                    rate of a WAV input, or 44100.
  -name name        optional: name stored in the VAG header, at most 16 bytes.
                    Defaults to the input's file name, cut to 16 bytes.
  -loop-start n     optional: first sample of the loop, at the output rate.
  -loop-end n       optional: sample right after the loop, at the output rate.
  -no-loop          optional: ignore the loop of a WAV input's smpl chunk.
  -no-unroll        optional: round the loop to whole SPU blocks, instead of
                    repeating it until it ends on one.
  -raw              optional: write the bare SPU-ADPCM data, without the header.

The input is mixed down to mono. A WAV input's smpl chunk gives the loop, moved
to the output rate, unless -loop-start and -loop-end are given, or -no-loop.
The SPU loops on whole blocks of 28 samples: zeros are added in front so the loop
starts on a block, and the loop is repeated until it ends on one, which keeps
its period exact, unless -no-unroll is given or it wouldn't fit in sound RAM.
)",
                   argv[0]);
        return -1;
    }

    const std::filesystem::path input = inputs[0];
    std::optional<PCSX::WAV::Info> wav;
    {
        PCSX::IO<PCSX::File> file(new PCSX::PosixFile(input));
        if (file->failed()) {
            fmt::print("Unable to open file: {}\n", input.string());
            return -1;
        }
        wav = PCSX::WAV::parse(file);
    }
    // The default output rate and the loop points both come from it.
    if (wav && (wav->sampleRate == 0)) {
        fmt::print("The WAV file's sample rate is 0.\n");
        return -1;
    }

    unsigned outputRate = rate.value_or(wav ? wav->sampleRate : 44100);
    std::vector<int16_t> samples;
#ifdef PCSX_NO_FFMPEG
    if (!wav) {
        fmt::print("This build has no FFmpeg, and only reads WAV files.\n");
        return -1;
    }
    if (outputRate != wav->sampleRate) {
        fmt::print("This build has no FFmpeg, and can't change the sample rate.\n");
        return -1;
    }
    {
        PCSX::IO<PCSX::File> file(new PCSX::PosixFile(input));
        samples = PCSX::WAV::readMono16(file, *wav);
        if (samples.empty() && (wav->frames() != 0)) {
            fmt::print("Unsupported WAV sample format.\n");
            return -1;
        }
    }
#else
    {
        PCSX::IO<PCSX::File> file(new PCSX::PosixFile(input));
        PCSX::IO<PCSX::File> audio(new PCSX::FFmpegAudioFile(file, PCSX::FFmpegAudioFile::Channels::Mono,
                                                             PCSX::FFmpegAudioFile::Endianness::Little,
                                                             PCSX::FFmpegAudioFile::SampleFormat::S16, outputRate));
        if (audio->failed()) {
            fmt::print("Unable to decode {}\n", input.string());
            return -1;
        }
        uint8_t buffer[65536];
        while (true) {
            ssize_t r = audio->read(buffer, sizeof(buffer));
            if (r <= 0) {
                // The reader also returns -1 at the end of the stream; anything else is a decoding error.
                if (audio->eof()) break;
                fmt::print("Error while decoding {}\n", input.string());
                return -1;
            }
            for (ssize_t i = 0; i + 1 < r; i += 2) samples.push_back(int16_t(buffer[i] | (buffer[i + 1] << 8)));
        }
    }
#endif

    PCSX::VAG::Options options;
    options.sampleRate = outputRate;
    options.header = !raw;
    options.unrollLoop = !args::get(noUnrollFlag);
    options.name = PCSX::ToolArgs::get(nameFlag).value_or(input.stem().string().substr(0, PCSX::VAG::c_nameSize));
    if (loopStart) {
        options.loop = PCSX::VAG::Loop{*loopStart, *loopEnd};
    } else if (wav && wav->loop && !args::get(noLoopFlag)) {
        // The SPU only plays loops forward.
        if (wav->loop->type != 0) {
            fmt::print("The WAV file's loop isn't a forward loop. Use -no-loop, or -loop-start and -loop-end.\n");
            return -1;
        }
        // The loop points move to the output rate.
        const double ratio = double(outputRate) / wav->sampleRate;
        const double start = std::round(wav->loop->start * ratio);
        const double end = std::min(std::round(wav->loop->end * ratio), double(samples.size()));
        if (start >= end) {
            fmt::print("The WAV file's loop is empty at {} Hz. Use -no-loop, or -loop-start and -loop-end.\n",
                       outputRate);
            return -1;
        }
        if (end > double(UINT32_MAX)) {
            fmt::print("The audio is too long for a looped VAG.\n");
            return -1;
        }
        options.loop = PCSX::VAG::Loop{uint32_t(start), uint32_t(end)};
        fmt::print("Loop from the WAV file: samples {} to {}\n", start, end);
    }

    PCSX::VAG::Result result;
    try {
        result = PCSX::VAG::encode(samples, options);
    } catch (const std::exception& e) {
        fmt::print("{}\n", e.what());
        return -1;
    }

    std::filesystem::path outputPath = output.has_value() ? std::filesystem::path(*output) : input;
    if (!output) outputPath.replace_extension(raw ? ".spu" : ".vag");
    // Truncating the output first would lose the input on a failed write.
    std::error_code sameFile;
    if (std::filesystem::equivalent(outputPath, input, sameFile)) {
        fmt::print("The output file is the input file: {}\n", outputPath.string());
        return -1;
    }
    PCSX::IO<PCSX::File> out(new PCSX::PosixFile(outputPath, PCSX::FileOps::TRUNCATE));
    if (out->failed()) {
        fmt::print("Unable to open output file: {}\n", outputPath.string());
        return -1;
    }
    if (out->write(result.data.data(), result.data.size()) != ssize_t(result.data.size())) {
        fmt::print("Unable to write output file: {}\n", outputPath.string());
        return -1;
    }
    if (out.asA<PCSX::PosixFile>()->closeChecked() != 0) {
        fmt::print("Unable to write output file: {}\n", outputPath.string());
        return -1;
    }

    fmt::print("{} samples at {} Hz, {} bytes written to {}\n", samples.size(), outputRate, result.data.size(),
               outputPath.string());
    if (options.loop) {
        fmt::print("Loop at byte {} of the ADPCM data", result.loopOffset);
        if (result.pad) fmt::print(", after {} samples of silence in front", result.pad);
        if (result.unroll > 1) fmt::print(", written {} times", result.unroll);
        fmt::print("\n");
        if (!result.exact) fmt::print("The loop is rounded to whole blocks, and its period isn't exact.\n");
    }
    return 0;
}
