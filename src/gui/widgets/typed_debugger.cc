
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

#include "gui/widgets/typed_debugger.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <magic_enum/magic_enum_all.hpp>
#include <optional>
#include <regex>
#include <sstream>

#include "core/psxemulator.h"
#include "core/system.h"
#include "fmt/format.h"
#include "gui/gui.h"
#include "imgui.h"
#include "imgui_stdlib.h"
#include "mips-common/util/encoder.hh"

// An array longer than this only shows its first elements.
static constexpr uint32_t c_maxArrayElements = 65536;

// Empty for anything but a number that fits: the imported files can have anything in there.
static std::optional<uint32_t> parseNumber(std::string_view str, int base = 10) {
    if ((base == 16) && (str.starts_with("0x") || str.starts_with("0X"))) str.remove_prefix(2);
    uint32_t value;
    const char* end = str.data() + str.size();
    auto result = std::from_chars(str.data(), end, value, base);
    if ((result.ec != std::errc()) || (result.ptr != end)) return std::nullopt;
    return value;
}

void PCSX::Widgets::TypedDebugger::import(std::string_view fileContents, ImportType importType) {
    std::istringstream file(std::string(fileContents), std::ios_base::in);
    std::string line;
    while (std::getline(file, line)) {
        if (line.ends_with('\r')) line.pop_back();
        // For data types.
        std::string name;
        std::vector<FieldOrArgumentData> fields;

        // For functions.
        std::optional<uint32_t> address;
        DebuggerFunction func;

        std::stringstream ss(line);
        std::string s;
        int linePartsCounter = 0;
        while (std::getline(ss, s, ';')) {
            if (linePartsCounter == 0) {
                switch (importType) {
                    case ImportType::DataTypes:
                        // @todo: implement robust typedef handling.
                        if (s.starts_with('_')) {
                            s.erase(0, 1);
                        }
                        name = s;
                        ++linePartsCounter;
                        continue;
                        break;
                    case ImportType::Functions:
                        address = parseNumber(s, 16);
                        ++linePartsCounter;
                        continue;
                        break;
                    default:
                        break;
                }
            }
            if (importType == ImportType::Functions && linePartsCounter == 1) {
                func.name = s;
                ++linePartsCounter;
                continue;
            }

            FieldOrArgumentData data;
            // Allow the data type and field name to be just about anything, as
            // long as it's between commas. While usually C/C++/whatever
            // identifiers have some rules, in Ghidra you can really just set
            // just about any label you want so be as generous as possible when
            // accepting input.
            const std::regex dataRegex(R"(([^,]+),([^,]+),(\d+))");
            std::smatch matches;
            if (std::regex_match(s, matches, dataRegex)) {
                data.type = matches[1].str();
                data.name = matches[2].str();
                data.size = parseNumber(matches[3].str()).value_or(0);
            } else if (importType == ImportType::DataTypes) {
                continue;
            } else {
                // It still takes the place of an argument.
                data.type = data.name = "?";
            }

            switch (importType) {
                case ImportType::DataTypes:
                    fields.push_back(data);
                    break;
                case ImportType::Functions:
                    func.arguments.push_back(data);

                    ++linePartsCounter;
                    // Address + name + 4 arguments = 6.
                    if (linePartsCounter == 6) {
                        break;
                    }
                    break;
                default:
                    break;
            }
        }
        switch (importType) {
            case ImportType::DataTypes:
                m_structs[name] = fields;
                m_typeNames.push_back(name);
                break;
            case ImportType::Functions:
                // Without an address, the line isn't a function.
                if (!address) break;
                m_functionAddresses.push_back(*address);
                m_functions[*address] = func;
                break;
            default:
                break;
        }
    }

    if (importType == ImportType::DataTypes) {
        std::sort(m_typeNames.begin(), m_typeNames.end(), [](const std::string& left, const std::string& right) {
            const auto leftSize = left.size();
            const auto rightSize = right.size();
            for (size_t i = 0; i < std::min(leftSize, rightSize); ++i) {
                const auto lowerLeft = std::tolower(left[i]);
                const auto lowerRight = std::tolower(right[i]);
                if (lowerLeft < lowerRight) {
                    return true;
                } else if (lowerLeft > lowerRight) {
                    return false;
                }
            }
            return leftSize < rightSize;
        });
    }
}

PCSX::Widgets::TypedDebugger::TypedDebugger(bool& show, std::vector<std::string>& favorites)
    : m_show(show),
      m_listener(g_system->m_eventBus),
      m_importDataTypesFileDialog(l_("Import data types"), favorites),
      m_importFunctionsFileDialog(l_("Import functions"), favorites) {
    m_listener.listen<PCSX::Events::ExecutionFlow::Reset>([this](const auto& event) {
        g_emulator->m_debug->removeBreakpoints(m_watchBreakpoints);
        m_displayedWatchData.clear();
        m_disabledInstructions.clear();

        m_displayedFunctionData.clear();
        g_emulator->m_debug->removeBreakpoints(m_functionBreakpoints);
        m_disabledFunctions.clear();
    });

    m_listener.listen<PCSX::Events::ExecutionFlow::SaveStateLoaded>([this](const auto& event) {
        // When loading a savestate, ensure instructions and functions that have been toggled off are disabled, just in
        // case they weren't when the savestate was created.
        IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();

        for (const auto& disabledInstruction : m_disabledInstructions) {
            const auto instructionAddress = disabledInstruction.first;
            constexpr uint32_t nop = Mips::Encoder::nop();
            memFile->writeAt<uint32_t>(nop, instructionAddress);
        }

        for (const auto& disabledFunction : m_disabledFunctions) {
            const auto functionAddress = disabledFunction.first;
            using namespace Mips::Encoder;
            constexpr uint32_t jr_ra[2] = {jr(Reg::RA), nop()};
            memFile->writeAt(jr_ra, sizeof(jr_ra), functionAddress);
        }
    });
}

