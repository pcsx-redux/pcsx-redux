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

#include "support/wav.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

uint16_t le16(const uint8_t* p) { return p[0] | (p[1] << 8); }
uint32_t le32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }

void setError(std::string* error, const char* message) {
    if (error) *error = message;
}

}  // namespace

std::optional<PCSX::WAV::Info> PCSX::WAV::parse(IO<File> file, std::string* error) {
    if (!file || file->failed()) {
        setError(error, "Unable to read the file");
        return std::nullopt;
    }
    const uint64_t fileSize = file->size();
    uint8_t riff[12];
    if ((file->readAt(riff, 12, 0) != 12) || (memcmp(riff, "RIFF", 4) != 0) || (memcmp(riff + 8, "WAVE", 4) != 0)) {
        setError(error, "Not a RIFF WAVE file");
        return std::nullopt;
    }
    // The RIFF size is not trusted beyond the end of the file.
    const uint64_t end = std::min<uint64_t>(fileSize, uint64_t(le32(riff + 4)) + 8);

    Info info;
    bool hasFormat = false;
    bool hasData = false;
    uint64_t pos = 12;
    while (pos + 8 <= end) {
        uint8_t chunk[8];
        if (file->readAt(chunk, 8, pos) != 8) break;
        const uint64_t size = le32(chunk + 4);
        const uint64_t body = pos + 8;
        const uint64_t available = std::min<uint64_t>(size, fileSize - body);
        if (memcmp(chunk, "fmt ", 4) == 0) {
            uint8_t fmt[40] = {};
            const unsigned length = std::min<uint64_t>(available, sizeof(fmt));
            if ((length < 16) || (file->readAt(fmt, length, body) != length)) {
                setError(error, "Truncated format chunk");
                return std::nullopt;
            }
            info.format = le16(fmt);
            info.channels = le16(fmt + 2);
            info.sampleRate = le32(fmt + 4);
            info.blockAlign = le16(fmt + 12);
            info.bitsPerSample = le16(fmt + 14);
            // WAVE_FORMAT_EXTENSIBLE: the format is the first two bytes of the subformat GUID.
            if ((info.format == 0xfffe) && (length >= 26)) info.format = le16(fmt + 24);
            hasFormat = true;
        } else if (memcmp(chunk, "data", 4) == 0) {
            info.dataOffset = body;
            info.dataSize = available;
            hasData = true;
        } else if ((memcmp(chunk, "smpl", 4) == 0) && (available >= 36)) {
            uint8_t header[36];
            uint8_t loop[24];
            if ((file->readAt(header, 36, body) == 36) && (le32(header + 28) > 0) && (available >= 60) &&
                (file->readAt(loop, 24, body + 36) == 24)) {
                const uint32_t start = le32(loop + 8);
                const uint32_t last = le32(loop + 12);
                if (last >= start && last != 0xffffffff) info.loop = Loop{start, last + 1, le32(loop + 4)};
            }
        }
        // A chunk of odd size is followed by a pad byte, which its size does not count.
        pos = body + size + (size & 1);
    }

    if (!hasFormat || !hasData) {
        setError(error, hasFormat ? "No data chunk" : "No format chunk");
        return std::nullopt;
    }
    if ((info.channels == 0) || (info.blockAlign == 0)) {
        setError(error, "Invalid format chunk");
        return std::nullopt;
    }
    return info;
}

std::vector<int16_t> PCSX::WAV::readMono16(IO<File> file, const Info& info) {
    std::vector<int16_t> ret;
    const unsigned bytes = info.bitsPerSample / 8;
    const bool isInt = (info.format == 1) && (bytes >= 1) && (bytes <= 4) && ((info.bitsPerSample % 8) == 0);
    const bool isFloat = (info.format == 3) && (info.bitsPerSample == 32);
    if (!isInt && !isFloat) return ret;
    if (info.blockAlign < bytes * info.channels) return ret;
    const uint64_t frames = info.frames();
    std::vector<uint8_t> data(frames * info.blockAlign);
    if (file->readAt(data.data(), data.size(), info.dataOffset) != ssize_t(data.size())) return ret;
    ret.resize(frames);
    for (uint64_t f = 0; f < frames; f++) {
        double sum = 0.0;
        for (unsigned c = 0; c < info.channels; c++) {
            const uint8_t* p = data.data() + f * info.blockAlign + c * bytes;
            double v;
            if (isFloat) {
                float fv;
                uint32_t u = le32(p);
                memcpy(&fv, &u, sizeof(fv));
                v = std::isnan(fv) ? 0.0 : double(fv) * 32768.0;
            } else if (bytes == 1) {
                // 8-bit PCM is unsigned.
                v = (int(p[0]) - 128) * 256.0;
            } else {
                // Keep the top 16 bits, sign extended.
                int32_t s = int32_t(uint32_t(p[bytes - 1]) << 24 | uint32_t(p[bytes - 2]) << 16);
                v = s / 65536.0;
                if (bytes > 2) v += double(p[bytes - 3]) / 256.0;
            }
            sum += v;
        }
        // Infinities of both signs average to NaN.
        const double mono = std::isnan(sum) ? 0.0 : std::round(sum / info.channels);
        ret[f] = int16_t(std::clamp(mono, -32768.0, 32767.0));
    }
    return ret;
}
