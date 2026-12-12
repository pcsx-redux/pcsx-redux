/*
 * Tests for supportpsx/adpcm: the encoder's output measured through ADPCM::Decoder.
 *
 * The decoder is the reference here: the encoder is only as good as what the
 * hardware gets back out of its blocks, so quality is measured on the decoded
 * signal against the source, not on the encoder's own intermediate values.
 */

#include "supportpsx/adpcm.h"

#include <math.h>
#include <stdint.h>

#include <algorithm>
#include <numbers>
#include <vector>

#include "gtest/gtest.h"

namespace {

// Signal to noise ratio of the decoded samples against the source, in dB, over the source's length.
double snr(const std::vector<int16_t>& source, const std::vector<int16_t>& decoded) {
    double signal = 0.0, noise = 0.0;
    for (size_t i = 0; i < source.size(); i++) {
        const double s = source[i];
        const double e = s - decoded[i];
        signal += s * s;
        noise += e * e;
    }
    return 10.0 * log10(signal / std::max(noise, 1e-9));
}

}  // namespace

// Two seconds of a 440 Hz tone at -6 dBFS, 8-bit mono at 18900 Hz. The encoder used to predict from the source
// rather than from what the decoder reconstructs, and to pick 8-bit shifts with the 4-bit rule; this measured
// 69.0 dB. Predicting from the decoder's own history with its integer arithmetic, and picking the largest shift
// the residual fits in a byte for, gives 79.5 dB, on par with psxavenc.
TEST(ADPCM, eightBitMonoToneDecodesAbove76dB) {
    constexpr unsigned c_rate = 18900;
    constexpr unsigned c_length = 2 * c_rate;
    const double amplitude = pow(10.0, -6.0 / 20.0) * 32767.0;
    std::vector<int16_t> source(c_length);
    for (unsigned i = 0; i < c_length; i++) {
        source[i] = static_cast<int16_t>(lrint(amplitude * sin(2.0 * std::numbers::pi * 440.0 * i / c_rate)));
    }
    // A 8-bit mono sound group holds 112 samples; pad the last one with silence.
    std::vector<int16_t> padded = source;
    padded.resize((c_length + 111) / 112 * 112, 0);

    PCSX::ADPCM::Encoder encoder;
    encoder.reset(PCSX::ADPCM::Encoder::Mode::XA);
    PCSX::ADPCM::Decoder decoder;
    std::vector<int16_t> decoded;
    for (size_t i = 0; i < padded.size(); i += 112) {
        uint8_t group[128] = {};
        encoder.processXABlock(padded.data() + i, group, PCSX::ADPCM::Encoder::XAMode::EightBits, 1);
        int16_t samples[112];
        ASSERT_EQ(decoder.decodeXASoundGroup(group, samples, 8, 1), 112u);
        decoded.insert(decoded.end(), samples, samples + 112);
    }

    EXPECT_GE(snr(source, decoded), 76.0);
}
