/***************************************************************************
 *   Copyright (C) 2020 PCSX-Redux authors                                 *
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

#include "supportpsx/psyq-obj.h"

#include <fstream>
#include <magic_enum/magic_enum_all.hpp>
#include <map>
#include <set>
#include <vector>

#include "support/djbhash.h"

#define SHF_MIPS_GPREL 0x10000000

#define vprint(...) \
    if (verbose) fmt::print(__VA_ARGS__)

namespace PCSX {

/* The psyq LNK parser code */
std::unique_ptr<PsyqLnkFile> PsyqLnkFile::parse(PCSX::IO<PCSX::File> file, bool verbose, bool sorted,
                                                bool convertCommToBss) {
    std::unique_ptr<PsyqLnkFile> ret = std::make_unique<PsyqLnkFile>();
    vprint(":: Reading signature.\n");
    std::string signature = file->readString(3);
    if (signature != "LNK") {
        fmt::print(stderr, "Wrong signature: {}\n", signature);
        return nullptr;
    }
    vprint(" --> Signature ok.\n");

    vprint(":: Reading version: ");
    uint8_t version = file->byte();
    vprint("{}\n", version);
    if (version != 2) {
        fmt::print(stderr, "Unknown version {}\n", version);
        return nullptr;
    }
    uint32_t curFunctionStart = 0;
    std::string curFunctionName = "";

    vprint(":: Parsing file...\n");
    while (!file->eof()) {
        uint8_t opcode;
        if (file->read(&opcode, 1) != 1) break;
        vprint("  :: Read opcode {} --> ", opcode);
        switch (opcode) {
            case (uint8_t)PsyqOpcode::END: {
                vprint("EOF\n");
                while (!ret->unseenSectionsList.empty()) {
                    ret->sectionsList.push_back(&*ret->unseenSectionsList.begin());
                }
                if (sorted) {
                    ret->sectionsList.clear();
                    ret->symbolsList.clear();
                    for (auto& section : ret->sections) {
                        ret->sectionsList.push_back(&section);
                    }
                    for (auto& symbol : ret->symbols) {
                        ret->symbolsList.push_back(&symbol);
                    }
                }
                // Determine bss symbol placement
                // This has to be done after parsing the whole psyq object, as bss may be out of order in the file.
                // Doing it here ensures that we process symbols in their id order, instead of by psyq object file
                // order, if the user requested ordering by id - otherwise, it'll indeed be order of appearance.
                for (auto& symbol : ret->symbolsList) {
                    // Static bss symbols will be represented as a ZEROES opcode instead of UNINITIALIZED.
                    // This will cause them to have a size of zero, so ignore size zero symbols here.
                    // Their relocs will resolve to an offset of the local .bss instead, so this causes no issues.
                    if (symbol.size > 0 && symbol.symbolType != PsyqLnkFile::Symbol::Type::COMM) {
                        auto section = ret->sections.find(symbol.sectionIndex);
                        if (section != ret->sections.end() && section->isBss()) {
                            auto align = std::min((uint32_t)section->alignment, symbol.size) - 1;
                            section->uninitializedOffset += align;
                            section->uninitializedOffset &= ~align;
                            symbol.offset = section->uninitializedOffset;
                            section->uninitializedOffset += symbol.size;
                        }
                    }
                }
                return ret;
            }
            case (uint8_t)PsyqOpcode::BYTES: {
                uint16_t size = file->read<uint16_t>();
                vprint("Bytes ({:04x})\n", size);
                PCSX::Slice slice = file->read(size);
                std::string hex = slice.toHexString();
                vprint("{}\n", hex.c_str());
                auto section = ret->getCurrentSection();
                if (!section) {
                    fmt::print("Section {} not found\n", ret->currentSection);
                    return nullptr;
                }
                if (!ret->sectionsList.isLinked(section)) {
                    ret->sectionsList.push_back(section);
                }
                section->pointer = section->getFullSize();
                if (section->zeroes) {
                    void* ptr = calloc(section->zeroes, 1);
                    PCSX::Slice zeroes;
                    zeroes.acquire(ptr, section->zeroes);
                    section->zeroes = 0;
                    section->data.concatenate(zeroes);
                }
                section->data.concatenate(slice);
                break;
            }
            case (uint8_t)PsyqOpcode::SWITCH: {
                uint16_t sectionIndex = file->read<uint16_t>();
                vprint("Switch to section {}\n", sectionIndex);
                ret->currentSection = sectionIndex;
                break;
            }
            case (uint8_t)PsyqOpcode::ZEROES: {
                uint32_t size = file->read<uint32_t>();
                vprint("Zeroes ({:04x})\n", size);
                auto section = ret->getCurrentSection();
                if (!section) {
                    fmt::print("Section {} not found\n", ret->currentSection);
                    return nullptr;
                }
                section->zeroes += size;
                break;
            }
            case (uint8_t)PsyqOpcode::RELOCATION: {
                uint8_t relocType = file->read<uint8_t>();
                vprint("Relocation {} ", relocType);
                switch (relocType) {
                    case (uint8_t)PsyqRelocType::REL32: {
                        vprint("(REL32), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::REL26: {
                        vprint("(REL26), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::HI16: {
                        vprint("(HI16), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::LO16: {
                        vprint("(LO16), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::GPREL16: {
                        vprint("(GPREL16), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::GPREL16_LE: {
                        vprint("(GPREL16 LE), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::GPREL16_BE: {
                        vprint("(GPREL16 BE), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::HI16_BE: {
                        vprint("(HI16 BE), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::LO16_BE: {
                        vprint("(LO16 BE), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::REL26_BE: {
                        vprint("(REL26 BE), ");
                        break;
                    }
                    case (uint8_t)PsyqRelocType::REL32_BE: {
                        vprint("(REL32 BE), ");
                        break;
                    }
                    default: {
                        fmt::print("Unknown relocation type {}\n", relocType);
                        return nullptr;
                    }
                }
                uint16_t offset = file->read<uint16_t>();
                auto section = ret->getCurrentSection();
                if (!section) {
                    fmt::print("Section {} not found\n", ret->currentSection);
                    return nullptr;
                }
                vprint("offset {:04x}+{:08x}, expression: \n", offset, section->pointer);
                std::unique_ptr<Expression> expression = Expression::parse(file, verbose);
                if (!expression) return nullptr;
                // Addend will be populated later during expression evaluation
                section->relocations.emplace_back(
                    Relocation{PsyqRelocType(relocType), offset + section->pointer, 0, std::move(expression)});
                break;
            }
            case (uint8_t)PsyqOpcode::EXPORTED_SYMBOL: {
                uint16_t symbolIndex = file->read<uint16_t>();
                uint16_t sectionIndex = file->read<uint16_t>();
                uint32_t offset = file->read<uint32_t>();
                std::string name = readPsyqString(file);
                vprint("Export: id {}, section {}, offset {:08x}, name {}\n", symbolIndex, sectionIndex, offset, name);
                Symbol* symbol = new Symbol();
                symbol->symbolType = Symbol::Type::EXPORTED;
                symbol->sectionIndex = sectionIndex;
                symbol->offset = offset;
                symbol->name = name;
                ret->symbols.insert(symbolIndex, symbol);
                ret->symbolsList.push_back(symbol);
                break;
            }
            case (uint8_t)PsyqOpcode::IMPORTED_SYMBOL: {
                uint16_t symbolIndex = file->read<uint16_t>();
                std::string name = readPsyqString(file);
                vprint("Import: id {}, name {}\n", symbolIndex, name);
                Symbol* symbol = new Symbol();
                symbol->symbolType = Symbol::Type::IMPORTED;
                symbol->name = name;
                ret->symbols.insert(symbolIndex, symbol);
                ret->symbolsList.push_back(symbol);
                break;
            }
            case (uint8_t)PsyqOpcode::SECTION: {
                uint16_t sectionIndex = file->read<uint16_t>();
                uint16_t group = file->read<uint16_t>();
                uint8_t alignment = file->read<uint8_t>();
                std::string name = readPsyqString(file);
                vprint("Section: id {}, group {}, alignment {}, name {}\n", sectionIndex, group, alignment, name);
                Section* section = new Section();
                section->group = group;
                section->alignment = alignment;
                section->name = name;
                ret->sections.insert(sectionIndex, section);
                ret->unseenSectionsList.push_back(section);
                if ((alignment - 1) & alignment) {
                    fmt::print(stderr, "Section alignment {} isn't a power of two.\n", alignment);
                    return nullptr;
                }
                break;
            }
            case (uint8_t)PsyqOpcode::LOCAL_SYMBOL: {
                uint16_t sectionIndex = file->read<uint16_t>();
                uint32_t offset = file->read<uint32_t>();
                std::string name = readPsyqString(file);
                vprint("Local: section {}, offset {}, name {}\n", sectionIndex, offset, name);
                Symbol* symbol = new Symbol();
                symbol->symbolType = Symbol::Type::LOCAL;
                symbol->sectionIndex = sectionIndex;
                symbol->offset = offset;
                symbol->name = name;
                ret->symbols.insert(--ret->localIndex, symbol);
                ret->symbolsList.push_back(symbol);
                break;
            }
            case (uint8_t)PsyqOpcode::FILENAME: {
                uint16_t index = file->read<uint16_t>();
                std::string name = readPsyqString(file);
                vprint("File {}: {}\n", index, name);
                break;
            }
            case (uint8_t)PsyqOpcode::PROGRAMTYPE: {
                uint8_t type = file->read<uint8_t>();
                vprint("Program type: {}\n", type);
                if (type != 7 && type != 9) {
                    fmt::print(stderr, "Unknown program type {}.\n", type);
                    return nullptr;
                }
                if (ret->gotProgramSeven) {
                    fmt::print(stderr, "Already got program type.\n");
                    return nullptr;
                }
                ret->gotProgramSeven = true;
                break;
            }
            case (uint8_t)PsyqOpcode::UNINITIALIZED: {
                uint16_t symbolIndex = file->read<uint16_t>();
                uint16_t sectionIndex = file->read<uint16_t>();
                uint32_t size = file->read<uint32_t>();
                std::string name = readPsyqString(file);

                Symbol* symbol = new Symbol();
                if (convertCommToBss) {
                    symbol->symbolType = Symbol::Type::UNINITIALIZED;
                } else {
                    symbol->symbolType = Symbol::Type::COMM;
                }
                symbol->sectionIndex = sectionIndex;
                symbol->size = size;
                symbol->name = name;
                vprint("Uninitialized: id {}, section {}, size {}, name {}\n", symbolIndex, sectionIndex, size, name);
                auto section = ret->sections.find(sectionIndex);
                if (section == ret->sections.end()) {
                    fmt::print(stderr, "Section {} not found for {}.\n", sectionIndex, name);
                    return nullptr;
                }
                symbol->offset = 0;  // Filled in later
                ret->symbols.insert(symbolIndex, symbol);
                ret->symbolsList.push_back(symbol);
                break;
            }
            case (uint8_t)PsyqOpcode::INC_SLD_LINENUM: {
                uint16_t offset = file->read<uint16_t>();
                vprint("INC_SLD_LINENUM: offset {}\n", offset);

                break;
            }
            case (uint8_t)PsyqOpcode::INC_SLD_LINENUM_BY_BYTE: {
                uint16_t offset = file->read<uint16_t>();
                uint8_t value = file->read<uint8_t>();
                vprint("INC_SLD_LINENUM_BY_BYTE: offset {}, value {}\n", offset, value);

                break;
            }
            case (uint8_t)PsyqOpcode::INC_SLD_LINENUM_BY_WORD: {
                uint16_t offset = file->read<uint16_t>();
                uint16_t value = file->read<uint16_t>();
                vprint("INC_SLD_LINENUM_BY_WORD: offset {}, value {}\n", offset, value);

                break;
            }
            case (uint8_t)PsyqOpcode::SET_SLD_LINENUM: {
                uint16_t offset = file->read<uint16_t>();
                uint32_t lineNum = file->read<uint32_t>();
                vprint("SET_SLD_LINENUM lineNum: {}, offset {}\n", lineNum, offset);
                break;
            }
            case (uint8_t)PsyqOpcode::SET_SLD_LINENUM_FILE: {
                uint16_t offset = file->read<uint16_t>();
                uint32_t lineNum = file->read<uint32_t>();
                uint16_t fileId = file->read<uint16_t>();
                vprint("SET_SLD_LINENUM_FILE: lineNum {}, offset {}, fileId {}\n", lineNum, offset, fileId);
                break;
            }
            case (uint8_t)PsyqOpcode::END_SLD: {
                // 2 bytes of nothing
                uint16_t zero = file->read<uint16_t>();
                assert(zero == 0);
                vprint("END_SLD\n");
                break;
            }
            case (uint8_t)PsyqOpcode::FUNCTION: {
                uint16_t section = file->read<uint16_t>();
                uint32_t offset = file->read<uint32_t>();
                uint16_t fileId = file->read<uint16_t>();
                uint32_t startLine = file->read<uint32_t>();
                uint16_t frameReg = file->read<uint16_t>();
                uint32_t frameSize = file->read<uint32_t>();
                uint16_t retnPcReg = file->read<uint16_t>();
                uint32_t mask = file->read<uint32_t>();
                uint32_t maskOffset = file->read<uint32_t>();
                std::string name = readPsyqString(file);
                curFunctionStart = offset;
                vprint(
                    "Function: section {}, offset {}, fileId {}, startLine {}, frameReg {}, frameSize {}, retnPcReg "
                    "{}, "
                    "mask {}, maskOffset {}, name {}\n",
                    section, offset, fileId, startLine, frameReg, frameSize, retnPcReg, mask, maskOffset, name);
                curFunctionName = std::move(name);
                break;
            }
            case (uint8_t)PsyqOpcode::FUNCTION_END: {
                uint16_t section = file->read<uint16_t>();
                uint32_t offset = file->read<uint32_t>();
                uint32_t endLine = file->read<uint32_t>();
                ret->functionSizes[curFunctionName] = offset - curFunctionStart;
                vprint("Function end: section {}, offset {}, endLine {}\n", section, offset, endLine);
                break;
            }
            case (uint8_t)PsyqOpcode::BLOCK_START: {
                uint16_t section = file->read<uint16_t>();
                uint32_t offset = file->read<uint32_t>();
                uint32_t start = file->read<uint32_t>();
                vprint("Block start at line {} in section {} with offset {:X}\n", start, section, offset);
                break;
            }
            case (uint8_t)PsyqOpcode::BLOCK_END: {
                uint16_t section = file->read<uint16_t>();
                uint32_t offset = file->read<uint32_t>();
                uint32_t end = file->read<uint32_t>();
                vprint("Block end at line {} in section {} with offset {:X}\n", end, section, offset);
                break;
            }
            case (uint8_t)PsyqOpcode::SECTION_DEF: {
                uint16_t section = file->read<uint16_t>();
                uint32_t value = file->read<uint32_t>();
                uint16_t classId = file->read<uint16_t>();
                uint16_t type = file->read<uint16_t>();
                uint32_t size = file->read<uint32_t>();
                std::string name = readPsyqString(file);
                vprint("Section Definition: section {}, value {}, _class {}, type {}, size {}, name {}\n", section,
                       value, classId, type, size, name);
                break;
            }
            case (uint8_t)PsyqOpcode::SECTION_DEF2: {
                uint16_t section = file->read<uint16_t>();
                uint32_t value = file->read<uint32_t>();
                uint16_t _class = file->read<uint16_t>();
                uint16_t type = file->read<uint16_t>();
                uint32_t size = file->read<uint32_t>();

                uint16_t dims = file->read<uint16_t>();
                while (dims-- > 0) {
                    // ignore for now
                    file->read<uint16_t>();
                }

                std::string tag = readPsyqString(file);
                std::string name = readPsyqString(file);
                vprint("SECTION_DEF2: section {}, value {}, _class {}, type {}, size {}, dims {}, tag {}, name {}\n",
                       section, value, _class, type, size, dims, tag, name);
                break;
            }
            case (uint8_t)PsyqOpcode::FUNCTION_START2: {
                uint16_t section = file->read<uint16_t>();
                uint32_t offset = file->read<uint32_t>();
                uint16_t fileId = file->read<uint16_t>();
                uint32_t startLine = file->read<uint32_t>();
                uint16_t frameReg = file->read<uint16_t>();
                uint32_t frameSize = file->read<uint32_t>();
                uint16_t retnPcReg = file->read<uint16_t>();
                uint32_t mask = file->read<uint32_t>();
                uint32_t maskOffset = file->read<uint32_t>();
                uint32_t unk1 = file->read<uint32_t>();
                uint32_t unk2 = file->read<uint32_t>();
                std::string name = readPsyqString(file);
                curFunctionStart = offset;
                vprint(
                    "Function (2): section {}, offset {}, fileId {}, startLine {}, frameReg {}, frameSize {}, "
                    "retnPcReg {}, "
                    "mask {}, maskOffset {}, name {}, unk1 {:08x}, unk2 {:08x}\n",
                    section, offset, fileId, startLine, frameReg, frameSize, retnPcReg, mask, maskOffset, name, unk1,
                    unk2);
                curFunctionName = std::move(name);
                break;
            }
            default: {
                fmt::print(stderr, "Unknown opcode {}.\n", opcode);
                return nullptr;
            }
        }
    }

    fmt::print(stderr, "Got actual end of file before EOF command.\n");

    return nullptr;
}

std::unique_ptr<PsyqLnkFile::Expression> PsyqLnkFile::Expression::parse(PCSX::IO<PCSX::File> file, bool verbose,
                                                                        int level) {
    std::unique_ptr<PsyqLnkFile::Expression> ret = std::make_unique<PsyqLnkFile::Expression>();
    uint8_t exprOp = file->read<uint8_t>();
    ret->type = PsyqExprOpcode(exprOp);
    vprint("    ");
    for (int i = 0; i < level; i++) vprint("  ");
    switch (exprOp) {
        case (uint8_t)PsyqExprOpcode::VALUE: {
            uint32_t value = file->read<uint32_t>();
            vprint("Value: {:08x}\n", value);
            ret->value = value;
            break;
        }
        case (uint8_t)PsyqExprOpcode::SYMBOL: {
            uint16_t import = file->read<uint16_t>();
            vprint("Import: {}\n", import);
            ret->symbolIndex = import;
            break;
        }
        case (uint8_t)PsyqExprOpcode::SECTION_BASE: {
            uint16_t sectionIndex = file->read<uint16_t>();
            vprint("Base of section {}\n", sectionIndex);
            ret->sectionIndex = sectionIndex;
            break;
        }
        case (uint8_t)PsyqExprOpcode::SECTION_START: {
            uint16_t sectionIndex = file->read<uint16_t>();
            vprint("Start of section {}\n", sectionIndex);
            ret->sectionIndex = sectionIndex;
            break;
        }
        case (uint8_t)PsyqExprOpcode::SECTION_END: {
            uint16_t sectionIndex = file->read<uint16_t>();
            vprint("End of section {}\n", sectionIndex);
            ret->sectionIndex = sectionIndex;
            break;
        }
        case (uint8_t)PsyqExprOpcode::ADD: {
            vprint("Add:\n");
            ret->right = parse(file, verbose, level + 1);
            ret->left = parse(file, verbose, level + 1);
            if ((ret->right->type == PsyqExprOpcode::ADD) && (ret->left->type == PsyqExprOpcode::VALUE)) {
                auto addend = ret->left->value;
                if (ret->right->right->type == PsyqExprOpcode::VALUE) {
                    ret->right->right->value += addend;
                    return std::move(ret->right);
                } else if (ret->right->left->type == PsyqExprOpcode::VALUE) {
                    ret->right->left->value += addend;
                    return std::move(ret->right);
                }
            } else if ((ret->left->type == PsyqExprOpcode::ADD) && (ret->right->type == PsyqExprOpcode::VALUE)) {
                auto addend = ret->right->value;
                if (ret->left->right->type == PsyqExprOpcode::VALUE) {
                    ret->left->right->value += addend;
                    return std::move(ret->left);
                } else if (ret->left->left->type == PsyqExprOpcode::VALUE) {
                    ret->left->left->value += addend;
                    return std::move(ret->left);
                }
            }
            if (!ret->left || !ret->right) {
                return nullptr;
            }
            break;
        }
        case (uint8_t)PsyqExprOpcode::SUB: {
            vprint("Sub:\n");
            ret->right = parse(file, verbose, level + 1);
            ret->left = parse(file, verbose, level + 1);
            if (!ret->left || !ret->right) {
                return nullptr;
            }
            break;
        }
        case (uint8_t)PsyqExprOpcode::DIV: {
            vprint("Div:\n");
            ret->right = parse(file, verbose, level + 1);
            ret->left = parse(file, verbose, level + 1);
            if (!ret->left || !ret->right) {
                return nullptr;
            }
            break;
        }
        default: {
            fmt::print(stderr, "Unknown expression type {}\n", exprOp);
            return nullptr;
        }
    }
    return ret;
}

/* The display functions */
void PsyqLnkFile::display() {
    fmt::print("  :: Symbols\n\n");
    fmt::print("    {:^4}   {:^6}   {:^6}  {:^12}   {:^8}   {:^8}   {}\n", "indx", "type", "sectn", "", "offset",
               "size", "name");
    fmt::print("    -----------------------------------------------------------------\n");
    for (auto& symbol : symbolsList) {
        symbol.display(this);
    }
    fmt::print("\n\n\n  :: Sections\n\n");
    fmt::print("    {:4}   {:4}   {:8}   {:8}   {:8}   {:8}   {:8}   {}\n", "indx", "grp", "alignmnt", "size", "data",
               "zeroes", "alloc", "name");
    fmt::print("    -------------------------------------------------------------------------\n");
    for (auto& section : sectionsList) {
        section.display(this);
    }
    fmt::print("\n\n\n  :: Relocations\n\n");
    fmt::print("    {:10}   {:>10}::{:8}  {}\n", "type", "section", "offset", "expression");
    fmt::print("    ------------------------------------------\n");
    for (auto& section : sectionsList) {
        section.displayRelocs(this);
    }
}

void PsyqLnkFile::Symbol::display(PsyqLnkFile* lnk) {
    if (symbolType == Type::EXPORTED) {
        auto section = lnk->sections.find(sectionIndex);
        if (section == lnk->sections.end()) {
            fmt::print("** BROKEN SYMBOL AT INDEX {:04x} **\n", getKey());
        } else {
            fmt::print("    {:04x}   {:6}   ({:04x})  {:12}   {:08x}   {:8}   {}\n", getKey(), "EXPORT", sectionIndex,
                       section->name, getOffset(lnk), "", name);
        }
    } else if (symbolType == Type::IMPORTED) {
        fmt::print("    {:04x}   {:6}   {:6}  {:12}   {:8}   {:8}   {}\n", getKey(), "IMPORT", "", "", "", "", name);
    } else {
        auto section = lnk->sections.find(sectionIndex);
        if (section == lnk->sections.end()) {
            fmt::print("** BROKEN SYMBOL AT INDEX {:04x} **\n", getKey());
        } else {
            fmt::print("    {:04x}   {:6}   ({:04x})  {:12}  ({:08x})  {:08x}   {}\n", getKey(), "UNDEFN", sectionIndex,
                       section->name, getOffset(lnk), size, name);
        }
    }
}

void PsyqLnkFile::Section::display(PsyqLnkFile* lnk) {
    fmt::print("    {:04x}   {:04x}   {:8}   {:08x}   {:08x}   {:08x}   {:08x}   {}\n", getKey(), group, alignment,
               getFullSize(), data.size(), zeroes, uninitializedOffset, name);
}

void PsyqLnkFile::Section::displayRelocs(PsyqLnkFile* lnk) {
    for (auto& reloc : relocations) {
        reloc.display(lnk, this);
        fmt::print("\n");
    }
}

void PsyqLnkFile::Relocation::display(PsyqLnkFile* lnk, PsyqLnkFile::Section* sec) {
    static const std::map<PsyqRelocType, std::string> typeStr = {
        {PsyqRelocType::REL32, "REL32"},
        {PsyqRelocType::REL26, "REL26"},
        {PsyqRelocType::HI16, "HI16"},
        {PsyqRelocType::LO16, "LO16"},
        {PsyqRelocType::GPREL16, "GPREL16"},
        {PsyqRelocType::GPREL16_LE, "GPREL16 LE"},
        {PsyqRelocType::GPREL16_BE, "GPREL16 BE"},
        {PsyqRelocType::REL32_BE, "REL32 BE"},
        {PsyqRelocType::REL26_BE, "REL26 BE"},
        {PsyqRelocType::HI16_BE, "HI16 BE"},
        {PsyqRelocType::LO16_BE, "LO16 BE"},
    };
    fmt::print("    {:10}   {:>10}::{:08x}  ", typeStr.find(type)->second, sec->name, offset);
    expression->display(lnk, true);
}

void PsyqLnkFile::Expression::display(PsyqLnkFile* lnk, bool top) {
    switch (type) {
        case PsyqExprOpcode::VALUE: {
            fmt::print("{}", value);
            break;
        }
        case PsyqExprOpcode::SYMBOL: {
            auto symbol = lnk->symbols.find(symbolIndex);
            fmt::print("{}", symbol == lnk->symbols.end() ? "**ERR**" : symbol->name);
            break;
        }
        case PsyqExprOpcode::SECTION_BASE: {
            auto section = lnk->sections.find(sectionIndex);
            fmt::print("{}__base", section == lnk->sections.end() ? "**ERR**" : section->name);
            break;
        }
        case PsyqExprOpcode::SECTION_START: {
            auto section = lnk->sections.find(sectionIndex);
            fmt::print("{}__start", section == lnk->sections.end() ? "**ERR**" : section->name);
            break;
        }
        case PsyqExprOpcode::SECTION_END: {
            auto section = lnk->sections.find(sectionIndex);
            fmt::print("{}__end", section == lnk->sections.end() ? "**ERR**" : section->name);
            break;
        }
        case PsyqExprOpcode::ADD: {
            if (left->type == PsyqExprOpcode::VALUE) {
                if (left->value == 0) {
                    right->display(lnk);
                } else {
                    if (!top) fmt::print("(");
                    right->display(lnk);
                    fmt::print(" + ");
                    left->display(lnk);
                    if (!top) fmt::print(")");
                }
            } else {
                if (!top) fmt::print("(");
                left->display(lnk);
                fmt::print(" + ");
                right->display(lnk);
                if (!top) fmt::print(")");
            }
            break;
        }
        case PsyqExprOpcode::SUB: {
            if (!top) fmt::print("(");
            left->display(lnk);
            fmt::print(" - ");
            right->display(lnk);
            if (!top) fmt::print(")");
            break;
        }
        case PsyqExprOpcode::DIV: {
            if (!top) fmt::print("(");
            left->display(lnk);
            fmt::print(" / ");
            right->display(lnk);
            if (!top) fmt::print(")");
            break;
        }
    }
}

/* The ELF writer code */
bool PsyqLnkFile::writeElf(const std::string& prefix, const std::string& out, bool abiNone, bool bigEndian) {
    ELFIO::elfio writer;
    writer.create(ELFIO::ELFCLASS32, bigEndian ? ELFIO::ELFDATA2MSB : ELFIO::ELFDATA2LSB);
    writer.set_os_abi(abiNone ? ELFIO::ELFOSABI_NONE : ELFIO::ELFOSABI_LINUX);
    writer.set_type(ELFIO::ET_REL);
    writer.set_machine(ELFIO::EM_MIPS);

    // conflate bigEndian with PSX vs N64
    if (bigEndian) {
        writer.set_flags(0x20001101);
    } else {
        writer.set_flags(0x1000);  // ?!
    }

    fmt::print("  :: Generating sections\n");
    for (auto& section : sectionsList) {
        if (section.getFullSize() == 0) continue;
        bool success = section.generateElfSection(this, writer);
        if (!success) return false;
    }

    ELFIO::section* str_sec = writer.sections.add(".strtab");
    str_sec->set_type(ELFIO::SHT_STRTAB);
    ELFIO::string_section_accessor stra(str_sec);
    ELFIO::section* sym_sec = writer.sections.add(".symtab");
    sym_sec->set_type(ELFIO::SHT_SYMTAB);
    sym_sec->set_addr_align(0x4);
    sym_sec->set_entry_size(writer.get_default_entry_size(ELFIO::SHT_SYMTAB));
    sym_sec->set_link(str_sec->get_index());
    ELFIO::symbol_section_accessor syma(writer, sym_sec);

    syma.add_symbol(stra, out.c_str(), 0, ELFIO::STB_LOCAL, ELFIO::STT_FILE, 0, ELFIO::SHN_ABS);

    fmt::print("  :: Generating relocations - pass 1, local only\n");
    for (auto& section : sectionsList) {
        bool success = section.generateElfRelocations(ElfRelocationPass::PASS1, prefix, this, writer,
                                                      sym_sec->get_index(), stra, syma);
        if (!success) return false;
    }

    fmt::print("  :: Generating symbols\n");
    // Generate local symbols first
    for (auto& symbol : symbolsList) {
        if (symbol.symbolType == Symbol::Type::LOCAL) {
            bool success = symbol.generateElfSymbol(this, writer, stra, syma);
            if (!success) return false;
        }
    }

    sym_sec->set_info(syma.get_symbols_num());

    // Generate all other symbols afterwards
    for (auto& symbol : symbolsList) {
        if (symbol.symbolType != Symbol::Type::LOCAL) {
            bool success = symbol.generateElfSymbol(this, writer, stra, syma);
            if (!success) return false;
        }
    }

    fmt::print("  :: Generating relocations - pass 2, globals only\n");
    for (auto& section : sectionsList) {
        bool success = section.generateElfRelocations(ElfRelocationPass::PASS2, prefix, this, writer,
                                                      sym_sec->get_index(), stra, syma);
        if (!success) return false;
    }

    ELFIO::section* note = writer.sections.add(".note");
    note->set_type(ELFIO::SHT_NOTE);

    ELFIO::note_section_accessor noteWriter(writer, note);
    noteWriter.add_note(0x01, "psyq-obj-parser", 0, 0);
    noteWriter.add_note(0x01, "pcsx-redux project", 0, 0);
    noteWriter.add_note(0x01, "https://github.com/grumpycoders/pcsx-redux", 0, 0);

    std::ofstream stream(out, std::ios::out | std::ios::binary);
    bool saved = writer.save(stream);
    stream.close();
    if (!saved || !stream) {
        setElfConversionError("Couldn't write {}", out);
        return false;
    }
    return true;
}

bool PsyqLnkFile::Symbol::generateElfSymbol(PsyqLnkFile* psyq, ELFIO::elfio& writer,
                                            ELFIO::string_section_accessor& stra,
                                            ELFIO::symbol_section_accessor& syma) {
    ELFIO::Elf_Half elfSectionIndex = 0;
    bool isText = false;
    bool isWeak = false;
    ELFIO::Elf64_Addr symbolValue = getOffset(psyq);

    if (symbolType == Type::COMM) {
        elfSectionIndex = ELFIO::SHN_COMMON;
        symbolValue = getCommAlignment();
    } else if (symbolType != Type::IMPORTED) {
        auto section = psyq->sections.find(sectionIndex);
        if (section == psyq->sections.end()) {
            psyq->setElfConversionError("Couldn't find section index {} for symbol {} ('{}')", sectionIndex, getKey(),
                                        name);
            return false;
        }
        // An empty section only exists in the output when something is defined in it.
        if (!section->generateElfSection(psyq, writer)) return false;
        elfSectionIndex = section->section->get_index();
        isText = section->isText();
        isWeak = symbolType != Type::EXPORTED;
    }
    fmt::print("    :: Generating symbol {} {} {}\n", name, symbolValue, sectionIndex);
    uint32_t functionSize = 0;
    if (isText) {
        auto functionSizeIter = psyq->functionSizes.find(name);
        if (functionSizeIter != psyq->functionSizes.end()) {
            functionSize = functionSizeIter->second;
        }
    }
    elfSym = syma.add_symbol(stra, name.c_str(), symbolValue, isText ? functionSize : size,
                             isWeak                      ? ELFIO::STB_WEAK
                             : symbolType == Type::LOCAL ? ELFIO::STB_LOCAL
                                                         : ELFIO::STB_GLOBAL,
                             isText ? ELFIO::STT_FUNC : ELFIO::STT_NOTYPE, 0, elfSectionIndex);
    return true;
}

bool PsyqLnkFile::Section::generateElfSection(PsyqLnkFile* psyq, ELFIO::elfio& writer) {
    if (section) return true;
    fmt::print("    :: Generating section {}\n", name);
    static const std::map<std::string, ELFIO::Elf_Xword> flagsMap = {
        {".text", ELFIO::SHF_ALLOC | ELFIO::SHF_EXECINSTR},
        {".rdata", ELFIO::SHF_ALLOC},
        {".data", ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE},
        {".sdata", ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE | SHF_MIPS_GPREL},
        {".bss", ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE},
        {".sbss", ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE | SHF_MIPS_GPREL},
    };
    auto flags = flagsMap.find(name);
    if (flags == flagsMap.end()) {
        psyq->setElfConversionError("Unknown section type '{}'", name);
        return false;
    }
    if (isBss() && data.size()) {
        psyq->setElfConversionError("Section {} looks like bss, but has data", name);
        return false;
    }
    section = writer.sections.add(name);
    section->set_type(isBss() ? ELFIO::SHT_NOBITS : ELFIO::SHT_PROGBITS);
    section->set_flags(flags->second);
    section->set_addr_align(alignment);
    if (isBss()) {
        section->set_size(getFullSize());
    } else {
        section->set_data(reinterpret_cast<const char*>(data.data()), ELFIO::Elf_Word(data.size()));
        ELFIO::Elf_Word z = zeroes + uninitializedOffset;
        if (z) {
            std::vector<char> zeroData(z, 0);
            section->append_data(zeroData.data(), z);
        }
    }
    return true;
}

static const std::map<PsyqRelocType, elf_mips_reloc_type> typeMap = {
    {PsyqRelocType::REL32, elf_mips_reloc_type::R_MIPS_32},
    {PsyqRelocType::REL26, elf_mips_reloc_type::R_MIPS_26},
    {PsyqRelocType::HI16, elf_mips_reloc_type::R_MIPS_HI16},
    {PsyqRelocType::LO16, elf_mips_reloc_type::R_MIPS_LO16},
    {PsyqRelocType::GPREL16, elf_mips_reloc_type::R_MIPS_GPREL16},
    {PsyqRelocType::GPREL16_LE, elf_mips_reloc_type::R_MIPS_GPREL16},
    {PsyqRelocType::GPREL16_BE, elf_mips_reloc_type::R_MIPS_GPREL16},
    {PsyqRelocType::REL26_BE, elf_mips_reloc_type::R_MIPS_26},
    {PsyqRelocType::HI16_BE, elf_mips_reloc_type::R_MIPS_HI16},
    {PsyqRelocType::LO16_BE, elf_mips_reloc_type::R_MIPS_LO16},
    {PsyqRelocType::REL32_BE, elf_mips_reloc_type::R_MIPS_32},
};

bool PsyqLnkFile::Section::generateElfRelocations(ElfRelocationPass pass, const std::string& prefix, PsyqLnkFile* psyq,
                                                  ELFIO::elfio& writer, ELFIO::Elf_Word symbolSectionIndex,
                                                  ELFIO::string_section_accessor& stra,
                                                  ELFIO::symbol_section_accessor& syma) {
    if (relocations.size() == 0) return true;
    if (!section) {
        psyq->setElfConversionError("Section {} is empty but has relocations.", name);
        return false;
    }
    if (pass == ElfRelocationPass::PASS1) {
        rel_sec = writer.sections.add(fmt::format(".rel{}", name));
        rel_sec->set_type(ELFIO::SHT_REL);
        rel_sec->set_info(section->get_index());
        rel_sec->set_addr_align(0x4);
        rel_sec->set_entry_size(writer.get_default_entry_size(ELFIO::SHT_REL));
        rel_sec->set_link(symbolSectionIndex);
    }
    ELFIO::relocation_section_accessor rela(writer, rel_sec);

    for (auto& relocation : relocations) {
        bool success = relocation.generateElf(pass, prefix, psyq, this, writer, stra, syma, rela);
        if (!success) return false;
    }

    if (pass == ElfRelocationPass::PASS2) pairHighRelocations(rela);
    return true;
}

// The addend of a HI16 is only complete with the low half of its LO16, and the linker takes the next LO16 against the
// same symbol for that. So every HI16 goes right before the first LO16 with its symbol and its full addend. Several
// HI16 can share one LO16. One without any goes to the LO16 with the closest low half, the least likely to give it
// a wrong carry.
void PsyqLnkFile::Section::pairHighRelocations(ELFIO::relocation_section_accessor& rela) {
    struct Entry {
        ELFIO::Elf64_Addr offset;
        ELFIO::Elf_Word symbol;
        unsigned type;
    };
    using Target = std::pair<ELFIO::Elf_Word, int32_t>;

    std::map<std::pair<unsigned, uint32_t>, int32_t> addends;
    for (auto& relocation : relocations) {
        addends.emplace(std::make_pair(unsigned(typeMap.at(relocation.type)), relocation.offset), relocation.addend);
    }

    const ELFIO::Elf_Xword count = rela.get_entries_num();
    std::vector<Entry> entries(count);
    auto target = [&](const Entry& entry) {
        return Target(entry.symbol, addends[std::make_pair(entry.type, uint32_t(entry.offset))]);
    };
    std::map<Target, std::vector<Entry>> highs;
    std::set<Target> lows;
    for (ELFIO::Elf_Xword i = 0; i < count; i++) {
        auto& entry = entries[i];
        ELFIO::Elf_Sxword ignored;
        rela.get_entry(i, entry.offset, entry.symbol, entry.type, ignored);
        if (entry.type == unsigned(elf_mips_reloc_type::R_MIPS_HI16)) highs[target(entry)].push_back(entry);
        if (entry.type == unsigned(elf_mips_reloc_type::R_MIPS_LO16)) lows.insert(target(entry));
    }

    // The low half that `alone` can be put before, or lows.end() when its symbol has none.
    auto closestLow = [&](const Target& alone) {
        auto best = lows.end();
        for (auto low = lows.lower_bound(Target(alone.first, INT32_MIN)); low != lows.end(); ++low) {
            if (low->first != alone.first) break;
            auto distance = [&](auto& it) { return std::abs(int16_t(it->second) - int16_t(alone.second)); };
            if (best == lows.end() || distance(low) < distance(best)) best = low;
        }
        return best;
    };
    std::map<Target, std::vector<Entry>> pending;
    std::set<Target> unpaired;
    for (auto& [wanted, list] : highs) {
        auto low = lows.find(wanted);
        if (low == lows.end()) {
            for (auto& entry : list) {
                fmt::print(stderr, "No low half for the relocation at {:08x}, the linked address can be off by 64kB\n",
                           entry.offset);
            }
            low = closestLow(wanted);
        }
        if (low == lows.end()) {
            unpaired.insert(wanted);
        } else {
            auto& target = pending[*low];
            target.insert(target.end(), list.begin(), list.end());
        }
    }

    ELFIO::Elf_Xword out = 0;
    auto emit = [&](const Entry& entry) { rela.set_entry(out++, entry.offset, entry.symbol, entry.type, 0); };
    for (auto& entry : entries) {
        if (entry.type == unsigned(elf_mips_reloc_type::R_MIPS_HI16)) {
            if (unpaired.find(target(entry)) == unpaired.end()) continue;
        } else if (entry.type == unsigned(elf_mips_reloc_type::R_MIPS_LO16)) {
            auto high = pending.find(target(entry));
            if (high != pending.end()) {
                for (auto& waiting : high->second) emit(waiting);
                pending.erase(high);
            }
        }
        emit(entry);
    }
}

bool PsyqLnkFile::Relocation::generateElf(ElfRelocationPass pass, const std::string& prefix, PsyqLnkFile* psyq,
                                          PsyqLnkFile::Section* section, ELFIO::elfio& writer,
                                          ELFIO::string_section_accessor& stra, ELFIO::symbol_section_accessor& syma,
                                          ELFIO::relocation_section_accessor& rela) {
    fmt::print("    :: Generating relocation ");
    display(psyq, section);
    fmt::print("\n");
    struct SkippedDisplay {
        ~SkippedDisplay() {
            if (skipped) fmt::print("      :: Skipped for this pass\n");
        }
        bool skipped = false;
    } skipped;
    auto simpleSymbolReloc = [&, this](Expression* expr, ELFIO::Elf_Word elfSym = 0, int32_t symbolOffset = 0) {
        if (expr) {
            auto symbol = psyq->symbols.find(expr->symbolIndex);
            if (symbol == psyq->symbols.end()) {
                psyq->setElfConversionError("Couldn't find symbol {} for relocation.", expr->symbolIndex);
                return false;
            }
            elfSym = symbol->elfSym;
        }
        if (type == PsyqRelocType::HI16_BE || type == PsyqRelocType::LO16_BE || type == PsyqRelocType::GPREL16_BE) {
            offset -= 0x2;
        }
        auto elfType = typeMap.find(type);
        if (section->isBss() || (uint64_t(offset) + 4 > section->section->get_size())) {
            psyq->setElfConversionError("Relocation at {:08x} is outside of section {}.", offset, section->name);
            return false;
        }
        // TODO get_entries_num to get the new entry index and insert the symbolOffset into a vector for referencing
        // later to be used for reloc pairing
        rela.add_entry(offset, elfSym, (unsigned char)elfType->second);
        ELFIO::Elf_Xword size = section->section->get_size();
        const char* original = section->section->get_data();
        std::vector<uint8_t> sectionData(original, original + size);
        switch (type) {
            case PsyqRelocType::REL32: {
                sectionData[offset + 0] = (uint8_t)(symbolOffset >> 0x00);
                sectionData[offset + 1] = (uint8_t)(symbolOffset >> 0x08);
                sectionData[offset + 2] = (uint8_t)(symbolOffset >> 0x10);
                sectionData[offset + 3] = (uint8_t)(symbolOffset >> 0x18);
                break;
            }
            case PsyqRelocType::REL26: {
                sectionData[offset + 0] = (uint8_t)(symbolOffset >> 0x02);
                sectionData[offset + 1] = (uint8_t)(symbolOffset >> 0x0A);
                sectionData[offset + 2] = (uint8_t)(symbolOffset >> 0x12);
                sectionData[offset + 3] &= 0xfc;
                sectionData[offset + 3] |= (uint8_t)(symbolOffset >> 0x1A);
                break;
            }
            case PsyqRelocType::HI16: {
                // Calculate the high reloc, accounting for the signedness of the corresponding low reloc
                uint16_t hi = symbolOffset >> 16;
                if (symbolOffset & 0x8000) {
                    hi += 1;
                }
                sectionData[offset + 0] = (uint8_t)(hi >> 0);
                sectionData[offset + 1] = (uint8_t)(hi >> 8);
                break;
            }
            case PsyqRelocType::LO16: {
                // Calculate the low reloc
                uint16_t lo = symbolOffset & 0xFFFF;
                sectionData[offset + 0] = (uint8_t)(lo >> 0);
                sectionData[offset + 1] = (uint8_t)(lo >> 8);
                break;
            }
            case PsyqRelocType::GPREL16:
            case PsyqRelocType::GPREL16_LE: {
                uint16_t lo = symbolOffset & 0xFFFF;
                sectionData[offset + 0] = (uint8_t)(lo >> 0);
                sectionData[offset + 1] = (uint8_t)(lo >> 8);
                break;
            }
            case PsyqRelocType::GPREL16_BE: {
                uint16_t lo = symbolOffset & 0xFFFF;
                sectionData[offset + 3] = (uint8_t)(lo >> 0);
                sectionData[offset + 2] = (uint8_t)(lo >> 8);
                break;
            }
            case PsyqRelocType::REL32_BE: {
                sectionData[offset + 3] = (uint8_t)(symbolOffset >> 0x00);
                sectionData[offset + 2] = (uint8_t)(symbolOffset >> 0x08);
                sectionData[offset + 1] = (uint8_t)(symbolOffset >> 0x10);
                sectionData[offset + 0] = (uint8_t)(symbolOffset >> 0x18);
                break;
            }
            case PsyqRelocType::REL26_BE: {
                sectionData[offset + 3] = (uint8_t)(symbolOffset >> 0x02);
                sectionData[offset + 2] = (uint8_t)(symbolOffset >> 0x0A);
                sectionData[offset + 1] = (uint8_t)(symbolOffset >> 0x12);
                sectionData[offset + 0] &= 0xfc;
                sectionData[offset + 0] |= (uint8_t)(symbolOffset >> 0x1A);
                break;
            }
            case PsyqRelocType::HI16_BE: {
                // Calculate the high reloc, accounting for the signedness of the corresponding low reloc
                uint16_t hi = symbolOffset >> 16;
                if (symbolOffset & 0x8000) {
                    hi += 1;
                }
                sectionData[offset + 3] = (uint8_t)(hi >> 0);
                sectionData[offset + 2] = (uint8_t)(hi >> 8);
                break;
            }
            case PsyqRelocType::LO16_BE: {
                // Calculate the low reloc
                uint16_t lo = symbolOffset & 0xFFFF;
                sectionData[offset + 3] = (uint8_t)(lo >> 0);
                sectionData[offset + 2] = (uint8_t)(lo >> 8);
                break;
            }
            default:
                psyq->setElfConversionError("Unsupported relocation type {}.", magic_enum::enum_integer(type));
                return false;
        }
        section->section->set_data(reinterpret_cast<const char*>(sectionData.data()), size);
        return true;
    };
    auto localSymbolReloc = [&, this](uint16_t sectionIndex, int32_t symbolOffset) {
        // The symbol of the ELF relocation is the section, so the offset in it is the whole addend.
        this->addend = symbolOffset;
        if (pass == ElfRelocationPass::PASS2) {
            skipped.skipped = true;
            return true;
        }
        auto section = psyq->sections.find(sectionIndex);
        if (section == psyq->sections.end()) {
            psyq->setElfConversionError("Section {} not found in relocation", sectionIndex);
            return false;
        }
        if (!section->generateElfSection(psyq, writer)) return false;
        constexpr bool useLocalSymOffsets = true;
        std::string symbolName =
            useLocalSymOffsets ? section->name : fmt::format("${}.rel{}@{:08x}", prefix, section->name, symbolOffset);
        auto existing = psyq->localElfSymbols.find(symbolName);
        ELFIO::Elf_Word elfSym;
        if (existing == psyq->localElfSymbols.end()) {
            elfSym = syma.add_symbol(stra, symbolName.c_str(), useLocalSymOffsets ? 0 : symbolOffset, 0,
                                     ELFIO::STB_LOCAL, ELFIO::STT_SECTION, 0, section->section->get_index());
            psyq->localElfSymbols.insert(std::make_pair(symbolName, elfSym));
        } else {
            elfSym = existing->second;
        }
        return simpleSymbolReloc(nullptr, elfSym, symbolOffset);
    };
    auto checkZero = [&, this](Expression* expr) {
        this->addend = 0;
        switch (expr->type) {
            case PsyqExprOpcode::SECTION_BASE: {
                return localSymbolReloc(expr->sectionIndex, 0);
            }
            case PsyqExprOpcode::SECTION_START:
            case PsyqExprOpcode::SYMBOL: {
                if (pass == ElfRelocationPass::PASS1) {
                    skipped.skipped = true;
                    return true;
                }
                return simpleSymbolReloc(expr);
            }
            default: {
                psyq->setElfConversionError("Unsupported relocation expression type: {}",
                                            magic_enum::enum_integer(expr->type));
                return false;
            }
        }
    };
    auto check = [&, this](Expression* expr, int32_t addend) {
        this->addend = addend;
        switch (expr->type) {
            case PsyqExprOpcode::SECTION_BASE: {
                return localSymbolReloc(expr->sectionIndex, addend);
            }
            case PsyqExprOpcode::SYMBOL: {
                auto symbol = psyq->symbols.find(expr->symbolIndex);
                if (symbol == psyq->symbols.end()) {
                    psyq->setElfConversionError("Couldn't find symbol {} for relocation.", expr->symbolIndex);
                    return false;
                }
                if (symbol->symbolType != PsyqLnkFile::Symbol::Type::IMPORTED &&
                    symbol->symbolType != PsyqLnkFile::Symbol::Type::COMM) {
                    return localSymbolReloc(symbol->sectionIndex, symbol->getOffset(psyq) + addend);
                }
                if (pass == ElfRelocationPass::PASS1) {
                    skipped.skipped = true;
                    return true;
                }
                ELFIO::Elf_Word elfSym = symbol->elfSym;
                // this is the most complex case, as the psyq format can do
                // relocations that have addend from a symbol, but ELF can't,
                // which means we need to alter the code's byte stream to
                // compute the proper addend.
                switch (type) {
                    case PsyqRelocType::HI16:
                    case PsyqRelocType::LO16:
                    case PsyqRelocType::REL32:
                    case PsyqRelocType::REL32_BE:
                    case PsyqRelocType::HI16_BE:
                    case PsyqRelocType::LO16_BE: {
                        return simpleSymbolReloc(nullptr, elfSym, addend);
                    }
                    default: {
                        psyq->setElfConversionError("Unsupported relocation from a symbol with an addend");
                        return false;
                    }
                }
            }
            default: {
                psyq->setElfConversionError("Unsupported relocation expression type: {}",
                                            magic_enum::enum_integer(expr->type));
                return false;
            }
        }
    };
    switch (expression->type) {
        case PsyqExprOpcode::ADD: {
            if (expression->right->type == PsyqExprOpcode::VALUE) {
                if ((expression->left->type == PsyqExprOpcode::SYMBOL) && (expression->right->value == 0)) {
                    return checkZero(expression->left.get());
                } else {
                    return check(expression->left.get(), expression->right->value);
                }
            } else if (expression->left->type == PsyqExprOpcode::VALUE) {
                if ((expression->right->type == PsyqExprOpcode::SYMBOL) && (expression->left->value == 0)) {
                    return checkZero(expression->right.get());
                } else {
                    return check(expression->right.get(), expression->left->value);
                }
            } else {
                psyq->setElfConversionError("Unsupported ADD operation in relocation");
                return false;
            }
            break;
        }
        case PsyqExprOpcode::SUB: {
            if (expression->right->type == PsyqExprOpcode::VALUE) {
                // Why
                if (expression->left->type == PsyqExprOpcode::ADD) {
                    if (expression->left->left->type == PsyqExprOpcode::VALUE) {
                        return check(expression->left->right.get(),
                                     expression->left->left->value - expression->right->value);
                    }
                } else {
                    return check(expression->left.get(), -((int32_t)expression->right->value));
                }
            } else if (expression->right->type == PsyqExprOpcode::SECTION_START) {
                // Why
                if (expression->left->type == PsyqExprOpcode::ADD) {
                    if (expression->left->left->type == PsyqExprOpcode::VALUE) {
                        return check(expression->left->right.get(),
                                     expression->left->left->value - expression->right->value);
                    }
                } else {
                    return checkZero(expression->left.get());
                }
            } else {
                psyq->setElfConversionError("Unsupported SUB operation in relocation");
                return false;
            }
            break;
        }
        case PsyqExprOpcode::DIV: {
            psyq->setElfConversionError("Unsupported DIV operation in relocation");
            return false;
        }
        default: {
            return checkZero(expression.get());
        }
    }
    psyq->setElfConversionError("Shouldn't happen");
    return false;
}

}  // namespace PCSX