PCSX::Widgets::TypedDebugger::~TypedDebugger() {
    if (!m_watchBreakpoints.empty()) g_emulator->m_debug->removeBreakpoints(m_watchBreakpoints);
    if (!m_functionBreakpoints.empty()) g_emulator->m_debug->removeBreakpoints(m_functionBreakpoints);
}

void PCSX::Widgets::TypedDebugger::populate(WatchTreeNode* node, const std::vector<std::string>& parents) {
    const auto type = node->type;

    const std::regex arrayRegex(R"((.*)\[(\d+)\])");
    std::smatch matches;
    if (std::regex_match(type, matches, arrayRegex)) {
        const auto elementType = matches[1].str();
        const auto numChildren = parseNumber(matches[2].str()).value_or(0);
        if (numChildren == 0) return;

        size_t elementSize = 0;
        if (m_structs.contains(elementType)) {
            for (const auto& field : m_structs[elementType]) {
                elementSize += field.size;
            }
        } else {
            elementSize = node->size / numChildren;
        }

        for (size_t i = 0; i < std::min(numChildren, c_maxArrayElements); ++i) {
            WatchTreeNode newNode{elementType, std::string(node->name + "[" + std::to_string(i) + "]"), elementSize};
            node->children.push_back(newNode);
            populate(&node->children.back(), parents);
        }
    } else if (m_structs.contains(type)) {
        // A structure can't hold itself, but the imported file can say that it does.
        if (std::find(parents.begin(), parents.end(), type) != parents.end()) return;
        auto path = parents;
        path.push_back(type);
        const size_t numChildren = m_structs[type].size();

        for (size_t i = 0; i < numChildren; ++i) {
            const auto& field = m_structs[type][i];
            WatchTreeNode newNode{field.type, field.name, field.size};
            node->children.push_back(newNode);
            populate(&node->children.back(), path);
        }
    }
}

static bool equals(const char* lhs, const char* rhs) { return strcmp(lhs, rhs) == 0; }

static bool isPrimitive(const char* type) {
    // Don't test against "char" since char* is handled specially.
    return equals(type, "uchar") || equals(type, "u_char") || equals(type, "short") || equals(type, "ushort") ||
           equals(type, "u_short") || equals(type, "int") || equals(type, "long") || equals(type, "uint") ||
           equals(type, "u_int") || equals(type, "ulong") || equals(type, "u_long");
}

