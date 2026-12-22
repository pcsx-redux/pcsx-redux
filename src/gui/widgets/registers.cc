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

#include "gui/widgets/registers.h"

#include <cmath>
#include <numbers>

#include "core/debug.h"
#include "core/disr3000a.h"
#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/system.h"
#include "fmt/format.h"
#include "gui/gui.h"
#include "imgui.h"
#include "imgui_stdlib.h"

void PCSX::Widgets::Registers::breakpointItem(const char* label, unsigned index, bool write, bool available) {
    auto& debugger = g_emulator->m_debug;
    const auto type = write ? Debug::BreakpointType::GprWrite : Debug::BreakpointType::GprRead;
    const std::string source = _("GUI");
    const Debug::Breakpoint* existing = nullptr;
    auto& tree = debugger->getTree();
    for (auto bp = tree.begin(); bp != tree.end(); bp++) {
        if ((bp->type() == type) && (bp->address() == index) && (bp->width() == 1) && (bp->source() == source)) {
            existing = &*bp;
            break;
        }
    }
    if (ImGui::MenuItem(label, nullptr, existing != nullptr)) {
        if (existing) {
            debugger->removeBreakpoint(existing);
        } else {
            debugger->addBreakpoint(index, type, 1, source)->skipKernel(true);
        }
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", available ? _("Outside the kernel. The Breakpoints window has more options.")
                                          : _("Needs the interpreter, with the debugger enabled."));
    }
}

void PCSX::Widgets::Registers::contextMenu(const char* name, uint32_t reg, uint32_t radix, int index) {
    std::string contextLabel = fmt::format(f_("Context##{}"), name);
    if (ImGui::BeginPopupContextItem(contextLabel.c_str())) {
        if (ImGui::MenuItem(_("Go to in Assembly"))) {
            g_system->m_eventBus->signal(PCSX::Events::GUI::JumpToPC{reg});
        }
        if (ImGui::MenuItem(_("Go to in Memory Editor"))) {
            g_system->m_eventBus->signal(PCSX::Events::GUI::JumpToMemory{reg, 1});
        }
        if (ImGui::MenuItem(_("Copy Value"))) {
            char strVal[20];
            if (radix == 16) {
                std::snprintf(strVal, sizeof(strVal), "%8.8x", reg);
            } else {
                std::snprintf(strVal, sizeof(strVal), "%d", (int32_t)reg);
            }
            ImGui::SetClipboardText(strVal);
        }
        if (index > 0) {
            const bool available =
                !g_emulator->m_cpu->isDynarec() &&
                g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::Debug>();
            ImGui::Separator();
            ImGui::BeginDisabled(!available);
            breakpointItem(_("Break on read"), index, false, available);
            breakpointItem(_("Break on write"), index, true, available);
            ImGui::EndDisabled();
        }
        ImGui::EndPopup();
    }
}

void PCSX::Widgets::Registers::updateRegisterValue(PCSX::psxRegisters* registers, const std::string& val, int reg,
                                                   int radix) {
    if (val.empty()) return;
    char* endPtr = nullptr;
    uint32_t newReg;
    if (radix == 16) {
        uint64_t parsed = strtoull(val.c_str(), &endPtr, 16);
        if (*endPtr || parsed > UINT32_MAX) return;
        newReg = (uint32_t)parsed;
    } else {
        int64_t parsed = strtoll(val.c_str(), &endPtr, 10);
        if (*endPtr || parsed < INT32_MIN || parsed > UINT32_MAX) return;
        newReg = (uint32_t)parsed;
    }
    if (reg == 34) {
        g_emulator->m_cpu->setPC(newReg);
    } else {
        g_emulator->m_cpu->setGPR(reg, newReg);
    }
}

void PCSX::Widgets::Registers::drawPending(PCSX::psxRegisters* registers) {
    // What the next step still commits: a load or a branch whose delay slot is next.
    // The recompilers keep neither between blocks, so there is nothing to show there.
    auto& cpu = g_emulator->m_cpu;
    if (cpu->isDynarec()) return;
    for (auto& pending : cpu->m_delayedLoadInfo) {
        if (pending.active) {
            uint32_t value = (registers->GPR.r[pending.index] & pending.mask) | pending.value;
            ImGui::TextUnformatted(
                fmt::format(f_("load: {} <- {:08x}"), PCSX::Disasm::s_disRNameGPR[pending.index], value).c_str());
            ImGui::SetItemTooltip("%s", _("Still in flight: the next step writes it to the register."));
        }
        if (pending.pcActive) {
            ImGui::TextUnformatted(fmt::format(f_("branch: -> {:08x}"), pending.pcValue).c_str());
            ImGui::SetItemTooltip("%s", _("Taken after the next step, which is its delay slot."));
        }
    }
}

