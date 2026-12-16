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

// A save state taken in the middle of a card read from a docked PocketStation, through
// SaveStates::save() and SaveStates::load(), lets the read finish as if nothing happened: the SIO0
// registers and the PocketStation slot (device blob, select and catch-up state) come back together.
// Every byte goes through the SIO registers into the device's COM port, with OpenPSK as the
// kernel. Build it with `make -C src/pocketstation/openpsk`, or point PCSX_POCKETSTATION_KERNEL at
// another 16 KiB image; without one the tests are skipped.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/arguments.h"
#include "core/commandline.h"
#include "core/gpu.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/sio.h"
#include "core/sstate.h"
#include "core/system.h"
#include "gtest/gtest.h"
#include "pocketstation/pocketstation.h"

namespace {

constexpr size_t c_sector = 128;
constexpr size_t c_cardSize = 1024 * c_sector;
// PSX cycles per byte, about one byte time at the BIOS's 250 kHz card clock.
constexpr uint64_t c_byteCycles = 1100;
// Bytes of a read clocked out before the save: past the address echo, in the middle of the data.
constexpr size_t c_splitAt = 80;
constexpr size_t c_readLength = 142;

const char* const c_argv[] = {"pcsx-redux", "-testmode"};

class TestSystem final : public PCSX::System {
  public:
    TestSystem() : m_commandLine(2, c_argv), m_args(m_commandLine) {}
    void softReset() override {}
    void hardReset() override {}
    void biosPutc(int) override {}
    const PCSX::Arguments& getArgs() const override { return m_args; }
    void printf(std::string&&) override {}
    void log(PCSX::LogClass, std::string&&) override {}
    void message(std::string&&) override {}
    void luaMessage(const std::string&, bool) override {}
    void update(bool) override {}
    void close() override {}
    void purgeAllEvents() override {}
    void testQuit(int) override {}