void PCSX::Widgets::TypedDebugger::displayBreakpointOptions(WatchTreeNode* node, const uint32_t address) {
    PCSX::Debug::BreakpointInvoker logReadsWritesInvoker =
        [this, node](const PCSX::Debug::Breakpoint* self, uint32_t address, unsigned width, const char* cause) {
            if (!node) {
                return false;
            }

            const auto pc = g_emulator->m_cpu->m_regs.pc;
            std::string_view funcName = getFunctionNameFromInstructionAddress(pc);
            if (funcName.empty()) {
                funcName = "Overlay?";
            }
            ReadWriteLogEntry::AccessType accessType = (equals(cause, "Read") || equals(cause, "ReadPause"))
                                                           ? ReadWriteLogEntry::AccessType::Read
                                                           : ReadWriteLogEntry::AccessType::Write;

            const bool pause = equals(cause, "ReadPause") || equals(cause, "WritePause");
            for (const auto& logEntry : node->logEntries) {
                if (logEntry.instructionAddress == pc) {
                    if (pause) {
                        g_system->pause();
                    }
                    return true;
                }
            }

            ReadWriteLogEntry newLogEntry{pc, funcName.data(), accessType};
            node->logEntries.push_back(newLogEntry);

            if (pause) {
                g_system->pause();
            }
            return true;
        };

    const auto logReadsWritesButtonName = fmt::format(f_("Log reads and writes##{}{}"), node->name.c_str(), address);
    if (ImGui::Button(logReadsWritesButtonName.c_str())) {
        auto* newReadBreakpoint = PCSX::g_emulator->m_debug->addBreakpoint(
            address, PCSX::Debug::BreakpointType::Read, node->size, _("Read"), logReadsWritesInvoker);
        auto* newWriteBreakpoint = PCSX::g_emulator->m_debug->addBreakpoint(
            address, PCSX::Debug::BreakpointType::Write, node->size, _("Write"), logReadsWritesInvoker);
        m_watchBreakpoints.push_back(newReadBreakpoint);
        m_watchBreakpoints.push_back(newWriteBreakpoint);
    }
    ImGui::SameLine();
    const auto readBreakpointButtonName = fmt::format(f_("Add read breakpoint##{}{}"), node->name.c_str(), address);
    if (ImGui::Button(readBreakpointButtonName.c_str())) {
        auto* newBreakpoint = PCSX::g_emulator->m_debug->addBreakpoint(
            address, PCSX::Debug::BreakpointType::Read, node->size, _("ReadPause"), logReadsWritesInvoker);
        m_watchBreakpoints.push_back(newBreakpoint);
    }
    ImGui::SameLine();
    const auto writeBreakpointButtonName = fmt::format(f_("Add write breakpoint##{}{}"), node->name.c_str(), address);
    if (ImGui::Button(writeBreakpointButtonName.c_str())) {
        auto* newBreakpoint = PCSX::g_emulator->m_debug->addBreakpoint(
            address, PCSX::Debug::BreakpointType::Write, node->size, _("WritePause"), logReadsWritesInvoker);
        m_watchBreakpoints.push_back(newBreakpoint);
    }

    if (node->logEntries.size() > 0) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();  // Name.
        bool open = ImGui::TreeNodeEx(fmt::format(f_("Display log entries##{}{}"), node->name.c_str(), address).c_str(),
                                      ImGuiTreeNodeFlags_SpanFullWidth);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TableNextColumn();  // Type.
        ImGui::TextUnformatted("--");
        ImGui::TableNextColumn();  // Size.
        ImGui::TextUnformatted("--");
        ImGui::TableNextColumn();  // Value.
        ImGui::TextUnformatted("--");
        ImGui::TableNextColumn();  // New value.
        ImGui::TextUnformatted("--");
        ImGui::TableNextColumn();  // Breakpoints.
        ImGui::PopStyleColor();
        if (open) {
            uint32_t accumulatedOffset = 0;
            for (const auto& logEntry : node->logEntries) {
                const auto instructionAddress = logEntry.instructionAddress;

                ImGui::TableNextRow();
                ImGui::TableNextColumn();  // Name.
                ImGui::TextUnformatted(logEntry.functionName.c_str());
                ImGui::TableNextColumn();  // Type.
                ImGui::Text("0x%x", instructionAddress);
                ImGui::TableNextColumn();  // Size.
                ImGui::TextUnformatted(magic_enum::enum_name(logEntry.accessType).data());
                ImGui::TableNextColumn();  // Value.
                const bool functionToggledOff = m_disabledInstructions.contains(instructionAddress);
                auto toggleButtonName = functionToggledOff ? fmt::format(f_("Re-enable##{}"), instructionAddress)
                                                           : fmt::format(f_("Disable##{}"), instructionAddress);
                if (ImGui::Button(toggleButtonName.c_str())) {
                    IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
                    if (functionToggledOff) {
                        memFile->writeAt(m_disabledInstructions[instructionAddress].data(), 4, instructionAddress);
                        m_disabledInstructions.erase(instructionAddress);
                    } else {
                        uint8_t instructions[4];
                        memFile->readAt(instructions, 4, instructionAddress);
                        m_disabledInstructions[instructionAddress] = std::to_array(instructions);
                        constexpr uint32_t nop = Mips::Encoder::nop();
                        memFile->writeAt(&nop, 4, instructionAddress);
                    }
                }
                ImGui::TableNextColumn();  // New value.
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
                ImGui::TextUnformatted("--");
                ImGui::PopStyleColor();
                ImGui::TableNextColumn();  // Breakpoints.
            }
            ImGui::TreePop();
        }
    }
}

std::string_view PCSX::Widgets::TypedDebugger::getFunctionNameFromInstructionAddress(uint32_t address) {
    if (m_instructionAddressToFunctionMap.contains(address)) {
        return m_instructionAddressToFunctionMap[address];
    } else {
        for (size_t i = 0; i + 1 < m_functionAddresses.size(); ++i) {
            if (address >= m_functionAddresses[i] && address < m_functionAddresses[i + 1]) {
                const auto knownAddress = m_functionAddresses[i];
                m_instructionAddressToFunctionMap[address] = m_functions[knownAddress].name;
                return m_instructionAddressToFunctionMap[address];
            }
        }
    }
    return std::string_view();
}

