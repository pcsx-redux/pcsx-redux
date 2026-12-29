/*

MIT License

Copyright (c) 2026 PCSX-Redux authors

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

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "fmt/format.h"
#include "support/file.h"

namespace PCSX {
namespace ToolOutput {

// Writes a whole output file of one of the command line tools. Returns false, after
// saying why, if it can't be opened or if any of it wasn't written. Doesn't seek, so the
// output can be a pipe.
inline bool write(const std::string& name, const void* data, size_t size) {
    std::ofstream out(std::filesystem::path(std::u8string(name.begin(), name.end())), std::ios::out | std::ios::binary);
    if (!out) {
        fmt::print("Unable to open output file: {}\n", name);
        return false;
    }
    out.write(static_cast<const char*>(data), size);
    out.close();
    if (!out) {
        fmt::print("Unable to write output file: {}\n", name);
        return false;
    }
    return true;
}

inline bool write(const std::string& name, IO<BufferFile> buffer) {
    const Slice data = buffer->borrow();
    return write(name, data.data(), data.size());
}

}  // namespace ToolOutput
}  // namespace PCSX
