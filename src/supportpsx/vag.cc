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

#include "supportpsx/vag.h"

#include <algorithm>
#include <stdexcept>
#include <string>

#include "support/file.h"
#include "supportpsx/adpcm.h"
#include "supportpsx/spu-sample-layout.h"

namespace {

constexpr uint8_t c_flagEnd = 0x01;
constexpr uint8_t c_flagRepeat = 0x02;
constexpr uint8_t c_flagStart = 0x04;
// Sound RAM is 512 KiB, the first 4 KiB of which hold the CD and voice capture buffers.
constexpr uint32_t c_maxSampleSize = (512 - 4) * 1024;
constexpr size_t c_maxLoopedSamples = 0x7fffffff / 28;
// 16 bytes per 28 samples, plus the silent block and the trailer, within 32 bits.
constexpr uint64_t c_maxSamples = (0xffffffffull / 16 - 2) * 28;

void putBE32(uint8_t* p, uint32_t v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

uint32_t getBE32(const uint8_t* p) { return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

}  // namespace

PCSX::VAG::Result PCSX::VAG::encode(std::span<const int16_t> samples, const Options& options) {
    if (options.name.size() > c_nameSize) {
        throw std::invalid_argument("VAG names are at most 16 bytes long");
    }
    if (options.loop) {
        const auto& loop = *options.loop;
        if ((loop.start >= loop.end) || (loop.end > samples.size())) {
            throw std::invalid_argument("The loop has to be within the samples, and not empty");
        }
        // The loop layout is computed in 32 bits, and may repeat the loop up to 28 times.
        if (samples.size() > c_maxLoopedSamples) {
            throw std::invalid_argument("Looped samples are limited to " + std::to_string(c_maxLoopedSamples) +
                                        " samples");
        }
    }
    if (uint64_t(samples.size()) > c_maxSamples) {
        throw std::invalid_argument("The header's data size is limited to 32 bits");
    }

    Result ret;
    std::vector<uint8_t> adpcm;
    // The leading silent block decodes to zero with any decoder history, so the first audio block
    // is always decoded from the same zero history the encoder started from.
    adpcm.resize(c_blockSize, 0);

    ADPCM::Encoder encoder;
    encoder.reset();

    if (!options.loop) {
        // Even an empty input gets one block of audio, so that there is a block to end on.
        const size_t blocks = std::max<size_t>(1, (samples.size() + c_samplesPerBlock - 1) / c_samplesPerBlock);
        int16_t input[c_samplesPerBlock];
        for (size_t b = 0; b < blocks; b++) {
            const size_t pos = b * c_samplesPerBlock;
            const size_t count = pos < samples.size() ? std::min<size_t>(c_samplesPerBlock, samples.size() - pos) : 0;
            std::copy_n(samples.begin() + pos, count, input);
            std::fill(input + count, input + c_samplesPerBlock, 0);
            uint8_t block[c_blockSize];
            encoder.processSPUBlock(input, block, ADPCM::Encoder::BlockAttribute::OneShot);
            // The loop start flag on the first block sets the voice's repeat address to the sample
            // itself, so once the end flag below stops the voice, its address stays within the sample
            // instead of whatever the repeat address was before.
            block[1] = 0;
            if (b == 0) block[1] |= c_flagStart;
            // The end flag without the repeat flag is what stops a one-shot voice. It has to be on the
            // last block that carries audio: the SPU reads the flags of a block when it is done playing
            // it, so a separate end block placed after the audio would be played too. This is also why
            // the encoder's finishSPU block, which has no flags, is not used here.
            if (b == blocks - 1) block[1] |= c_flagEnd;
            adpcm.insert(adpcm.end(), block, block + c_blockSize);
        }
        adpcm.insert(adpcm.end(), c_oneShotTrailer, c_oneShotTrailer + c_blockSize);
    } else {
        const auto& loop = *options.loop;
        const unsigned loopLength = loop.end - loop.start;
        const auto layout = SPUSampleLayout::compute(samples.size(), true, loop.start, loopLength, 0,
                                                     options.unrollLoop, c_maxSampleSize - c_blockSize);
        std::vector<int16_t> source(samples.begin(), samples.end());
        IO<File> out(new BufferFile(FileOps::READWRITE));
        SPUSampleLayout::encode(encoder, source, layout, out);
        const unsigned loopBlock = (layout.pad + loop.start) / c_samplesPerBlock;
        std::vector<uint8_t> encoded(out->size());
        out->rSeek(0, SEEK_SET);
        out->read(encoded.data(), encoded.size());
        const uint8_t* data = encoded.data();
        const size_t blocks = encoded.size() / c_blockSize;
        for (size_t b = 0; b < blocks; b++) {
            uint8_t block[c_blockSize];
            std::copy_n(data + b * c_blockSize, c_blockSize, block);
            // The repeat flag only matters on the end block, but every block of a looped sample
            // carries it, so a block of a looped sample can be told from a one-shot one by itself.
            block[1] = c_flagRepeat;
            if (b == loopBlock) block[1] |= c_flagStart;
            if (b == blocks - 1) block[1] |= c_flagEnd;
            adpcm.insert(adpcm.end(), block, block + c_blockSize);
        }
        ret.pad = layout.pad;
        ret.unroll = layout.unroll;
        ret.exact = layout.exact;
        ret.loopOffset = (loopBlock + 1) * c_blockSize;
    }

    if (options.header) {
        ret.data.resize(c_headerSize, 0);
        uint8_t* h = ret.data.data();
        h[0] = 'V';
        h[1] = 'A';
        h[2] = 'G';
        h[3] = 'p';
        putBE32(h + 0x04, c_version);
        putBE32(h + 0x0c, adpcm.size());
        putBE32(h + 0x10, options.sampleRate);
        std::copy(options.name.begin(), options.name.end(), h + 0x20);
    }
    ret.data.insert(ret.data.end(), adpcm.begin(), adpcm.end());
    return ret;
}

std::optional<PCSX::VAG::Header> PCSX::VAG::parseHeader(std::span<const uint8_t> data) {
    if (data.size() < c_headerSize) return std::nullopt;
    if ((data[0] != 'V') || (data[1] != 'A') || (data[2] != 'G') || (data[3] != 'p')) return std::nullopt;
    Header ret;
    ret.version = getBE32(data.data() + 0x04);
    ret.dataSize = getBE32(data.data() + 0x0c);
    ret.sampleRate = getBE32(data.data() + 0x10);
    const char* name = reinterpret_cast<const char*>(data.data() + 0x20);
    ret.name.assign(name, std::find(name, name + c_nameSize, '\0'));
    return ret;
}