void PCSX::Widgets::Registers::draw(PCSX::GUI* gui, PCSX::psxRegisters* registers, const char* title) {
    ImGui::SetNextWindowPos(ImVec2(1040, 20), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(210, 512), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(title, &m_show)) {
        ImGui::End();
        return;
    }

    if (ImGui::BeginTabBar(_("Registers"))) {
        gui->useMonoFont();
        if (ImGui::BeginTabItem("GPR")) {
            unsigned counter = 0;

            static const uint8_t colorIndices[34] = {0, 1, 2, 2, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 1,
                                                     1, 1, 1, 1, 1, 1, 1, 2, 2, 0, 0, 1, 1, 1, 1, 0, 0};

            static const ImVec4 colors[3] = {
                ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
                ImVec4(0.0f, 1.0f, 1.0f, 1.0f),
                ImVec4(1.0f, 1.0f, 1.0f, 1.0f),
            };

            ImGui::PushItemWidth(100);

            for (auto& reg : registers->GPR.r) {
                const char* name;
                if (counter >= 32) {
                    switch (counter) {
                        case 32:
                            name = "lo";
                            break;
                        case 33:
                            name = "hi";
                            break;
                        default:
                            name = "??";
                            break;
                    }
                } else {
                    name = PCSX::Disasm::s_disRNameGPR[counter];
                }

                ImGui::TextColored(colors[colorIndices[counter]], "%s:", name);
                ImGui::SameLine();

                char label[8];
                std::snprintf(label, sizeof(label), "##%2d", counter);
                std::string val = fmt::format("{0:08x}", reg);
                if (ImGui::InputText(label, &val,
                                     ((counter == 0) ? ImGuiInputTextFlags_ReadOnly : 0) |
                                         ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue |
                                         ImGuiInputTextFlags_AutoSelectAll) ||
                    ImGui::IsItemDeactivatedAfterEdit()) {
                    updateRegisterValue(registers, val, counter, 16);
                }

                if (counter > 0) {
                    contextMenu(label, reg, 16, counter);
                    ImGui::SameLine();
                    ImGui::PushItemWidth(120);

                    char label2[8];
                    std::snprintf(label2, sizeof(label2), "##i%2d", counter);
                    std::string val2 = fmt::format("{0}", (int32_t)reg);
                    if (ImGui::InputText(label2, &val2,
                                         ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_EnterReturnsTrue |
                                             ImGuiInputTextFlags_AutoSelectAll) ||
                        ImGui::IsItemDeactivatedAfterEdit()) {
                        updateRegisterValue(registers, val2, counter, 10);
                    }
                    std::snprintf(label2, sizeof(label2), "##ic%2d", counter);
                    contextMenu(label2, reg, 10, counter);
                    ImGui::PopItemWidth();
                }

                counter++;
            }

            ImGui::Separator();
            ImGui::Text("pc:");
            ImGui::SameLine();
            std::string valPC = fmt::format("{0:08x}", registers->pc);
            if (ImGui::InputText("##pc", &valPC,
                                 ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue |
                                     ImGuiInputTextFlags_AutoSelectAll) ||
                ImGui::IsItemDeactivatedAfterEdit()) {
                updateRegisterValue(registers, valPC, counter, 16);
            }
            contextMenu("##pc", registers->pc, 16);
            ImGui::PopItemWidth();

            drawPending(registers);

            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("CP0")) {
            unsigned counter = 0;
            for (auto& reg : registers->CP0.r) {
                const char* name = PCSX::Disasm::s_disRNameCP0[counter++];
                ImGui::Text("%9s: %08x", name, reg);
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("CP2D")) {
            ImGui::Checkbox(_("Show fixed point"), &m_showFixed);
            auto v0 = registers->CP2D.n.v0;
            if (m_showFixed) {
                ImGui::Text("v0  : {% 3.5f, % 3.5f, % 3.5f}", fixedToFloat(v0.x), fixedToFloat(v0.y),
                            fixedToFloat(v0.z));
            } else {
                ImGui::Text("v0  : {%i, %i, %i}", v0.x, v0.y, v0.z);
            }
            auto v1 = registers->CP2D.n.v1;
            if (m_showFixed) {
                ImGui::Text("v1  : {% 3.5f, % 3.5f, % 3.5f}", fixedToFloat(v1.x), fixedToFloat(v1.y),
                            fixedToFloat(v1.z));
            } else {
                ImGui::Text("v1  : {%i, %i, %i}", v1.x, v1.y, v1.z);
            }
            auto v2 = registers->CP2D.n.v2;
            if (m_showFixed) {
                ImGui::Text("v2  : {% 3.5f, % 3.5f, % 3.5f}", fixedToFloat(v2.x), fixedToFloat(v2.y),
                            fixedToFloat(v2.z));
            } else {
                ImGui::Text("v2  : {%i, %i, %i}", v2.x, v2.y, v2.z);
            }
            auto rgb = registers->CP2D.n.rgb;
            ImGui::Text("rgb : {%i, %i, %i, %i}", rgb.r, rgb.g, rgb.b, rgb.c);
            ImGui::Text("otz : %i", registers->CP2D.n.otz);
            if (m_showFixed) {
                ImGui::Text("ir0 : % 3.5f", fixedToFloat(registers->CP2D.n.ir0));
            } else {
                ImGui::Text("ir0 : %i", registers->CP2D.n.ir0);
            }
            if (m_showFixed) {
                ImGui::Text("ir1 : % 3.5f", fixedToFloat(registers->CP2D.n.ir1));
            } else {
                ImGui::Text("ir1 : %i", registers->CP2D.n.ir1);
            }
            if (m_showFixed) {
                ImGui::Text("ir2 : % 3.5f", fixedToFloat(registers->CP2D.n.ir2));
            } else {
                ImGui::Text("ir2 : %i", registers->CP2D.n.ir2);
            }
            if (m_showFixed) {
                ImGui::Text("ir3 : % 3.5f", fixedToFloat(registers->CP2D.n.ir3));
            } else {
                ImGui::Text("ir3 : %i", registers->CP2D.n.ir3);
            }
            auto sxy0 = registers->CP2D.n.sxy0;
            ImGui::Text("sxy0: {%i, %i}", sxy0.x, sxy0.y);
            auto sxy1 = registers->CP2D.n.sxy1;
            ImGui::Text("sxy1: {%i, %i}", sxy1.x, sxy1.y);
            auto sxy2 = registers->CP2D.n.sxy2;
            ImGui::Text("sxy2: {%i, %i}", sxy2.x, sxy2.y);
            auto sxyp = registers->CP2D.n.sxyp;
            ImGui::Text("sxyp: {%i, %i}", sxyp.x, sxyp.y);
            auto sz0 = registers->CP2D.n.sz0;
            ImGui::Text("sz0 : %i", sz0.z);
            auto sz1 = registers->CP2D.n.sz1;
            ImGui::Text("sz1 : %i", sz1.z);
            auto sz2 = registers->CP2D.n.sz2;
            ImGui::Text("sz2 : %i", sz2.z);
            auto sz3 = registers->CP2D.n.sz3;
            ImGui::Text("sz3 : %i", sz3.z);
            auto rgb0 = registers->CP2D.n.rgb0;
            ImGui::Text("rgb0: {%i, %i, %i, %i}", rgb0.r, rgb0.g, rgb0.b, rgb0.c);
            auto rgb1 = registers->CP2D.n.rgb1;
            ImGui::Text("rgb1: {%i, %i, %i, %i}", rgb1.r, rgb1.g, rgb1.b, rgb1.c);
            auto rgb2 = registers->CP2D.n.rgb2;
            ImGui::Text("rgb2: {%i, %i, %i, %i}", rgb2.r, rgb2.g, rgb2.b, rgb2.c);
            if (m_showFixed) {
                ImGui::Text("mac0: % 3.5f", fixedToFloat(registers->CP2D.n.mac0));
            } else {
                ImGui::Text("mac0: %i", registers->CP2D.n.mac0);
            }
            if (m_showFixed) {
                ImGui::Text("mac1: % 3.5f", fixedToFloat(registers->CP2D.n.mac1));
            } else {
                ImGui::Text("mac1: %i", registers->CP2D.n.mac1);
            }
            if (m_showFixed) {
                ImGui::Text("mac2: % 3.5f", fixedToFloat(registers->CP2D.n.mac2));
            } else {
                ImGui::Text("mac2: %i", registers->CP2D.n.mac2);
            }
            if (m_showFixed) {
                ImGui::Text("mac3: % 3.5f", fixedToFloat(registers->CP2D.n.mac3));
            } else {
                ImGui::Text("mac3: %i", registers->CP2D.n.mac3);
            }
            auto irgb = registers->CP2D.n.irgb;
            ImGui::Text("irgb: {%i, %i, %i}", irgb & 0x1f, (irgb >> 5) & 0x1f, (irgb >> 10) & 0x1f);
            auto orgb = registers->CP2D.n.orgb;
            ImGui::Text("orgb: {%i, %i, %i}", orgb & 0x1f, (orgb >> 5) & 0x1f, (orgb >> 10) & 0x1f);
            ImGui::Text("lzcs: %i", registers->CP2D.n.lzcs);
            ImGui::Text("lzcr: %i", registers->CP2D.n.lzcr);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("CP2C")) {
            ImGui::Checkbox(_("Show fixed point"), &m_showFixed);
            auto showFixed = m_showFixed;
            auto displayMatrixPlain = [](SMatrix3D matrix, const char* name) {
                ImGui::Text("   [%5i, %5i, %5i]", matrix.m11, matrix.m12, matrix.m13);
                ImGui::Text("%s: [%5i, %5i, %5i]", name, matrix.m21, matrix.m22, matrix.m23);
                ImGui::Text("   [%5i, %5i, %5i]", matrix.m31, matrix.m32, matrix.m33);
            };
            auto displayMatrixFixed = [](SMatrix3D matrix, const char* name) {
                ImGui::Text("   [% 3.5f, % 3.5f, % 3.5f]", fixedToFloat(matrix.m11), fixedToFloat(matrix.m12),
                            fixedToFloat(matrix.m13));
                ImGui::Text("%s: [% 3.5f, % 3.5f, % 3.5f]", name, fixedToFloat(matrix.m21), fixedToFloat(matrix.m22),
                            fixedToFloat(matrix.m23));
                ImGui::Text("   [% 3.5f, % 3.5f, % 3.5f]", fixedToFloat(matrix.m31), fixedToFloat(matrix.m32),
                            fixedToFloat(matrix.m33));
            };
            auto displayMatrix = showFixed ? displayMatrixFixed : displayMatrixPlain;
            displayMatrix(registers->CP2C.n.rMatrix, "R");
            if (showFixed) {
                float m11 = fixedToFloat(registers->CP2C.n.rMatrix.m11);
                float m12 = fixedToFloat(registers->CP2C.n.rMatrix.m12);
                float m13 = fixedToFloat(registers->CP2C.n.rMatrix.m13);
                float m21 = fixedToFloat(registers->CP2C.n.rMatrix.m21);
                float m22 = fixedToFloat(registers->CP2C.n.rMatrix.m22);
                float m23 = fixedToFloat(registers->CP2C.n.rMatrix.m23);
                float m31 = fixedToFloat(registers->CP2C.n.rMatrix.m31);
                float m32 = fixedToFloat(registers->CP2C.n.rMatrix.m32);
                float m33 = fixedToFloat(registers->CP2C.n.rMatrix.m33);
                float c11 = m22 * m33 - m23 * m32;
                float c12 = m23 * m31 - m21 * m33;
                float c13 = m21 * m32 - m22 * m31;
                auto trace = m11 + m22 + m33;
                auto determinant = m11 * c11 + m12 * c12 + m13 * c13;
                ImGui::Text(" :: deter: % 3.5f", determinant);
                ImGui::Text(" :: trace: % 3.5f", trace);
                auto angle = std::acos((trace - 1.0) / 2.0);
                ImGui::Text(" :: angle: % 3.5f x Pi", angle / std::numbers::pi);
                float f = 1.0f / (2.0f * std::sin(angle));
                float x = (m32 - m23) * f;
                float y = (m13 - m31) * f;
                float z = (m21 - m12) * f;
                float magnitude = std::sqrt(x * x + y * y + z * z);
                x /= magnitude;
                y /= magnitude;
                z /= magnitude;
                ImGui::Text(" :: axis : {%3.5f, %3.5f, %3.5f}", x, y, z);
            }
            if (showFixed) {
                ImGui::Text("trX : % 3.5f", fixedToFloat(registers->CP2C.n.trX));
                ImGui::Text("trY : % 3.5f", fixedToFloat(registers->CP2C.n.trY));
                ImGui::Text("trZ : % 3.5f", fixedToFloat(registers->CP2C.n.trZ));
            } else {
                ImGui::Text("trX : %i", registers->CP2C.n.trX);
                ImGui::Text("trY : %i", registers->CP2C.n.trY);
                ImGui::Text("trZ : %i", registers->CP2C.n.trZ);
            }
            displayMatrix(registers->CP2C.n.lMatrix, "L");
            if (showFixed) {
                ImGui::Text("rbk : % 3.5f", fixedToFloat(registers->CP2C.n.rbk));
                ImGui::Text("gbk : % 3.5f", fixedToFloat(registers->CP2C.n.gbk));
                ImGui::Text("bbk : % 3.5f", fixedToFloat(registers->CP2C.n.bbk));
            } else {
                ImGui::Text("rbk : %i", registers->CP2C.n.rbk);
                ImGui::Text("gbk : %i", registers->CP2C.n.gbk);
                ImGui::Text("bbk : %i", registers->CP2C.n.bbk);
            }
            displayMatrix(registers->CP2C.n.cMatrix, "C");
            if (showFixed) {
                ImGui::Text("rfc : % 3.5f", fixedToFloat<4>(registers->CP2C.n.rfc));
                ImGui::Text("gfc : % 3.5f", fixedToFloat<4>(registers->CP2C.n.gfc));
                ImGui::Text("bfc : % 3.5f", fixedToFloat<4>(registers->CP2C.n.bfc));
                ImGui::Text("ofx : % 3.5f", fixedToFloat<16>(registers->CP2C.n.ofx));
                ImGui::Text("ofy : % 3.5f", fixedToFloat<16>(registers->CP2C.n.ofy));
                ImGui::Text("h   : % i", registers->CP2C.n.h);
                ImGui::Text("dqa : % 3.5f", fixedToFloat<8>(registers->CP2C.n.dqa));
                ImGui::Text("dqb : % 3.5f", fixedToFloat<24>(registers->CP2C.n.dqb));
                ImGui::Text("zsf3: % 3.5f", fixedToFloat(registers->CP2C.n.zsf3));
                ImGui::Text("zsf4: % 3.5f", fixedToFloat(registers->CP2C.n.zsf4));
            } else {
                ImGui::Text("rfc : %i", registers->CP2C.n.rfc);
                ImGui::Text("gfc : %i", registers->CP2C.n.gfc);
                ImGui::Text("bfc : %i", registers->CP2C.n.bfc);
                ImGui::Text("ofx : %i", registers->CP2C.n.ofx);
                ImGui::Text("ofy : %i", registers->CP2C.n.ofy);
                ImGui::Text("h   : %i", registers->CP2C.n.h);
                ImGui::Text("dqa : %i", registers->CP2C.n.dqa);
                ImGui::Text("dqb : %i", registers->CP2C.n.dqb);
                ImGui::Text("zsf3: %i", registers->CP2C.n.zsf3);
                ImGui::Text("zsf4: %i", registers->CP2C.n.zsf4);
            }
            ImGui::Text("flag: 0x%08x", registers->CP2C.n.flag);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(_("Misc"))) {
            ImGui::Text("pc   :");
            ImGui::SameLine();
            ImGui::PushItemWidth(100);
            std::string val = fmt::format("{0:08x}", registers->pc);
            if (ImGui::InputText("##pc", &val,
                                 ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue |
                                     ImGuiInputTextFlags_AutoSelectAll) ||
                ImGui::IsItemDeactivatedAfterEdit()) {
                updateRegisterValue(registers, val, 34, 16);
            }
            contextMenu("##pc", registers->pc, 16);
            ImGui::PopItemWidth();
            ImGui::Text("cycle: %08x", registers->cycle);
            ImGui::Text("sched: %08x", registers->scheduleMask);
            ImGui::EndTabItem();
        }
        ImGui::PopFont();
        ImGui::EndTabBar();
    }

    ImGui::End();
}
