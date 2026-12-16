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
#include <array>
#include <numbers>
#include <random>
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

// Two seconds of noise-like SPU material at 44100 Hz: twelve sines at random frequencies between 100 Hz and
// 8 kHz, with random phases and 1/sqrt(f) amplitudes, normalised to a -12 dBFS peak. mt19937's raw output is
// specified by the standard, so the signal is the same everywhere.
std::vector<int16_t> spuNoise() {
    constexpr unsigned c_rate = 44100;
    constexpr unsigned c_length = 2 * c_rate;
    std::mt19937 rng(1);
    auto uniform = [&rng](double lo, double hi) { return lo + (hi - lo) * (rng() / 4294967296.0); };
    std::array<std::pair<double, double>, 12> sines;
    for (auto& [frequency, phase] : sines) {
        frequency = uniform(100.0, 8000.0);
        phase = uniform(0.0, 2.0 * std::numbers::pi);
    }
    std::vector<double> raw(c_length);
    double peak = 0.0;
    for (unsigned i = 0; i < c_length; i++) {
        double v = 0.0;
        for (auto& [frequency, phase] : sines) {
            v += sin(2.0 * std::numbers::pi * frequency * i / c_rate + phase) / sqrt(frequency);
        }
        raw[i] = v;
        peak = std::max(peak, fabs(v));
    }
    const double scale = pow(10.0, -12.0 / 20.0) * 32767.0 / peak;
    std::vector<int16_t> source(c_length);
    for (unsigned i = 0; i < c_length; i++) source[i] = static_cast<int16_t>(lrint(raw[i] * scale));
    return source;
}

double spuNoiseSNR() {
    const auto source = spuNoise();
    std::vector<int16_t> padded = source;
    padded.resize((source.size() + 27) / 28 * 28, 0);
    PCSX::ADPCM::Encoder encoder;
    encoder.reset(PCSX::ADPCM::Encoder::Mode::Normal);
    PCSX::ADPCM::Decoder decoder;
    std::vector<int16_t> decoded;
    for (size_t i = 0; i < padded.size(); i += 28) {
        uint8_t block[16];
        encoder.processSPUBlock(padded.data() + i, block, PCSX::ADPCM::Encoder::BlockAttribute::OneShot);
        int16_t samples[28];
        decoder.decodeSPUBlock(block, samples);
        decoded.insert(decoded.end(), samples, samples + 28);
    }
    decoded.resize(source.size());
    return snr(source, decoded);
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

// The encoder used to pick the filter with the smallest peak residual and the shift that peak asks for. On
// noise-like material that measured 37.8 dB here; trying each filter at the peak's shift and its neighbours,
// and keeping the lowest squared error of the decoded unit, gives 39.2 dB.
TEST(ADPCM, spuNoiseDecodesAbove38dB) { EXPECT_GE(spuNoiseSNR(), 38.5); }

// The XA decoder only has filters 0 to 3: a header naming filter 4 is decoded as filter 0. The 4-bit search
// encodes each unit with every filter and kept the lowest weighted error, but an exact fit weighs zero however
// heavily filter 4 is penalised. This unit follows filter 4's own recurrence, so it fits exactly with it: the
// encoder wrote header 0x48, and the unit decoded as 64 followed by silence.
TEST(ADPCM, fourBitXANeverNamesFilter4) {
    std::vector<int16_t> source(224, 0);
    int32_t prev = 0, cur = 64;
    source[0] = cur;
    for (unsigned i = 1; i < 28; i++) {
        const int32_t next = (122 * cur - 60 * prev + 32) >> 6;
        prev = cur;
        cur = next;
        source[i] = next;
    }

    PCSX::ADPCM::Encoder encoder;
    encoder.reset(PCSX::ADPCM::Encoder::Mode::XA);
    uint8_t group[128] = {};
    encoder.processXABlock(source.data(), group, PCSX::ADPCM::Encoder::XAMode::FourBits, 1);
    for (unsigned i = 0; i < 16; i++) EXPECT_LT(group[i] >> 4, 4) << "header byte " << i;

    PCSX::ADPCM::Decoder decoder;
    int16_t decoded[224];
    ASSERT_EQ(decoder.decodeXASoundGroup(group, decoded, 4, 1), 224u);
    int worst = 0;
    for (unsigned i = 0; i < 28; i++) worst = std::max(worst, abs(source[i] - decoded[i]));
    EXPECT_LE(worst, 8);
}