void PCSX::Widgets::TypedDebugger::displayNode(WatchTreeNode* node, const uint32_t currentAddress, bool watchView,
                                               bool addressOfPointer, uint32_t extraImGuiId) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();  // Name.
    std::string nameColumnString = fmt::format("{}\t@ {:#x}##{}", node->name, currentAddress, extraImGuiId);
    IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();

    const char* nodeType = node->type.c_str();
    const bool isPointer = node->type.back() == '*';
    uint32_t startAddress = currentAddress;
    if (isPointer && addressOfPointer) {
        startAddress = memFile->readAt<uint32_t>(currentAddress);
    }

    if (node->children.size() > 0) {  // If this is a struct, array or already populated pointer, display children.
        const bool isExpandable = !isPointer;
        const auto additionalTreeFlags =
            isExpandable ? ImGuiTreeNodeFlags_None
                         : (ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_Bullet | ImGuiTreeNodeFlags_NoTreePushOnOpen);

        // We need
        //      && isExpandable
        // because TreeNodeEx() always returns true for a non-expandable and therefore non-pushed tree, which would
        // lead us to try to pop a tree we haven't pushed.
        bool open =
            ImGui::TreeNodeEx(nameColumnString.c_str(), ImGuiTreeNodeFlags_SpanFullWidth | additionalTreeFlags) &&
            isExpandable;
        ImGui::TableNextColumn();  // Type.
        ImGui::TextUnformatted(node->type.c_str());
        ImGui::TableNextColumn();  // Size.
        ImGui::Text("%zu", node->size);
        ImGui::TableNextColumn();  // Value.
        if (isPointer) {
            ImGui::Text("0x%x", startAddress);
            ImGui::SameLine();
            const auto showMemButtonName = fmt::format(f_("Show in memory editor##{}{}"), currentAddress, extraImGuiId);
            if (ImGui::Button(showMemButtonName.c_str())) {
                g_system->m_eventBus->signal(PCSX::Events::GUI::JumpToMemory{startAddress, 4});
            }
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
            ImGui::TextUnformatted("--");
            ImGui::PopStyleColor();
        }
        ImGui::TableNextColumn();  // New value.
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextUnformatted("--");
        ImGui::PopStyleColor();
        ImGui::TableNextColumn();  // Breakpoints.
        if (watchView) {
            displayBreakpointOptions(node, currentAddress);
        } else {
            auto addToWatchButtonName = fmt::format(f_("Add to Watch tab##{}{}"), currentAddress, extraImGuiId);
            if (ImGui::Button(addToWatchButtonName.c_str())) {
                m_displayedWatchData.push_back({currentAddress, addressOfPointer, *node});
            }
        }
        if (open) {
            uint32_t accumulatedOffset = 0;
            for (int child_n = 0; child_n < node->children.size(); child_n++) {
                displayNode(&node->children[child_n], startAddress + accumulatedOffset, watchView, true);
                accumulatedOffset += node->children[child_n].size;
            }
            ImGui::TreePop();
        }
    } else if (isPointer) {  // If this is an unpopulated pointer, populate it.
        ImGui::TreeNodeEx(nameColumnString.c_str(), ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_Bullet |
                                                        ImGuiTreeNodeFlags_NoTreePushOnOpen |
                                                        ImGuiTreeNodeFlags_SpanFullWidth);
        ImGui::TableNextColumn();  // Type.
        ImGui::TextUnformatted(nodeType);
        // @todo: for pointers to non-char primitives, offer the option of displaying them as an array of a given
        // number of elements.
        if (isPrimitive(node->type.substr(0, node->type.find(' ')).c_str()) || equals(nodeType, "void *")) {
            ImGui::TableNextColumn();  // Size.
            ImGui::TextUnformatted("4");
            ImGui::TableNextColumn();  // Value.
            ImGui::Text("0x%x", startAddress);
            ImGui::SameLine();
            const auto showMemButtonName = fmt::format(f_("Show in memory editor##{}{}"), currentAddress, extraImGuiId);
            if (ImGui::Button(showMemButtonName.c_str())) {
                g_system->m_eventBus->signal(PCSX::Events::GUI::JumpToMemory{startAddress, 4});
            }
            ImGui::TableNextColumn();  // New value.
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
            ImGui::TextUnformatted("--");
            ImGui::PopStyleColor();
            ImGui::TableNextColumn();  // Breakpoints.
            if (watchView) {
                displayBreakpointOptions(node, currentAddress);
            }
            return;
        }
        if (equals(nodeType, "char *")) {
            memFile->rSeek(startAddress, SEEK_SET);
            auto str = memFile->gets();
            unsigned strLength = str.size() + 1;

            ImGui::TableNextColumn();  // Size.
            ImGui::Text("4 (string: %zu)", strLength);
            ImGui::TableNextColumn();  // Value.
            ImGui::Text("%s", str.c_str());
            ImGui::SameLine();
            const auto showMemButtonName = fmt::format(f_("Show in memory editor##{}{}"), currentAddress, extraImGuiId);
            if (ImGui::Button(showMemButtonName.c_str())) {
                const uint32_t editorAddress = startAddress;
                g_system->m_eventBus->signal(PCSX::Events::GUI::JumpToMemory{editorAddress, strLength});
            }
            ImGui::TableNextColumn();  // New value.
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
            ImGui::TextUnformatted("--");
            ImGui::PopStyleColor();
            ImGui::TableNextColumn();  // Breakpoints.
            if (watchView) {
                displayBreakpointOptions(node, currentAddress);
            }
            return;
        }
        const auto pointerType = node->type;
        const auto pointedToType = node->type.substr(0, node->type.size() - 2);
        node->type = pointedToType;
        populate(node);
        node->type = pointerType;
    } else {  // This is a primitive.
        ImGui::TreeNodeEx(nameColumnString.c_str(), ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_Bullet |
                                                        ImGuiTreeNodeFlags_NoTreePushOnOpen |
                                                        ImGuiTreeNodeFlags_SpanFullWidth);
        ImGui::TableNextColumn();  // Type.
        ImGui::TextUnformatted(node->type.c_str());
        ImGui::TableNextColumn();  // Size.
        ImGui::Text("%zu", node->size);
        ImGui::TableNextColumn();  // Value.
        auto value = memFile->readAt(node->size, startAddress);
        const auto* nodeType = node->type.c_str();
        printValue(nodeType, node->size, value);
        ImGui::TableNextColumn();  // New value.
        memFile->wSeek(startAddress, SEEK_SET);
        displayNewValueInput(nodeType, node->size, value, memFile, currentAddress);
        ImGui::TableNextColumn();  // Breakpoints.
        if (watchView) {
            displayBreakpointOptions(node, currentAddress);
        }
    }
}

void PCSX::Widgets::TypedDebugger::printValue(const char* type, size_t type_size, void* value) {
    Slice slice;
    slice.borrow(value, type_size);
    printValue(type, type_size, slice);
}

