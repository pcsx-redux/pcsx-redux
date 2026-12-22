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

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include "args/args.hxx"
#include "fmt/format.h"
#include "support/file.h"
#include "support/tool-args.h"
#include "supportpsx/it-convert.h"
#include "supportpsx/reverb-presets.h"

int main(int argc, char** argv) {
    args::ArgumentParser parser("");
    args::ValueFlag<std::string> outputFlag(parser, "output", "", {"o"});
    args::ValueFlag<std::string> samplesFlag(parser, "samples", "", {"s"});
    args::ValueFlag<unsigned> amplificationFlag(parser, "amplification", "", {"a"});
    args::ValueFlag<std::string> reverbFlag(parser, "reverb", "", {"r"});
    args::Flag fitFlag(parser, "fit", "", {"f"});
    args::Flag unusedFlag(parser, "unused", "", {"u"});
    args::Flag helpFlag(parser, "help", "", {"h"});
    args::PositionalList<std::string> inputsList(parser, "inputs", "");
    PCSX::ToolArgs::parse(parser, argc, argv);
    const auto output = PCSX::ToolArgs::get(outputFlag);
    const auto samplesFile = PCSX::ToolArgs::get(samplesFlag);

    fmt::print(R"(
itconv
https://github.com/pcsx-redux/pcsx-redux/tree/main/tools/itconv/

)");

    std::string presets;
    for (auto& preset : PCSX::c_reverbPresets) presets += fmt::format(" {}", preset.name);
    const auto inputs = args::get(inputsList);
    if (args::get(helpFlag) || inputs.size() != 1 || !output.has_value() || !samplesFile.has_value()) {
        fmt::print(R"(
Usage: {} input.it [-h] [-a amp] [-f] [-u] [-r preset] -o output.psit -s output.smp
  input.it          mandatory: the input Impulse Tracker module.
  -o output.psit    mandatory: the song file (patterns, instruments, sample headers)
  -s output.smp     mandatory: the sample file, to upload to SPU memory
  -a amp            optional: sample amplification in 1/256ths. Defaults to 224, which
                    leaves headroom for ADPCM overshoot on full-scale samples.
  -f                optional: if the samples don't fit in SPU memory, halve the
                    sample rate of the largest samples until they do.
  -u                optional: leave out the samples the song never plays.
  -r preset         optional: set up the SPU's reverb, for macros to send channels to,
                    and keep its work area free. One of:{}
  -h                displays this help information and exit.
)",
                   argv[0], presets);
        return -1;
    }

    const auto sameFile = [](const std::string& a, const std::string& b) {
        std::error_code ec;
        if (std::filesystem::equivalent(a, b, ec)) return true;
        const auto resolve = [&](const std::string& name) {
            return std::filesystem::weakly_canonical(std::filesystem::absolute(name, ec), ec);
        };
        const auto path = resolve(a);
        return !path.empty() && path == resolve(b);
    };
    if (sameFile(output.value(), samplesFile.value()) || sameFile(output.value(), inputs[0]) ||
        sameFile(samplesFile.value(), inputs[0])) {
        fmt::print("The input, the song and the samples have to be three different files.\n");
        return -1;
    }

    PCSX::ITConvert::Options options;
    options.amplification = PCSX::ToolArgs::get(amplificationFlag).value_or(224);
    options.fit = args::get(fitFlag);
    options.dropUnused = args::get(unusedFlag);
    options.log = [](std::string_view text) { fmt::print("{}", text); };
    if (const auto reverb = PCSX::ToolArgs::get(reverbFlag)) {
        options.reverb = -1;
        for (int i = 0; i < PCSX::c_reverbPresetCount; i++) {
            if (reverb.value() == PCSX::c_reverbPresets[i].name) options.reverb = i;
        }
        if (options.reverb < 0) {
            fmt::print("Unknown reverb preset {}, the presets are:{}\n", reverb.value(), presets);
            return -1;
        }
    }

    PCSX::IO<PCSX::File> file(new PCSX::PosixFile(inputs[0]));
    if (file->failed()) {
        fmt::print("Unable to open file: {}\n", inputs[0]);
        return -1;
    }
    PCSX::IO<PCSX::File> song(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::IO<PCSX::File> samples(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    if (!PCSX::ITConvert::convert(file, song, samples, options)) return -1;
    auto save = [](PCSX::IO<PCSX::File>& from, const std::string& name) {
        PCSX::IO<PCSX::File> to(new PCSX::PosixFile(name.c_str(), PCSX::FileOps::TRUNCATE));
        const auto slice = from.asA<PCSX::BufferFile>()->borrow();
        const bool ok = !to->failed() && to->write(slice.data(), slice.size()) == ssize_t(slice.size()) &&
                        to.asA<PCSX::PosixFile>()->closeChecked() == 0;
        if (!ok) fmt::print("Unable to write file: {}\n", name);
        return ok;
    };
    if (!save(song, output.value())) return -1;
    // the samples can be a link to a song file that didn't exist until now
    if (sameFile(output.value(), samplesFile.value())) {
        fmt::print("The song and the samples have to be two different files.\n");
        return -1;
    }
    if (!save(samples, samplesFile.value())) return -1;
    fmt::print("All done, files {} and {} written out.\n", output.value(), samplesFile.value());
    return 0;
}
