/***************************************************************************
 *   Copyright (C) 2022 PCSX-Redux authors                                 *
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

#include "gui/widgets/memory_observer.h"

#ifdef MEMORY_OBSERVER_X86
#include <xbyak_util.h>
#endif

#include <algorithm>
#include <functional>
#include <iterator>
#include <magic_enum/magic_enum_all.hpp>
#include <utility>

#include "core/debug.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/system.h"
#include "imgui.h"
#include "imgui_stdlib.h"

PCSX::Widgets::MemoryObserver::MemoryObserver(bool& show, ViewSettings& view)
    : m_show(show), m_view(view), m_listener(g_system->m_eventBus) {
    m_listener.listen<PCSX::Events::GPU::VSync>([this](const auto& event) {
        for (const auto& addressValuePair : m_addressValuePairs) {
            if (addressValuePair.frozen) {
                const auto dataSize = getStrideFromValueType(addressValuePair.valueType);
                memcpy(g_emulator->m_mem->m_wram + addressValuePair.address - 0x80000000, &addressValuePair.frozenValue,
                       dataSize);
            }
        }
    });

#ifdef MEMORY_OBSERVER_X86
    const auto cpu = Xbyak::util::Cpu();
    m_useSIMD = cpu.has(Xbyak::util::Cpu::tAVX2);
#endif
}

const void* PCSX::Widgets::MemoryObserver::memmem(const void* haystack_, size_t n, const void* needle_, size_t m) {
    const uint8_t* haystack = reinterpret_cast<const uint8_t*>(haystack_);
    const uint8_t* needle = reinterpret_cast<const uint8_t*>(needle_);

    if ((m > n) || (m == 0) || (n == 0)) return nullptr;
    // The algo doesn't like it when the needle is too small.
    if (m == 1) return memchr(haystack, needle[0], n);

    // http://www-igm.univ-mlv.fr/~lecroq/string/node13.html#SECTION00130
    // Preprocessing
    size_t k = 1, l = 2;
    if (needle[0] == needle[1]) {
        k = 2;
        l = 1;
    }
    // Searching
    size_t j = 0;
    while (j <= (n - m)) {
        if (needle[1] != haystack[j + 1]) {
            j += k;
        } else {
            if ((memcmp(needle + 2, haystack + j + 2, m - 2) == 0) && (needle[0] == haystack[j])) {
                return static_cast<const void*>(haystack + j);
            }
            j += l;
        }
    }
    return nullptr;
}

void PCSX::Widgets::MemoryObserver::draw(const char* title) {
    if (!ImGui::Begin(title, &m_show)) {
        ImGui::End();
        return;
    }

    m_scanValueType = std::clamp(m_scanValueType, ScanValueType::Char, ScanValueType::Uint);
    // This bounds the text input into m_sequence, and only SIMD searches can pick something else than 255.
    if (!m_useSIMD || ((m_sequenceSize != 8) && (m_sequenceSize != 16))) m_sequenceSize = 255;

    if (ImGui::BeginTabBar("SearchTabBar")) {
        const uint8_t* const memData = g_emulator->m_mem->m_wram;
        const uint32_t memSize = 1024 * 1024 * (g_emulator->settings.get<PCSX::Emulator::Setting8MB>() ? 8 : 2);
        constexpr uint32_t memBase = 0x80000000;

        static constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                                      ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable |
                                                      ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersV;

        if (ImGui::BeginTabItem(_("Plain search"))) {
            bool gotEnter = ImGui::InputText(_("Pattern"), &m_plainSearchString, ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::Checkbox(_("Hex"), &m_plainHex);
            auto needleSize = 0;
            std::string needle;
            bool valid = true;
            if (m_plainHex) {
                char n = 0;
                bool gotOne = false;
                auto maybePushOne = [&]() {
                    if (gotOne) {
                        needle += n;
                        gotOne = false;
                        needleSize++;
                        n = 0;
                    } else {
                        gotOne = true;
                    }
                };
                for (auto c : m_plainSearchString) {
                    if (c >= '0' && c <= '9') {
                        n <<= 4;
                        n |= c - '0';
                        maybePushOne();
                    } else if (c >= 'a' && c <= 'f') {
                        n <<= 4;
                        n |= c - 'a' + 10;
                        maybePushOne();
                    } else if (c >= 'A' && c <= 'F') {
                        n <<= 4;
                        n |= c - 'A' + 10;
                        maybePushOne();
                    } else if (c == ' ') {
                        if (gotOne) {
                            needle += n;
                            gotOne = false;
                            needleSize++;
                            n = 0;
                        }
                    } else {
                        valid = false;
                        break;
                    }
                }
                if (gotOne) {
                    needle += n;
                    needleSize++;
                }
            } else {
                needleSize = m_plainSearchString.size();
                needle = m_plainSearchString;
            }
            if (!valid) {
                ImGui::BeginDisabled();
            }
            if (ImGui::Button(_("Search")) || (gotEnter && valid)) {
                auto ptr = memData;
                m_plainAddresses.clear();
                while (true) {
                    auto found = reinterpret_cast<const uint8_t*>(
                        memmem(ptr, memData + memSize - ptr, needle.c_str(), needleSize));
                    if (found) {
                        m_plainAddresses.push_back(memBase + static_cast<uint32_t>(found - memData));
                        ptr = reinterpret_cast<const uint8_t*>(found) + 1;
                    } else {
                        break;
                    }
                }
            }
            if (!valid) {
                ImGui::EndDisabled();
            }
            if (ImGui::BeginTable(_("Found values"), 3, tableFlags)) {
                ImGui::TableSetupColumn(_("Address"));
                ImGui::TableSetupColumn(_("Access"));
                ImGui::TableSetupColumn(_("Remove"));
                ImGui::TableHeadersRow();

                ImGuiListClipper clipper;
                clipper.Begin(m_plainAddresses.size());
                int rowToRemove = -1;
                while (clipper.Step()) {
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                        const auto& currentAddress = m_plainAddresses[row];

                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%x", currentAddress);
                        ImGui::TableSetColumnIndex(1);
                        auto buttonName = fmt::format(f_("Show in memory editor##{}"), row);
                        if (ImGui::Button(buttonName.c_str())) {
                            const uint32_t editorAddress = currentAddress - memBase;
                            g_system->m_eventBus->signal(
                                PCSX::Events::GUI::JumpToMemory{editorAddress, static_cast<unsigned>(needleSize)});
                        }
                        ImGui::TableSetColumnIndex(2);
                        auto removeButtonName = fmt::format(f_("╳##{}"), row);
                        if (ImGui::Button(removeButtonName.c_str())) {
                            rowToRemove = row;
                        }
                    }
                }
                ImGui::EndTable();
                if (rowToRemove != -1) {
                    m_plainAddresses.erase(m_plainAddresses.begin() + rowToRemove);
                }
            }
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(_("Delta-over-time search"))) {
            const auto stride = getStrideFromValueType(m_scanValueType);
            // With results on screen, the value input and the display options follow the type they were scanned as.
            const auto activeType =
                m_addressValuePairs.empty() ? m_scanValueType : m_addressValuePairs.front().valueType;

            if (ImGui::Button(_("New scan"))) {
                if (m_addressValuePairs.empty()) {
                    m_undoResults.clear();
                    m_value = getValueAsSelectedType(m_value);
                    int64_t memValue = 0;

                    auto evaluateBlock = [this](uint32_t address, int64_t blockValue) {
                        switch (m_scanType) {
                            case ScanType::ExactValue:
                                if (blockValue == m_value) {
                                    m_addressValuePairs.push_back({address, blockValue, m_scanValueType});
                                }
                                break;
                            case ScanType::GreaterThan:
                                if (blockValue > m_value) {
                                    m_addressValuePairs.push_back({address, blockValue, m_scanValueType});
                                }
                                break;
                            case ScanType::LessThan:
                                if (blockValue < m_value) {
                                    m_addressValuePairs.push_back({address, blockValue, m_scanValueType});
                                }
                                break;
                            case ScanType::Changed:
                            case ScanType::Unchanged:
                            case ScanType::Increased:
                            case ScanType::Decreased:
                                break;
                            case ScanType::UnknownInitialValue:
                                m_addressValuePairs.push_back({address, blockValue, m_scanValueType});
                                break;
                        }
                    };

                    for (uint32_t i = 0; i < memSize; ++i) {
                        const uint8_t currentByte = memData[i];
                        const uint8_t leftShift = 8 * (i % stride);
                        const uint32_t mask = 0xffffffff ^ (0xff << leftShift);
                        const int byteToWrite = currentByte << leftShift;
                        memValue = (memValue & mask) | byteToWrite;
                        memValue = getValueAsSelectedType(memValue);

                        if ((i + 1) % stride == 0) {
                            evaluateBlock(memBase + i + 1 - stride, memValue);
                            memValue = 0;
                        }
                    }
                } else {
                    m_undoResults = std::exchange(m_addressValuePairs, {});
                    m_undoScanType = m_scanType;
                    m_undoValue = m_value;
                    m_scanType = ScanType::ExactValue;
                }
            }

            ImGui::Checkbox(_("Hex"), &m_hex);

            if (!m_hex && getStrideFromValueType(activeType) > 1) {
                ImGui::SameLine();
                ImGui::Checkbox(_("Display as fixed-point values"), &m_fixedPoint);
            }

            const auto currentScanValueType = magic_enum::enum_name(m_scanValueType);
            if (ImGui::BeginCombo(_("Value type"), currentScanValueType.data())) {
                for (auto v : magic_enum::enum_values<ScanValueType>()) {
                    bool selected = (v == m_scanValueType);
                    auto name = magic_enum::enum_name(v);
                    if (ImGui::Selectable(name.data(), selected)) {
                        m_scanValueType = v;
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }

            if (!m_addressValuePairs.empty()) {
                const auto resultsTypeName = magic_enum::enum_name(activeType);
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled(
                    "%s", fmt::format(f_("Results were scanned as {}, and Next keeps using that type. The Value type "
                                         "above applies to the next New scan."),
                                      resultsTypeName)
                              .c_str());
                ImGui::PopTextWrapPos();
            }

            const auto currentScanType = magic_enum::enum_name(m_scanType);
            if (ImGui::BeginCombo(_("Scan type"), currentScanType.data())) {
                for (auto v : magic_enum::enum_values<ScanType>()) {
                    bool selected = (v == m_scanType);
                    auto name = magic_enum::enum_name(v);
                    if (ImGui::Selectable(name.data(), selected)) {
                        m_scanType = v;
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }

            bool InputDisabled = (m_scanType != ScanType::ExactValue && m_scanType != ScanType::GreaterThan &&
                                  m_scanType != ScanType::LessThan);

            if (InputDisabled) {
                ImGui::BeginDisabled();
            }

            ImGui::InputScalar(_("Value"), ImGuiDataType_S64, &m_value, NULL, NULL, m_hex ? "%x" : "%i",
                               m_hex ? ImGuiInputTextFlags_CharsHexadecimal : ImGuiInputTextFlags_CharsDecimal);
            if (m_addressValuePairs.empty()) {
                m_value = getValueAsSelectedType(m_value);
            }

            if (InputDisabled) {
                ImGui::EndDisabled();
            }

            ImGui::BeginDisabled(!comparesToEarlierScan(m_scanType));
            ImGui::Checkbox(_("Compare to first scan"), &m_compareToFirst);
            ImGui::EndDisabled();

            ImGui::Separator();
            if (!m_addressValuePairs.empty() && ImGui::Button(_("Next"))) {
                auto doesntMatchCriterion = [this, memData, memSize](const AddressValuePair& addressValuePair) {
                    const uint32_t address = addressValuePair.address;
                    const auto entryType = addressValuePair.valueType;
                    const int64_t memValue = getValueAsType(
                        entryType, getMemValue(address, memData, memSize, memBase, getStrideFromValueType(entryType)));
                    const int64_t value = getValueAsType(entryType, m_value);
                    const int64_t earlier =
                        m_compareToFirst ? addressValuePair.firstValue : addressValuePair.scannedValue;

                    switch (m_scanType) {
                        case ScanType::ExactValue:
                            return memValue != value;
                        case ScanType::GreaterThan:
                            return memValue <= value;
                        case ScanType::LessThan:
                            return memValue >= value;
                        case ScanType::Changed:
                            return memValue == earlier;
                        case ScanType::Unchanged:
                            return memValue != earlier;
                        case ScanType::Increased:
                            return memValue <= earlier;
                        case ScanType::Decreased:
                            return memValue >= earlier;
                        case ScanType::UnknownInitialValue:
                            return true;
                    }

                    return true;
                };

                m_undoResults = std::exchange(m_addressValuePairs, {});
                m_undoScanType = m_scanType;
                m_undoValue = m_value;
                std::copy_if(m_undoResults.begin(), m_undoResults.end(), std::back_inserter(m_addressValuePairs),
                             std::not_fn(doesntMatchCriterion));

                if (m_addressValuePairs.empty()) {
                    m_scanType = ScanType::ExactValue;
                } else {
                    for (auto& addressValuePair : m_addressValuePairs) {
                        const auto entryType = addressValuePair.valueType;
                        addressValuePair.scannedValue =
                            getValueAsType(entryType, getMemValue(addressValuePair.address, memData, memSize, memBase,
                                                                  getStrideFromValueType(entryType)));
                    }
                }
            }

            if (!m_undoResults.empty()) {
                if (!m_addressValuePairs.empty()) ImGui::SameLine();
                if (ImGui::Button(_("Undo last scan"))) undoLastScan();
            }

            ImGui::Separator();
            if (!m_addressValuePairs.empty() && ImGui::Button(_("Freeze all"))) {
                for (auto& addressValuePair : m_addressValuePairs) {
                    addressValuePair.frozen = true;
                    const auto entryType = addressValuePair.valueType;
                    addressValuePair.frozenValue =
                        getValueAsType(entryType, getMemValue(addressValuePair.address, memData, memSize, memBase,
                                                              getStrideFromValueType(entryType)));
                }
            }
            ImGui::SameLine();
            if (!m_addressValuePairs.empty() && ImGui::Button(_("Unfreeze all"))) {
                for (auto& addressValuePair : m_addressValuePairs) {
                    addressValuePair.frozen = false;
                }
            }
            ImGui::SameLine();
            if (!m_addressValuePairs.empty() && ImGui::Button(_("Remove frozen addresses"))) {
                std::erase_if(m_addressValuePairs, [](const AddressValuePair& pair) { return pair.frozen; });
            }

            if (ImGui::BeginTable(_("Found values"), 8, tableFlags)) {
                ImGui::TableSetupColumn(_("Address"));
                ImGui::TableSetupColumn(_("Current"));
                ImGui::TableSetupColumn(_("Previous"));
                ImGui::TableSetupColumn(_("First"));
                ImGui::TableSetupColumn(_("Freeze"));
                ImGui::TableSetupColumn(_("Access"));
                ImGui::TableSetupColumn(_("Add breakpoint"));
                ImGui::TableSetupColumn(_("Remove"));
                ImGui::TableHeadersRow();

                ImGuiListClipper clipper;
                clipper.Begin(m_addressValuePairs.size());
                int rowToRemove = -1;
                while (clipper.Step()) {
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                        auto& addressValuePair = m_addressValuePairs[row];
                        const uint32_t currentAddress = addressValuePair.address;
                        const auto entryType = addressValuePair.valueType;
                        const auto entryStride = getStrideFromValueType(entryType);
                        const auto memValue = getValueAsType(
                            entryType, getMemValue(currentAddress, memData, memSize, memBase, entryStride));
                        const bool displayAsFixedPoint = !m_hex && m_fixedPoint && entryStride > 1;
                        const bool as_uint = (entryType == ScanValueType::Uint);
                        const auto valueDisplayFormat = m_hex                 ? "%x"
                                                        : displayAsFixedPoint ? (as_uint ? "%u.%u" : "%i.%i")
                                                                              : (as_uint ? "%u" : "%i");

                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%x", currentAddress);
                        auto showValue = [&](int column, int64_t value) {
                            ImGui::TableSetColumnIndex(column);
                            if (displayAsFixedPoint) {
                                ImGui::Text(valueDisplayFormat, static_cast<int32_t>(value >> 12),
                                            static_cast<int32_t>(value & 0xfff));
                            } else {
                                ImGui::Text(valueDisplayFormat, static_cast<int32_t>(value));
                            }
                        };
                        showValue(1, memValue);
                        showValue(2, addressValuePair.scannedValue);
                        showValue(3, addressValuePair.firstValue);
                        ImGui::TableSetColumnIndex(4);
                        auto CheckboxName = fmt::format(f_("##{}"), row);
                        if (ImGui::Checkbox(CheckboxName.c_str(), &addressValuePair.frozen)) {
                            addressValuePair.frozenValue = memValue;
                        }
                        ImGui::TableSetColumnIndex(5);
                        auto showInMemEditorButtonName = fmt::format(f_("Show in memory editor##{}"), row);
                        if (ImGui::Button(showInMemEditorButtonName.c_str())) {
                            const uint32_t editorAddress = currentAddress - memBase;
                            g_system->m_eventBus->signal(PCSX::Events::GUI::JumpToMemory{editorAddress, entryStride});
                        }
                        ImGui::TableSetColumnIndex(6);
                        auto addReadBreakpointButtonName = fmt::format(f_("Read##{}"), row);
                        if (ImGui::Button(addReadBreakpointButtonName.c_str())) {
                            g_emulator->m_debug->addBreakpoint(currentAddress, Debug::BreakpointType::Read, entryStride,
                                                               _("Memory Observer"));
                        }
                        ImGui::SameLine();
                        auto addWriteBreakpointButtonName = fmt::format(f_("Write##{}"), row);
                        if (ImGui::Button(addWriteBreakpointButtonName.c_str())) {
                            g_emulator->m_debug->addBreakpoint(currentAddress, Debug::BreakpointType::Write,
                                                               entryStride, _("Memory Observer"));
                        }
                        ImGui::TableSetColumnIndex(7);
                        auto removeButtonName = fmt::format(f_("╳##{}"), row);
                        if (ImGui::Button(removeButtonName.c_str())) {
                            rowToRemove = row;
                        }
                    }
                }
                ImGui::EndTable();
                if (rowToRemove != -1) {
                    m_addressValuePairs.erase(m_addressValuePairs.begin() + rowToRemove);
                }
            }

            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(_("Pattern search"))) {
            if (m_useSIMD) {
                ImGui::TextUnformatted(_("Sequence size:"));
                ImGui::SameLine();
                if (ImGui::RadioButton(_("8 bytes (fast)"), &m_sequenceSize, 8) && strlen(m_sequence) > 8) {
                    m_sequence[8] = '\0';
                }
                ImGui::SameLine();
                if (ImGui::RadioButton(_("16 bytes (fast)"), &m_sequenceSize, 16) && strlen(m_sequence) > 16) {
                    m_sequence[16] = '\0';
                }
                ImGui::SameLine();
                ImGui::RadioButton(_("Arbitrary"), &m_sequenceSize, 255);
            }

            ImGui::InputText(_("Sequence"), m_sequence, m_sequenceSize + 1);

            ImGui::InputInt(C_("Search increment", "Step"), &m_step);

            if (m_step >= 1 && ImGui::Button(_("Search"))) {
                m_searchedSequenceLength = strlen(m_sequence);
                if (m_sequence[0] == '\0') {
                    m_addresses.clear();
                } else if (m_useSIMD && m_sequenceSize == 8 && m_searchedSequenceLength == 8) {
                    simd_populateAddressList<8>(memData, memBase, memSize);
                } else if (m_useSIMD && m_sequenceSize == 16 && m_searchedSequenceLength == 16) {
                    simd_populateAddressList<16>(memData, memBase, memSize);
                } else {
                    populateAddressList(memData, memBase, memSize);
                }
            }

            if (ImGui::BeginTable(_("Found values"), 2, tableFlags)) {
                ImGui::TableSetupColumn(_("Address"));
                ImGui::TableSetupColumn(_("Access"));
                ImGui::TableHeadersRow();

                ImGuiListClipper clipper;
                clipper.Begin(m_addresses.size());
                while (clipper.Step()) {
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                        const auto& currentAddress = m_addresses[row];

                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%x", currentAddress);
                        ImGui::TableSetColumnIndex(1);
                        auto buttonName = fmt::format(f_("Show in memory editor##{}"), row);
                        if (ImGui::Button(buttonName.c_str())) {
                            const uint32_t editorAddress = currentAddress - memBase;
                            g_system->m_eventBus->signal(PCSX::Events::GUI::JumpToMemory{
                                editorAddress, static_cast<unsigned>(m_searchedSequenceLength)});
                        }
                    }
                }
                ImGui::EndTable();
            }

            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }

    ImGui::End();
}

void PCSX::Widgets::MemoryObserver::undoLastScan() {
    // What is frozen now stays frozen, and an address that comes back isn't: the scan or the user
    // released it, and its old value must not be written again. Both lists are sorted by address.
    auto current = m_addressValuePairs.begin();
    for (auto& pair : m_undoResults) {
        while ((current != m_addressValuePairs.end()) && (current->address < pair.address)) ++current;
        const bool listed = (current != m_addressValuePairs.end()) && (current->address == pair.address);
        pair.frozen = listed && current->frozen;
        if (pair.frozen) pair.frozenValue = current->frozenValue;
    }
    m_addressValuePairs = std::exchange(m_undoResults, {});
    m_scanType = m_undoScanType;
    m_value = m_undoValue;
}

uint8_t PCSX::Widgets::MemoryObserver::getStrideFromValueType(ScanValueType valueType) {
    switch (valueType) {
        case ScanValueType::Char:
        case ScanValueType::Uchar:
            return 1;
        case ScanValueType::Short:
        case ScanValueType::Ushort:
            return 2;
        case ScanValueType::Int:
        case ScanValueType::Uint:
            return 4;
        default:
            throw std::runtime_error("Invalid value type.");
    }
}

int64_t PCSX::Widgets::MemoryObserver::getValueAsType(ScanValueType valueType, int64_t memValue) {
    switch (valueType) {
        case ScanValueType::Char:
            int8_t char_val;
            memcpy(&char_val, &memValue, 1);
            return char_val;
        case ScanValueType::Uchar:
            uint8_t uchar_val;
            memcpy(&uchar_val, &memValue, 1);
            return uchar_val;
        case ScanValueType::Short:
            short short_val;
            memcpy(&short_val, &memValue, 2);
            return short_val;
        case ScanValueType::Ushort:
            unsigned short ushort_val;
            memcpy(&ushort_val, &memValue, 2);
            return ushort_val;
        case ScanValueType::Int:
            int int_val;
            memcpy(&int_val, &memValue, 4);
            return int_val;
        case ScanValueType::Uint:
            unsigned int uint_val;
            memcpy(&uint_val, &memValue, 4);
            return uint_val;
        default:
            throw std::runtime_error("Invalid value type.");
    }
}

int PCSX::Widgets::MemoryObserver::getMemValue(uint32_t absoluteAddress, const uint8_t* memData, uint32_t memSize,
                                               uint32_t memBase, uint8_t stride) {
    int memValue = 0;
    const uint32_t relativeAddress = absoluteAddress - memBase;
    assert(relativeAddress < memSize);
    for (uint32_t i = relativeAddress; i < relativeAddress + stride; ++i) {
        const uint8_t currentByte = memData[i];
        const uint8_t leftShift = 8 * (i % stride);
        const uint32_t mask = 0xffffffff ^ (0xff << leftShift);
        const int byteToWrite = currentByte << leftShift;
        memValue = (memValue & mask) | byteToWrite;
    }
    return memValue;
}

std::vector<uint8_t> PCSX::Widgets::MemoryObserver::getShuffleResultsFor(const std::vector<uint8_t>& buffer) {
    const size_t bufferSize = buffer.size();
    auto results = std::vector<uint8_t>(bufferSize * bufferSize);

    auto shuffledBuffer = buffer;
    for (auto i = 0u; i < bufferSize; ++i) {
        std::shift_left(shuffledBuffer.begin(), shuffledBuffer.end(), 1);

        for (auto j = 0u; j < bufferSize; ++j) {
            results[i * bufferSize + j] = (shuffledBuffer[j] == buffer[j]);
        }
    }

    return results;
}

bool PCSX::Widgets::MemoryObserver::matchesPattern(const std::vector<uint8_t>& buffer,
                                                   const std::vector<uint8_t>& patternShuffleResults) {
    const size_t bufferSize = buffer.size();

    auto shuffledBuffer = buffer;
    for (auto i = 0u; i < bufferSize; ++i) {
        std::shift_left(shuffledBuffer.begin(), shuffledBuffer.end(), 1);

        for (auto j = 0u; j < bufferSize; ++j) {
            if (patternShuffleResults[i * bufferSize + j] != (shuffledBuffer[j] == buffer[j])) {
                return false;
            }
        }
    }

    return true;
}

void PCSX::Widgets::MemoryObserver::populateAddressList(const uint8_t* memData, uint32_t memBase, uint32_t memSize) {
    const auto sequenceSize = strlen(m_sequence);
    auto buffer = std::vector<uint8_t>(m_sequence, m_sequence + sequenceSize);
    const auto patternShuffleResults = getShuffleResultsFor(buffer);

    m_addresses.clear();
    if (sequenceSize == 0) return;
    for (auto i = 0; i + sequenceSize <= memSize; i += m_step) {
        std::copy_n(memData + i, sequenceSize, buffer.data());

        if (matchesPattern(buffer, patternShuffleResults)) {
            m_addresses.push_back(memBase + i);
        }
    }
}