// Print value of the given type at the given address. If type is not a known
// primitive, it'll try to print something based on its size anyway.
void PCSX::Widgets::TypedDebugger::printValue(const char* type, size_t type_size, Slice value) {
    static char s[64];

    switch (type_size) {
        case 1:
            if (equals(type, "char")) {
                int8_t fieldValue = *value.data<int8_t>();
                ImGui::Text("Value: %d (0x%x)", fieldValue, fieldValue);
            } else {
                // We have a uchar or something of size 1.
                uint8_t fieldValue = *value.data<uint8_t>();
                ImGui::Text("Value: %u (0x%x)", fieldValue, fieldValue);
            }
            break;
        case 2:
            if (equals(type, "short")) {
                int16_t fieldValue = *value.data<int16_t>();
                ImGui::Text("Value: %hi (0x%x)", fieldValue, fieldValue);
            } else {
                // We have a ushort or something of size 2.
                uint16_t fieldValue = *value.data<uint16_t>();
                ImGui::Text("Value: %hu (0x%x)", fieldValue, fieldValue);
            }
            break;
        case 4:
            if (equals(type, "int") || equals(type, "long")) {
                int32_t fieldValue = *value.data<int32_t>();
                ImGui::Text("Value: %i (0x%x)", fieldValue, fieldValue);
            } else {
                // We have uint or something of size 4.
                uint32_t fieldValue = *value.data<uint32_t>();
                ImGui::Text("Value: %u (0x%x)", fieldValue, fieldValue);
            }
            break;
        default:
            ImGui::Text("Cannot yet print out value of type %s (size %zu)", type, type_size);
    }
}

// Make an input widget for the value at the given address of the given type. If
// type is not a known primitive, it'll try to allow editing of the value
// anyway.
void PCSX::Widgets::TypedDebugger::displayNewValueInput(const char* type, size_t type_size, const Slice& value,
                                                        IO<File>& memFile, uint32_t address) {
    static const int8_t step = 1;
    static const int8_t stepFast = 100;
    const auto signedFormat = m_hex ? "%x" : "%d";
    const auto unsignedFormat = m_hex ? "%x" : "%u";
    const auto inputFlags = m_hex ? ImGuiInputTextFlags_CharsHexadecimal : ImGuiInputTextFlags_CharsDecimal;

    switch (type_size) {
        case 1:
            if (equals(type, "char")) {
                m_newValues[address] = *value.data<int8_t>();
                if (ImGui::InputScalar(fmt::format("##{}", address).c_str(), ImGuiDataType_S8, &m_newValues[address],
                                       &step, &stepFast, signedFormat, inputFlags)) {
                    memFile->write<int8_t>(m_newValues[address]);
                }
            } else {
                // We have a uchar or something of size 1.

                m_newValues[address] = *value.data<uint8_t>();
                if (ImGui::InputScalar(fmt::format("##{}", address).c_str(), ImGuiDataType_U8, &m_newValues[address],
                                       &step, &stepFast, unsignedFormat, inputFlags)) {
                    memFile->write<uint8_t>(m_newValues[address]);
                }
            }
            break;
        case 2:
            if (equals(type, "short")) {
                m_newValues[address] = *value.data<int16_t>();
                if (ImGui::InputScalar(fmt::format("##{}", address).c_str(), ImGuiDataType_S16, &m_newValues[address],
                                       &step, &stepFast, signedFormat, inputFlags)) {
                    memFile->write<int16_t>(m_newValues[address]);
                }
            } else {
                // We have a ushort or something of size 2.
                m_newValues[address] = *value.data<uint16_t>();
                if (ImGui::InputScalar(fmt::format("##{}", address).c_str(), ImGuiDataType_U16, &m_newValues[address],
                                       &step, &stepFast, unsignedFormat, inputFlags)) {
                    memFile->write<uint16_t>(m_newValues[address]);
                }
            }
            break;
        case 4:
            if (equals(type, "int") || equals(type, "long")) {
                m_newValues[address] = *value.data<int32_t>();
                if (ImGui::InputScalar(fmt::format("##{}", address).c_str(), ImGuiDataType_S32, &m_newValues[address],
                                       &step, &stepFast, signedFormat, inputFlags)) {
                    memFile->write<int32_t>(m_newValues[address]);
                }
            } else {
                // We have uint or something of size 4.
                m_newValues[address] = *value.data<uint32_t>();
                if (ImGui::InputScalar(fmt::format("##{}", address).c_str(), ImGuiDataType_U32, &m_newValues[address],
                                       &step, &stepFast, unsignedFormat, inputFlags)) {
                    memFile->write<uint32_t>(m_newValues[address]);
                }
            }
            break;
        default:
            ImGui::Text("Cannot yet input value of type %s (size: %zu)", type, type_size);
    }
}

