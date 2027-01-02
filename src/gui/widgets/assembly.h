/***************************************************************************
 *   Copyright (C) 2019 PCSX-Redux authors                                 *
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

#include <list>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "core/disr3000a.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "gui/widgets/filedialog.h"
#include "support/eventbus.h"
#include "support/settings.h"

namespace PCSX {

class Memory;
class GUI;

namespace Widgets {

class Assembly : private Disasm {
  public:
    typedef Setting<bool, TYPESTRING("FollowPC"), false> FollowPC;
    typedef Setting<bool, TYPESTRING("PseudoFilling"), true> PseudoFilling;
    typedef Setting<bool, TYPESTRING("Pseudo"), true> Pseudo;
    typedef Setting<bool, TYPESTRING("DelaySlotNotch"), true> DelaySlotNotch;
    typedef Setting<bool, TYPESTRING("JumpArrows"), false> JumpArrows;
    typedef Setting<int, TYPESTRING("Columns"), 4> Columns;
    typedef Setting<int, TYPESTRING("Region"), 0> Region;
    typedef Setting<bool, TYPESTRING("Symbols"), false> Symbols;
    typedef Settings<FollowPC, PseudoFilling, Pseudo, DelaySlotNotch, JumpArrows, Columns, Region, Symbols>
        ViewSettings;

    Assembly(bool& show, ViewSettings& view, std::vector<std::string>& favorites)
        : m_show(show),
          m_listener(g_system->m_eventBus),
          m_view(view),
          m_symbolsFileDialog(l_("Load Symbols"), favorites) {
        m_listener.listen<Events::GUI::JumpToPC>([this](const auto& event) {
            m_jumpToPC = event.pc;
            m_show = true;
        });
        memset(m_jumpAddressString, 0, sizeof(m_jumpAddressString));
    }
    bool draw(GUI* gui, psxRegisters* registers, Memory* memory, const char* title);
    // The list of the symbols, in a window of its own
    void drawSymbols();

    bool& m_show;

  private:
    EventBus::Listener m_listener;
    ViewSettings& m_view;
    bool& m_followPC = m_view.get<FollowPC>().value;
    bool& m_pseudoFilling = m_view.get<PseudoFilling>().value;
    bool& m_pseudo = m_view.get<Pseudo>().value;
    bool& m_delaySlotNotch = m_view.get<DelaySlotNotch>().value;
    bool& m_displayArrowForJumps = m_view.get<JumpArrows>().value;
    int& m_numColumns = m_view.get<Columns>().value;
    int& m_region = m_view.get<Region>().value;  // index into c_regions: which physical block the view shows
    char m_jumpAddressString[20];
    uint32_t m_previousPC = 0;
    FileDialog<> m_symbolsFileDialog;
    std::vector<std::pair<uint32_t, uint32_t>> m_arrows;

    // Disasm section
    void sameLine();
    void comma();
    const uint8_t* ptr(uint32_t addr);
    void jumpToMemory(uint32_t addr, unsigned size, unsigned editorIndex = 0);
    uint8_t mem8(uint32_t addr);
    uint16_t mem16(uint32_t addr);
    uint32_t mem32(uint32_t addr);
    virtual void Invalid() final;
    virtual void OpCode(std::string_view) final;
    virtual void GPR(uint8_t reg) final;
    virtual void CP0(uint8_t reg) final;
    virtual void CP2C(uint8_t reg) final;
    virtual void CP2D(uint8_t reg) final;
    virtual void HI() final;
    virtual void LO() final;
    virtual void Imm16(int16_t value) final;
    virtual void Imm16u(uint16_t value) final;
    virtual void Imm32(uint32_t value) final;
    virtual void Target(uint32_t value) final;
    virtual void Sa(uint8_t value) final;
    virtual void OfB(int16_t offset, uint8_t reg, int size) final;
    virtual void BranchDest(uint32_t value) final;
    virtual void Offset(uint32_t addr, int size) final;
    virtual void SyscallName(const char*) final;
    bool m_gotArg = false;
    bool m_notch = false;
    bool m_notchAfterSkip[2] = {false, false};
    psxRegisters* m_registers;
    uint32_t m_currentAddr = 0;
    std::optional<uint32_t> m_jumpToPC;
    Memory* m_memory;
    uint32_t m_ramBase = 0x80000000;
    uint32_t m_assembleAddress;
    uint32_t m_symbolAddress;
    std::string m_assembleCode = "";
    std::string m_assembleStatus = "";
    std::string m_addSymbolName = "";

    struct symbolInfo {
        uint32_t addr;
    };

    // Several symbols can have the same name: functions that are static to their file, for one.
    std::multimap<std::string, uint32_t> m_symbolsCache;

    void rebuildSymbolsCache();
    void addMemoryEditorContext(uint32_t addr, int size);
    void addMemoryEditorSubMenu(uint32_t addr, int size);

    bool& m_showSymbols = m_view.get<Symbols>().value;

    // Range selection, in byte offsets into the region it was made in.
    int m_selectionRegion = -1;
    uint32_t m_selectionAnchor = 0;
    uint32_t m_selectionCursor = 0;
    bool m_selectionDragging = false;
    bool hasSelection() const { return m_selectionRegion >= 0; }
    std::string selectionAsText();
    std::string m_symbolFilter;
};

}  // namespace Widgets
}  // namespace PCSX
