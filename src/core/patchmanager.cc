/***************************************************************************
 *   Copyright (C) 2024 PCSX-Redux authors                                 *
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

#include "core/patchmanager.h"

#include <algorithm>

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"

std::span<const uint32_t> PCSX::PatchManager::codeOf(Patch::Type type) {
    static constexpr uint32_t c_return[] = {0x03e00008, 0};
    static constexpr uint32_t c_nop[] = {0};
    switch (type) {
        case Patch::Type::Return:
            return c_return;
        case Patch::Type::NOP:
            return c_nop;
        default:
            return {};
    }
}

int PCSX::PatchManager::registerPatch(uint32_t address, Patch::Type type) {
    auto it = std::upper_bound(m_patches.begin(), m_patches.end(), address,
                               [](uint32_t address, const Patch& patch) { return address < patch.addr; });
    it = m_patches.emplace(it, address, type);
    doPatch(*it);
    return int(it - m_patches.begin());
}

void PCSX::PatchManager::doPatch(Patch& patch) {
    if (patch.active) return;
    uint32_t address = patch.addr;
    for (const uint32_t code : codeOf(patch.type)) {
        // Read the original code each time, as the game can load something else while a patch is inactive.
        auto [word, inserted] = m_words.try_emplace(physical(address));
        if (inserted) word->second.original = g_emulator->m_mem->read32(address);
        word->second.patches++;
        g_emulator->m_mem->write32(address, code);
        address += 4;
    }
    patch.active = true;
    patch.activation = ++m_activations;
    g_emulator->m_cpu->invalidateCache();
}

void PCSX::PatchManager::undoPatch(Patch& patch) {
    if (!patch.active) return;
    patch.active = false;
    uint32_t address = patch.addr;
    for (size_t i = 0; i < codeOf(patch.type).size(); i++) {
        auto word = m_words.find(physical(address));
        if (--word->second.patches == 0) {
            g_emulator->m_mem->write32(address, word->second.original);
            m_words.erase(word);
        } else {
            g_emulator->m_mem->write32(address, newestCodeAt(address));
        }
        address += 4;
    }
    g_emulator->m_cpu->invalidateCache();
}

uint32_t PCSX::PatchManager::newestCodeAt(uint32_t address) const {
    uint64_t newest = 0;
    uint32_t ret = 0;
    for (const auto& patch : m_patches) {
        const auto code = codeOf(patch.type);
        const uint32_t index = (physical(address) - physical(patch.addr)) / 4;
        if (!patch.active || index >= code.size() || patch.activation <= newest) continue;
        newest = patch.activation;
        ret = code[index];
    }
    return ret;
}

int PCSX::PatchManager::findPatch(uint32_t address) const {
    int idx = 0;
    for (const Patch& patch : m_patches) {
        // The same word is visible in several segments
        if (physical(patch.addr) == physical(address)) {
            return idx;
        }
        idx++;
    }
    return -1;
}

void PCSX::PatchManager::deletePatch(uint32_t index) {
    if (m_patches[index].active) undoPatch(m_patches[index]);
    m_patches.erase(m_patches.begin() + index);
}

void PCSX::PatchManager::deleteAllPatches() {
    deactivateAll();
    m_patches.clear();
}

void PCSX::PatchManager::deactivateAll() {
    for (Patch& patch : m_patches) {
        if (patch.active) {
            undoPatch(patch);
        }
    }
}

void PCSX::PatchManager::activateAll() {
    for (Patch& patch : m_patches) {
        if (!patch.active) {
            doPatch(patch);
        }
    }
}