void PCSX::Widgets::TypedDebugger::draw(const char* title, GUI* gui) {
    if (!ImGui::Begin(title, &m_show)) {
        ImGui::End();
        return;
    }

    bool showImportDataTypesFileDialog = false;
    GUI::MarkDown md(gui);
    if (m_structs.empty()) {
        md.print(_(R"(
Data types can be imported from Ghidra using tools/ghidra_scripts/export_redux.py, which will
generate a redux_data_types.txt file in its folder, or from any text file where each line specifies the
data type's name and fields, separated by semi-colons; fields are specified in type-name-size tuples
whose elements are separated by commas.

For example:
```
CdlLOC;u_char,minute,1;u_char,second,1;u_char,sector,1;u_char,track,1;
```

Arrays are specified as `type[number]` and pointers as `type *`.)"));
        showImportDataTypesFileDialog = ImGui::Button(_("Import data types"));
        if (showImportDataTypesFileDialog) {
            m_importDataTypesFileDialog.openDialog();
        }
        if (m_importDataTypesFileDialog.draw()) {
            m_dataTypesFile = m_importDataTypesFileDialog.selected();
            if (!m_dataTypesFile.empty()) {
                std::ifstream file(reinterpret_cast<const char*>(m_dataTypesFile[0].c_str()));
                std::stringstream fileContents;
                fileContents << file.rdbuf();
                import(fileContents.str(), ImportType::DataTypes);
            }
        }
    }
    ImGui::Separator();

    bool showImportFunctionsFileDialog = false;
    if (m_functions.empty()) {
        md.print(_(R"(
Functions can be imported from Ghidra using tools/ghidra_scripts/export_redux.py, which will generate
a redux_funcs.txt file in its folder, or from any text file where each line specifies the function
address, name and arguments, separated by semi-colons; arguments are specified in type-name-size tuples
whose elements are separated by commas.

For example:
```
800148b8;task_main_800148B8;int,param_1,4;int,param_2,1;
```

Arrays and pointers are specified as for data types)"));
        showImportFunctionsFileDialog = ImGui::Button(_("Import functions"));
        if (showImportFunctionsFileDialog) {
            m_importFunctionsFileDialog.openDialog();
        }
        if (m_importFunctionsFileDialog.draw()) {
            m_functionsFile = m_importFunctionsFileDialog.selected();
            if (!m_functionsFile.empty()) {
                std::ifstream file(reinterpret_cast<const char*>(m_functionsFile[0].c_str()));
                std::stringstream fileContents;
                fileContents << file.rdbuf();
                import(fileContents.str(), ImportType::Functions);
            }
        }
    }

    if (m_structs.empty() || m_functions.empty()) {
        ImGui::End();
        return;
    }

    const auto showReimportButton = [this](const char* buttonText, const std::vector<PCSX::u8string>& fileToOpen,
                                           ImportType importType) {
        if (ImGui::Button(buttonText)) {
            if (!fileToOpen.empty()) {
                if (importType == ImportType::DataTypes) {
                    m_structs.clear();
                    m_typeNames.clear();
                } else {
                    m_functionAddresses.clear();
                    m_functions.clear();
                    m_instructionAddressToFunctionMap.clear();
                }
                std::ifstream file(reinterpret_cast<const char*>(fileToOpen[0].c_str()));
                std::stringstream fileContents;
                fileContents << file.rdbuf();
                import(fileContents.str(), importType);

                if (importType == ImportType::DataTypes) {
                    // Refresh displayed Watch data. The breakpoints are for the old sizes and children.
                    g_emulator->m_debug->removeBreakpoints(m_watchBreakpoints);
                    for (auto& data : m_displayedWatchData) {
                        // Refresh size.
                        const std::regex arrayRegex(R"((.*)\[(\d+)\])");
                        std::smatch matches;
                        auto type = data.node.type;
                        size_t numberOfElements = 1;
                        if (std::regex_match(type, matches, arrayRegex)) {
                            type = matches[1].str();
                            numberOfElements = parseNumber(matches[2].str()).value_or(0);
                        }

                        data.node.size = type.back() == '*' ? 4 : 0;
                        for (const auto& field : m_structs[type]) {
                            data.node.size += field.size;
                        }
                        data.node.size *= numberOfElements;

                        // Refresh children.
                        data.node.children.clear();
                        populate(&data.node);
                    }
                }
            }
        }
    };

    showReimportButton(_("Reimport data types from updated file"), m_dataTypesFile, ImportType::DataTypes);
    ImGui::SameLine();
    showReimportButton(_("Reimport functions from updated file"), m_functionsFile, ImportType::Functions);

    const float TEXT_BASE_WIDTH = ImGui::CalcTextSize("A").x;
    const float TEXT_BASE_HEIGHT = ImGui::GetTextLineHeightWithSpacing();

    static ImGuiTableFlags treeTableFlags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersV |
                                            ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_Resizable |
                                            ImGuiTableFlags_RowBg | ImGuiTableFlags_NoBordersInBody;

    if (ImGui::BeginTabBar(_("TypedDebuggerTabBar"))) {
        if (ImGui::BeginTabItem(_("Watch"))) {
            ImGuiInputTextFlags textFlags = ImGuiInputTextFlags_CharsHexadecimal |
                                            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll |
                                            ImGuiInputTextFlags_NoHorizontalScroll | ImGuiInputTextFlags_CallbackAlways;

            static std::string addressInputBuffer;
            ImGui::InputText("Address##data", &addressInputBuffer, textFlags);
            unsigned int addressInputValue = 0;
            sscanf(addressInputBuffer.c_str(), "%X", &addressInputValue);

            static std::string type;
            if (ImGui::BeginCombo("Type##combo", type.c_str())) {
                for (const auto& typeName : m_typeNames) {
                    bool isSelected = (type == typeName);
                    if (ImGui::Selectable(typeName.c_str(), isSelected)) {
                        type = typeName;
                    }
                    if (isSelected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }

            static bool createArray;
            ImGui::Checkbox("Array", &createArray);

            static int numberToCreate = 1;
            if (createArray) {
                ImGui::SameLine();
                ImGui::InputInt("Number", &numberToCreate);
            } else {
                numberToCreate = 1;
            }

            ImGui::SameLine();
            if (numberToCreate > 0 && ImGui::Button("Add") && !type.empty() && m_structs.contains(type)) {
                WatchTreeNode rootNode;
                const auto inputType = createArray ? fmt::format("{}[{}]", type, numberToCreate) : type;
                rootNode.type = inputType;
                rootNode.name = inputType;
                for (const auto& field : m_structs[type]) {
                    rootNode.size += field.size;
                }
                rootNode.size *= numberToCreate;
                populate(&rootNode);
                m_displayedWatchData.push_back({addressInputValue, true, rootNode});
            }
            ImGui::SameLine();
            if (ImGui::Button(_("Clear"))) {
                g_emulator->m_debug->removeBreakpoints(m_watchBreakpoints);
                m_displayedWatchData.clear();
            }
            if (m_watchBreakpoints.size() > 0) {
                ImGui::SameLine();
                if (ImGui::Button(_("Clear breakpoints"))) {
                    g_emulator->m_debug->removeBreakpoints(m_watchBreakpoints);
                }
            }
            if (m_disabledInstructions.size() > 0) {
                ImGui::SameLine();
                if (ImGui::Button(_("Restore disabled instructions"))) {
                    IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
                    for (const auto& instruction : m_disabledInstructions) {
                        const auto instructionAddress = instruction.first;
                        const auto& instructions = instruction.second;
                        memFile->writeAt(instructions.data(), 4, instructionAddress);
                    }
                    m_disabledInstructions.clear();
                }
            }

            ImGui::Checkbox("Input in hexadecimal", &m_hex);

            gui->useMonoFont();
            if (ImGui::BeginTable("WatchTable", 6, treeTableFlags)) {
                ImGui::TableSetupColumn(_("Name"));
                ImGui::TableSetupColumn(_("Type"));
                ImGui::TableSetupColumn(_("Size"));
                ImGui::TableSetupColumn(_("Value"));
                ImGui::TableSetupColumn(_("New value"));
                ImGui::TableSetupColumn(_("Breakpoints"), ImGuiTableColumnFlags_NoHide);
                ImGui::TableHeadersRow();

                for (auto& addressNodePair : m_displayedWatchData) {
                    displayNode(&addressNodePair.node, addressNodePair.address, true, addressNodePair.addressOfPointer);
                }

                ImGui::EndTable();
            }
            ImGui::PopFont();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(_("Functions"))) {
            if (ImGui::Button(_("Clear log"))) {
                m_displayedFunctionData.clear();
            }
            if (m_functionBreakpoints.size() > 0) {
                ImGui::SameLine();
                if (ImGui::Button(_("Clear breakpoints"))) {
                    g_emulator->m_debug->removeBreakpoints(m_functionBreakpoints);
                }
            }
            if (m_disabledFunctions.size() > 0) {
                ImGui::SameLine();
                if (ImGui::Button(_("Restore disabled functions"))) {
                    IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
                    for (const auto& function : m_disabledFunctions) {
                        const auto functionAddress = function.first;
                        const auto& instructionsToRestore = function.second;
                        memFile->writeAt(instructionsToRestore.data(), 8, functionAddress);
                    }
                    m_disabledFunctions.clear();
                }
            }

            gui->useMonoFont();
            ImVec2 outerSize{0.f, TEXT_BASE_HEIGHT * 30.f};
            if (ImGui::BeginTable(_("FunctionBreakpoints"), 6, treeTableFlags, outerSize)) {
                ImGui::TableSetupColumn(_("Name"));
                ImGui::TableSetupColumn(_("Type"));
                ImGui::TableSetupColumn(_("Size"));
                ImGui::TableSetupColumn(_("Value"));
                ImGui::TableSetupColumn(_("New value"));
                ImGui::TableSetupColumn(_("Breakpoints"), ImGuiTableColumnFlags_NoHide);
                ImGui::TableHeadersRow();

                for (auto& functionData : m_displayedFunctionData) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();  // Name.
                    const std::string nameColumnString =
                        fmt::format(f_("{}\t(called from {}\t@ {:#x})##{}"), functionData.functionName,
                                    functionData.callerName, functionData.callerAddress, functionData.id);
                    ImGui::TextUnformatted(nameColumnString.c_str());
                    ImGui::TableNextColumn();  // Type.
                    ImGui::TableNextColumn();  // Size.
                    ImGui::TableNextColumn();  // Value.
                    ImGui::TableNextColumn();  // New value.
                    ImGui::TableNextColumn();  // Breakpoints.
                    for (auto& argData : functionData.argData) {
                        if (auto* addressNodeTuple = std::get_if<AddressNodeTuple>(&argData)) {
                            displayNode(&addressNodeTuple->node, addressNodeTuple->address, false,
                                        addressNodeTuple->addressOfPointer, functionData.id);
                        } else if (auto* registerValue = std::get_if<ImmediateValue>(&argData)) {
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();  // Name.
                            ImGui::TreeNodeEx(registerValue->name.c_str(), ImGuiTreeNodeFlags_Leaf |
                                                                               ImGuiTreeNodeFlags_Bullet |
                                                                               ImGuiTreeNodeFlags_NoTreePushOnOpen |
                                                                               ImGuiTreeNodeFlags_SpanFullWidth);
                            ImGui::TableNextColumn();  // Type.
                            ImGui::TextUnformatted(registerValue->type.c_str());
                            ImGui::TableNextColumn();  // Size.
                            ImGui::Text("%zu", registerValue->size);
                            ImGui::TableNextColumn();  // Value.
                            printValue(registerValue->type.c_str(), registerValue->size, &registerValue->value);
                            ImGui::TableNextColumn();  // New value.
                            ImGui::TableNextColumn();  // Breakpoints.
                        } else {
                            assert(false);
                        }
                    }
                    ImGui::Separator();
                }
                ImGui::EndTable();
            }
            ImGui::PopFont();

            static ImGuiTableFlags functionTableFlags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                                                        ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersV |
                                                        ImGuiTableFlags_Resizable | ImGuiTableFlags_Reorderable |
                                                        ImGuiTableFlags_Hideable;

            gui->useMonoFont();
            if (ImGui::BeginTable(_("Functions"), 4, functionTableFlags)) {
                ImGui::TableSetupColumn(_("Address"));
                ImGui::TableSetupColumn(_("Name"));
                ImGui::TableSetupColumn(_("Breakpoints"));
                ImGui::TableSetupColumn(_("Toggle"));
                ImGui::TableHeadersRow();

                ImGuiListClipper clipper;
                clipper.Begin(m_functionAddresses.size());
                while (clipper.Step()) {
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                        const auto currentAddress = m_functionAddresses[row];

                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("0x%x", currentAddress);
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%s", m_functions[currentAddress].name.c_str());
                        ImGui::TableSetColumnIndex(2);
                        auto breakpointButtonName = fmt::format(f_("Add breakpoint##{}"), row);
                        PCSX::Debug::BreakpointInvoker invoker = [this, currentAddress](
                                                                     const PCSX::Debug::Breakpoint* self,
                                                                     uint32_t address, unsigned width,
                                                                     const char* cause) {
                            const auto& func = m_functions[currentAddress];

                            FunctionBreakpointData bpData;
                            static uint32_t id = 0;
                            bpData.id = id++;
                            bpData.functionName = func.name;

                            const auto& regs = g_emulator->m_cpu->m_regs.GPR.n;

                            // todo: handle arguments of greater size than a word that are passed by value.

                            // First, we handle up to 4 arguments passed in registers.
                            for (int i = 0; i < std::min(size_t{4}, func.arguments.size()); ++i) {
                                const auto& arg = func.arguments[i];
                                uint32_t regValue = 0;
                                switch (i) {
                                    case 0:
                                        regValue = regs.a0;
                                        break;
                                    case 1:
                                        regValue = regs.a1;
                                        break;
                                    case 2:
                                        regValue = regs.a2;
                                        break;
                                    case 3:
                                        regValue = regs.a3;
                                        break;
                                    default:
                                        assert(false);
                                }

                                if (arg.type.back() == '*') {
                                    WatchTreeNode argNode{arg.type, arg.name, arg.size};
                                    populate(&argNode);
                                    bpData.argData.push_back(AddressNodeTuple{regValue, false, argNode});
                                } else {
                                    bpData.argData.push_back(ImmediateValue{regValue, arg.type, arg.name, arg.size});
                                }
                            }

                            // Next, we handle arguments passed on the stack.
                            const auto sp = regs.sp;
                            auto stackArgAddress = sp + 0x10;
                            IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();

                            for (int i = 4; i < func.arguments.size(); ++i) {
                                const auto& arg = func.arguments[i];
                                uint32_t argValue = memFile->readAt<uint32_t>(stackArgAddress);

                                if (arg.type.back() == '*') {
                                    WatchTreeNode argNode{arg.type, arg.name, arg.size};
                                    populate(&argNode);
                                    bpData.argData.push_back(AddressNodeTuple{argValue, false, argNode});
                                } else {
                                    bpData.argData.push_back(ImmediateValue{argValue, arg.type, arg.name, arg.size});
                                }

                                stackArgAddress += arg.size;
                            }

                            const auto ra = g_emulator->m_cpu->m_regs.GPR.n.ra;
                            std::string_view callerName = getFunctionNameFromInstructionAddress(ra);
                            if (callerName.empty()) {
                                callerName = "Overlay?";
                            }
                            bpData.callerName = callerName;
                            bpData.callerAddress = ra;

                            m_displayedFunctionData.push_back(bpData);

                            g_system->pause();
                            return true;
                        };
                        if (ImGui::Button(breakpointButtonName.c_str())) {
                            auto* newBreakpoint = g_emulator->m_debug->addBreakpoint(
                                currentAddress, Debug::BreakpointType::Exec, 4, _("Typed Debugger"), invoker);
                            m_functionBreakpoints.push_back(newBreakpoint);
                        }
                        ImGui::TableSetColumnIndex(3);
                        const bool functionToggledOff = m_disabledFunctions.contains(currentAddress);
                        auto toggleButtonName = functionToggledOff ? fmt::format(f_("Re-enable##{}"), row)
                                                                   : fmt::format(f_("Disable##{}"), row);
                        if (ImGui::Button(toggleButtonName.c_str())) {
                            IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
                            if (functionToggledOff) {
                                memFile->writeAt(m_disabledFunctions[currentAddress].data(), 8, currentAddress);
                                m_disabledFunctions.erase(currentAddress);
                            } else {
                                uint8_t instructions[8];
                                memFile->readAt(instructions, 8, currentAddress);
                                m_disabledFunctions[currentAddress] = std::to_array(instructions);
                                using namespace Mips::Encoder;
                                constexpr uint32_t jr_ra[2] = {jr(Reg::RA), nop()};
                                memFile->writeAt(jr_ra, 8, currentAddress);
                            }
                        }
                    }
                }
                ImGui::EndTable();
            }
            ImGui::PopFont();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}
