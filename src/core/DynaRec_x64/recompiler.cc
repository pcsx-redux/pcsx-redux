/***************************************************************************
 *   Copyright (C) 2021 PCSX-Redux authors                                 *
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

#include "recompiler.h"

#if defined(DYNAREC_X86_64)
#include <algorithm>
#include <cassert>
#include <cstring>

bool DynaRecCPU::Init() {
    // Initialize recompiler memory
    // Check for 8MB RAM expansion
    const bool ramExpansion = PCSX::g_emulator->settings.get<PCSX::Emulator::Setting8MB>();
    m_ramSize = ramExpansion ? 0x800000 : 0x200000;
    const auto biosSize = 0x80000;

    // The amount of 64KB RAM pages. 0x80 with the ram expansion, 0x20 otherwise
    const int ramPages = m_ramSize >> 16;

    // Instructions need to be on 4-byte boundaries. So the amount of valid block entrypoints
    // in a region of memory is REGION_SIZE / 4
    m_ramBlocks = new DynarecCallback[m_ramSize / 4];
    m_biosBlocks = new DynarecCallback[biosSize / 4];
    m_blockWords = std::make_unique<uint8_t[]>(m_ramSize / 4);
    m_dummyBlocks = new DynarecCallback[0x10000 / 4];  // Allocate one page worth of dummy blocks
    m_uncachedEntries = new DynarecCallback[0x10000 / 4];

    gen.resetAll();

    // The 32-bit address space is split into 64KB pages, so 0x10000 pages in total
    for (int page = 0; page < 0x10000; page++) {  // Default all pages to dummy blocks
        m_recompilerLUT[page] = &m_dummyBlocks[0];
    }

    // For every 64KB page of memory, we can have 64*1024/4 unique blocks = 0x4000
    // Hence the multiplications below
    // Map RAM and its mirrors to the recompiler LUT
    for (int page = 0; page < 0x80; page++) {
        // Get a pointer to the page of RAM blocks
        const auto pointer = &m_ramBlocks[(page % ramPages) * 0x4000];
        m_recompilerLUT[page + 0x0000] = pointer;  // Map KUSEG, KSEG0 and KSEG1 RAM respectively
        m_recompilerLUT[page + 0x8000] = pointer;
        m_recompilerLUT[page + 0xA000] = m_uncachedEntries;
    }

    // Cartridge ROM. Bank switches, flash commands and the setting change what is there, so its blocks compare their
    // words like the ones in KSEG1 do.
    for (int page = 0; page < 6; page++) {
        m_recompilerLUT[page + 0x1F00] = m_uncachedEntries;
        m_recompilerLUT[page + 0x9F00] = m_uncachedEntries;
        m_recompilerLUT[page + 0xBF00] = m_uncachedEntries;
    }

    for (int page = 0; page < 8; page++) {  // Map BIOS to recompiler LUT
        const auto pointer = &m_biosBlocks[page * 0x4000];
        m_recompilerLUT[page + 0x1FC0] = pointer;  // Map KUSEG, KSEG0 and KSEG1 BIOS respectively
        m_recompilerLUT[page + 0x9FC0] = pointer;
        m_recompilerLUT[page + 0xBFC0] = pointer;
    }

    if (!gen.setRWX()) {
        PCSX::g_system->message("[Dynarec] Failed to allocate executable memory.\nTry disabling the Dynarec CPU.");
        return false;
    }
    emitDispatcher();  // Emit our assembly dispatcher
    uncompileAll();    // Mark all blocks as uncompiled

    for (int i = 0; i < 0x10000 / 4; i++) {  // Mark all dummy blocks as invalid
        m_dummyBlocks[i] = m_invalidBlock;
        m_uncachedEntries[i] = m_enterUncachedBlock;
    }

    if constexpr (ENABLE_SYMBOLS) {
        makeSymbols();
    }

    if constexpr (ENABLE_PROFILER) {
        m_profiler.init();
    }

    m_gprs[0].markConst(0);  // $zero is always zero
    m_currentDelayedLoad = 0;
    m_runtimeLoadDelay.active = false;
    return true;
}

void DynaRecCPU::Shutdown() {
    delete[] m_ramBlocks;
    delete[] m_biosBlocks;
    delete[] m_dummyBlocks;
    delete[] m_uncachedEntries;
    m_uncachedBlocks.clear();

    if constexpr (ENABLE_SYMBOLS) {
        std::ofstream out("DynarecOutput.map");
        out << m_symbols;
        m_symbols.clear();
        dumpBuffer();
    }

    if constexpr (ENABLE_PROFILER) {
        dumpProfileData();
    }
}

void DynaRecCPU::Reset() {
    R3000Acpu::Reset();  // Reset CPU registers
    Shutdown();          // Deinit and re-init dynarec
    Init();
}

static_assert(sizeof(DynaRecCPU) <= PCSX::R3000Acpu::c_storageSize);
std::unique_ptr<PCSX::R3000Acpu> PCSX::Cpus::getDynaRec() { return std::unique_ptr<PCSX::R3000Acpu>(new DynaRecCPU()); }

/// Params: A program counter value
/// Returns: A pointer to the host x64 code that points to the block that starts from the given PC
DynarecCallback* DynaRecCPU::getBlockPointer(uint32_t pc) {
    const auto base = m_recompilerLUT[pc >> 16];
    const auto offset = (pc & 0xFFFF) >> 2;  // Remove the 2 lower bits, they're guaranteed to be 0

    return &base[offset];
}

void DynaRecCPU::signalShellReached(DynaRecCPU* that) {
    if (!that->m_shellStarted) {
        BetweenBlocks betweenBlocks(*that);
        that->m_shellStarted = true;
        PCSX::g_system->m_eventBus->signal(PCSX::Events::ExecutionFlow::ShellReached{});
    }
}

// There are no blocks for the PC, or it is not word aligned. Raises the exception a console raises there, and returns
// true to go on in the handler. Otherwise it is code we can't compile, in I/O registers, an expansion region other than
// a cartridge's ROM, or MSAN memory.
bool DynaRecCPU::invalidBlock() {
    const uint32_t pc = m_regs.pc;  // the reset changes it
    if (failedFetch()) return true;
    BetweenBlocks betweenBlocks(*this);
    PCSX::g_system->hardReset();
    PCSX::g_system->pause();
    PCSX::g_system->message("Unrecoverable error while running recompiler\nProgram counter: %08X\n", pc);
    return false;
}

void DynaRecCPU::uncompileAll() {
    m_directAccessCompiled = false;
    m_directStores->reset();
    constexpr int biosSize = 0x80000;
    for (auto i = 0; i < m_ramSize / 4; i++) {  // Mark all RAM blocks as uncompiled
        m_ramBlocks[i] = m_uncompiledBlock;
    }
    for (auto i = 0; i < biosSize / 4; i++) {  // Mark all BIOS blocks as uncompiled
        m_biosBlocks[i] = m_uncompiledBlock;
    }
    m_uncachedBlocks.clear();
    m_links.clear();
    forgetLines();
}

DynarecCallback DynaRecCPU::enterUncachedBlock() {
    const uint32_t pc = m_regs.pc & ~3;
    const auto block = m_uncachedBlocks.find(pc);
    // RAM_SIZE, or the bank of a cartridge, can put other memory behind an address. There are no words when nothing
    // was there to compile.
    if (block != m_uncachedBlocks.end() && !block->second.words.empty() &&
        std::ranges::all_of(block->second.words, [](const auto& word) {
            const auto* now = PCSX::g_emulator->m_mem->getPointer<uint32_t>(word.first);
            return now && (*now == word.second);
        })) {
        return block->second.code;
    }
    return recompile(pc, false);
}

void DynaRecCPU::forgetLines() {
    m_staleBlocks.clear();
    std::ranges::fill(m_lineOwners, 0xffffffff);
}

bool DynaRecCPU::ownsItsLines(uint32_t index, bool overwritten) {
    if (!m_blockWords[index] || !PCSX::g_emulator->m_mem->isiCacheEnabled()) return false;
    const uint32_t start = index * 4;
    for (uint32_t line = start & ~15; line < start + m_blockWords[index] * 4; line += 16) {
        const uint32_t owner = m_lineOwners[(line >> 4) & 0xff];
        if ((owner >= 0x800000) || (overwritten && !(owner & OVERWRITTEN))) return false;
        // The blocks are the same for all mirrors of the RAM. A miss in the middle of a line leaves the words before it
        // out, so the first word of the block has to be at or after the one that was missed.
        if ((((owner & ~3) - line) & (m_ramSize - 1)) > (line < start ? start - line : 0)) return false;
    }
    return true;
}

void DynaRecCPU::dropStaleBlocks(uint32_t line) {
    std::erase_if(m_staleBlocks, [this, line](const auto& stale) {
        const uint32_t start = stale.first * 4;
        if ((line < (start & ~15)) || (line >= start + m_blockWords[stale.first] * 4)) return false;
        // Something else is there when the address was compiled again since.
        auto& block = m_ramBlocks[stale.first];
        if (block == m_enterStaleBlock) block = m_uncompiledBlock;
        return true;
    });
}

// Something wrote to the start of this block.
void DynaRecCPU::invalidateBlock(uint32_t index) {
    DynarecCallback& block = m_ramBlocks[index];
    if ((block == m_uncompiledBlock) || (block == m_enterStaleBlock)) return;
    if (ownsItsLines(index, false)) {
        const uint32_t end = (index + m_blockWords[index]) * 4;
        for (uint32_t line = index * 4 & ~15; line < end; line += 16) {
            uint32_t& owner = m_lineOwners[(line >> 4) & 0xff];
            // Without the bit, the line has been filled again since older blocks in it were set aside.
            if (!(owner & OVERWRITTEN)) dropStaleBlocks(line);
            owner |= OVERWRITTEN;
        }
        m_staleBlocks[index] = block;
        block = m_enterStaleBlock;
    } else {
        block = m_uncompiledBlock;
    }
}

DynarecCallback DynaRecCPU::enterStaleBlock() {
    const uint32_t pc = m_regs.pc & ~3;
    const uint32_t index = getBlockPointer(pc) - m_ramBlocks;
    if (ownsItsLines(index, true)) return m_staleBlocks.at(index);
    return recompile(pc, false);
}

void DynaRecCPU::dropBlocks() {
    m_invalidateBlocks();
    std::fill_n(m_biosBlocks, 0x80000 / 4, m_uncompiledBlock);
    m_uncachedBlocks.clear();
    m_directAccessCompiled = false;
    m_directStores->reset();
    forgetLines();
}

void DynaRecCPU::flushCache() {
    gen.resetAll();    // Reset the emitter's code pointer and code size variables
    emitDispatcher();  // Re-emit dispatcher
    uncompileAll();    // Mark all blocks as uncompiled
}

// Goes to the label if the PC is not word aligned.
void DynaRecCPU::emitBlockLookup(Xbyak::Label& misaligned) {
    const auto lutOffset = (size_t)m_recompilerLUT - (size_t)this;

    gen.mov(ecx, dword[contextPointer + PC_OFFSET]);  // ecx = pc
    gen.mov(edx, ecx);                                // edx = pc
    gen.test(cl, 3);
    gen.jnz(misaligned, Xbyak::CodeGenerator::T_NEAR);
    gen.shr(ecx, 16);       // ecx = pc >> 16
    gen.and_(edx, 0xfffc);  // edx = index into the recompiler LUT page, multiplied by 4

    // Load base pointer to recompiler LUT page in rax
    // Using a single mov if possible
    if (Xbyak::inner::IsInInt32(lutOffset)) {
        gen.mov(rax, qword[contextPointer + rcx * 8 + lutOffset]);
    } else {
        loadAddress(rax, m_recompilerLUT);
        gen.mov(rax, qword[rax + rcx * 8]);
    }
    gen.jmp(ptr[rax + rdx * 2]);  // Jump to block
}

void DynaRecCPU::emitDispatcher() {
    Xbyak::Label done, misaligned;

    gen.align(16);
    m_dispatcher = gen.getCurr<DynarecCallback>();
    gen.push(contextPointer);                  // Save context pointer register in stack (also align stack pointer)
    gen.mov(contextPointer, (uintptr_t)this);  // Load context pointer

    // Back up all our allocateable volatile regs
    static_assert((ALLOCATEABLE_NON_VOLATILE_COUNT & 1) == 0);  // Make sure we've got an even number of regs
    for (auto i = 0; i < ALLOCATEABLE_NON_VOLATILE_COUNT; i++) {
        const auto reg = allocateableNonVolatiles[i];
        gen.push(reg.cvt64());
    }
    gen.mov(qword[contextPointer + HOST_REG_CACHE_OFFSET(0)], runningPointer);  // Backup running pointer

    // Allocate shadow stack space on Windows
    if constexpr (isWindows()) {
        gen.sub(rsp, 32);
    }

    emitBlockLookup(misaligned);  // Look up block

    // Code to be executed after each block
    // Blocks will jmp to here
    gen.align(16);
    m_returnFromBlock = gen.getCurr<DynarecCallback>();

    // Poll events
    emitMemberFunctionCall(&PCSX::R3000Acpu::branchTest, this);
    gen.mov(runningPointer, (uintptr_t)PCSX::g_system->runningPtr());   // Load pointer to "running" variable
    gen.test(Xbyak::util::byte[runningPointer], 1);                     // Check if PCSX::g_system->running is true
    gen.jz(done);                                                       // If it's not, return
    gen.mov(runningPointer, (uintptr_t)PCSX::g_system->quittingPtr());  // Load pointer to "quitting" variable
    gen.test(Xbyak::util::byte[runningPointer], 1);                     // Check if PCSX::g_system->running is true
    gen.jnz(done);                                                      // If it is, return
    emitBlockLookup(misaligned);                                        // Otherwise, look up next block

    gen.align(16);
    // Code for exiting JIT context
    gen.L(done);

    // Deallocate shadow stack space on Windows
    if constexpr (isWindows()) {
        gen.add(rsp, 32);
    }

    // Restore all non-volatiles
    for (int i = ALLOCATEABLE_NON_VOLATILE_COUNT - 1; i >= 0; i--) {
        const auto reg = allocateableNonVolatiles[i];
        gen.pop(reg.cvt64());
    }
    gen.mov(runningPointer, qword[contextPointer + HOST_REG_CACHE_OFFSET(0)]);

    gen.pop(contextPointer);  // Restore our context pointer
    gen.ret();                // Return

    // Code for when the block to be executed needs to be compiled.
    gen.align(16);
    m_uncompiledBlock = gen.getCurr<DynarecCallback>();

    loadThisPointer(arg1.cvt64());
    gen.xor_(arg2, arg2);               // Do not fully emulate load delays at first
    gen.callFunc(recRecompileWrapper);  // Call recompilation function. Returns pointer to emitted code
    gen.jmp(rax);

    // Code for entering RAM code through KSEG1
    gen.align(16);
    m_enterUncachedBlock = gen.getCurr<DynarecCallback>();

    loadThisPointer(arg1.cvt64());
    gen.callFunc(enterUncachedBlockWrapper);  // Returns pointer to the block's code
    gen.jmp(rax);

    // Code for entering a block whose code in RAM has changed since
    gen.align(16);
    m_enterStaleBlock = gen.getCurr<DynarecCallback>();

    loadThisPointer(arg1.cvt64());
    gen.callFunc(enterStaleBlockWrapper);  // Returns pointer to the block's code
    gen.jmp(rax);

    // Code for when the block we've jumped to is invalid. Goes on in the exception handler, or throws an error and
    // exits
    gen.align(16);
    m_invalidBlock = gen.getCurr<DynarecCallback>();
    gen.L(misaligned);

    loadThisPointer(arg1.cvt64());
    gen.callFunc(invalidBlockWrapper);
    gen.test(al, al);
    gen.jnz((void*)m_returnFromBlock);
    gen.jmp(done);  // Exit

    // Code that will invalidate all RAM blocks when FlushCache is called
    gen.align(16);
    m_invalidateBlocks = gen.getCurr<DynarecCallback>();

    const uint32_t blockCount = m_ramSize / 4;  // Each 4 bytes correspond to 1 block
    gen.mov(rax, (uintptr_t)m_ramBlocks);       // rax = pointer to the blocks we'll be invalidating
    gen.xor_(edx, edx);                         // edx = iteration counter
    Label literalPool;

    if (gen.hasAVX) {                                 // AVX version
        gen.vmovdqa(ymm0, yword[rip + literalPool]);  // Broadcast the pointer in ymm0 four times over
        Label loop;
        gen.L(loop);                     // Memset loop
        for (auto i = 0; i < 16; i++) {  // Unroll 16 iterations of the loop
            gen.vmovdqu(yword[rax + rdx * 8 + i * 32], ymm0);
        }
        gen.add(edx, 16 * 4);  // We cleared 64 blocks in total
        gen.cmp(edx, blockCount);
        gen.jb(loop);
        gen.vzeroupper();  // Exit AVX context
        gen.ret();
    } else {  // SSE version
        // Store the pointer in xmm0 twice over, so we can write it twice in 1 128-bit write
        gen.movdqa(xmm0, xword[rip + literalPool]);
        Label loop;
        gen.L(loop);                     // Memset loop
        for (auto i = 0; i < 16; i++) {  // Unroll 16 iterations of the loop
            gen.movdqu(xword[rax + rdx * 8 + i * 16], xmm0);
        }
        gen.add(edx, 16 * 2);  // We cleared 32 blocks in total
        gen.cmp(edx, blockCount);
        gen.jb(loop);
        gen.ret();
    }

    // Code for handling load delays at the beginning of a block
    {
        gen.align(16);
        const auto& delay = m_runtimeLoadDelay;
        const auto isActiveOffset = (uintptr_t)&delay.active - (uintptr_t)this;
        const auto indexOffset = (uintptr_t)&delay.index - (uintptr_t)this;
        const auto valueOffset = (uintptr_t)&delay.value - (uintptr_t)this;
        const auto registerArrayOffset = (uintptr_t)&m_regs.GPR.r[0] - (uintptr_t)this;

        m_loadDelayHandler = gen.getCurr<DynarecCallback>();
        gen.mov(ecx, dword[contextPointer + indexOffset]);  // Index of the register that needs to be loaded to
        gen.mov(edx, dword[contextPointer + valueOffset]);  // Value of the register that needs to be loaded to
        gen.mov(dword[contextPointer + rcx * 4 + registerArrayOffset], edx);  // Write the value
        gen.mov(Xbyak::util::byte[contextPointer + isActiveOffset], 0);       // Load is no longer active
        gen.ret();
    }

    // Literal pool containing the pointer to our uncompiled block handler four times.
    // Used for our SSE/AVX code for block invalidaton
    gen.align(32);
    gen.L(literalPool);
    for (int i = 0; i < 4; i++) {
        gen.dq((uintptr_t)m_uncompiledBlock);
    }

    // Code to recompile the current block with full load delay emulation if necessary
    gen.align(16);
    m_needFullLoadDelays = gen.getCurr<DynarecCallback>();
    loadThisPointer(arg1.cvt64());
    gen.mov(arg2, 1);                   // Fully emulate load delays
    gen.callFunc(recRecompileWrapper);  // Call recompilation function. Returns pointer to emitted code
    gen.jmp(rax);
}

// Compile a block, write address of compiled code to *callback
// Returns the address of the compiled block
DynarecCallback DynaRecCPU::recompile(uint32_t pc, bool fullLoadDelayEmulation, bool align) {
    m_stopCompiling = false;
    m_cu2Checked = false;
    m_inDelaySlot = false;
    m_nextIsDelaySlot = false;
    m_pcWrittenBack = false;
    m_linkedPC = std::nullopt;
    m_delayedLoadInfo[0].active = false;
    m_delayedLoadInfo[1].active = false;
    m_pc = pc & ~3;
    m_firstInstruction = true;
    m_fullLoadDelayEmulation = fullLoadDelayEmulation;
    m_gteQueue.count = 0;
    m_gteEntryWindow = 0;
    auto& memory = PCSX::g_emulator->m_mem;

    // Nothing to compile there. RAM_SIZE can leave holes in the RAM pages.
    if (!isPcValid(m_pc) || !memory->getPointer<uint32_t>(m_pc)) return m_invalidBlock;

    const auto startingPC = m_pc;
    unsigned count = 0;  // How many instructions have we compiled?
    unsigned extra = 0;  // How many instructions in rom?

    if (align) {
        gen.align(16);  // Align next block
    }

    if (gen.isFull()) {  // Flush JIT cache if we've gone above the acceptable size
        flushCache();
    }

    if constexpr (ENABLE_SYMBOLS) {
        m_symbols += fmt::format("{} recompile_{:08X}\n", gen.getCurr<void*>(), m_pc);
        // This is unnecessary, but it acts as a hint to the decompiler about the context pointer's value
        gen.mov(contextPointer, (uintptr_t)this);
    }

    const auto blockStart = gen.getCurr<DynarecCallback>();  // Pointer to emitted code
    if constexpr (ENABLE_PROFILER) {
        if (startProfiling(m_pc)) {  // Uncompile all blocks if the profiler data overflower
            uncompileAll();
        }
    }

    if (!isUncached(m_pc)) noteCodeStart(m_pc);  // May drop all blocks, so before this one is in the table
    m_uncachedBlock = isUncached(m_pc) ? &m_uncachedBlocks[m_pc] : nullptr;
    if (m_uncachedBlock) m_uncachedBlock->words.clear();
    // Pointer to where we'll store the addr of the emitted code
    DynarecCallback* callback = m_uncachedBlock ? &m_uncachedBlock->code : getBlockPointer(m_pc);
    *callback = blockStart;
    m_links.erase(callback);

    if (!m_fullLoadDelayEmulation) {
        const auto isActiveOffset = (uintptr_t)&m_runtimeLoadDelay.active - (uintptr_t)this;

        // Check if there's a pending load at the start of the block. If so we need to
        // Recompile the block with full load delay support
        gen.cmp(Xbyak::util::byte[contextPointer + isActiveOffset], 0);
        gen.jne((void*)m_needFullLoadDelays);
    }
    handleKernelCall();  // Check if this is a kernel call vector, emit some extra code in that case.

    // GTE writes left in flight by the previous block, the interpreter or a save state land here, unless one of the
    // next two instructions can tell.
    {
        m_gteEntryWindow = 0;
        for (uint32_t i = 0; i < 2; i++) {
            const uint32_t* next = memory->getPointer<uint32_t>(m_pc + i * 4);
            if (next && usesGTE(*next)) m_gteEntryWindow = 2;
            if (next && m_uncachedBlock) m_uncachedBlock->words.emplace_back(m_pc + i * 4, *next);
        }
        if (!m_gteEntryWindow) emitGTEPendingCall(drainGTEPendingWrapper);
    }

    const auto shouldContinue = [this, &count, &memory]() {
        if (m_nextIsDelaySlot) {
            return true;
        }
        if (m_stopCompiling) {
            return false;
        }
        // The next instruction isn't there. The dispatcher raises the exception once the PC is at it.
        if (!memory->getPointer<uint32_t>(m_pc)) {
            return false;
        }
        if (count >= MAX_BLOCK_SIZE && !m_delayedLoadInfo[0].active && !m_delayedLoadInfo[1].active) {
            return false;
        }
        return true;
    };

    const auto processDelayedLoad = [this]() {
        m_currentDelayedLoad ^= 1;
        auto& delayedLoad = m_delayedLoadInfo[m_currentDelayedLoad];

        if (delayedLoad.active) {
            delayedLoad.active = false;
            const unsigned index = delayedLoad.index;
            const auto delayedValueOffset = (uintptr_t)&delayedLoad.value - (uintptr_t)this;
            const auto delayedLoadActiveOffset = (uintptr_t)&delayedLoad.active - (uintptr_t)this;
            allocateRegWithoutLoad(index);
            m_gprs[index].setWriteback(true);
            gen.mov(m_gprs[index].allocatedReg, dword[contextPointer + delayedValueOffset]);
        }
    };

    // Has the emitted code take the line of the i-cache this instruction is in.
    uint32_t markedLine = 1;
    bool jumpsInside = false;  // The block has the target of a branch in it
    const auto markLine = [this, &markedLine](uint32_t pc) {
        // KSEG1 doesn't go through the i-cache. The blocks of the BIOS are the same for all segments, and count.
        if (m_uncachedBlock && ((pc >> 29) == 5)) return;
        const uint32_t line = pc & 0x1ffffff0;
        if (line == markedLine) return;
        markedLine = line;
        const auto offset = (uintptr_t)&m_lineOwners[(line >> 4) & 0xff] - (uintptr_t)this;
        const uint32_t word = pc & 12;
        Label cached;
        gen.cmp(dword[contextPointer + offset], line);
        gen.je(cached);
        // Or the line is there from this word on at least, overwritten in RAM or not
        gen.mov(eax, dword[contextPointer + offset]);
        gen.sub(eax, line);
        gen.cmp(eax, word | 3);
        gen.jbe(cached);
        gen.mov(dword[contextPointer + offset], line | word);
        gen.L(cached);
    };

    // Target of the branch whose delay slot is compiled next, when it is known at compile time.
    std::optional<uint32_t> slotBranchTarget;

    const auto compileInstruction = [this, &count, &memory, &extra, &slotBranchTarget, &markLine]() {
        m_inDelaySlot = m_nextIsDelaySlot;
        m_nextIsDelaySlot = false;
        m_slotBranchPC = m_nestedSlotBranchPC.value_or(m_pc - 4);
        m_nestedSlotBranchPC = std::nullopt;
        m_instructionPC = m_pc;
        m_slotNextPC = m_pcWrittenBack ? std::nullopt : std::optional(m_pc + 4);

        // Fetch instruction
        uint32_t* ptr = (m_pc & 3) ? nullptr : memory->getPointer<uint32_t>(m_pc);
        if (!ptr) {
            // Only a delay slot: the block starts at an instruction, and ends before any other that isn't there.
            // Cause.CE comes from the branch, which is what ran last.
            const uint32_t branch = *memory->getPointer<uint32_t>(m_slotBranchPC);
            const auto codeOffset = (uintptr_t)&m_regs.code - (uintptr_t)this;
            gen.mov(dword[contextPointer + codeOffset], branch);
            if (m_pc & 3) {
                const auto badVAddrOffset = (uintptr_t)&m_regs.CP0.n.BadVAddr - (uintptr_t)this;
                gen.mov(dword[contextPointer + badVAddrOffset], m_pc);
                recException(Exception::LoadAddressError);
            } else {
                // An open bus reads as a reserved opcode
                recException(memory->fetchFaults(m_pc) ? Exception::InstructionBusError
                                                       : Exception::ReservedInstruction);
            }
            return;
        }
        uint32_t code = m_regs.code = *ptr;
        markLine(m_pc);
        if (m_uncachedBlock) m_uncachedBlock->words.emplace_back(m_pc, code);
        m_pc += 4;  // Increment recompiler PC
        count++;    // Increment instruction count
        if ((m_pc & 0xffc00000) == 0xbfc00000) extra++;
        m_instructionCount = count;
        m_romInstructionCount = extra;
        slotBranchTarget = staticBranchTarget(code, m_pc);

        const bool storeAhead = isStoreAhead(code);
        const auto func = m_recBSC[code >> 26];  // Look up the opcode in our decoding LUT
        (*this.*func)(code);                     // Jump into the handler to recompile it
        if (storeAhead) {
            // No eager link either: compiling the branch target now would read the bytes before the store.
            m_stopCompiling = true;
            m_linkedPC = std::nullopt;
        }
    };

    const auto resolveInitialLoadDelay = [this]() {
        if (!m_fullLoadDelayEmulation) return;
        flushRegs();

        Label noDelayedLoad;
        const auto& delay = m_runtimeLoadDelay;
        const auto isActiveOffset = (uintptr_t)&delay.active - (uintptr_t)this;

        gen.cmp(Xbyak::util::byte[contextPointer + isActiveOffset], 0);  // Check if there's an active delay
        gen.je(noDelayedLoad);
        gen.call((void*)m_loadDelayHandler);
        gen.L(noDelayedLoad);
    };

    // For the first instruction in the block: Check if there's a pending load as well
    compileInstruction();
    resolveInitialLoadDelay();
    processDelayedLoad();
    tickGTEWrites();
    m_firstInstruction = false;

    // Ends the block: writes back the registers and the PC, adds the cycles, returns to the dispatcher.
    const auto endBlock = [this, &count, &extra]() {
        flushRegs();
        emitGTEFlushQueue(false);
        if (!m_pcWrittenBack) {
            gen.mov(dword[contextPointer + PC_OFFSET], m_pc);
        }
        if constexpr (ENABLE_PROFILER) {
            endProfiling();
        }
        gen.add(qword[contextPointer + CYCLE_OFFSET],
                (count + extra * PCSX::Emulator::ROM_EXTRA_BIAS) * PCSX::Emulator::BIAS);
        gen.jmp((void*)m_returnFromBlock);
    };

    while (shouldContinue()) {
        // A branch in the delay slot of a branch that may be taken. When the first branch is taken, the
        // second one is relative to the first one's target, and its own delay slot is the instruction at
        // that target. Compile that path separately, then fall through to the not-taken path, which is
        // an ordinary branch with its delay slot after it.
        uint32_t* slotPtr =
            m_nextIsDelaySlot && m_pcWrittenBack && slotBranchTarget ? memory->getPointer<uint32_t>(m_pc) : nullptr;
        if (slotPtr && isBranch(*slotPtr)) {
            const uint32_t firstTarget = *slotBranchTarget;
            const bool alwaysTaken = m_linkedPC.has_value();
            const uint32_t slotPC = m_pc;
            jumpsInside = true;
            const auto savedLoads0 = m_delayedLoadInfo[0];
            const auto savedLoads1 = m_delayedLoadInfo[1];
            const auto savedCurrentLoad = m_currentDelayedLoad;
            const auto savedGTEQueue = m_gteQueue;
            const auto savedGTEEntryWindow = m_gteEntryWindow;
            const bool savedCu2Checked = m_cu2Checked;  // a CU2 check emitted on the taken path does not cover this one
            const auto savedCount = count;
            const auto savedExtra = extra;
            Label notTaken;

            flushRegs();
            gen.cmp(dword[contextPointer + PC_OFFSET], firstTarget);
            gen.jne(notTaken, Xbyak::CodeGenerator::T_NEAR);

            // Taken: the second branch, based on the first branch's target.
            m_inDelaySlot = true;
            m_nextIsDelaySlot = false;
            m_pcWrittenBack = false;
            m_slotBranchPC = slotPC - 4;
            m_instructionPC = slotPC;
            m_slotNextPC = firstTarget;
            const uint32_t code = m_regs.code = *slotPtr;
            m_pc = firstTarget;
            count++;
            markLine(slotPC);
            if (m_uncachedBlock) m_uncachedBlock->words.emplace_back(slotPC, code);
            if (((slotPC + 4) & 0xffc00000) == 0xbfc00000) extra++;
            m_instructionCount = count;
            m_romInstructionCount = extra;
            (*this.*m_recBSC[code >> 26])(code);
            if (!m_pcWrittenBack) {
                gen.mov(dword[contextPointer + PC_OFFSET], firstTarget + 4);
                m_pcWrittenBack = true;
            }
            processDelayedLoad();
            tickGTEWrites();
            // Its delay slot is the instruction at the first branch's target.
            m_nextIsDelaySlot = true;
            m_nestedSlotBranchPC = slotPC;
            compileInstruction();
            processDelayedLoad();
            tickGTEWrites();
            m_pcWrittenBack = true;
            endBlock();

            // Not taken: back to the state before the taken path and compile it the ordinary way.
            gen.L(notTaken);
            markedLine = 1;
            m_delayedLoadInfo[0] = savedLoads0;
            m_delayedLoadInfo[1] = savedLoads1;
            m_currentDelayedLoad = savedCurrentLoad;
            m_gteQueue = savedGTEQueue;
            m_gteEntryWindow = savedGTEEntryWindow;
            m_cu2Checked = savedCu2Checked;
            count = savedCount;
            extra = savedExtra;
            m_pc = slotPC;
            m_inDelaySlot = false;
            m_nextIsDelaySlot = true;
            // The second branch may leave the PC alone, so it has to be the ordinary one again.
            m_stopCompiling = false;
            m_pcWrittenBack = false;
            m_linkedPC = std::nullopt;
            if (alwaysTaken) break;  // Nothing gets here, and there may be no more code in memory
        }
        compileInstruction();
        processDelayedLoad();
        tickGTEWrites();
    }

    if (!m_uncachedBlock && (callback >= m_ramBlocks) && (callback < m_ramBlocks + m_ramSize / 4)) {
        const uint32_t words = (m_pc - startingPC) / 4;
        m_blockWords[callback - m_ramBlocks] = jumpsInside || (words > 255) ? 0 : words;
    }

    // A load in the last instruction before the end of a region has no next one to wait for.
    if (!m_stopCompiling && (m_delayedLoadInfo[0].active || m_delayedLoadInfo[1].active)) processDelayedLoad();

    flushRegs();
    emitGTEFlushQueue(false);
    if (!m_pcWrittenBack) {
        gen.mov(dword[contextPointer + PC_OFFSET], m_pc);
    }

    // If this was the block at 0x8003'0000 (Start of shell), don't link the PC in case we fastboot
    if (startingPC == 0x80030000) {
        m_linkedPC = std::nullopt;
    }
    // Nor to or from uncached blocks, which have to be entered through the dispatcher.
    if (m_uncachedBlock || (m_linkedPC && isUncached(*m_linkedPC))) {
        m_linkedPC = std::nullopt;
    }
    if constexpr (ENABLE_PROFILER) {
        endProfiling();
    }

    gen.add(qword[contextPointer + CYCLE_OFFSET],
            (count + extra * PCSX::Emulator::ROM_EXTRA_BIAS) * PCSX::Emulator::BIAS);  // Add block cycles;
    if (m_linkedPC && ENABLE_BLOCK_LINKING) {
        handleLinking(callback);
    } else {
        gen.jmp((void*)m_returnFromBlock);
    }

    // Block linking might have invalidated this block, so don't cache the pointer to the invalidated block.
    // Instead, read the callback address again
    return *callback;
}

void DynaRecCPU::recSpecial(uint32_t code) {
    const auto func = m_recSPC[code & 0x3f];  // Look up the opcode in our decoding LUT
    (*this.*func)(code);                      // Jump into the handler to recompile it
}

// Checks if the block being compiled is one of the kernel call vectors
// If so, emit a call to "InterceptBIOS", which handles the kernel call debugger features
// Also handles fast booting by intercepting the shell reached signal and setting pc to $ra if fastboot is on
void DynaRecCPU::handleKernelCall() {
    if (m_pc == 0x80030000) {
        handleShellReached();
        return;
    }

    const uint32_t pc = m_pc & PCSX::g_emulator->getRamMask();
    const uint32_t base = (m_pc >> 20) & 0xffc;
    if ((base != 0x000) && (base != 0x800) && (base != 0xa00))
        return;  // Mask out the segment, return if not a kernel call vector

    if (pc == 0xA0 || pc == 0xB0 || pc == 0xC0) {
        gen.mov(arg2, m_pc);
        emitMemberFunctionCall(&PCSX::R3000Acpu::InterceptBIOS<false>, this);
    }
}

// Emits a jump to the dispatcher if there's no block to link to.
// Otherwise, handle linking blocks
void DynaRecCPU::handleLinking(DynarecCallback* block) {
    // Don't link unless the next PC is valid, and there's over 1MB of free space in the code cache
    if (isPcValid(m_linkedPC.value()) && PCSX::g_emulator->m_mem->getPointer<uint32_t>(m_linkedPC.value()) &&
        gen.getRemainingSize() > 0x100000) {
        const auto nextPC = m_linkedPC.value();
        const auto nextBlockPointer = getBlockPointer(nextPC);
        const auto nextBlockOffset = (size_t)nextBlockPointer - (size_t)this;

        // Nothing but the dispatcher looks at the clock, so linked blocks must not form a loop. Follow the links
        // from there. The same RAM has one block for all segments, and a block that isn't compiled has no link. A row
        // that is too long to follow gets no link either.
        unsigned links = 0;
        for (auto* linked = nextBlockPointer; linked;) {
            if (linked == block || links++ == MAX_LINKS) {
                gen.jmp((void*)m_returnFromBlock);
                return;
            }
            const auto next = *linked == m_uncompiledBlock ? m_links.end() : m_links.find(linked);
            linked = next == m_links.end() ? nullptr : next->second;
        }
        // The next block is compiled from here, which takes some of the stack for each block in a row.
        const bool compiled = *nextBlockPointer != m_uncompiledBlock;
        if (!compiled && m_linkDepth == MAX_LINKS) {
            gen.jmp((void*)m_returnFromBlock);
            return;
        }
        m_links[block] = nextBlockPointer;

        // Events that are due go first, and the interrupts they raise.
        gen.mov(rcx, qword[contextPointer + CYCLE_OFFSET]);
        gen.cmp(rcx, qword[contextPointer + ((uintptr_t)&m_regs.lowestTarget - (uintptr_t)this)]);
        gen.jae((void*)m_returnFromBlock);
        loadAddress(rax, &PCSX::g_emulator->m_counters->m_psxNextCounter);
        gen.cmp(rcx, qword[rax]);
        gen.jae((void*)m_returnFromBlock);

        if (!compiled) {  // If the next block hasn't been compiled yet
            // Check that the block hasn't been invalidated/moved
            // The value will be patched later. Since all code is within the same 32MB segment,
            // We can get away with only checking the low 32 bits of the block pointer
            if (Xbyak::inner::IsInInt32(nextBlockOffset)) {
                gen.cmp(dword[contextPointer + nextBlockOffset], 0xcccccccc);
            } else {
                loadAddress(rax, nextBlockPointer);
                gen.cmp(dword[rax], 0xcccccccc);
            }

            const auto pointer = gen.getCurr<uint8_t*>();
            gen.jne((void*)m_returnFromBlock);  // Return if the block addr changed
            m_linkDepth++;
            recompile(nextPC, false);  // Fallthrough to next block
            m_linkDepth--;

            const uint32_t patchValue = (uint32_t)(uintptr_t)*nextBlockPointer;
            std::memcpy(pointer - 4, &patchValue, sizeof(patchValue));  // Patch comparison value
        } else {  // If it has already been compiled, link by jumping to the compiled code
            if (Xbyak::inner::IsInInt32(nextBlockOffset)) {
                gen.cmp(dword[contextPointer + nextBlockOffset], (uint32_t)(uintptr_t)*nextBlockPointer);
            } else {
                loadAddress(rax, nextBlockPointer);
                gen.cmp(dword[rax], (uint32_t)(uintptr_t)*nextBlockPointer);
            }

            gen.jne((void*)m_returnFromBlock);  // Return if the block addr changed
            gen.jmp((void*)*nextBlockPointer);  // Jump to linked block otherwise
        }
    } else {  // Can't link, so return to dispatcher
        gen.jmp((void*)m_returnFromBlock);
    }
}

void DynaRecCPU::handleShellReached() {
    Xbyak::Label alreadyReached;

    loadAddress(rax, &m_shellStarted);  // Check if shell has already been reached
    gen.cmp(Xbyak::util::byte[rax], 0);
    gen.jne(alreadyReached);  // Skip signalling that we've reached the shell if so

    loadThisPointer(arg1.cvt64());  // Signal that we've reached the shell
    call(signalShellReached);

    gen.jmp((void*)m_returnFromBlock);
    gen.L(alreadyReached);
}

// Peek at the next instruction to see if it has a read dependency on register "index"
// If it does, we need to emulate the load delay
DynaRecCPU::LoadDelayDependencyType DynaRecCPU::getLoadDelayDependencyType(int index) {
    // Always emulate load delays when there's a load in a branch delay slot
    if (m_stopCompiling && index != 0) return LoadDelayDependencyType::DependencyAcrossBlocks;

    if (index == 0) {  // Loads to $zero go to the void, so don't bother emulating it as a delayed load
        return LoadDelayDependencyType::NoDependency;
    }

    const uint32_t instruction = PCSX::g_emulator->m_mem->read32(m_pc, PCSX::Memory::ReadType::Instr);
    if (const auto* ptr = PCSX::g_emulator->m_mem->getPointer<uint32_t>(m_pc); ptr && m_uncachedBlock) {
        m_uncachedBlock->words.emplace_back(m_pc, instruction);  // The block may end before it
    }
    const auto rt = (instruction >> 16) & 0x1f;
    const auto rs = (instruction >> 21) & 0x1f;
    const auto opcode = instruction >> 26;
    enum : uint8_t { NoDep, DepIfRs, DepIfRt, DepIfRsOrRt };

    static constexpr uint8_t mainDependencyList[64] = {
        NoDep,   DepIfRs, NoDep,   NoDep,   DepIfRsOrRt, DepIfRsOrRt, DepIfRsOrRt, DepIfRsOrRt,  // 0x0-0x7
        DepIfRs, DepIfRs, DepIfRs, DepIfRs, DepIfRs,     DepIfRs,     DepIfRs,     NoDep,        // 0x8-0xF
        NoDep,   NoDep,   NoDep,   NoDep,   NoDep,       NoDep,       NoDep,       NoDep,        // 0x10-0x17
        NoDep,   NoDep,   NoDep,   NoDep,   NoDep,       NoDep,       NoDep,       NoDep,        // 0x18-0x1F
        DepIfRs, DepIfRs, DepIfRs, DepIfRs, DepIfRs,     DepIfRs,     DepIfRs,     NoDep,        // 0x20-0x27
        NoDep,   NoDep,   NoDep,   NoDep,   NoDep,       NoDep,       NoDep,       NoDep,        // 0x28-0x2F
        DepIfRs, DepIfRs, DepIfRs, DepIfRs, NoDep,       NoDep,       NoDep,       NoDep,        // 0x30-0x37
        DepIfRs, DepIfRs, DepIfRs, DepIfRs, NoDep,       NoDep,       NoDep,       NoDep,        // 0x38-0x3F
    };

    static constexpr uint8_t specialDependencyList[64] = {
        DepIfRsOrRt, NoDep,       DepIfRt,     DepIfRt,
        DepIfRsOrRt, NoDep,       DepIfRsOrRt, DepIfRsOrRt,  // 0x0-0x7
        DepIfRs,     DepIfRs,     NoDep,       NoDep,
        NoDep,       NoDep,       NoDep,       NoDep,  // 0x8-0xF
        NoDep,       DepIfRs,     NoDep,       DepIfRs,
        NoDep,       NoDep,       NoDep,       NoDep,  // 0x10-0x17
        DepIfRsOrRt, DepIfRsOrRt, DepIfRsOrRt, DepIfRsOrRt,
        NoDep,       NoDep,       NoDep,       NoDep,  // 0x18-0x1F
        DepIfRsOrRt, DepIfRsOrRt, DepIfRsOrRt, DepIfRsOrRt,
        DepIfRsOrRt, DepIfRsOrRt, DepIfRsOrRt, DepIfRsOrRt,  // 0x20-0x27
        NoDep,       NoDep,       DepIfRsOrRt, DepIfRsOrRt,
        NoDep,       NoDep,       NoDep,       NoDep,  // 0x28-0x2F
        NoDep,       NoDep,       NoDep,       NoDep,
        NoDep,       NoDep,       NoDep,       NoDep,  // 0x30-0x37
        NoDep,       NoDep,       NoDep,       NoDep,
        NoDep,       NoDep,       NoDep,       NoDep,  // 0x38-0x3F
    };

    uint8_t dependencyType = NoDep;
    switch (opcode) {
        case 0:  // Special instructions
            dependencyType = specialDependencyList[instruction & 0x3F];
            break;
        case 0x10: {  // COP0 instructions also need special handling
            // MTC0 reads the register, and MFC0 to it cancels our pending load
            return ((rs == 4 || rs == 0) && rt == index) ? LoadDelayDependencyType::DependencyInsideBlock
                                                         : LoadDelayDependencyType::NoDependency;
        } break;
        case 0x12: {  // COP2 instructions too
            // MTC2 and CTC2 read the register, and MFC2 or CFC2 to it cancels our pending load
            return (isGTEMove(instruction) && rt == index) ? LoadDelayDependencyType::DependencyInsideBlock
                                                           : LoadDelayDependencyType::NoDependency;
            break;
        }
        case 0x28:  // SB
            // The Lua function of an exec slot can read any register, and doesn't see the loaded value yet.
            if (m_gprs[rs].isConst() && isExecSlotPort(m_gprs[rs].val + int16_t(instruction))) {
                return LoadDelayDependencyType::DependencyInsideBlock;
            }
            dependencyType = DepIfRsOrRt;
            break;
        case 0x20:  // LB
        case 0x21:  // LH
        case 0x23:  // LW
        case 0x24:  // LBU
        case 0x25:  // LHU
        case 0x22:  // LWL
        case 0x26:  // LWR
                    // A load into the same register in the delay slot cancels our pending load, so we emulate the delay
                    // and let the next load cancel it. LWL/LWR merge with the pending value instead, which never lands
                    // on its own.
        case 0x29:  // SH
        case 0x2a:  // SWL
        case 0x2b:  // SW
        case 0x2e:  // SWR
            dependencyType = DepIfRsOrRt;
            break;
        default:
            dependencyType = mainDependencyList[opcode];
            break;
    }

    switch (dependencyType) {
        case NoDep:
            return LoadDelayDependencyType::NoDependency;
        case DepIfRs:
            return (index == rs) ? LoadDelayDependencyType::DependencyInsideBlock
                                 : LoadDelayDependencyType::NoDependency;
        case DepIfRt:
            return (index == rt) ? LoadDelayDependencyType::DependencyInsideBlock
                                 : LoadDelayDependencyType::NoDependency;
        case DepIfRsOrRt:
            return (index == rs || index == rt) ? LoadDelayDependencyType::DependencyInsideBlock
                                                : LoadDelayDependencyType::NoDependency;
    }

    // Unreachable, but returning nothing would technically be UB.
    abort();
    return LoadDelayDependencyType::NoDependency;
}
#endif  // DYNAREC_X86_64
