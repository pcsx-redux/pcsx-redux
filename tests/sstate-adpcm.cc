/*
 * A voice parked at AdpcmDecoder::kStopped must come back stopped from a save
 * state, whatever address sound RAM happens to live at.
 */

#include <stdint.h>

#include "gtest/gtest.h"
#include <algorithm>
#include <vector>

#include "spu/adpcm.h"

namespace {

using PCSX::SPU::AdpcmDecoder;

// saveTo and loadFrom only do pointer arithmetic against the base, so it never
// needs to point at real memory. Pick one above 4 GiB, like a 64-bit heap. Its
// low 32 bits must not be zero: an old state then stored kStopped as -1, which
// can't be told apart from a null cursor.
uint8_t *const kHighBase = reinterpret_cast<uint8_t *>(uintptr_t(0x78351234a000ull));

struct Fields {
    PCSX::Protobuf::Int32 h1, h2, start, curr, loop, pos;
    PCSX::Protobuf::Int32 sb[AdpcmDecoder::kSavedSlots];
};

void save(const AdpcmDecoder &d, Fields &f, uint8_t *base) {
    d.saveTo(f.h1, f.h2, f.start, f.curr, f.loop, base, f.sb, f.pos);
}

void load(AdpcmDecoder &d, const Fields &f, uint8_t *base) {
    d.loadFrom(f.h1, f.h2, f.start, f.curr, f.loop, base, f.sb, f.pos);
}

}  // namespace

TEST(SaveStateAdpcm, StoppedCursorRoundTrips) {
    AdpcmDecoder saved;
    saved.setStart(kHighBase + 0x1000);
    saved.setCurr(AdpcmDecoder::kStopped);
    saved.setLoop(nullptr);
    Fields f;
    save(saved, f, kHighBase);

    AdpcmDecoder loaded;
    load(loaded, f, kHighBase);
    EXPECT_TRUE(loaded.stopped());
    EXPECT_EQ(loaded.start(), kHighBase + 0x1000);
    EXPECT_EQ(loaded.loop(), nullptr);
}

TEST(SaveStateAdpcm, ValidCursorRoundTrips) {
    AdpcmDecoder saved;
    saved.setCurr(kHighBase + AdpcmDecoder::kRamSize - 16);
    Fields f;
    save(saved, f, kHighBase);

    AdpcmDecoder loaded;
    load(loaded, f, kHighBase);
    EXPECT_FALSE(loaded.stopped());
    EXPECT_EQ(loaded.curr(), kHighBase + AdpcmDecoder::kRamSize - 16);
}

// States written before kStoppedOffset stored kStopped as a truncated pointer
// difference. Those must load as stopped, not as a wild pointer.
TEST(SaveStateAdpcm, LegacyStoppedCursorLoadsStopped) {
    Fields f;
    AdpcmDecoder blank;
    save(blank, f, kHighBase);
    f.curr.value = int32_t(uint32_t(uintptr_t(AdpcmDecoder::kStopped) - uintptr_t(kHighBase)));

    AdpcmDecoder loaded;
    load(loaded, f, kHighBase);
    EXPECT_TRUE(loaded.stopped());
}

// States used to hold the whole block being played and how much of it is taken. The samples still to
// come go on where they were, up to the ones the SPU would have read by then.
TEST(SaveStateAdpcm, WholeBlocksLoadAsWhatTheSPUHasRead) {
    for (int taken = 0; taken <= 28; taken++) {
        SCOPED_TRACE(taken);
        Fields f;
        AdpcmDecoder blank;
        save(blank, f, kHighBase);
        for (auto &slot : f.sb) slot.value = 0;
        for (int i = 0; i < 28; i++) f.sb[i].value = 100 + i;
        f.pos.value = taken;
        f.curr.value = 0x1010;
        AdpcmDecoder loaded;
        load(loaded, f, kHighBase);
        const int groups = std::min(taken / 4 + 2, 7);
        EXPECT_EQ(loaded.queued(), groups * 4 - taken);
        EXPECT_EQ(loaded.block(), groups == 7 ? nullptr : kHighBase + 0x1000);
        for (int i = taken; i < groups * 4; i++) EXPECT_EQ(loaded.takeSample(), 100 + i);
        EXPECT_EQ(loaded.curr(), kHighBase + 0x1010);
    }
}

TEST(SaveStateAdpcm, TheRingRoundTrips) {
    std::vector<uint8_t> ram(AdpcmDecoder::kRamSize);
    for (size_t i = 0x1000; i < 0x1100; i++) ram[i] = (i & 15) > 1 ? i * 7 : 0;
    AdpcmDecoder decoder;
    decoder.setStart(ram.data() + 0x1000);
    decoder.setLoop(ram.data());
    decoder.keyOn();
    for (int n = 0; n < 100; n++) {
        if (decoder.wantsGroup(0)) decoder.readGroup(ram.data(), false);
        decoder.takeSample();
        Fields f;
        save(decoder, f, ram.data());
        AdpcmDecoder copy, original = decoder;
        load(copy, f, ram.data());
        for (int i = 0; i < 40; i++) {
            ASSERT_EQ(copy.wantsGroup(0), original.wantsGroup(0));
            if (copy.wantsGroup(0)) {
                copy.readGroup(ram.data(), false);
                original.readGroup(ram.data(), false);
            }
            ASSERT_EQ(copy.takeSample(), original.takeSample()) << n << " " << i;
        }
    }
}
