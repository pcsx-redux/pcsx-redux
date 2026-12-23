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

#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"

int PCSX::PatchManager::registerPatch(uint32_t address, Patch::Type type) {
    int index = (int)m_patches.size();
    Patch patch = Patch(address, type);
    doPatch(patch);
    m_patches.push_back(patch);
    std::sort(m_patches.begin(), m_patches.end(), [](Patch const& a, Patch const& b) { return a.addr < b.addr; });
    return index;
}

void PCSX::PatchManager::doPatch(Patch& patch) {
    switch (patch.type) {
        case PatchManager::Patch::Type::Return:
            // Read the original code each time, as the game can load something else while a patch is inactive.
            patch.org0 = g_emulator->m_mem->read32(patch.addr);
            patch.org1 = g_emulator->m_mem->read32(patch.addr + 4);
            g_emulator->m_mem->write32(patch.addr, 0x03e00008);
            g_emulator->m_mem->write32(patch.addr + 4, 0);
            g_emulator->m_cpu->invalidateCache();
            break;

        case PatchManager::Patch::Type::NOP:
            patch.org0 = g_emulator->m_mem->read32(patch.addr);
            g_emulator->m_mem->write32(patch.addr, 0);
            g_emulator->m_cpu->invalidateCache();
            break;

        default:
            return;
    }
    patch.active = true;
}

void PCSX::PatchManager::undoPatch(Patch& patch) {
    switch (patch.type) {
        case PatchManager::Patch::Type::Return:
            g_emulator->m_mem->write32(patch.addr, patch.org0);
            g_emulator->m_mem->write32(patch.addr + 4, patch.org1);
            g_emulator->m_cpu->invalidateCache();
            break;

        case PatchManager::Patch::Type::NOP:
            g_emulator->m_mem->write32(patch.addr, patch.org0);
            g_emulator->m_cpu->invalidateCache();
            break;

        default:
            return;
    }
    patch.active = false;
}

int PCSX::PatchManager::findPatch(uint32_t address) const {
    int idx = 0;
    for (const Patch& patch : m_patches) {
        // The same word is visible in several segments
        if (((patch.addr ^ address) & 0x1fffffff) == 0) {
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
