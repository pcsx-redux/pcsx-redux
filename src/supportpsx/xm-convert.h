/***************************************************************************
 *   Copyright (C) 2026 PCSX-Redux authors                                 *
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

#include <functional>
#include <string_view>

#include "support/file.h"

namespace PCSX {

namespace XMConvert {

struct Options {
    unsigned amplification = 224;  // of the samples, in 1/256ths; the default leaves headroom for ADPCM overshoot
    bool fit = false;              // halve the rate of the largest samples until they fit in spuMemory
    std::function<void(std::string_view)> log;  // what the conversion does and why it fails, in pieces of lines
    unsigned spuMemory = 512 * 1024 - 0x1010;   // the most the samples may take, in bytes
};

// Converts a FastTracker 2 .xm module (or a .mod, read as the Amiga-period subset of XM) into the two files
// used by nugget's xmplayer: a song file with the patterns, instruments and sample headers, and a sample file
// with the SPU ADPCM data to upload. The song file format is described in xmplayer.h in nugget, and is written
// here field by field. Version 1. `name` is only for messages. The input is read from its start. Returns false on
// failure, with the reason in the log; nothing is written to the outputs unless the conversion itself worked.
bool convert(IO<File> input, std::string_view name, IO<File> song, IO<File> samples, const Options& options = {});

}  // namespace XMConvert

}  // namespace PCSX
