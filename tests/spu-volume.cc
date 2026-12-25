/*
 * Tests for the SPU voice volume sweep's lazy CPU-side reader.
 *
 * The reader jumps over the gap between two accesses in one call. It has to
 * land on the same level as the SPU thread's track, which steps once per
 * sample, however long the gap: the slowest sweep rate steps every 1 << 20
 * samples, so a gap of several of those must still count every step.
 */

#include <stdint.h>

#include <vector>

#include "gtest/gtest.h"
#include "spu/volume.h"

namespace {

struct Case {
    int16_t start;  // fixed-mode value written first, to set the starting level
    uint16_t sweep;
};

constexpr Case c_cases[] = {
    {0, 0x807c},                       // linear increase, shift 31 step 0: one step per 32768 samples
    {0, 0x8000 | (20 << 2)},           // linear increase
    {0, 0xc000 | (14 << 2) | 1},       // exponential increase, crosses the knee
    {0x3fff, 0xe000 | (13 << 2) | 2},  // exponential decrease from the top
    {0x3fff, 0xa000 | (16 << 2)},      // linear decrease
    {0, 0x9000 | (12 << 2)},           // linear increase, negative phase
    {0x4001, 0xf000 | (15 << 2)},      // exponential decrease from a negative level
};

}  // namespace

TEST(SPUVoiceVolume, readerMatchesPerSampleSteppingAcrossLongGaps) {
    constexpr uint64_t c_end = (9u << 20) + 12345;
    for (const auto& c : c_cases) {
        PCSX::SPU::VoiceVolume once, every, mix;
        for (auto* v : {&once, &every}) {
            v->setLeft(c.start, 0);
            v->setLeft(static_cast<int16_t>(c.sweep), 1);
        }
        // A fixed level counts from the next sample on.
        mix.applyLeft(c.start);
        mix.step(1);
        mix.applyLeft(static_cast<int16_t>(c.sweep));
        uint16_t first = every.currentLeft(1);
        bool moved = false;
        for (uint64_t n = 2; n <= c_end; n++) {
            mix.step(n);
            const uint16_t v = every.currentLeft(n);
            if (v != first) moved = true;
            ASSERT_EQ(static_cast<int16_t>(v) >> 1, mix.left()) << "sweep " << std::hex << c.sweep << " sample " << n;
        }
        EXPECT_TRUE(moved) << "sweep " << std::hex << c.sweep << " never moved, the case tests nothing";
        EXPECT_EQ(once.currentLeft(c_end), every.currentLeft(c_end)) << "sweep " << std::hex << c.sweep;
    }
}

// Above 6000h an exponential increase steps a quarter as often, but at most every 32768 samples. At
// shifts 30 and 31 the slower rate overflows, and it steps every 32 and 64 (SCPH-1001, 5501, 7001).
TEST(SPUVoiceVolume, slowestExponentialSweepsOverflowPastTheKnee) {
    static constexpr struct {
        int rate;
        int samples;
        int rise;
    } c_sweeps[] = {{0x74, 65536, 2 * 7}, {0x78, 320, 10 * 7}, {0x7b, 320, 10 * 4}, {0x7c, 640, 10 * 7}};
    for (const auto& c : c_sweeps) {
        PCSX::SPU::VoiceVolume volume;
        volume.applyLeft(0x3800);
        volume.step(0);
        volume.applyLeft(static_cast<int16_t>(0xc000 | c.rate));
        for (int n = 1; n <= c.samples; n++) volume.step(n);
        EXPECT_EQ(volume.leftLevel(), 0x7000 + c.rise) << c.rate;
    }
}

// The levels a sweep goes through, as SCPH-1001, 5501 and 7001 do. A linear decrease may go past zero, and is
// back there one sample later, whatever the rate.
TEST(SPUVoiceVolume, sweepsGoThroughTheLevelsOfAConsole) {
    static const struct {
        int start;
        uint16_t raw;
        std::vector<int> levels;
    } c_sweeps[] = {
        {0x2222, 0xa000, {-7646, 0}},
        {0x5ffe, 0xa000, {8190, -8194, 0}},
        {0x0032, 0xa03a, {0x2c, 0x26, 0x20, 0x1a, 0x14, 0x0e, 0x08, 0x02, -4, 0}},
        {-0x2222, 0xa03a, {0}},
        {-0x2222, 0xb000, {5598, 0}},
        {-0x8000, 0xb000, {-18432, -4096, 10240, 0}},
        {-0x0032, 0xb042, {-45, -40, -35, -30, -25, -20, -15, -10, -5, 0}},
        {-0x8000, 0xc003, {-30720, -28672, -26624, -24576, -16384, -8192, 0, 8192, 16384, 24576, 26624, 28672, 30720}},
        {0, 0xd006, {-6144, -12288, -18432, -24576, -30720, -32256, -32768}},
        {0x7ffe, 0xd000, {28670, 24574, 8190, -8194, -24578, -28674, -32768}},
        {0x2222, 0xf000, {4369, 2184, 1092, 546, 273, 136, 68, 34, 17, 8, 4, 2, 1}},
        {-0x2222, 0xe000, {0}},
        // A rate of all ones never steps, and still ends past zero.
        {-0x2222, 0xa07f, {0}},
        {0x2222, 0xb07f, {0}},
        {-0x2222, 0xe07f, {0}},
    };
    for (const auto& c : c_sweeps) {
        SCOPED_TRACE(::testing::Message() << std::hex << c.raw << " from " << c.start);
        PCSX::SPU::VoiceVolume volume, reader;
        volume.applyLeft((c.start >> 1) & 0x7fff);
        volume.step(1);
        volume.applyLeft(static_cast<int16_t>(c.raw));
        reader.setLeft((c.start >> 1) & 0x7fff, 0);
        reader.setLeft(static_cast<int16_t>(c.raw), 1);
        std::vector<int> seen;
        std::vector<uint64_t> at;
        int last = c.start;
        for (uint64_t n = 2; n < 1000 && seen.size() < c.levels.size(); n++) {
            volume.step(n);
            EXPECT_EQ(static_cast<int16_t>(reader.currentLeft(n)), volume.leftLevel()) << n;
            if (volume.leftLevel() == last) continue;
            seen.push_back(last = volume.leftLevel());
            at.push_back(n);
        }
        EXPECT_EQ(seen, c.levels);
        const size_t count = seen.size();
        if (count > 1 && seen[count - 1] == 0 && (seen[count - 2] < 0) != (c.start < 0)) {
            EXPECT_EQ(at[count - 1], at[count - 2] + 1);
        }
    }
}
