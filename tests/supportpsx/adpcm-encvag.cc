/*
 * Pins the SPU-ADPCM encoder's default output to Sony's original encoder, and
 * the opt-in carry compensation to the case it exists for.
 *
 * The expected hashes are FNV-1a 64 over the bytes ENCVAG.DLL (Psy-Q SDK 4.4)
 * produces for the same signals with EncVagInit(mode), EncVag(..., ENC_VAG_1_SHOT)
 * per 28-sample block, then EncVagFin. The signals are integer-only so they are
 * identical on every host.
 */

#include <math.h>
#include <stdint.h>
#include <stdlib.h>

#include <algorithm>
#include <numbers>
#include <span>
#include <vector>

#include "gtest/gtest.h"
#include "supportpsx/adpcm.h"

namespace {

using Encoder = PCSX::ADPCM::Encoder;

std::vector<int16_t> signal(unsigned which) {
    std::vector<int16_t> v(28 * 200);
    uint32_t s = 0x12345678;
    for (size_t i = 0; i < v.size(); i++) {
        switch (which) {
            case 0:
                v[i] = 32767;
                break;
            case 1:
                v[i] = -32768;
                break;
            case 2:
                s = s * 1664525u + 1013904223u;
                v[i] = static_cast<int16_t>((static_cast<int32_t>(s >> 16) - 32768) / 2);
                break;
            case 3: {
                const int p = static_cast<int>(i % 200);
                v[i] = static_cast<int16_t>((p < 100 ? p : 200 - p) * 600 - 30000);
                break;
            }
        }
    }
    return v;
}

uint64_t encode(std::span<const int16_t> pcm, Encoder::Mode mode) {
    Encoder encoder;
    encoder.reset(mode);
    uint64_t hash = 0xcbf29ce484222325ull;
    auto add = [&hash](const uint8_t* block) {
        for (unsigned i = 0; i < 16; i++) {
            hash ^= block[i];
            hash *= 0x100000001b3ull;
        }
    };
    uint8_t block[16];
    for (size_t b = 0; b < pcm.size() / 28; b++) {
        encoder.processSPUBlock(pcm.data() + b * 28, block, Encoder::BlockAttribute::OneShot);
        add(block);
    }
    encoder.finishSPU(block);
    add(block);
    return hash;
}

constexpr Encoder::Mode c_modes[4] = {Encoder::Mode::Normal, Encoder::Mode::High, Encoder::Mode::Low,
                                      Encoder::Mode::FourBits};

// Rows are the signals above (constant 32767, constant -32768, noise, triangle), columns the modes.
constexpr uint64_t c_encvag[4][4] = {
    {0x8ceaedaa7ee19717ull, 0x7686ae7bf2588475ull, 0x03340596196a3f7aull, 0xbb6e2bbb6a9e113cull},
    {0xf95fa18fbdb2cbb8ull, 0x7722c3a367ad4429ull, 0xca6582fe9b17fa6full, 0x1a648e3469cd2e6cull},
    {0x740e5b2a51bc069aull, 0x740e5b2a51bc069aull, 0x740e5b2a51bc069aull, 0x1fb1b06901944281ull},
    {0x64ea6e88fd8c916bull, 0xb2ae6ad66f765bc4ull, 0x63258ff354e3be50ull, 0xe0b274e246e18d6cull},
};

}  // namespace

TEST(ADPCMEncVag, DefaultMatchesSonyEncoder) {
    for (unsigned s = 0; s < 4; s++) {
        const auto pcm = signal(s);
        for (unsigned m = 0; m < 4; m++) {
            EXPECT_EQ(encode(pcm, c_modes[m]), c_encvag[s][m]) << "signal " << s << ", mode " << m;
        }
    }
}

// The stimulus measured on hardware (see setCarryCompensation): a silent block, then a 1500 Hz sine at
// amplitude 20000 with every fourth block forced to filter 0. Returns the largest decoded error.
static int forcedFilter0Error(bool compensate) {
    Encoder encoder;
    encoder.reset();
    encoder.setCarryCompensation(compensate);
    PCSX::ADPCM::Decoder decoder;
    decoder.reset();
    int worst = 0;
    for (int b = 0; b < 17; b++) {
        int16_t in[28], out[28];
        uint8_t block[16];
        for (int i = 0; i < 28; i++) {
            const int n = (b - 1) * 28 + i;
            in[i] =
                b == 0 ? 0 : static_cast<int16_t>(lrint(20000.0 * sin(2.0 * std::numbers::pi * 1500.0 * n / 44100.0)));
        }
        encoder.processSPUBlock(in, block, Encoder::BlockAttribute::OneShot, b > 0 && (b - 1) % 4 == 3);
        decoder.decodeSPUBlock(block, out);
        for (int i = 0; i < 28; i++) worst = std::max(worst, abs(out[i] - in[i]));
    }
    return worst;
}

TEST(ADPCMEncVag, CarryCompensationAvoidsTheClipAfterAForcedFilter0Block) {
    EXPECT_GT(forcedFilter0Error(false), 10000);
    EXPECT_LT(forcedFilter0Error(true), 2100);
}