  private:
    PCSX::CommandLine m_commandLine;
    PCSX::Arguments m_args;
};

std::filesystem::path findKernel() {
    if (const char* env = std::getenv("PCSX_POCKETSTATION_KERNEL")) return env;
    std::filesystem::path dir = std::filesystem::current_path();
    while (true) {
        auto maybe = dir / "src" / "pocketstation" / "openpsk" / "openpsk.bin";
        if (std::filesystem::exists(maybe)) return maybe;
        if (!dir.has_parent_path() || dir.parent_path() == dir) return {};
        dir = dir.parent_path();
    }
}

std::vector<uint8_t> pattern(uint8_t seed, size_t size) {
    std::vector<uint8_t> v(size);
    uint32_t x = 0x12345678u ^ seed;
    for (auto& b : v) {
        x = x * 1103515245u + 12345u;
        b = uint8_t(x >> 16);
    }
    return v;
}

std::vector<uint8_t> readCommand(unsigned sector) {
    std::vector<uint8_t> tx = {0x81, 0x52, 0x00, 0x00, uint8_t(sector >> 8), uint8_t(sector)};
    tx.resize(c_readLength, 0x00);
    return tx;
}

// Index of the first data byte of a read reply, located from the 5Dh + address echo; 0 if absent.
size_t dataStart(const std::vector<uint8_t>& rx, unsigned sector) {
    for (size_t i = 6; i + 3 <= rx.size(); i++) {
        if (rx[i] == 0x5d && rx[i + 1] == uint8_t(sector >> 8) && rx[i + 2] == uint8_t(sector)) return i + 3;
    }
    return 0;
}

// The 128 data bytes of a complete read reply, or nothing.
std::vector<uint8_t> dataOf(const std::vector<uint8_t>& rx, unsigned sector) {
    const size_t start = dataStart(rx, sector);
    if (!start || start + c_sector > rx.size()) return {};
    return {rx.begin() + start, rx.begin() + start + c_sector};
}

std::vector<uint8_t> concat(std::vector<uint8_t> a, const std::vector<uint8_t>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

std::string hex(const std::vector<uint8_t>& v) {
    std::string s;
    char buf[4];
    for (uint8_t b : v) {
        snprintf(buf, sizeof(buf), "%02X ", b);
        s += buf;
    }
    return s;
}

class PocketStationSaveState : public ::testing::Test {
  protected:
    void SetUp() override {
        m_kernel = findKernel();
        if (m_kernel.empty()) GTEST_SKIP() << "no PocketStation kernel image; build src/pocketstation/openpsk";
        std::error_code ec;
        ASSERT_EQ(std::filesystem::file_size(m_kernel, ec), 16384u) << m_kernel << " is not a 16 KiB kernel image";
        m_dir = std::filesystem::temp_directory_path() /
                ("pcsx-redux-psk-sstate-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "-" +
                 ::testing::UnitTest::GetInstance()->current_test_info()->name());
        // A run that died before TearDown leaves its directory behind; start from an empty one.
        std::filesystem::remove_all(m_dir, ec);
        std::filesystem::create_directories(m_dir);
        m_cardPath = m_dir / "card.mcd";
        m_initial = pattern(1, c_cardSize);
        {
            std::ofstream out(m_cardPath, std::ios::binary);
            out.write(reinterpret_cast<const char*>(m_initial.data()), m_initial.size());
        }

        m_oldSystem = PCSX::g_system;
        m_oldEmulator = PCSX::g_emulator;
        PCSX::g_system = &m_system;
        // Torn down by hand in TearDown: the destructor closes a Lua state this fixture never opens.
        m_emulator = new PCSX::Emulator();
        PCSX::g_emulator = m_emulator;
        auto& settings = m_emulator->settings;
        settings.get<PCSX::Emulator::SettingDynarec>().value = false;
        settings.get<PCSX::Emulator::SettingMcd1>().value = m_cardPath.u8string();
        settings.get<PCSX::Emulator::SettingMcd2>().value = (m_dir / "card2.mcd").u8string();
        settings.get<PCSX::Emulator::SettingMcd1Pocketstation>().value = true;
        settings.get<PCSX::Emulator::SettingPocketstationBios>().value = m_kernel;
        ASSERT_NE(m_emulator->m_mem->init(), -1);
        ASSERT_TRUE(PCSX::R3000Acpu::psxInit());
        // SaveStates::save() and load() serialize the GPU as well.
        m_emulator->m_gpu = PCSX::GPU::getSoft();
        ASSERT_EQ(m_emulator->m_gpu->init(nullptr), 0);
        m_emulator->m_cpu->m_regs.cycle = 0;
        m_sio = m_emulator->m_sio.get();
        m_sio->loadMcds(m_cardPath.u8string(), (m_dir / "card2.mcd").u8string());
        m_sio->togglePocketstationMode();
        m_card = m_sio->getMemoryCard(0);
        ASSERT_NE(m_card->getPocketstation(), nullptr);

        // Boot for a second; the device docks itself once its kernel arms the dock interrupt.
        run(33868800);
        ASSERT_TRUE(m_card->isPocketstationDocked());
    }

    void TearDown() override {
        if (m_emulator) {
            m_card = nullptr;
            m_emulator->m_sio->getMemoryCard(0)->disablePocketstation();
            if (m_emulator->m_gpu) m_emulator->m_gpu->shutdown();
            PCSX::g_emulator = m_oldEmulator;
            PCSX::g_system = m_oldSystem;
        }
        std::error_code ec;
        if (!m_dir.empty()) std::filesystem::remove_all(m_dir, ec);
    }

    // Advance the R3000A clock and let the SIO clock the device by as much, as branchTest does.
    void run(uint64_t cycles) {
        constexpr uint64_t step = 10000;
        while (cycles) {
            const uint64_t n = std::min(cycles, step);
            m_emulator->m_cpu->m_regs.cycle += n;
            m_sio->stepPocketstation();
            cycles -= n;
        }
    }

    // A card transaction on port 1 in pieces: /SEL, bytes through the SIO data register, /SEL off.
    void select() {
        m_sio->writeCtrl16(0x0007);  // TX enable, /SEL, RX enable, port 1
        run(2000);
    }
    std::vector<uint8_t> exchange(const std::vector<uint8_t>& tx, size_t from, size_t to) {
        std::vector<uint8_t> rx;
        for (size_t i = from; i < to; i++) {
            m_sio->write8(tx[i]);
            rx.push_back(m_sio->read8());
            run(c_byteCycles);
        }
        return rx;
    }
    void release() {
        m_sio->writeCtrl16(0x0000);
        run(100000);
    }

    std::vector<uint8_t> readSector(unsigned sector, std::vector<uint8_t>* raw) {
        const auto tx = readCommand(sector);
        select();
        *raw = exchange(tx, 0, tx.size());
        release();
        return dataOf(*raw, sector);
    }

    // Start a read of `sector`, stop after c_splitAt bytes with /SEL still held, and save the state
    // there. Returns the bytes clocked out so far.
    std::vector<uint8_t> startReadAndSave(unsigned sector, std::string* state) {
        const auto tx = readCommand(sector);
        select();
        auto head = exchange(tx, 0, c_splitAt);
        const size_t start = dataStart(head, sector);
        EXPECT_NE(start, 0u) << "no address echo before the save point: " << hex(head);
        EXPECT_LT(start, c_splitAt) << "save point is not inside the data: " << hex(head);
        *state = PCSX::SaveStates::save();
        return head;
    }

    // Clock out the rest of the read started by startReadAndSave(), and release /SEL.
    std::vector<uint8_t> finishRead(unsigned sector) {
        const auto tx = readCommand(sector);
        auto tail = exchange(tx, c_splitAt, tx.size());
        release();
        return tail;
    }

    const uint8_t* cardSector(unsigned sector) {
        return reinterpret_cast<const uint8_t*>(m_sio->getMcdData(1)) + sector * c_sector;
    }
    const uint8_t* flashSector(unsigned sector) { return m_card->getPocketstation()->flashData() + sector * c_sector; }
    std::vector<uint8_t> initialSector(unsigned sector) {
        return {m_initial.begin() + sector * c_sector, m_initial.begin() + (sector + 1) * c_sector};
    }

    TestSystem m_system;
    PCSX::System* m_oldSystem = nullptr;
    PCSX::Emulator* m_oldEmulator = nullptr;
    PCSX::Emulator* m_emulator = nullptr;
    PCSX::SIO* m_sio = nullptr;
    PCSX::MemoryCard* m_card = nullptr;
    std::filesystem::path m_kernel, m_dir, m_cardPath;
    std::vector<uint8_t> m_initial;
};

}  // namespace

// Save mid-read and finish the read to get the reference tail; then load the state and finish the
// same read again. The tails match byte for byte and both complete reads carry the card's sector.
// Finishing the first read releases /SEL, so at the load the live device is idle and deselected:
// only the restored state puts it back in the middle of the command.
TEST_F(PocketStationSaveState, MidReadRoundTrip) {
    constexpr unsigned sector = 7;
    std::string state;
    const auto head = startReadAndSave(sector, &state);
    ASSERT_FALSE(state.empty());

    const auto tailA = finishRead(sector);
    const auto readA = concat(head, tailA);
    ASSERT_EQ(dataOf(readA, sector), initialSector(sector)) << "read without a load: " << hex(readA);

    ASSERT_TRUE(PCSX::SaveStates::load(state));
    const auto tailB = finishRead(sector);
    const auto readB = concat(head, tailB);
    EXPECT_EQ(tailB, tailA) << "after the load: " << hex(tailB) << "\nwithout it: " << hex(tailA);
    EXPECT_EQ(dataOf(readB, sector), initialSector(sector)) << "read across the load: " << hex(readB);

    // A fresh full read of the same sector after the restored transfer returns the card's bytes.
    std::vector<uint8_t> raw;
    EXPECT_EQ(readSector(sector, &raw), initialSector(sector)) << hex(raw);
}

// Save mid-read, then edit the card image on the host before the load. A load does not roll back
// the card image (memorycard.cc, loadPocketstationState), but the device's flash is part of the
// state, so the read in flight finishes from the flash the state carried: the same tail as without
// the edit, consistent with the half sector the host received before the save. The card image keeps
// the edit, and the next read sees it, as with any host-side edit.
TEST_F(PocketStationSaveState, MidReadCardEditAfterSave) {
    constexpr unsigned sector = 11;
    std::string state;
    const auto head = startReadAndSave(sector, &state);
    ASSERT_FALSE(state.empty());

    const auto tailA = finishRead(sector);
    ASSERT_EQ(dataOf(concat(head, tailA), sector), initialSector(sector)) << hex(concat(head, tailA));

    const auto edit = pattern(4, c_sector);
    ASSERT_NE(edit, initialSector(sector));
    memcpy(m_sio->getMcdData(1) + sector * c_sector, edit.data(), c_sector);

    ASSERT_TRUE(PCSX::SaveStates::load(state));
    const auto tailB = finishRead(sector);
    const auto readB = concat(head, tailB);
    EXPECT_EQ(tailB, tailA) << "after the load: " << hex(tailB) << "\nwithout it: " << hex(tailA);
    EXPECT_EQ(dataOf(readB, sector), initialSector(sector)) << "read across the load: " << hex(readB);

    EXPECT_EQ(memcmp(cardSector(sector), edit.data(), c_sector), 0) << "the load rolled back the card image";
    std::vector<uint8_t> raw;
    EXPECT_EQ(readSector(sector, &raw), edit) << "the next read did not see the edit: " << hex(raw);
    EXPECT_EQ(memcmp(flashSector(sector), edit.data(), c_sector), 0);
}
