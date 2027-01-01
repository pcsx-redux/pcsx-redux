/*

MIT License

Copyright (c) 2023 PCSX-Redux authors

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

#include "supportpsx/binlua.h"

#include <stdint.h>

#include <algorithm>
#include <vector>

#include "lua/luafile.h"
#include "lua/luawrapper.h"
#include "lua/register-symbol.h"
#include "supportpsx/binloader.h"
#include "supportpsx/n2e-d.h"
#include "supportpsx/ps1-packer.h"
#include "supportpsx/ucl-utils.h"
#include "ucl/ucl.h"

namespace {

struct BinaryLoaderInfo {
    PCSX::BinaryLoader::Region region;
    uint32_t pc;
    uint32_t sp;
    uint32_t gp;
};

bool binaryLoaderLoad(PCSX::LuaFFI::LuaFile* src, PCSX::LuaFFI::LuaFile* dest, BinaryLoaderInfo* info) {
    PCSX::BinaryLoader::Info i;
    std::map<uint32_t, std::string> symbols;
    info->region = PCSX::BinaryLoader::Region::UNKNOWN;
    info->pc = 0;
    info->sp = 0;
    info->gp = 0;
    bool ret = PCSX::BinaryLoader::load(src->file, dest->file, i, symbols);
    if (ret) {
        info->region = i.region.value_or(PCSX::BinaryLoader::Region::UNKNOWN);
        info->pc = i.pc.value_or(0);
        info->sp = i.sp.value_or(0);
        info->gp = i.gp.value_or(0);
    }
    return ret;
}

void ps1PackerPack(PCSX::LuaFFI::LuaFile* src, PCSX::LuaFFI::LuaFile* dest, uint32_t addr, uint32_t pc, uint32_t gp,
                   uint32_t sp, PCSX::PS1Packer::Options options) {
    PCSX::PS1Packer::pack(src->file, dest->file, addr, pc, gp, sp, options);
}

uint32_t writeUclDecomp(PCSX::LuaFFI::LuaFile* dest) {
    dest->file->write(n2e_d::code, sizeof(n2e_d::code));
    return sizeof(n2e_d::code);
}

uint32_t uclWrapper(const uint8_t* in, uint32_t size, uint8_t* out) {
    ucl_uint outSize;
    auto r = ucl_nrv2e_99_compress(in, size, out, &outSize, nullptr, 10, nullptr, nullptr);
    return r == UCL_E_OK ? outSize : 0;
}

uint32_t uclGetOverlapMargin(const uint8_t* src, size_t srcLen, size_t expectedDstLen) {
    // The compressed data has to start at least `start` bytes into the buffer, which puts its end this far past the end
    // of the decompressed data.
    auto start = PCSX::UCLUtils::inPlaceOverlapMargin(src, srcLen, expectedDstLen);
    int64_t extra = static_cast<int64_t>(start + srcLen) - static_cast<int64_t>(expectedDstLen);
    return static_cast<uint32_t>(std::max<int64_t>(extra, 0));
}

// Decompress an NRV2E-compressed payload into a caller-allocated buffer of capacity
// expectedOutSize. The decompressor is the bounds-checked "safe" variant so corrupted
// input produces an error return rather than a buffer overrun. Returns the actual
// number of bytes written on success, or 0 on any failure (UCL error or size mismatch).
uint32_t uclUnpackWrapper(const uint8_t* in, uint32_t inSize, uint8_t* out, uint32_t expectedOutSize) {
    ucl_uint outSize = expectedOutSize;
    auto r = ucl_nrv2e_decompress_safe_8(in, inSize, out, &outSize, nullptr);
    if (r != UCL_E_OK) return 0;
    return outSize;
}

void registerAllSymbols(PCSX::Lua L) {
    L.getfieldtable("_CLIBS", LUA_REGISTRYINDEX);
    L.push("SUPPORTPSX_BINARY");
    L.newtable();
    REGISTER(L, binaryLoaderLoad);
    REGISTER(L, ps1PackerPack);
    REGISTER(L, uclWrapper);
    REGISTER(L, uclUnpackWrapper);
    REGISTER(L, uclGetOverlapMargin);
    REGISTER(L, writeUclDecomp);
    L.settable();
    L.pop();
}

}  // namespace

void PCSX::LuaSupportPSX::open_binaries(Lua L) {
    static int lualoader = 1;
    static const char* binffi = (
#include "supportpsx/binffi.lua"
    );
    registerAllSymbols(L);
    L.load(binffi, "src:supportpsx/binffi.lua");
}
