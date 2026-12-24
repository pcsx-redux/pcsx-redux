/***************************************************************************
 *   Copyright (C) 2025 PCSX-Redux authors                                 *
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

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <filesystem>
#include <memory>
#include <semaphore>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "args/args.hxx"
#include "fmt/format.h"
#include "json.hpp"
#include "mips-common/util/bitfield.hh"
#include "support/container-file.h"
#include "support/djbhash.h"
#include "support/ffmpeg-movie-file.h"
#include "support/file.h"
#include "support/mem4g.h"
#include "support/polyfills.h"
#include "support/tool-args.h"
#include "supportpsx/binloader.h"
#include "supportpsx/iec-60908b.h"
#include "supportpsx/iso9660-builder.h"
#include "supportpsx/iso9660-lowlevel.h"
#include "supportpsx/ps1-packer.h"
#include "supportpsx/str.h"
#include "supportpsx/ucl-utils.h"
#include "supportpsx/xa.h"
#include "ucl/ucl.h"

template <PCSX::PolyFill::IntegralConcept T, std::endian endianess = std::endian::little>
void writeToBuffer(void* buffer_, T v) {
    if constexpr (endianess != std::endian::native) {
        v = PCSX::PolyFill::byteSwap(v);
    }
    uint8_t* buffer = reinterpret_cast<uint8_t*>(buffer_);
    for (unsigned i = 0; i < sizeof(T); i++) {
        buffer[i] = v & 0xff;
        v >>= 8;
    }
}

static constexpr unsigned c_maximumSectorCount = (99 * 60 + 59) * 75 + 74 - 150;

union IndexEntry {
    enum class Method : uint32_t {
        NONE = 0,
        UCL_NRV2E = 1,
        LZ4 = 2,
        // Raw sectors, such as a movie, streamed rather than loaded. The
        // entry's first 32-bit field holds the sector count.
        STREAM = 3,
        COUNT = 4,
    };
    typedef Utilities::BitSpan<uint32_t, 21> DecompSizeField;
    typedef Utilities::BitSpan<uint32_t, 11> PaddingField;
    typedef Utilities::BitSpan<uint32_t, 19> SectorOffsetField;
    typedef Utilities::BitSpan<uint32_t, 10> CompressedSizeField;
    typedef Utilities::BitSpan<Method, 3> MethodField;
    typedef Utilities::BitField<DecompSizeField, PaddingField, SectorOffsetField, CompressedSizeField, MethodField>
        CompressedEntry;
    uint32_t getDecompSize() const { return entry.get<DecompSizeField>(); }
    uint32_t getPadding() const { return entry.get<PaddingField>(); }
    uint32_t getSectorOffset() const { return entry.get<SectorOffsetField>(); }
    uint32_t getCompressedSize() const { return entry.get<CompressedSizeField>(); }
    Method getCompressionMethod() const { return entry.get<MethodField>(); }
    void setDecompSize(uint32_t v) { entry.set<DecompSizeField>(v); }
    void setPadding(uint32_t v) { entry.set<PaddingField>(v); }
    void setSectorOffset(uint32_t v) { entry.set<SectorOffsetField>(v); }
    void setCompressedSize(uint32_t v) { entry.set<CompressedSizeField>(v); }
    void setMethod(Method v) { entry.set<MethodField>(v); }
    uint32_t asArray[4];
    struct {
        uint64_t hash;
        CompressedEntry entry;
    };
};

static_assert(sizeof(IndexEntry) == 16);

// What psyqo-paths' StrPlayer, as it comes, does not play of a movie: frames of more
// sectors than its maxSectorsPerFrame (32 at most), decoding to more run-level than its
// rlHalfwords, not in whole macroblocks, or larger than its display.
static std::string playerWarning(const PCSX::STR::Result& result) {
    std::string warning;
    auto add = [&warning](std::string text) {
        if (!warning.empty()) warning += "; ";
        warning += text;
    };
    if (result.mostSectorsAFrame > 32) {
        add(fmt::format(
            "frames take up to {} sectors, more than StrPlayer holds at all (32); a higher frame rate, or speed 1, "
            "gives each frame fewer",
            result.mostSectorsAFrame));
    } else if (result.mostSectorsAFrame > 12) {
        add(fmt::format(
            "frames take up to {} sectors, and StrPlayer drops those over its maxSectorsPerFrame, 12 unless raised "
            "(to 32 at most); a higher frame rate, or speed 1, gives each frame fewer",
            result.mostSectorsAFrame));
    }
    if (result.mostRunLevel > 28672) {
        add(fmt::format(
            "a frame decodes to {} run-level halfwords, and StrPlayer drops those over its rlHalfwords, 28672 "
            "unless raised",
            result.mostRunLevel));
    }
    if (result.width % 16 || result.height % 16) {
        add(fmt::format("its frames are {}x{}, and StrPlayer plays only whole 16x16 macroblocks", result.width,
                        result.height));
    }
    if (result.width > 320 || result.height > 240) {
        add(
            fmt::format("its {}x{} frames are larger than the 320x240 display StrPlayer plays into unless "
                        "given a larger one",
                        result.width, result.height));
    }
    return warning;
}

// A movie entry: the file encoded to STR sectors by the options of its "movie"
// key. `summary` says what came out, or what went wrong, and `warning` what a
// player may not play.
static bool encodeMovie(const std::string& path, const nlohmann::json& options, std::vector<uint8_t>& sectors,
                        std::string& summary, std::string& warning) {
    if (!options.is_object() && !options.is_boolean()) {
        summary = "\"movie\" is true or an object of options";
        return false;
    }
    if (options.is_object()) {
        static const char* const known[] = {"fps",    "speed", "channels", "rate",       "width",
                                            "height", "file",  "channel",  "rlHalfwords"};
        for (const auto& [key, value] : options.items()) {
            if (std::find(std::begin(known), std::end(known), key) == std::end(known)) {
                summary = fmt::format("\"{}\" is not a movie option", key);
                return false;
            }
        }
    }
    // A whole number, written as one or as a float (15.0), up to StrPlayer's largest rlHalfwords.
    const char* wrongKey = nullptr;
    auto get = [&](const char* key, unsigned fallback) -> unsigned {
        if (!options.is_object() || !options.contains(key)) return fallback;
        const auto& value = options[key];
        constexpr double largest = 1 << 22;
        if (value.is_number_unsigned() && value.get<uint64_t>() <= largest) return value.get<unsigned>();
        if (value.is_number_float()) {
            const double d = value.get<double>();
            if (d >= 0 && d <= largest && d == std::floor(d)) return static_cast<unsigned>(d);
        }
        if (!wrongKey) wrongKey = key;
        return fallback;
    };
    PCSX::STR::Settings settings;
    settings.fps = get("fps", 15);
    settings.speed = get("speed", 2);
    settings.channels = get("channels", 2);
    settings.rate = get("rate", 37800);
    const unsigned width = get("width", 320), height = get("height", 240);
    const unsigned fileNumber = get("file", 0), channelNumber = get("channel", 0);
    settings.rlHalfwords = get("rlHalfwords", settings.rlHalfwords);
    if (wrongKey) {
        summary =
            fmt::format("the movie's \"{}\" is {}, where a whole number is wanted", wrongKey, options[wrongKey].dump());
        return false;
    }
    if (width < 16 || width > 640 || height < 16 || height > 480 || fileNumber > 255 || channelNumber > 31) {
        summary = "a movie is 16..640 wide and 16..480 high, with a file 0..255 and a channel 0..31";
        return false;
    }
    settings.fileNumber = static_cast<uint8_t>(fileNumber);
    settings.channelNumber = static_cast<uint8_t>(channelNumber);
    if (auto error = PCSX::STR::check(settings); !error.empty()) {
        summary = std::move(error);
        return false;
    }
    unsigned damaged = 0;
    std::vector<int16_t> pcm;
    if (settings.channels) {
        auto sound = PCSX::FFmpegMovieFile::readAudio(path, settings.channels, settings.rate, damaged, summary);
        if (!sound) return false;
        pcm = std::move(*sound);
    }
    if (pcm.empty()) settings.channels = 0;
    auto video = PCSX::FFmpegMovieFile::open(path, settings.fps, width, height, summary);
    if (!video) return false;
    const auto result = PCSX::STR::encode(
        settings,
        [&](PCSX::STR::Planes& planes, std::string& error) {
            const uint8_t* rgb = nullptr;
            const int got = video->nextFrame(rgb, error);
            if (got == 1) planes.fromRGB(rgb, width, height, width * 3);
            return got;
        },
        pcm, sectors);
    if (result.failed) {
        summary = result.error;
        return false;
    }
    damaged += video->damaged();
    summary = fmt::format(
        "{} frames of {}x{} at {} fps, {} sectors ({:.2f} s at speed {}), {} of them audio; up to {} sectors a "
        "frame; q_scale {:.1f} on average, {} at worst{}",
        result.frames, result.width, result.height, settings.fps, result.sectors,
        result.sectors / (75.0 * settings.speed), settings.speed, result.audioSectors, result.mostSectorsAFrame,
        result.averageQScale, result.worstQScale,
        damaged ? fmt::format("; {} damaged packet{} of the source left out", damaged, damaged == 1 ? "" : "s") : "");
    warning = playerWarning(result);
    if (video->isStr()) {
        if (!warning.empty()) warning += "; ";
        warning += "it is an STR movie already, decoded and encoded again here";
    }
    return true;
}

// An XA stream entry: the sound of its tracks, the entry's own file unless
// "tracks" lists others, interleaved into XA audio sectors by the options of
// its "xa" key, a track a channel. `summary` says what came out, or what went wrong.
static bool encodeXA(const std::filesystem::path& basePath, const std::string& path, const nlohmann::json& options,
                     std::vector<uint8_t>& sectors, std::string& summary) {
    if (!options.is_object() && !options.is_boolean()) {
        summary = "\"xa\" is true or an object of options";
        return false;
    }
    if (options.is_object()) {
        static const char* const known[] = {"tracks", "speed", "rate", "channels", "bits", "file", "channel"};
        for (const auto& [key, value] : options.items()) {
            if (std::find(std::begin(known), std::end(known), key) == std::end(known)) {
                summary = fmt::format("\"{}\" is not an xa option", key);
                return false;
            }
        }
    }
    const char* wrongKey = nullptr;
    auto get = [&](const char* key, unsigned fallback) -> unsigned {
        if (!options.is_object() || !options.contains(key)) return fallback;
        const auto& value = options[key];
        constexpr double largest = 1 << 22;
        if (value.is_number_unsigned() && value.get<uint64_t>() <= largest) return value.get<unsigned>();
        if (value.is_number_float()) {
            const double d = value.get<double>();
            if (d >= 0 && d <= largest && d == std::floor(d)) return static_cast<unsigned>(d);
        }
        if (!wrongKey) wrongKey = key;
        return fallback;
    };
    PCSX::XA::StreamSettings settings;
    settings.speed = get("speed", 2);
    settings.audio.rate = get("rate", 37800);
    settings.audio.channels = get("channels", 2);
    settings.audio.bits = get("bits", 4);
    const unsigned fileNumber = get("file", 1), channelNumber = get("channel", 0);
    if (wrongKey) {
        summary = fmt::format("the xa stream's \"{}\" is {}, where a whole number is wanted", wrongKey,
                              options[wrongKey].dump());
        return false;
    }
    if (fileNumber > 255 || channelNumber > 31) {
        summary = "an xa stream has a file 0..255 and a channel 0..31";
        return false;
    }
    settings.audio.fileNumber = static_cast<uint8_t>(fileNumber);
    settings.audio.channelNumber = static_cast<uint8_t>(channelNumber);
    if (auto error = PCSX::XA::check(settings.audio); !error.empty()) {
        summary = std::move(error);
        return false;
    }
    std::vector<std::string> paths;
    if (options.is_object() && options.contains("tracks")) {
        const auto& tracks = options["tracks"];
        if (!tracks.is_array() || tracks.empty()) {
            summary = "the xa stream's \"tracks\" is an array of paths";
            return false;
        }
        for (const auto& track : tracks) {
            if (!track.is_string()) {
                summary = "the xa stream's \"tracks\" is an array of paths";
                return false;
            }
            paths.push_back(track.get<std::string>());
        }
    } else {
        paths.push_back(path);
    }
    unsigned damaged = 0;
    std::vector<std::vector<int16_t>> tracks;
    for (const auto& track : paths) {
        const auto file = (basePath / track).string();
        auto sound =
            PCSX::FFmpegMovieFile::readAudio(file, settings.audio.channels, settings.audio.rate, damaged, summary);
        if (!sound) {
            summary = fmt::format("{}: {}", track, summary);
            return false;
        }
        if (sound->empty()) {
            summary = fmt::format("{} has no sound", track);
            return false;
        }
        tracks.push_back(std::move(*sound));
    }
    if (auto error = PCSX::XA::encodeStream(settings, tracks, sectors); !error.empty()) {
        summary = std::move(error);
        return false;
    }
    const size_t count = sectors.size() / PCSX::IEC60908b::FRAMESIZE_RAW;
    summary = fmt::format(
        "{} track{} of {}-bit {} at {} Hz, {} sectors ({:.2f} s at speed {}), file {}, channel{} {}{}", tracks.size(),
        tracks.size() == 1 ? "" : "s", settings.audio.bits, settings.audio.channels == 2 ? "stereo" : "mono",
        settings.audio.rate, count, count / (75.0 * settings.speed), settings.speed, fileNumber,
        tracks.size() == 1 ? "" : "s",
        tracks.size() == 1 ? fmt::format("{}", channelNumber)
                           : fmt::format("{}..{}", channelNumber, channelNumber + tracks.size() - 1),
        damaged ? fmt::format("; {} damaged packet{} of the sources left out", damaged, damaged == 1 ? "" : "s") : "");
    return true;
}

static int author(int argc, char** argv) {
    args::ArgumentParser parser("");
    args::ValueFlag<std::string> outputFlag(parser, "output", "", {"o"});
    args::ValueFlag<std::string> basedirFlag(parser, "basedir", "", {"basedir"});
    args::ValueFlag<std::string> licenseFlag(parser, "license", "", {"license"});
    args::ValueFlag<unsigned> threadsFlag(parser, "threads", "", {"threads"});
    args::Flag quietFlag(parser, "quiet", "", {"q"});
    args::Flag helpFlag(parser, "help", "", {"h"});
    args::PositionalList<std::string> inputsList(parser, "inputs", "");
    PCSX::ToolArgs::parse(parser, argc, argv);
    const auto output = PCSX::ToolArgs::get(outputFlag);
    const auto inputs = args::get(inputsList);
    const auto license = PCSX::ToolArgs::get(licenseFlag);
    const bool asksForHelp = args::get(helpFlag);
    const bool quiet = args::get(quietFlag);
    const bool hasOutput = output.has_value();
    const bool hasExactlyOneInput = inputs.size() == 1;

    if (asksForHelp || !hasExactlyOneInput || !hasOutput) {
        fmt::print(R"(
Usage: {} input.json [-h] -o output.bin
  input.json        mandatory: specify the input JSON file.
  -o output.bin     mandatory: name of the output file.
  -basedir path     optional: base directory for the input files.
  -license file     optional: use this license file.
  -threads count    optional: number of threads to use for compression.
  -q                optional: only print errors and warnings.
  -h                displays this help information and exit.
)",
                   argv[0]);
        return -1;
    }

    auto input = inputs[0];
    const std::filesystem::path basePath =
        PCSX::ToolArgs::get(basedirFlag).value_or(std::filesystem::path(input).parent_path().string());
    PCSX::IO<PCSX::File> indexFile(new PCSX::PosixFile(input));
    if (indexFile->failed()) {
        fmt::print("Unable to open file: {}\n", input);
        return -1;
    }
    PCSX::FileAsContainer container(indexFile);
    auto indexData = nlohmann::json::parse(container.begin(), container.end(), nullptr, false, true);
    if (indexData.is_discarded()) {
        fmt::print("Unable to parse JSON file: {}\n", input);
        return -1;
    }
    if (indexData.is_null()) {
        fmt::print("Unable to parse JSON file: {}\n", input);
        return -1;
    }

    if (!indexData.is_object()) {
        fmt::print("Invalid JSON file: {}\n", input);
        return -1;
    }

    if (!indexData.contains("executable") || !indexData["executable"].is_string()) {
        fmt::print("Invalid JSON file: {}\n", input);
        return -1;
    }

    if (!indexData.contains("files") || !indexData["files"].is_array()) {
        fmt::print("Invalid JSON file: {}\n", input);
        return -1;
    }

    // The inputs are read after the output gets truncated.
    auto isOutput = [&output](const std::filesystem::path& path) {
        std::error_code ec;
        if (!std::filesystem::equivalent(path, output.value(), ec)) return false;
        fmt::print("The output file is an input file: {}\n", output.value());
        return true;
    };
    if (isOutput(input) || (license.has_value() && isOutput(license.value())) ||
        isOutput(basePath / indexData["executable"].get<std::string>())) {
        return -1;
    }
    for (const auto& fileInfo : indexData["files"]) {
        if (!fileInfo.is_object()) continue;
        const bool hasTracks =
            fileInfo.contains("xa") && fileInfo["xa"].is_object() && fileInfo["xa"].contains("tracks");
        // With tracks, the path is only a name on the disc.
        if (!hasTracks && fileInfo.contains("path") && fileInfo["path"].is_string() &&
            isOutput(basePath / fileInfo["path"].get<std::string>())) {
            return -1;
        }
        if (!hasTracks) continue;
        for (const auto& track : fileInfo["xa"]["tracks"]) {
            if (track.is_string() && isOutput(basePath / track.get<std::string>())) return -1;
        }
    }

    PCSX::IO<PCSX::File> licenseFile(new PCSX::FailedFile);
    if (license.has_value()) {
        licenseFile.setFile(new PCSX::PosixFile(license.value()));
        if (licenseFile->failed()) {
            fmt::print("Error opening license file {}\n", license.value());
            return -1;
        }
        if (!PCSX::ISO9660Builder::isLicense(licenseFile)) {
            fmt::print("Not a license file: {}\n", license.value());
            return -1;
        }
    }

    PCSX::IO<PCSX::File> out(new PCSX::PosixFile(output.value(), PCSX::FileOps::TRUNCATE));
    if (out->failed()) {
        fmt::print("Error opening output file {}\n", output.value());
        return -1;
    }
    PCSX::ISO9660Builder builder(out);

    unsigned threadCount = PCSX::ToolArgs::get(threadsFlag).value_or(0);
    if (threadCount == 0) threadCount = std::thread::hardware_concurrency();
    if (threadCount == 0) threadCount = 1;

    nlohmann::json pvdData = nlohmann::json::object();
    if (indexData.contains("pvd") && indexData["pvd"].is_object()) {
        pvdData = indexData["pvd"];
    }

    auto executablePath = indexData["executable"].get<std::string>();
    PCSX::IO<PCSX::File> executableFile(new PCSX::PosixFile(basePath / executablePath));
    if (executableFile->failed()) {
        fmt::print("Unable to open file: {}\n", executablePath);
        return -1;
    }

    builder.writeLicense(licenseFile);

    PCSX::BinaryLoader::Info info;
    PCSX::IO<PCSX::Mem4G> memory(new PCSX::Mem4G());
    std::map<uint32_t, std::string> symbols;
    bool success = PCSX::BinaryLoader::load(executableFile, memory, info, symbols);
    if (!success) {
        fmt::print("Unable to load file: {}\n", executablePath);
        return -1;
    }
    if (!info.pc.has_value()) {
        fmt::print("File {} is invalid.\n", executablePath);
        return -1;
    }
    if (memory->actualSize() == 0) {
        fmt::print("File {} has nothing to load.\n", executablePath);
        return -1;
    }

    const unsigned filesCount = indexData["files"].size();
    const unsigned indexSectorsCount = ((filesCount + 1) * sizeof(IndexEntry) + 2047) / 2048;

    if (filesCount > c_maximumSectorCount) {
        fmt::print("Too many files specified ({}), max allowed is {}\n", filesCount, c_maximumSectorCount);
        return -1;
    }
    if (!quiet) {
        fmt::print("Index size: {}\n", indexSectorsCount * 2048);
    }

    PCSX::PS1Packer::Options options;
    options.booty = false;
    options.raw = false;
    options.rom = false;
    options.cpe = false;
    options.shell = false;
    options.nokernel = true;
    options.tload = false;
    options.nopad = false;
    PCSX::IO<PCSX::File> compressedExecutable(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::PS1Packer::pack(new PCSX::SubFile(memory, memory->lowestAddress(), memory->actualSize()),
                          compressedExecutable, memory->lowestAddress(), info.pc.value_or(0), info.gp.value_or(0),
                          info.sp.value_or(0), options);

    if (compressedExecutable->size() % 2048 != 0) {
        fmt::print("Executable size is not a multiple of 2048\n");
        return -1;
    }
    if (!quiet) {
        fmt::print("Executable size: {}\n", compressedExecutable->size());
        fmt::print("Executable location: {}\n", 23 + indexSectorsCount);
    }

    const unsigned executableSectorsCount = compressedExecutable->size() / 2048;
    unsigned currentSector = 23 + indexSectorsCount;
    std::atomic<uint32_t> maxMargin;

    for (unsigned i = 0; i < executableSectorsCount; i++) {
        auto sector = compressedExecutable.asA<PCSX::BufferFile>()->borrow(i * 2048);
        builder.writeSectorAt(sector.data<uint8_t>(), PCSX::IEC60908b::MSF{150 + currentSector++},
                              PCSX::IEC60908b::SectorMode::M2_FORM1);
    }

    std::unique_ptr<uint8_t[]> indexEntryDataBuffer(new uint8_t[indexSectorsCount * 2048]);
    memset(indexEntryDataBuffer.get(), 0, indexSectorsCount * 2048);
    std::span<IndexEntry> indexEntryData = {reinterpret_cast<IndexEntry*>(indexEntryDataBuffer.get()) + 1, filesCount};

    struct WorkUnit {
        WorkUnit() : semaphore(0), failed(false) {}
        std::binary_semaphore semaphore;
        std::vector<uint8_t> sectorData;
        nlohmann::json fileInfo;
        std::string summary, warning;
        uint32_t margin = 0;
        bool failed;
    };
    static WorkUnit work[c_maximumSectorCount];
    for (unsigned i = 0; i < filesCount; i++) {
        auto& fileInfo = indexData["files"][i];
        if (!fileInfo.is_object()) {
            fmt::print("Invalid JSON file: {}\n", input);
            return -1;
        }
        if (!fileInfo.contains("path") || !fileInfo["path"].is_string()) {
            fmt::print("Invalid JSON file: {}\n", input);
            return -1;
        }
        work[i].fileInfo = fileInfo;
    }
    auto createSectorHeader = [](uint8_t sector[2352]) {
        memcpy(sector, PCSX::IEC60908b::SYNC, sizeof(PCSX::IEC60908b::SYNC));
        sector[15] = 2;
        sector[18] = sector[22] = 8;
    };

    std::atomic<unsigned> currentWorkUnit = 0;
    // Leaving early waits for the workers: they use the variables above.
    struct Workers {
        std::atomic<unsigned>& next;
        const unsigned end;
        std::vector<std::thread> threads;
        ~Workers() {
            next = end;
            for (auto& thread : threads) thread.join();
        }
    } workers{currentWorkUnit, filesCount};
    for (unsigned i = 0; i < threadCount; i++) {
        workers.threads.emplace_back([&]() {
            while (1) {
                std::atomic_thread_fence(std::memory_order_acq_rel);
                unsigned workUnitIndex = currentWorkUnit.fetch_add(1);
                if (workUnitIndex >= filesCount) return;
                auto& workUnit = work[workUnitIndex];
                auto filePath = workUnit.fileInfo["path"].get<std::string>();
                // A movie is a STREAM entry: never compressed, and with its sector count in the entry's
                // first 32-bit field, so neither the 2 MB nor the 1023-sector limit of a stored file applies.
                const bool movie = workUnit.fileInfo.contains("movie") && workUnit.fileInfo["movie"] != false;
                // An XA stream is one too, audio only.
                const bool xa = workUnit.fileInfo.contains("xa") && workUnit.fileInfo["xa"] != false;
                if (movie && xa) {
                    workUnit.summary = "an entry is a \"movie\" or an \"xa\" stream, not both";
                    workUnit.failed = true;
                    workUnit.semaphore.release();
                    continue;
                }
                if (movie || xa) {
                    IndexEntry* entry = &indexEntryData[workUnitIndex];
                    entry->hash = PCSX::djb::hash(workUnit.fileInfo["name"].is_string()
                                                      ? workUnit.fileInfo["name"].get<std::string>()
                                                      : filePath);
                    workUnit.margin = 0;
                    workUnit.failed = movie ? !encodeMovie((basePath / filePath).string(), workUnit.fileInfo["movie"],
                                                           workUnit.sectorData, workUnit.summary, workUnit.warning)
                                            : !encodeXA(basePath, filePath, workUnit.fileInfo["xa"],
                                                        workUnit.sectorData, workUnit.summary);
                    if (!workUnit.failed) {
                        entry->asArray[2] = static_cast<uint32_t>(workUnit.sectorData.size() / 2352);
                        entry->setMethod(IndexEntry::Method::STREAM);
                    }
                    workUnit.semaphore.release();
                    continue;
                }
                PCSX::IO<PCSX::File> file(new PCSX::PosixFile(basePath / filePath));
                if (file->failed()) {
                    workUnit.summary = "cannot open it";
                    workUnit.failed = true;
                    workUnit.semaphore.release();
                    continue;
                }
                const size_t fileSize = file->size();
                if (fileSize >= 2 * 1024 * 1024) {
                    workUnit.summary = "it is 2 MB or more, more than an archive file holds (a video needs \"movie\")";
                    workUnit.failed = true;
                    workUnit.semaphore.release();
                    continue;
                }
                const unsigned size = fileSize;
                unsigned originalSectorsCount = (size + 2047) / 2048;
                std::vector<uint8_t> dataIn;
                dataIn.resize(originalSectorsCount * 2048);
                file->read(dataIn.data(), dataIn.size());

                // "compress": false keeps a file stored, so it can be read sector by sector.
                const bool store = workUnit.fileInfo.contains("compress") &&
                                   workUnit.fileInfo["compress"].is_boolean() &&
                                   !workUnit.fileInfo["compress"].get<bool>();

                std::vector<uint8_t> dataOut;
                ucl_uint outSize = 0;
                unsigned compressedSectorsCount = originalSectorsCount;
                if (!store) {
                    dataOut.resize(dataIn.size() * 1.2 + 2064 + 2048);
                    int r = ucl_nrv2e_99_compress(dataIn.data(), size, dataOut.data() + 2048, &outSize, nullptr, 10,
                                                  nullptr, nullptr);
                    if (r != UCL_E_OK) {
                        workUnit.failed = true;
                        workUnit.semaphore.release();
                        continue;
                    }
                    compressedSectorsCount = (outSize + 2047) / 2048;
                }
                const bool compressed = compressedSectorsCount < originalSectorsCount;
                // The index holds a size of at most 1023 sectors; a stored file of 1024 would read as 0.
                if (!compressed && originalSectorsCount > 1023) {
                    workUnit.summary = fmt::format("stored, it is {} sectors, more than the index counts (1023)",
                                                   originalSectorsCount);
                    workUnit.failed = true;
                    workUnit.semaphore.release();
                    continue;
                }

                // Only a compressed entry is decompressed in place, so only it needs a margin.
                if (compressed) {
                    ssize_t margin = PCSX::UCLUtils::inPlaceOverlapMargin(dataOut.data() + 2048, outSize, size);
                    ssize_t relMargin = margin - size + outSize;
                    workUnit.margin = relMargin > 0 ? static_cast<uint32_t>(relMargin) : 0;
                    do {
                        auto oldOverlap = maxMargin.load();
                        if (workUnit.margin <= oldOverlap) break;
                        if (maxMargin.compare_exchange_weak(oldOverlap, workUnit.margin)) break;
                    } while (1);
                }

                IndexEntry* entry = &indexEntryData[workUnitIndex];

                if (workUnit.fileInfo["name"].is_string()) {
                    entry->hash = PCSX::djb::hash(workUnit.fileInfo["name"].get<std::string>());
                } else {
                    entry->hash = PCSX::djb::hash(filePath);
                }
                entry->setDecompSize(size);
                std::span<uint8_t> source;
                unsigned sectorCount = 0;
                if (compressed) {
                    entry->setCompressedSize(compressedSectorsCount);
                    entry->setMethod(IndexEntry::Method::UCL_NRV2E);
                    unsigned padding = outSize % 2048;
                    if (padding > 0) {
                        padding = 2048 - padding;
                    }
                    entry->setPadding(padding);
                    sectorCount = compressedSectorsCount;
                    source = {reinterpret_cast<uint8_t*>(dataOut.data()) - padding + 2048, sectorCount * 2048};
                } else {
                    entry->setCompressedSize(originalSectorsCount);
                    entry->setMethod(IndexEntry::Method::NONE);
                    entry->setPadding(0);
                    sectorCount = originalSectorsCount;
                    source = {reinterpret_cast<uint8_t*>(dataIn.data()), sectorCount * 2048};
                }
                workUnit.sectorData.resize(sectorCount * 2352);
                for (unsigned sector = 0; sector < sectorCount; sector++) {
                    uint8_t* dest = workUnit.sectorData.data() + sector * 2352;
                    createSectorHeader(dest);
                    memcpy(dest + 24, source.data() + sector * 2048, 2048);
                    PCSX::IEC60908b::computeEDCECC(dest);
                }
                workUnit.semaphore.release();
            }
        });
    }

    auto putSectorLBA = [](uint8_t sector[2352], uint32_t lba) {
        PCSX::IEC60908b::MSF time(lba + 150);
        time.toBCD(sector + 12);
    };

    for (unsigned workUnitIndex = 0; workUnitIndex < filesCount; workUnitIndex++) {
        auto& workUnit = work[workUnitIndex];
        workUnit.semaphore.acquire();
        std::atomic_thread_fence(std::memory_order_acq_rel);
        const auto path = workUnit.fileInfo["path"].get<std::string>();
        if (workUnit.failed) {
            fmt::print("Error processing file: {}{}\n", path, workUnit.summary.empty() ? "" : ": " + workUnit.summary);
            return -1;
        }
        IndexEntry* entry = &indexEntryData[workUnitIndex];
        const bool stream = entry->getCompressionMethod() == IndexEntry::Method::STREAM;
        if (!workUnit.warning.empty()) fmt::print("Warning: {}: {}\n", path, workUnit.warning);
        if (!quiet && stream) {
            const bool xa = workUnit.fileInfo.contains("xa") && workUnit.fileInfo["xa"] != false;
            fmt::print("Processed {}: {}\n", xa ? "XA stream" : "movie", path);
            fmt::print("  {}\n", workUnit.summary);
            fmt::print("  Sector offset: {}\n", currentSector);
        } else if (!quiet) {
            fmt::print("Processed file: {}\n", workUnit.fileInfo["path"].get<std::string>());
            fmt::print("  Original size: {}\n", entry->getDecompSize());
            fmt::print("  Compressed size: {}\n", entry->getCompressedSize() * 2048);
            fmt::print("  Compression method: {}\n", static_cast<uint32_t>(entry->getCompressionMethod()));
            fmt::print("  Sector offset: {}\n", currentSector);
            fmt::print("  Margin: {}\n", workUnit.margin);
        }
        entry->setSectorOffset(currentSector);
        unsigned sectorCount = stream ? entry->asArray[2] : entry->getCompressedSize();
        // MSF addresses end at 99:59:74, before the index's 19-bit sector offsets do; 9000 empty sectors end the disc.
        if (currentSector + sectorCount + 9000 - 1 > c_maximumSectorCount) {
            fmt::print("Error processing file: {}: the disc would be {} sectors, more than its addresses reach ({})\n",
                       path, currentSector + sectorCount + 9000, c_maximumSectorCount + 1);
            return -1;
        }
        for (unsigned sector = 0; sector < sectorCount; sector++) {
            uint8_t* dest = workUnit.sectorData.data() + sector * 2352;
            putSectorLBA(dest, currentSector);
            builder.writeSectorAt(dest, PCSX::IEC60908b::MSF{150 + currentSector++}, PCSX::IEC60908b::SectorMode::RAW);
        }
        // Written, so let it go: a movie is not held to 2 MB, and a disc of them would otherwise stay in memory whole.
        std::vector<uint8_t>().swap(workUnit.sectorData);
    }

    if (!quiet) {
        fmt::print("Processed {} files.\n", filesCount);
        fmt::print("Maximum margin: {}\n", maxMargin.load());
    }

    uint8_t empty[2048] = {0};
    for (unsigned i = 0; i < 9000; i++) {
        builder.writeSectorAt(empty, PCSX::IEC60908b::MSF{150 + currentSector++},
                              PCSX::IEC60908b::SectorMode::M2_FORM1);
    }

    const unsigned totalSectorCount = currentSector;
    // The disc's first two seconds are the pregap before LBA 0.
    if (totalSectorCount + 150 > 80 * 60 * 75) {
        fmt::print("Warning: the disc is {:.1f} minutes long, more than an 80-minute CD-R holds.\n",
                   (totalSectorCount + 150) / (60.0 * 75));
    }

    indexEntryDataBuffer[0] = 'P';
    indexEntryDataBuffer[1] = 'S';
    indexEntryDataBuffer[2] = 'X';
    indexEntryDataBuffer[3] = '-';
    indexEntryDataBuffer[4] = 'A';
    indexEntryDataBuffer[5] = 'R';
    indexEntryDataBuffer[6] = 'C';
    indexEntryDataBuffer[7] = '1';
    // The reader allows (byte + 1) * 16 bytes, so 4095 is the largest margin the byte holds.
    if (maxMargin.load() >= 4096) {
        fmt::print("Decompression margin of {} bytes does not fit the archive header (4095 max).\n", maxMargin.load());
        return -1;
    }
    uint32_t maxMarginValue = maxMargin.load() >> 4;
    writeToBuffer(indexEntryDataBuffer.get() + 8, filesCount);
    writeToBuffer<uint8_t>(indexEntryDataBuffer.get() + 11, maxMarginValue);
    writeToBuffer(indexEntryDataBuffer.get() + 12, totalSectorCount);
    std::sort(indexEntryData.begin(), indexEntryData.end(),
              [](const IndexEntry& a, const IndexEntry& b) { return a.hash < b.hash; });

    for (unsigned i = 0; i < indexSectorsCount; i++) {
        auto sector = indexEntryDataBuffer.get() + i * 2048;
        builder.writeSectorAt(sector, PCSX::IEC60908b::MSF{150 + i + 23}, PCSX::IEC60908b::SectorMode::M2_FORM1);
    }

    PCSX::IO<PCSX::File> pvdSector(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::ISO9660LowLevel::PVD pvd;
    pvd.reset();
    pvd.get<PCSX::ISO9660LowLevel::PVD_TypeCode>().value = 1;
    pvd.get<PCSX::ISO9660LowLevel::PVD_StdIdent>().set("CD001");
    pvd.get<PCSX::ISO9660LowLevel::PVD_Version>().value = 1;
    auto systemIdent = pvdData["system_id"].is_string() ? pvdData["system_id"].get<std::string>() : "PLAYSTATION";
    pvd.get<PCSX::ISO9660LowLevel::PVD_SystemIdent>().set(systemIdent, ' ');
    auto volumeIdent = pvdData["volume_id"].is_string() ? pvdData["volume_id"].get<std::string>() : "";
    pvd.get<PCSX::ISO9660LowLevel::PVD_VolumeIdent>().set(volumeIdent, ' ');
    pvd.get<PCSX::ISO9660LowLevel::PVD_VolumeSpaceSize>().value = totalSectorCount;
    pvd.get<PCSX::ISO9660LowLevel::PVD_VolumeSpaceSizeBE>().value = totalSectorCount;
    pvd.get<PCSX::ISO9660LowLevel::PVD_VolumeSetSize>().value = 1;
    pvd.get<PCSX::ISO9660LowLevel::PVD_VolumeSetSizeBE>().value = 1;
    pvd.get<PCSX::ISO9660LowLevel::PVD_VolumeSequenceNumber>().value = 1;
    pvd.get<PCSX::ISO9660LowLevel::PVD_VolumeSequenceNumberBE>().value = 1;
    pvd.get<PCSX::ISO9660LowLevel::PVD_LogicalBlockSize>().value = 2048;
    pvd.get<PCSX::ISO9660LowLevel::PVD_LogicalBlockSizeBE>().value = 2048;
    pvd.get<PCSX::ISO9660LowLevel::PVD_PathTableSize>().value = 10;
    pvd.get<PCSX::ISO9660LowLevel::PVD_PathTableSizeBE>().value = 10;
    pvd.get<PCSX::ISO9660LowLevel::PVD_LPathTableLocation>().value = 18;
    pvd.get<PCSX::ISO9660LowLevel::PVD_LPathTableOptLocation>().value = 19;
    pvd.get<PCSX::ISO9660LowLevel::PVD_MPathTableLocation>().value = 20;
    pvd.get<PCSX::ISO9660LowLevel::PVD_MPathTableOptLocation>().value = 21;
    auto& root = pvd.get<PCSX::ISO9660LowLevel::PVD_RootDir>();
    root.get<PCSX::ISO9660LowLevel::DirEntry_Length>().value = 34;
    root.get<PCSX::ISO9660LowLevel::DirEntry_ExtLength>().value = 0;
    root.get<PCSX::ISO9660LowLevel::DirEntry_LBA>().value = 22;
    root.get<PCSX::ISO9660LowLevel::DirEntry_LBABE>().value = 22;
    root.get<PCSX::ISO9660LowLevel::DirEntry_Size>().value = 2048;
    root.get<PCSX::ISO9660LowLevel::DirEntry_SizeBE>().value = 2048;
    root.get<PCSX::ISO9660LowLevel::DirEntry_Flags>().value = 2;
    root.get<PCSX::ISO9660LowLevel::DirEntry_VolSeqNo>().value = 1;
    root.get<PCSX::ISO9660LowLevel::DirEntry_VolSeqNoBE>().value = 1;
    root.get<PCSX::ISO9660LowLevel::DirEntry_Filename>().value.resize(1);
    auto volumeSetIdent = pvdData["volume_set_id"].is_string() ? pvdData["volume_set_id"].get<std::string>() : "";
    pvd.get<PCSX::ISO9660LowLevel::PVD_VolSetIdent>().set(volumeSetIdent, ' ');
    auto publisherIdent = pvdData["publisher"].is_string() ? pvdData["publisher"].get<std::string>() : "";
    pvd.get<PCSX::ISO9660LowLevel::PVD_PublisherIdent>().set(publisherIdent, ' ');
    auto dataPreparerIdent = pvdData["preparer"].is_string() ? pvdData["preparer"].get<std::string>() : "";
    pvd.get<PCSX::ISO9660LowLevel::PVD_DataPreparerIdent>().set(dataPreparerIdent, ' ');
    auto applicationIdent = pvdData["application_id"].is_string() ? pvdData["application_id"].get<std::string>() : "";
    pvd.get<PCSX::ISO9660LowLevel::PVD_ApplicationIdent>().set(applicationIdent, ' ');
    auto copyrightFileIdent = pvdData["copyright"].is_string() ? pvdData["copyright"].get<std::string>() : "";
    pvd.get<PCSX::ISO9660LowLevel::PVD_CopyrightFileIdent>().set(copyrightFileIdent, ' ');
    auto abstractFileIdent = pvdData["abstract"].is_string() ? pvdData["abstract"].get<std::string>() : "";
    pvd.get<PCSX::ISO9660LowLevel::PVD_AbstractFileIdent>().set(abstractFileIdent, ' ');
    auto bibliographicFileIdent =
        pvdData["bibliographic"].is_string() ? pvdData["bibliographic"].get<std::string>() : "";
    pvd.get<PCSX::ISO9660LowLevel::PVD_BibliographicFileIdent>().set(bibliographicFileIdent, ' ');
    pvd.get<PCSX::ISO9660LowLevel::PVD_FileStructureVersion>().value = 1;

    pvd.serialize(pvdSector);
    while (pvdSector->size() < 2048) {
        pvdSector->write<uint8_t>(0);
    }
    builder.writeSectorAt(pvdSector.asA<PCSX::BufferFile>()->borrow(0).data<uint8_t>(), {0, 2, 16},
                          PCSX::IEC60908b::SectorMode::M2_FORM1);

    uint8_t sector[2048];
    memset(sector, 0, sizeof(sector));
    sector[0] = 0xff;
    sector[1] = 'C';
    sector[2] = 'D';
    sector[3] = '0';
    sector[4] = '0';
    sector[5] = '1';
    builder.writeSectorAt(sector, {0, 2, 17}, PCSX::IEC60908b::SectorMode::M2_FORM1);

    memset(sector, 0, sizeof(sector));
    sector[0] = 1;
    sector[2] = 22;
    sector[6] = 1;
    builder.writeSectorAt(sector, {0, 2, 18}, PCSX::IEC60908b::SectorMode::M2_FORM1);
    builder.writeSectorAt(sector, {0, 2, 19}, PCSX::IEC60908b::SectorMode::M2_FORM1);

    memset(sector, 0, sizeof(sector));
    sector[0] = 1;
    sector[5] = 22;
    sector[7] = 1;
    builder.writeSectorAt(sector, {0, 2, 20}, PCSX::IEC60908b::SectorMode::M2_FORM1);
    builder.writeSectorAt(sector, {0, 2, 21}, PCSX::IEC60908b::SectorMode::M2_FORM1);

    uint8_t rootSector[2048] = {
        0x22, 0x00, 0x16, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x16, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00,
        0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x01,
        0x01, 0x00, 0x22, 0x00, 0x16, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x16, 0x00, 0x08, 0x00, 0x00,
        0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00,
        0x00, 0x01, 0x01, 0x01, 0x2a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x01, 0x09, 0x50, 0x53, 0x58, 0x2e, 0x45, 0x58, 0x45, 0x3b, 0x31,
    };
    writeToBuffer<uint32_t, std::endian::little>(rootSector + 70, indexSectorsCount + 23);
    writeToBuffer<uint32_t, std::endian::big>(rootSector + 74, indexSectorsCount + 23);
    writeToBuffer<uint32_t, std::endian::little>(rootSector + 78, executableSectorsCount * 2048);
    writeToBuffer<uint32_t, std::endian::big>(rootSector + 82, executableSectorsCount * 2048);
    builder.writeSectorAt(rootSector, {0, 2, 22}, PCSX::IEC60908b::SectorMode::M2_FORM1);

    if (out.asA<PCSX::PosixFile>()->closeChecked() != 0) {
        fmt::print("Unable to write output file: {}\n", output.value());
        return -1;
    }

    return 0;
}

int main(int argc, char** argv) {
    try {
        return author(argc, argv);
    } catch (const std::exception& e) {
        fmt::print("Unable to create the image: {}\n", e.what());
        return -1;
    }
}
