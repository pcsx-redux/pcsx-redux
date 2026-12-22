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

#include <string_view>

#include "args/args.hxx"
#include "fmt/format.h"
#include "support/file.h"
#include "support/tool-args.h"
#include "supportpsx/xm-convert.h"

int main(int argc, char** argv) {
    args::ArgumentParser parser("");
    args::ValueFlag<std::string> outputFlag(parser, "output", "", {"o"});
    args::ValueFlag<std::string> samplesFlag(parser, "samples", "", {"s"});
    args::ValueFlag<unsigned> amplificationFlag(parser, "amplification", "", {"a"});
    args::Flag fitFlag(parser, "fit", "", {"f"});
    args::Flag helpFlag(parser, "help", "", {"h"});
    args::PositionalList<std::string> inputsList(parser, "inputs", "");
    PCSX::ToolArgs::parse(parser, argc, argv);
    const auto output = PCSX::ToolArgs::get(outputFlag);
    const auto samplesFile = PCSX::ToolArgs::get(samplesFlag);

    fmt::print(R"(
xmconv
https://github.com/grumpycoders/pcsx-redux/tree/main/tools/xmconv/

)");

    const auto inputs = args::get(inputsList);
    const bool asksForHelp = args::get(helpFlag);
    const bool fit = args::get(fitFlag);
    const auto amplification = PCSX::ToolArgs::get(amplificationFlag).value_or(224);
    if (asksForHelp || inputs.size() != 1 || !output.has_value() || !samplesFile.has_value()) {
        fmt::print(R"(
Usage: {} input.xm|input.mod [-h] [-a amp] [-f] -o output.xmp -s output.smp
  input.xm          mandatory: the input FastTracker 2 module, or a ProTracker-family .mod,
                    which plays with FastTracker 2 effect semantics
  -o output.xmp     mandatory: the song file (patterns, instruments, sample headers)
  -s output.smp     mandatory: the sample file, to upload to SPU memory
  -a amp            optional: sample amplification in 1/256ths. Defaults to 224, which
                    leaves headroom for ADPCM overshoot on full-scale samples.
  -f                optional: if the samples don't fit in SPU memory, halve the
                    sample rate of the largest samples until they do.
  -h                displays this help information and exit.
)",
                   argv[0]);
        return -1;
    }

    PCSX::IO<PCSX::File> file(new PCSX::PosixFile(inputs[0]));
    if (file->failed()) {
        fmt::print("Unable to open file: {}\n", inputs[0]);
        return -1;
    }
    PCSX::IO<PCSX::File> samples(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::IO<PCSX::File> song(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    const auto print = [](std::string_view text) { fmt::print("{}", text); };
    if (!PCSX::XMConvert::convert(file, inputs[0], song, samples, {amplification, fit, print})) return -1;
    auto store = [](PCSX::IO<PCSX::File> from, const std::string& path) {
        PCSX::IO<PCSX::File> out(new PCSX::PosixFile(path.c_str(), PCSX::FileOps::TRUNCATE));
        const auto slice = from.asA<PCSX::BufferFile>()->borrow();
        const bool ok = !out->failed() && out->write(slice.data(), slice.size()) == ssize_t(slice.size()) &&
                        out.asA<PCSX::PosixFile>()->closeChecked() == 0;
        if (!ok) fmt::print("Unable to write file: {}\n", path);
        return ok;
    };
    if (!store(samples, samplesFile.value()) || !store(song, output.value())) return -1;
    fmt::print("All done, files {} and {} written out.\n", output.value(), samplesFile.value());
    return 0;
}
