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

#include "spu/samplepitch.h"

#include <algorithm>
#include <array>
#include <cstdlib>

#include "supportpsx/adpcm.h"
#include "supportpsx/rootkey.h"

std::vector<int16_t> PCSX::SPU::decodeSample(const uint8_t* spuRam, const SPUSample::Extent& extent, size_t minPoints) {
    using SPUSample::c_blockSize;
    std::vector<int16_t> out;
    out.reserve(extent.blocks() * SPUSample::c_samplesPerBlock);
    std::array<int32_t, 2> history = {};
    auto decodeRange = [&](uint32_t from) {
        for (uint32_t addr = from; addr + c_blockSize <= extent.end; addr += c_blockSize) {
            out.resize(out.size() + SPUSample::c_samplesPerBlock);
            ADPCM::Decoder::decodeSPUSamples(spuRam + addr, history,
                                             out.data() + out.size() - SPUSample::c_samplesPerBlock);
        }
    };
    decodeRange(extent.start);
    if (extent.repeats && extent.hasLoop && extent.loop < extent.end) {
        while (out.size() < minPoints) decodeRange(extent.loop);
    }
    return out;
}

std::optional<double> PCSX::SPU::sampleFundamental(const uint8_t* spuRam, const SPUSample::Extent& extent) {
    if (extent.truncated) return std::nullopt;
    const bool loops = extent.repeats && extent.hasLoop;
    const uint32_t loopStart = (extent.loop - extent.start) / SPUSample::c_blockSize * SPUSample::c_samplesPerBlock;
    // Decoded on round the loop rather than repeating its first pass, so a filtered loop
    // keeps the history it really plays with.
    const auto pcm = decodeSample(spuRam, extent, loops ? loopStart + Fundamental::c_maxInput : 0);
    const auto window = RootKey::analysisWindow(pcm, loops, loopStart);
    return Fundamental::estimate(window, 44100);
}

bool PCSX::SPU::isSilentSample(const uint8_t* spuRam, const SPUSample::Extent& extent) {
    if (extent.truncated) return false;
    bool zeros = true;
    for (uint32_t addr = extent.start; zeros && addr < extent.end; addr += SPUSample::c_blockSize) {
        zeros =
            std::all_of(spuRam + addr + 2, spuRam + addr + SPUSample::c_blockSize, [](uint8_t b) { return b == 0; });
    }
    if (zeros) return true;
    if (extent.blocks() != 1 || !extent.repeats || !extent.hasLoop || extent.loop != extent.start) return false;
    // 36 dB below full scale.
    constexpr int c_quiet = 512;
    // The filter carries its history round the loop, and has settled after this many blocks.
    constexpr size_t c_settled = 16 * SPUSample::c_samplesPerBlock;
    const auto pcm = decodeSample(spuRam, extent, c_settled);
    return std::all_of(pcm.begin(), pcm.end(), [](int v) { return std::abs(v) < c_quiet; });
}
