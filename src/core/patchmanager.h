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

#pragma once

#include <stdint.h>

#include <map>
#include <span>
#include <vector>

namespace PCSX {

class PatchManager {
  public:
    struct Patch {
        enum class Type : uint8_t { None, Return, NOP };

        Patch(uint32_t addr, Type type) : addr(addr), type(type) {}

        uint32_t addr;
        bool active = false;
        Type type;
        uint64_t activation = 0;
    };

    int getNumPatches() const { return (int)m_patches.size(); }
    const Patch& getPatch(int index) const { return m_patches[index]; }

    int registerPatch(uint32_t address, Patch::Type type);
    int findPatch(uint32_t address) const;
    void deletePatch(uint32_t index);
    void deleteAllPatches();
    void deactivateAll();
    void activateAll();

    void doPatch(int index) { doPatch(m_patches[index]); }
    void undoPatch(int index) { undoPatch(m_patches[index]); }

  private:
    // What a patched word held before its first active patch, and how many are active on it. Patches can overlap, and
    // then the word shows the one switched on last.
    struct Word {
        uint32_t original = 0;
        unsigned patches = 0;
    };

    static uint32_t physical(uint32_t address) { return address & 0x1fffffff; }
    static std::span<const uint32_t> codeOf(Patch::Type type);
    uint32_t newestCodeAt(uint32_t address) const;
    void doPatch(Patch& patch);
    void undoPatch(Patch& patch);

    std::vector<Patch> m_patches;
    std::map<uint32_t, Word> m_words;
    uint64_t m_activations = 0;
};

}  // namespace PCSX
