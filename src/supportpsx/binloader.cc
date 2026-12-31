/*

MIT License

Copyright (c) 2020 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#include "supportpsx/binloader.h"

#include <stdio.h>

#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "elfio/elfio.hpp"
#include "fmt/format.h"
#include "support/file.h"
#include "support/stream-file.h"
#include "support/strings-helpers.h"
#include "support/zfile.h"
#include "support/zip.h"

namespace PCSX {

namespace {

// A file of a known format with a part missing. load() reports it and returns false.
struct IncompleteBinary : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

void eraseSymbolsInSpan(uint32_t low, uint32_t high, std::map<uint32_t, std::string>& symbols) {
    for (auto s = symbols.begin(); s != symbols.end();) {
        if (s->first >= low && s->first < high) {
            s = symbols.erase(s);
        } else {
            s++;
        }
    }
}

// Has to be called before reading the data in, so that a size field gone wrong doesn't
// get to allocate gigabytes on the host before being refused.
void checkSpan(const BinaryLoader::Info& info, uint32_t addr, uint64_t size) {
    if (!info.spanCheck) return;
    auto refusal = info.spanCheck(addr, size);
    if (refusal.has_value()) throw std::runtime_error(refusal.value());
}

bool loadCPE(IO<File> file, IO<File> dest, BinaryLoader::Info& info, std::map<uint32_t, std::string>& symbols) {
    uint32_t magic = file->read<uint32_t>();
    if (magic != 0x1455043) return false;
    file->skip<uint16_t>();

    uint8_t opcode;

    while ((opcode = file->byte())) {
        uint16_t reg;
        uint32_t value;
        bool setRegister = false;

        switch (opcode) {
            case 1: {  // load
                uint32_t addr = file->read<uint32_t>();
                uint32_t size = file->read<uint32_t>();
                checkSpan(info, addr, size);
                auto data = file->read(size);
                if (data.size() != size) {
                    throw IncompleteBinary(
                        fmt::format("the CPE record for 0x{:08x} holds {} of its {} bytes", addr, data.size(), size));
                }
                dest->writeAt(std::move(data), addr);
                eraseSymbolsInSpan(addr, addr + size, symbols);
            } break;
            case 2: {
                file->read<uint32_t>();
            } break;
            case 3: {
                reg = file->read<uint16_t>();
                value = file->read<uint32_t>();
                setRegister = true;
            } break;
            case 4: {
                reg = file->read<uint16_t>();
                value = file->read<uint16_t>();
                setRegister = true;
            } break;
            case 5: {
                reg = file->read<uint16_t>();
                value = file->read<uint8_t>();
                setRegister = true;
            } break;
            case 6: {
                reg = file->read<uint16_t>();
                value = file->read<uint16_t>();
                uint32_t remainder = file->read<uint8_t>();
                value |= remainder << 16;
                setRegister = true;
            } break;
            case 7: {
                file->read<uint32_t>();
            } break;
            case 8: {
                file->byte();
            } break;
        }

        if (setRegister) {
            switch (reg) {
                case 0x90: {
                    info.pc = value;
                } break;
            }
        }
    }

    return true;
}

// `overlay` means another PS-EXE has already been loaded underneath this one, which
// happens for a minipsf sitting on its _lib. The psf spec takes the initial pc/sp
// from the FIRST exe loaded; a minipsf's own header carries a placeholder pc (the
// lib's text base, not an entry point), so honouring it starts execution on data.
bool loadPSEXE(IO<File> file, IO<File> dest, BinaryLoader::Info& info, std::map<uint32_t, std::string>& symbols,
               bool overlay = false, bool checkMagic = true) {
    uint64_t magic = file->read<uint64_t>();
    if (checkMagic && magic != 0x45584520582d5350) return false;

    file->read<uint32_t>();
    file->read<uint32_t>();

    const auto pcInFile = file->read<uint32_t>();
    if (!overlay) info.pc = pcInFile;
    const auto gpInFile = file->read<uint32_t>();
    if (!overlay && gpInFile != 0) info.gp = gpInFile;
    uint32_t addr = file->read<uint32_t>();
    // The header's size is ignored when the file's own size is known: some EXEs declare only an
    // unpacker stub there and carry the packed data behind it, so load the whole file body. A
    // stream with no size, such as the compressed EXE inside a PSF, keeps the declared size.
    uint64_t size = file->read<uint32_t>();
    try {
        const size_t fileSize = file->size();
        const uint64_t declared = size;
        size = fileSize > 2048 ? fileSize - 2048 : 0;
        if (size < declared) {
            const auto warning =
                fmt::format("Warning: the PS-X EXE holds {} of the {} bytes its header declares.\n", size, declared);
            fputs(warning.c_str(), stderr);
        }
    } catch (const std::runtime_error&) {
    }
    file->read<uint32_t>();
    file->read<uint32_t>();
    file->read<uint32_t>();
    file->read<uint32_t>();
    const auto spInFile = file->read<uint32_t>();
    if (!overlay && spInFile != 0) info.sp = spInFile;
    file->rSeek(0x71, SEEK_SET);
    uint8_t regionByte = file->byte();
    checkSpan(info, addr, size);
    file->rSeek(2048, SEEK_SET);
    dest->writeAt(file->read(size), addr);
    eraseSymbolsInSpan(addr, addr + size, symbols);
    switch (regionByte) {
        case 'A':
        case 'J':
            info.region = BinaryLoader::Region::NTSC;
            break;
        case 'E':
            info.region = BinaryLoader::Region::PAL;
            break;
    }
    return true;
}

// `seenExe` tracks whether any PS-EXE has been loaded yet across the whole recursive
// load, so that a _lib's entry point survives the minipsf that sits on top of it.
bool loadPSF(IO<File> file, IO<File> dest, BinaryLoader::Info& info, std::map<uint32_t, std::string>& symbols,
             bool& seenExe, unsigned& loads, bool seenRefresh = false, unsigned depth = 0) {
    // A library can name itself, or others that lead back to it, any number of times.
    if ((depth >= 10) || (++loads > 64)) return false;
    uint32_t magic = file->read<uint32_t>();
    if (magic != 0x1465350) return false;
    uint32_t R = file->read<uint32_t>();
    uint32_t N = file->read<uint32_t>();
    uint32_t C = file->read<uint32_t>();
    file->rSeek(R, SEEK_CUR);
    IO<File> zpsexe(new SubFile(file, file->rTell(), N));
    file->rSeek(N, SEEK_CUR);
    char tagtag[6] = {};
    file->read(tagtag, 5);
    tagtag[5] = 0;
    std::string tagsStorage;

    std::map<std::string_view, std::string_view> pairs;

    if (strcmp(tagtag, "[TAG]") == 0) {
        size_t tagsSize = file->size() - file->rTell();
        tagsStorage = file->readString(tagsSize);
        std::string_view tags = tagsStorage;

        auto lines = StringsHelpers::split(tags, "\n\r");

        for (auto& line : lines) {
            auto e = line.find('=', 0);
            if (e == std::string::npos) continue;
            pairs[line.substr(0, e)] = line.substr(e + 1);
        }
    }

    if (!seenRefresh && pairs.find("refresh") != pairs.end()) {
        const auto& refresh = pairs["refresh"];
        if (refresh == "50") {
            info.region = BinaryLoader::Region::PAL;
        } else if (refresh == "60") {
            info.region = BinaryLoader::Region::NTSC;
        }
        seenRefresh = true;
    }

    // Checked before anything gets written.
    for (unsigned num = 1;; num++) {
        const std::string name = num == 1 ? "_lib" : fmt::format("_lib{}", num);
        const auto lib = pairs.find(name);
        if (lib == pairs.end()) {
            if (num == 1) continue;
            break;
        }
        IO<File> libFile(openFileOrMember(file->filename().parent_path() / lib->second));
        if (libFile->failed()) {
            throw IncompleteBinary(fmt::format("the PSF library {} can't be opened", lib->second));
        }
    }

    if (pairs.find("_lib") != pairs.end()) {
        std::filesystem::path subFilePath(file->filename());
        IO<File> subFile(openFileOrMember(subFilePath.parent_path() / pairs["_lib"]));
        if (!subFile->failed()) loadPSF(subFile, dest, info, symbols, seenExe, loads, seenRefresh, depth + 1);
    }

    IO<File> psexe(new ZReader(zpsexe));
    loadPSEXE(psexe, dest, info, symbols, seenExe);
    seenExe = true;

    unsigned libNum = 2;

    while (true) {
        std::string libName = fmt::format("_lib{}", libNum++);
        if (pairs.find(libName) == pairs.end()) break;
        std::filesystem::path subFilePath(file->filename());
        IO<File> subFile(openFileOrMember(subFilePath.parent_path() / pairs[libName]));
        if (!subFile->failed()) loadPSF(subFile, dest, info, symbols, seenExe, loads, seenRefresh, depth + 1);
    }

    return true;
}

bool loadELF(IO<File> file, IO<File> dest, BinaryLoader::Info& info, std::map<uint32_t, std::string>& symbols) {
    using namespace ELFIO;
    elfio reader;
    FileIStream stream(file);

    // Lazily, so that a section's data is only read once its span has been checked.
    if (!reader.load(stream, true)) return false;
    if (reader.get_class() != ELFCLASS32) return false;
    // The sections of a relocatable file don't have an address yet.
    if (reader.get_type() == ET_REL) return false;

    info.pc = static_cast<uint32_t>(reader.get_entry());

    Elf_Half sec_num = reader.sections.size();
    Elf_Half seg_num = reader.segments.size();
    struct Chunk {
        const char* data;
        Elf_Xword size;
        Elf64_Addr vaddr;
        Elf64_Addr loadAddr;
    };
    std::vector<Chunk> chunks;
    for (unsigned i = 0; i < sec_num; i++) {
        section* psec = reader.sections[i];

        if (!(psec->get_flags() & SHF_ALLOC)) continue;
        if (psec->get_type() == SHT_NOBITS) continue;

        auto name = psec->get_name();
        if (StringsHelpers::endsWith(name, "_Header")) continue;

        auto size = psec->get_size();
        auto vaddr = psec->get_address();
        auto loadAddr = vaddr;
        for (unsigned j = 0; j < seg_num; j++) {
            segment* pseg = reader.segments[j];
            if (pseg->get_type() != PT_LOAD) continue;
            auto segVaddr = pseg->get_virtual_address();
            if (vaddr >= segVaddr && vaddr + size <= segVaddr + pseg->get_memory_size()) {
                loadAddr = pseg->get_physical_address() + (vaddr - segVaddr);
                break;
            }
        }
        // A segment's physical address can put the section past the end of the 32-bit space,
        // which the span check, taking a 32-bit address, wouldn't see.
        if (info.spanCheck && (loadAddr + size > 0x100000000ULL)) {
            throw std::runtime_error(
                fmt::format("Section {} at 0x{:x} runs past the end of the address space", name, loadAddr));
        }
        checkSpan(info, loadAddr, size);
        const char* data = psec->get_data();
        if (size && !data) throw std::runtime_error(fmt::format("Section {} is not in the file", name));
        chunks.push_back({data, size, vaddr, loadAddr});
    }
    // All of the sections are checked before the first one gets written.
    for (auto& chunk : chunks) {
        dest->writeAt(chunk.data, chunk.size, chunk.loadAddr);
        eraseSymbolsInSpan(chunk.vaddr, chunk.vaddr + chunk.size, symbols);
    }

    // Only symbols that name an address are imported: file and section symbols, undefined
    // ones and absolute ones (sizes and other constants, like the _size half of an objcopy
    // blob) are not. Where several symbols share an address, a function beats a data object,
    // which beats an untyped label, so the zero-sized linker markers placed at the start of
    // a function (__build_id, __init_array_start, ...) do not hide its name.
    auto rank = [](unsigned char type) {
        switch (type) {
            case STT_FUNC:
                return 3;
            case STT_OBJECT:
                return 2;
            default:
                return 1;
        }
    };
    std::map<uint32_t, int> ranks;
    for (unsigned i = 0; i < sec_num; i++) {
        section* psec = reader.sections[i];

        if (psec->get_type() != SHT_SYMTAB) continue;
        const ELFIO::symbol_section_accessor symbolstab(reader, psec);
        for (unsigned s = 0; s < symbolstab.get_symbols_num(); s++) {
            std::string name;
            Elf64_Addr value;
            Elf_Xword size;
            unsigned char bind;
            unsigned char type;
            Elf_Half section_index;
            unsigned char other;
            symbolstab.get_symbol(s, name, value, size, bind, type, section_index, other);
            if (name.empty()) continue;
            if (type == STT_FILE || type == STT_SECTION) continue;
            if (section_index == SHN_UNDEF || section_index == SHN_ABS) continue;
            uint32_t address = value;
            int r = rank(type);
            auto [it, inserted] = ranks.try_emplace(address, r);
            if (!inserted && it->second >= r) continue;
            it->second = r;
            symbols[address] = name;
        }
    }

    return true;
}

}  // namespace

}  // namespace PCSX

bool PCSX::BinaryLoader::load(IO<File> in, IO<File> dest, Info& info, std::map<uint32_t, std::string>& symbols) try {
    // Nothing identifies a forced file, so at least require a header and a body, and refuse it
    // before libps.exe gets loaded underneath.
    if (info.forcePsExe && (in->failed() || in->size() <= 2048)) return false;
    {
        IO<File> ny(openFileOrMember(in->filename().parent_path() / "libps.exe"));
        if (!ny->failed()) loadPSEXE(ny, dest, info, symbols);
    }

    if (in->failed()) return false;
    if (info.forcePsExe) return loadPSEXE(in, dest, info, symbols, false, false);
    if (loadCPE(in, dest, info, symbols)) return true;
    in->rSeek(0, SEEK_SET);
    if (loadPSEXE(in, dest, info, symbols)) return true;
    in->rSeek(0, SEEK_SET);
    bool seenExe = false;
    unsigned loads = 0;
    if (loadPSF(in, dest, info, symbols, seenExe, loads)) return true;
    in->rSeek(0, SEEK_SET);
    if (loadELF(in, dest, info, symbols)) return true;
    return false;
} catch (const IncompleteBinary& e) {
    fputs(fmt::format("Incomplete file: {}.\n", e.what()).c_str(), stderr);
    // What was loaded so far must not be started.
    info.pc.reset();
    return false;
}
