/***************************************************************************
 *   Copyright (C) 2023 PCSX-Redux authors                                 *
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

#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/hwevents.h"
#include "core/psxemulator.h"
#include "support/eventbus.h"
#include "support/polyfills.h"
#include "support/sharedmem.h"

#if defined(__BIGENDIAN__)

#define SWAP_LE16(v) ((((v) & 0xff00) >> 8) | (((v) & 0xff) << 8))
#define SWAP_LE32(v) \
    ((((v) & 0xff000000ul) >> 24) | (((v) & 0xff0000ul) >> 8) | (((v) & 0xff00ul) << 8) | (((v) & 0xfful) << 24))
#define SWAP_LEu16(v) SWAP_LE16((uint16_t)(v))
#define SWAP_LEu32(v) SWAP_LE32((uint32_t)(v))

#else

#define SWAP_LE16(b) (b)
#define SWAP_LE32(b) (b)
#define SWAP_LEu16(b) (b)
#define SWAP_LEu32(b) (b)

#endif

namespace PCSX {

enum class MsanStatus {
    UNUSABLE,       // memory that hasn't been allocated or has been freed
    UNINITIALIZED,  // allocated memory that has never been written to, has undefined contents
    OK              // free to use
};

class Memory {
  public:
    Memory();
    int init();
    void reset();
    void shutdown();

    // Returns whether any RAM address reads other memory than before.
    bool setLuts();

    // Preserved is the emulator's read of the bytes SWL and SWR keep. It is a data read which, like the
    // stores, leaves the scratchpad alone in data cache mode.
    // Guest is a load of the guest, which can raise a data bus error. So can the other accesses with guest set, see
    // takeBusError.
    enum class ReadType { Data, Instr, Preserved, Guest };

    uint8_t read8(uint32_t address, bool guest = false);
    uint16_t read16(uint32_t address, bool guest = false);
    uint32_t read32(uint32_t address, ReadType = ReadType::Data);
    void write8(uint32_t address, uint32_t value, bool guest = false);
    void write16(uint32_t address, uint32_t value, bool guest = false);
    void write32(uint32_t address, uint32_t value, bool guest = false);
    // Aligned 32-bit accesses for LWL/LWR/SWL/SWR, which only consume or overwrite some bytes of the
    // word. Msan only checks the bytes set in byteMask (bit n = byte n of the word at address).
    // These are the guest's own accesses, but for a read with no byte set.
    uint32_t read32Masked(uint32_t address, uint32_t byteMask);
    uint32_t read32Preserved(uint32_t address);
    // The word SWL and SWR merge with, for a CPU which then stores the result with write32Masked
    uint32_t read32ForMerge(uint32_t address);
    void write32Masked(uint32_t address, uint32_t value, uint32_t byteMask);
    // FFFE0130h
    void writeBIU(uint32_t value);
    // Bytes of the aligned word touched by LWL/SWL and LWR/SWR, for the unaligned address
    static constexpr uint32_t leftByteMask(uint32_t address) { return (2 << (address & 3)) - 1; }
    static constexpr uint32_t rightByteMask(uint32_t address) { return (0xf << (address & 3)) & 0xf; }
    const void *pointerRead(uint32_t address);
    const void *pointerWrite(uint32_t address, int size);

    static constexpr uint16_t ISTAT = 0x1070;
    static constexpr uint16_t IMASK = 0x1074;

    static constexpr uint16_t DMA_BASE = 0x1080;
    static constexpr uint16_t DMA_MADR = 0;
    static constexpr uint16_t DMA_BCR = 4;
    static constexpr uint16_t DMA_CHCR = 8;
    static constexpr uint16_t DMA_PCR = 0x10f0;
    static constexpr uint16_t DMA_ICR = 0x10f4;

    void initMsan(bool reset);
    inline bool msanInitialized() const { return m_msanRAM != nullptr; }
    uint32_t msanAlloc(uint32_t size);
    void msanFree(uint32_t ptr);
    uint32_t msanRealloc(uint32_t ptr, uint32_t size);
    uint32_t msanSetChainPtr(uint32_t headerAddr, uint32_t ptrToNext, uint32_t size);
    uint32_t msanGetChainPtr(uint32_t addr) const;

    template <uint32_t length>
    MsanStatus msanGetStatus(uint32_t addr) const {
        return msanGetStatus(addr, (1 << length) - 1);
    }

    // byteMask selects which of the bytes starting at addr are checked, bit n = byte n
    MsanStatus msanGetStatus(uint32_t addr, uint32_t byteMask) const {
        uint32_t bitmapIndex = (addr - c_msanStart) / 8;
        uint32_t bitmask = byteMask << addr % 8;
        MsanStatus bestCase = MsanStatus::OK;
        if (uint32_t nextBitmask = bitmask >> 8) [[unlikely]] {
            if ((m_msanInitializedBitmap[bitmapIndex + 1] & nextBitmask) != nextBitmask) {
                if ((m_msanUsableBitmap[bitmapIndex + 1] & nextBitmask) != nextBitmask) {
                    return MsanStatus::UNUSABLE;
                }
                bestCase = MsanStatus::UNINITIALIZED;
            }
            bitmask &= 0xff;
        }
        if ((m_msanInitializedBitmap[bitmapIndex] & bitmask) != bitmask) [[unlikely]] {
            if ((m_msanUsableBitmap[bitmapIndex] & bitmask) != bitmask) {
                return MsanStatus::UNUSABLE;
            }
            return MsanStatus::UNINITIALIZED;
        }
        return bestCase;
    }

    // if the write is valid, marks the address as initialized, otherwise returns false
    template <uint32_t length>
    bool msanValidateWrite(uint32_t addr) {
        return msanValidateWrite(addr, (1 << length) - 1);
    }

    bool msanValidateWrite(uint32_t addr, uint32_t byteMask) {
        uint32_t bitmapIndex = (addr - c_msanStart) / 8;
        uint32_t bitmask = byteMask << addr % 8;
        if (uint32_t nextBitmask = bitmask >> 8) [[unlikely]] {
            if ((m_msanUsableBitmap[bitmapIndex + 1] & nextBitmask) != nextBitmask) {
                return false;
            }
            m_msanInitializedBitmap[bitmapIndex + 1] |= nextBitmask;
            bitmask &= 0xff;
        }
        if ((m_msanUsableBitmap[bitmapIndex] & bitmask) != bitmask) [[unlikely]] {
            return false;
        }
        m_msanInitializedBitmap[bitmapIndex] |= bitmask;
        return true;
    }

    void msanDmaWrite(uint32_t addr, uint64_t size) {
        if (!msanInitialized() || !inMsanRange(addr)) return;
        size = std::min<uint64_t>(size, c_msanEnd - addr);
        addr -= c_msanStart;
        for (uint32_t i = 0; i < size; ++i) {
            m_msanInitializedBitmap[(addr + i) / 8] |= 1 << ((addr + i) % 8);
        }
    }

    static inline bool inMsanRange(uint32_t addr) { return addr >= c_msanStart && addr < c_msanEnd; }

    // Raises a channel's interrupt. Its enable bit alone sets the flag; the master enable, bit 23, only
    // feeds bit 31 and the IRQ (SCPH-1000, 5501 and 7001, nugget tests/dma/edges).
    template <unsigned n>
    void dmaSetFlag() {
        uint32_t icr = readHardwareRegister<DMA_ICR>();
        if ((icr & (1 << (16 + n))) == 0) return;
        const bool raise = (icr & 0x80800000) == 0x00800000;
        icr |= 1 << (24 + n);
        if (raise) icr |= 0x80000000;
        writeHardwareRegister<DMA_ICR>(icr);
        if (raise) setIRQ(8);
    }

    // The channel's transfer is over.
    template <unsigned n>
    void dmaInterrupt() {
        uint32_t icr = readHardwareRegister<DMA_ICR>();
        auto &events = *g_emulator->m_hwEvents;
        if (events.armed(HWEvents::Source::DMA)) [[unlikely]] {
            events.record(HWEvents::DMAComplete, n, icr);
        }
        dmaSetFlag<n>();
    }

    // A bus error needs no enable bit, and sets bit 31 along with bit 15 (SCPH-1000, 1001, 5501 and 7001,
    // nugget tests/dma/ram-edge). The IRQ comes from bit 31 going up.
    void dmaInterruptError() {
        uint32_t icr = readHardwareRegister<DMA_ICR>();
        writeHardwareRegister<DMA_ICR>(icr | 0x80008000);
        if ((icr & 0x80000000) == 0) setIRQ(8);
    }

    template <unsigned n>
    bool isDMAEnabled() {
        uint32_t pcr = readHardwareRegister<DMA_PCR>();
        return pcr & (8 << (n * 4));
    }

    template <unsigned n>
    bool isDMABusy() {
        uint32_t chcr = readHardwareRegister<DMA_BASE + DMA_CHCR + n * 0x10>();
        return chcr & 0x01000000;
    }

    template <unsigned n>
    void setDMABusy() {
        uint32_t chcr = readHardwareRegister<DMA_BASE + DMA_CHCR + n * 0x10>();
        writeHardwareRegister<DMA_BASE + DMA_CHCR + n * 0x10>(chcr | 0x01000000);
    }

    template <unsigned n>
    void clearDMABusy() {
        uint32_t chcr = readHardwareRegister<DMA_BASE + DMA_CHCR + n * 0x10>();
        writeHardwareRegister<DMA_BASE + DMA_CHCR + n * 0x10>(chcr & ~0x01000000);
    }

    template <unsigned n>
    uint32_t getMADR() {
        return readHardwareRegister<DMA_BASE + DMA_MADR + n * 0x10>();
    }

    template <unsigned n>
    void setMADR(uint32_t value) {
        if (!msanInitialized() || !inMsanRange(value)) {
            value &= 0xffffff;
        }
        writeHardwareRegister<DMA_BASE + DMA_MADR + n * 0x10>(value);
    }

    template <unsigned n>
    uint32_t getBCR() {
        return readHardwareRegister<DMA_BASE + DMA_BCR + n * 0x10>();
    }

    template <unsigned n>
    void setBCR(uint32_t value) {
        writeHardwareRegister<DMA_BASE + DMA_BCR + n * 0x10>(value);
    }

    template <unsigned n>
    uint32_t getCHCR() {
        return readHardwareRegister<DMA_BASE + DMA_CHCR + n * 0x10>();
    }

    template <unsigned n>
    void setCHCR(uint32_t value) {
        writeHardwareRegister<DMA_BASE + DMA_CHCR + n * 0x10>(value);
    }

    template <uint16_t reg, typename T = uint32_t>
    T readHardwareRegister() const {
        T *ptr = (T *)&m_hard[reg];
        if constexpr (std::endian::native == std::endian::big) {
            return PolyFill::byteSwap(*ptr);
        } else if constexpr (std::endian::native == std::endian::little) {
            return *ptr;
        }
    }

    template <uint16_t reg, typename T = uint32_t>
    void writeHardwareRegister(T value) {
        T *ptr = (T *)&m_hard[reg];
        if constexpr (std::endian::native == std::endian::big) {
            *ptr = PolyFill::byteSwap(value);
        } else if constexpr (std::endian::native == std::endian::little) {
            *ptr = value;
        }
    }

    void setIRQ(uint32_t irq) {
        uint32_t istat = readHardwareRegister<ISTAT>();
        auto &events = *g_emulator->m_hwEvents;
        if (events.armed(HWEvents::Source::IRQ)) [[unlikely]] {
            events.record(HWEvents::IRQAssert, irq, istat, readHardwareRegister<IMASK>());
        }
        istat |= irq;
        writeHardwareRegister<ISTAT>(istat);
    }

    void clearIRQ(uint32_t irq) {
        uint32_t istat = readHardwareRegister<ISTAT>();
        istat &= ~irq;
        writeHardwareRegister<ISTAT>(istat);
    }

    uint32_t getBiosCRC32() { return m_biosCRC; }
    std::string_view getBiosVersionString();
    // A name for a 512K BIOS ROM image, for the user: the known model, OpenBIOS, or unknown, then its CRC32.
    static std::string describeBios(const uint8_t *rom);

    bool loadEXP1FromFile(std::filesystem::path rom_path);
    int sendReadToLua(uint32_t address, size_t size);
    bool sendWriteToLua(uint32_t address, size_t size, uint32_t value);

    class MemoryAsFile : public File {
      public:
        ssize_t rSeek(ssize_t pos, int wheel) final override;
        ssize_t rTell() final override { return m_ptrR; }
        ssize_t wSeek(ssize_t pos, int wheel) final override;
        ssize_t wTell() final override { return m_ptrW; }
        size_t size() final override { return c_size; }
        using File::isEquivalent;
        // The emulated address space: no path names it.
        virtual std::optional<bool> isEquivalent(std::filesystem::path) final override { return false; }
        ssize_t read(void *dest, size_t size) final override {
            auto ret = readAt(dest, size, m_ptrR);
            m_ptrR += ret;
            return ret;
        }
        ssize_t write(const void *dest, size_t size) final override {
            auto ret = writeAt(dest, size, m_ptrW);
            m_ptrW += ret;
            return ret;
        }
        ssize_t readAt(void *dest, size_t size, size_t ptr) final override;
        ssize_t writeAt(const void *src, size_t size, size_t ptr) final override;

      private:
        MemoryAsFile(Memory *memory) : File(File::FileType::RW_SEEKABLE), m_memory(memory) {}
        // The whole 32-bit address space. Where size_t is 32 bits (wasm32) 4GiB does not fit and
        // would wrap to 0, refusing every access, so the file stops one byte short there.
        constexpr static size_t c_size = sizeof(size_t) > 4 ? size_t(0x100000000ULL) : SIZE_MAX;
        constexpr static size_t c_blockSize = 64 * 1024;
        size_t m_ptrR = 0;
        size_t m_ptrW = 0;
        size_t cappedSize(size_t size, size_t ptr) const { return std::min(size, c_size - ptr); }
        Memory *m_memory;

        void readBlock(void *dest, size_t size, size_t ptr);
        void writeBlock(const void *src, size_t size, size_t ptr);
        friend class ::PCSX::Memory;
    };

    IO<MemoryAsFile> getMemoryAsFile() { return m_memoryAsFile; }

    // BIU_CONFIG (0xfffe0130) bits the memory map decodes.
    static constexpr uint32_t c_biuTag = 1 << 2;   // TAG: isolated stores reach the i-cache tags
    static constexpr uint32_t c_biuRAM = 1 << 3;   // RAM: the data cache's memory is the scratchpad
    static constexpr uint32_t c_biuDS = 1 << 7;    // DS: data cache (scratchpad) enable
    static constexpr uint32_t c_biuIS1 = 1 << 11;  // IS1: i-cache enable
    // The running configuration: i-cache and scratchpad on, tag test mode off. RAM stores take the
    // write LUT, unless SR.IsC isolates them into the i-cache (Memory::isolatedStore).
    static bool biuRunning(uint32_t biu) { return (biu & (c_biuTag | c_biuDS | c_biuIS1)) == (c_biuDS | c_biuIS1); }
    // The i-cache on outside the running configuration, the way cache flush routines set it up before
    // raising SR.IsC: tag test mode armed, or the scratchpad off.
    static bool biuCacheMaintenance(uint32_t biu) { return (biu & c_biuIS1) && !biuRunning(biu); }
    bool isiCacheEnabled() { return biuRunning(m_BIU); }
    // The RAM behind the window: 8MB needs both the setting and the guest's own RAM_SIZE
    // register to ask for it, otherwise it's 2MB, mirrored over the window.
    uint32_t ramSize() const;
    // How much address space the DRAM controller decodes for a RAM_SIZE value: /RAS0 then,
    // if enabled, /RAS1, each 1MB << ((bank size bit 1 << 1) | bit 11).
    static uint32_t ramWindow(uint32_t ramSizeRegister);
    // /RAS0 alone, where the chips of a 2MB console sit.
    static uint32_t ramBank0(uint32_t ramSizeRegister);
    // Data bus errors. A guest access that reaches the slow path at an address no device answers takes the
    // fault instead (nothing is stored, the load value is dropped) and sets the CPU's m_busErrorTaken, for it
    // to raise DBE. Debugger, DMA and Lua accesses don't.
    bool decodesBusError(uint32_t address) const;
    // Where an instruction fetch raises a bus error (IBE).
    bool fetchFaults(uint32_t address) const;
    // A Lua UnknownMemoryRead/UnknownMemoryWrite handler is a device the script puts in the gap,
    // so it answers instead of the fault.
    bool luaHandlesUnknown(bool write) const;
    // True when a guest access lands in a gap. The access then goes nowhere else: it either takes
    // the fault (m_busErrorTaken) or, with a Lua handler defined, goes to that handler alone.
    bool takeBusError(uint32_t address, bool write, bool guest);
    // What a load takeBusError took gets: all ones on a fault, else the Lua handler's answer.
    uint32_t busErrorRead(uint32_t address, size_t size);
    void busErrorWrite(uint32_t address, size_t size, uint32_t value);
    // Whether address is in the EXP1 window, as its base and delay/size registers set it, with nothing
    // plugged in. Reads there return all ones and writes are dropped, which programs looking for a
    // cartridge rely on, the BIOS first.
    bool inEmptyExpansion(uint32_t address) const;
    // Logs the access, and pauses when the debugger is on, if the EmptyExpansion setting asks for it.
    void emptyExpansionAccess(uint32_t address, bool write);
    // Asks the read LUT whether every page of a span is RAM or BIOS ROM, and whether a span in
    // RAM is no larger than the RAM behind the window. Returns why not, if it isn't.
    std::optional<std::string> checkLoadSpan(uint32_t address, uint64_t size) const;
    bool isolatedLoad(uint32_t address) const;
    bool isolatedStore(uint32_t address) const;
    void writeIsolated(uint32_t address, uint32_t value);
    // The bodies of read8 to read32 and write8 to write32.
    template <typename T>
    T read(uint32_t address, ReadType readType);
    template <typename T>
    void write(uint32_t address, uint32_t value, bool guest);
    void fillScratchpad(uint32_t address);
    // With DS set and RAM clear the scratchpad's memory works as a data cache whose tag never matches
    // main RAM: every cached load from RAM misses, and fills one scratchpad word, the one picked by
    // address bits 9-2, with the whole word holding the loaded value, whatever the load's width.
    // KSEG1 loads and all stores leave the scratchpad alone. nugget tests/cpu/dcache measures it.
    static bool biuDataCacheFills(uint32_t biu) { return (biu & (c_biuDS | c_biuRAM)) == c_biuDS; }
    bool loadFillsScratchpad(uint32_t address) const {
        return biuDataCacheFills(m_BIU) && ((address & 0x7f800000) == 0) && (m_readLUT[address >> 16] != nullptr);
    }
    uint8_t *unisolatedRamStore(uint32_t page) const;
    uint32_t getBIU() const { return m_BIU; }
    // For save states: the guest's own write to 0xfffe0130 also invalidates the code cache on
    // some values, which a restore does by itself.
    void setBIU(uint32_t value) {
        m_BIU = value;
        // States without the first-write flag: a saved 0 reads as cold start.
        m_biuWritten = value != 0;
        setLuts();
    }
    bool getBIUWritten() const { return m_biuWritten; }
    void setBIUWritten(bool written) { m_biuWritten = written; }

  private:
    friend class MemoryAsFile;
    IO<MemoryAsFile> m_memoryAsFile;

    // The scratchpad and the hardware registers share a single 64kB page, and the guest path has
    // to dispatch register accesses to the hardware itself for their side effects, so that page is
    // deliberately absent from the read LUT. Both are shadowed by m_hard at the same offsets,
    // which spans the whole page and is safe to read at any time, so debugger-style accesses -
    // which want a faithful view of memory and none of the side effects - resolve through here
    // instead of through the read LUT directly.
    static constexpr uint32_t c_scratchpadSize = 0x400;
    uint8_t *debugPointer(uint32_t page) const {
        auto pointer = m_readLUT[page];
        if (pointer != nullptr) return pointer;
        if ((page == 0x1f80) || (page == 0x9f80) || (page == 0xbf80)) return m_hard;
        return nullptr;
    }

    uint32_t m_biosCRC = 0;

    // Shared memory wrappers, pointers below point to these where appropriate
    friend class GdbClient;
    SharedMem m_wramShared;

    uint32_t m_BIU = 0;
    // False from reset until the first BIU_CONFIG write by the guest, so an explicit 0 differs from cold start.
    bool m_biuWritten = false;

    // hopefully this should become private eventually, with only certain classes having direct access.
  public:
    /* Counts accesses to anything that isn't plain RAM or BIOS ROM, with the scratchpad
       excluded because a RAM-scoped snapshot covers that too. Zero of these across a stretch
       of guest execution is positive evidence that the code touched nothing but memory - which
       turns "this routine is safe to snapshot RAM-only" from an assertion into something with
       an answer. Keyed on the READ LUT deliberately: the write LUT is nulled wholesale
       whenever the BIU says the caches are isolated, so keying on it would call every RAM
       store on a cold machine a hardware access. */
    uint64_t m_nonRamAccesses = 0;
    void countNonRamAccess(uint32_t address, uint32_t page) {
        if (m_readLUT[page] != nullptr) return;
        if ((page == 0x1f80 || page == 0x9f80 || page == 0xbf80) && ((address & 0xffff) < 0x400)) return;
        m_nonRamAccesses++;
    }

    /* PCSX.runSlice's sandbox. While it is on, the only guest data accesses that go anywhere are
       the ones to main RAM, through every segment and mirror the LUT maps to it, and to the
       scratchpad. Anything else reads 0 and drops its writes before reaching a device or a
       LUT entry that isn't RAM, which is why the SRAM and ROM pages are refused here and not just
       the hardware registers. The one exception is a nonzero byte store to the exec slot: that
       is how the guest calls the host, and a zero would pause the emulator. Instruction fetches
       are confined too, more tightly, by sandboxAllowsFetch(): only main RAM, through any
       segment or mirror, since the R3000A can't execute from the scratchpad. RunSlice asks it
       before every instruction, and a fetch it refuses counts a violation and ends the slice
       before that instruction runs, with pc left on it. PCdrv is off as well: a BREAK takes the
       guest's own exception, as on hardware, rather than reaching host files and guest memory
       from the emulator's side. */
    bool m_sandbox = false;
    uint64_t m_sandboxViolations = 0;
    // Where a sandboxed guest's data accesses may go. Counts nothing.
    bool sandboxAllowsData(uint32_t address) const {
        const uint32_t page = address >> 16;
        const uint8_t *pointer = m_readLUT[page];
        if (pointer && (pointer >= m_wram) && (pointer < m_wram + ramSize())) return true;
        return (page == 0x1f80 || page == 0x9f80 || page == 0xbf80) && ((address & 0xffff) < 0x400);
    }
    bool sandboxBlocks(uint32_t address) {
        if (sandboxAllowsData(address)) return false;
        m_sandboxViolations++;
        return true;
    }
    // The one place that decides where a sandboxed guest may execute from. Counts nothing.
    bool sandboxAllowsFetch(uint32_t address) const {
        const uint8_t *pointer = m_readLUT[address >> 16];
        return pointer && (pointer >= m_wram) && (pointer < m_wram + ramSize());
    }
    bool sandboxBlocksByteStore(uint32_t address, uint32_t value) {
        const uint32_t page = address >> 16;
        if ((page == 0x1f80 || page == 0x9f80 || page == 0xbf80) && ((address & 0xffff) == 0x2081)) {
            if ((value & 0xff) != 0) return false;
            m_sandboxViolations++;
            return true;
        }
        return sandboxBlocks(address);
    }

    uint8_t *m_wram = nullptr;  // Kernel & User Memory (8 Meg)
    uint8_t *m_exp1 = nullptr;  // Expansion Region 1 (ROM/RAM) / Parallel Port (8 Meg buffer; up to 256K loaded)
    uint8_t *m_bios = nullptr;  // BIOS ROM (512K)
    uint8_t *m_sram = nullptr;  // DTL-H2000 dev board BIOS SRAM (2 Meg) @ 0x1fa00000
    uint8_t *m_hard = nullptr;  // Scratch Pad (1K) & Hardware Registers (8K)

    uint8_t **m_writeLUT = nullptr;
    uint8_t **m_readLUT = nullptr;

    static constexpr uint32_t c_msanSize = 1'610'612'736;
    static constexpr uint32_t c_msanStart = 0x20000000;
    static constexpr uint32_t c_msanEnd = c_msanStart + c_msanSize;
    // Exit code for msan violations in test mode, matching a failing guest test's exit code.
    static constexpr int c_msanExitCode = 1;
    uint8_t *m_msanRAM = nullptr;
    uint8_t *m_msanUsableBitmap = nullptr;
    uint8_t *m_msanInitializedBitmap = nullptr;
    uint32_t m_msanPtr = 1024;
    EventBus::Listener m_listener;

    // Address of the psyqo heap metadata struct in guest memory,
    // registered by the MIPS allocator via pcsxhw write to 0x1f8020a0.
    uint32_t m_psyqoHeapMetadata = 0;
    // Guest address of a scoped-profiler ring buffer header (pcsxprof.h),
    // registered with PCSX_CMD_REGISTER_PROFILER.
    uint32_t m_profilerHeader = 0;

    std::unordered_map<uint32_t, uint32_t> m_msanAllocs;
    static constexpr uint32_t c_msanChainMarker = 0x7ffffd;
    std::unordered_map<uint32_t, uint32_t> m_msanChainRegistry;

    template <typename T = void>
    T *getPointer(uint32_t address) {
        auto lut = m_readLUT[address >> 16];
        if (!lut) return nullptr;
        uint8_t *ptr = reinterpret_cast<uint8_t *>(lut);
        return reinterpret_cast<T *>(ptr + (address & 0xffff));
    }

    // DMA channels only reach the first 8MB, where the RAM window is. The first address past it stops
    // the channel with a bus error (nugget tests/dma/ram-edge, SCPH-1000, 1001, 5501 and 7001).
    static constexpr uint32_t c_dmaWindow = 0x00800000;
    // A zero in BCR's block count or block size is 10000h.
    static constexpr uint32_t dmaCount(uint32_t field) { return field ? field : 0x10000; }
    bool dmaReaches(uint32_t address) const {
        return (address < c_dmaWindow) || (msanInitialized() && inMsanRange(address));
    }

    // A DMA2 linked list ends at FFFFFFh, and with a bus error at any other address outside the window that
    // RAM_SIZE sets, which is 8MB as the BIOS leaves it. The second half of a 16MB window has no RAM and reads as
    // ones (nugget tests/dma/list-end-window with 2, 4, 8 and 16MB, SCPH-1000, 1001, 5501, 5903, 7001 and 9002).
    // RAM_SIZE reads 0 until the BIOS sets it.
    bool dmaListEnds(uint32_t address) const {
        if (msanInitialized() && inMsanRange(address)) return false;
        if (address == 0xffffff) return true;
        const uint32_t ramSizeRegister = readHardwareRegister<0x1060>();
        return address >= (ramSizeRegister ? ramWindow(ramSizeRegister) : c_dmaWindow);
    }
    bool inMissingBank(uint32_t address) const {
        return (address >= c_dmaWindow) && !(msanInitialized() && inMsanRange(address));
    }

    // Calls f(pointer, address, words) for each stretch of host memory covered by a DMA of that many
    // words going up from address. A stretch stays inside one LUT page, so a transfer goes from the end
    // of RAM into its mirror, and never past the buffer. Unmapped pages are skipped. Returns false if
    // the transfer ran out of the window; the words past it go nowhere.
    template <typename F>
    bool forEachDMARun(uint32_t address, uint64_t words, F &&f) {
        while (words) {
            if (!dmaReaches(address)) return false;
            const uint32_t run = std::min<uint64_t>(words, (0x10000 - (address & 0xffff)) / 4);
            if (auto *p = getPointer<uint32_t>(address)) f(p, address, run);
            address += run * 4;
            words -= run;
        }
        return true;
    }
};

}  // namespace PCSX
