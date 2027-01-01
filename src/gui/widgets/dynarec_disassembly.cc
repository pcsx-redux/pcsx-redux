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

// v1 wasm is interpreter-only, so there is no dynarec to disassemble.
#ifndef __EMSCRIPTEN__

#include "gui/widgets/dynarec_disassembly.h"

#include <capstone.h>

#include <algorithm>
#include <cinttypes>
#include <fstream>

#include "fmt/printf.h"
#include "gui/gui.h"
#include "imgui.h"

#if defined(DYNAREC_AA64)
static constexpr cs_arch c_arch = CS_ARCH_ARM64;
static constexpr cs_mode c_mode = CS_MODE_ARM;
#else
static constexpr cs_arch c_arch = CS_ARCH_X86;
static constexpr cs_mode c_mode = CS_MODE_64;
#endif

PCSX::Widgets::HostCodeListing::~HostCodeListing() {
    csh handle = m_handle;
    if (handle) cs_close(&handle);
}

void PCSX::Widgets::HostCodeListing::clear() {
    m_parts.clear();
    m_starts.clear();
}

size_t PCSX::Widgets::HostCodeListing::codeSize() const {
    size_t ret = 0;
    for (const auto& part : m_parts) ret += part.code.size();
    return ret;
}

bool PCSX::Widgets::HostCodeListing::load(const std::vector<R3000Acpu::HostCode>& parts) {
    clear();
    if (!m_handle) {
        csh handle;
        if (cs_open(c_arch, c_mode, &handle) != CS_ERR_OK) return false;
        // Goes on after bytes which aren't an instruction.
        cs_option(handle, CS_OPT_SKIPDATA, CS_OPT_ON);
        m_handle = handle;
    }
    cs_insn* insn = cs_malloc(m_handle);
    for (const auto& part : parts) {
        if (part.code.empty()) continue;
        m_parts.push_back({{part.code.begin(), part.code.end()}, part.offset, m_starts.size()});
        const uint8_t* const begin = m_parts.back().code.data();
        const uint8_t* code = begin;
        size_t left = part.code.size();
        uint64_t address = part.offset;
        while (left) {
            m_starts.push_back(code - begin);
            if (!cs_disasm_iter(m_handle, &code, &left, &address, insn)) break;
        }
    }
    cs_free(insn, 1);
    return true;
}

std::string PCSX::Widgets::HostCodeListing::line(size_t index) const {
    const auto next = std::upper_bound(m_parts.begin(), m_parts.end(), index,
                                       [](size_t index, const Part& part) { return index < part.first; });
    const auto& part = *std::prev(next);
    const uint32_t start = m_starts[index];
    const uint8_t* code = part.code.data() + start;
    size_t left = part.code.size() - start;
    uint64_t address = part.offset + start;
    cs_insn* insn = cs_malloc(m_handle);
    std::string ret;
    if (cs_disasm_iter(m_handle, &code, &left, &address, insn)) {
        ret = fmt::sprintf("0x%08" PRIx64 ":\t\t%-12s\t%s", insn->address, insn->mnemonic, insn->op_str);
    } else {
        ret = fmt::sprintf("0x%08" PRIx64 ":\t\t(%i bytes which are not an instruction)", address, left);
    }
    cs_free(insn, 1);
    return ret;
}

void PCSX::Widgets::Disassembly::writeFile() {
    std::ofstream file;
    // Open file - default location in resources directory
    file.open("DynarecDisassembly.txt", std::ios::app);
    // If file exists, write to it, otherwise return
    if (file) {
        for (size_t i = 0; i < m_listing.size(); i++) file << m_listing.line(i) << '\n';
    } else {
        PCSX::g_system->printf("Disassembler Error: failed to open output file for disassembly.\n");
        m_showError = true;
        return;
    }
    // Close out file
    file.close();
    // If bad bit is set, there was an error, return -1
    if (file.fail()) {
        PCSX::g_system->printf("Disassembler Error: failed to write disassembly to output file.\n");
        m_showError = true;
    }
}

void PCSX::Widgets::Disassembly::draw(GUI* gui, const char* title) {
    ImGui::SetNextWindowSize(ImVec2(520, 600), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(title, &m_show)) {
        ImGui::End();
        return;
    }
    // Disassemble button
    if (ImGui::Button(_("Disassemble Buffer"))) {
        disassembleBuffer();
    }
    ImGui::SameLine();
    // Save to File button
    if (ImGui::Button(_("Save to File"))) {
        writeFile();
    }
    // Error popup
    if (m_showError) {
        ImGui::OpenPopup(_("Disassembler Error"));
        if (ImGui::BeginPopupModal(_("Disassembler Error"), NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted(_("Disassembly Failed.\nCheck Logs"));
            if (ImGui::Button(_("Close"))) {
                ImGui::CloseCurrentPopup();
                m_showError = false;
            }
            ImGui::EndPopup();
        }
    }
    // Close error popup
    if (ImGui::BeginPopupContextItem()) {
        if (ImGui::MenuItem(_("Close Disassembler"))) {
            m_show = false;
        }
        ImGui::EndPopup();
    }

    ImGui::Separator();
    // Clear items button
    if (ImGui::SmallButton(_("Clear"))) {
        m_listing.clear();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(_("Copy"))) {
        std::string text;
        for (size_t i = 0; i < m_listing.size(); i++) text += m_listing.line(i) + '\n';
        ImGui::SetClipboardText(text.c_str());
    }

    // Options menu
    if (ImGui::BeginPopup("Options")) {
        ImGui::Checkbox(_("Monospace"), &m_mono);
        ImGui::EndPopup();
    }

    ImGui::SameLine();
    // Options, Filter
    if (ImGui::SmallButton(_("Options"))) {
        ImGui::OpenPopup("Options");
    }

    ImGui::SameLine();
    // Show buffer size returned from disassembly function
    ImGui::Text(_("Code size: %.2fMB"), (double)m_listing.codeSize() / (1024 * 1024));
    ImGui::Separator();

    if (m_mono) {
        gui->useMonoFont();
    }
    // Scrolling child window containing diassembly output
    ImGui::BeginChild("ScrollingRegion", ImVec2(0, -4), false, ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4, 1));  // Tighten spacing

    ImGuiListClipper clipper;
    clipper.Begin(int(m_listing.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
            ImGui::TextUnformatted(m_listing.line(i).c_str());
        }
    }

    ImGui::PopStyleVar();
    ImGui::EndChild();

    if (m_mono) {
        ImGui::PopFont();
    }

    ImGui::Separator();

    // Auto-focus on window apparition
    ImGui::SetItemDefaultFocus();

    ImGui::End();
}

void PCSX::Widgets::Disassembly::disassembleBuffer() {
    if (!m_listing.load(g_emulator->m_cpu->getHostCode())) {
        g_system->printf("Disassembler Error: Failed to initialize Capstone.\n");
        m_showError = true;
    }
}

#endif
