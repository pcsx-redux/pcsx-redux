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

#include <stdint.h>

#include <string>

#include "core/sstate.h"
#include "gtest/gtest.h"
#include "support/file.h"
#include "support/zfile.h"

namespace {

typedef PCSX::Protobuf::Message<TYPESTRING("SaveState"), PCSX::SaveStates::SaveStateInfoField> StateHead;

std::string encodeHead(const char* version) {
    StateHead head;
    head.get<PCSX::SaveStates::SaveStateInfoField>().get<PCSX::SaveStates::VersionString>().value = version;
    head.get<PCSX::SaveStates::SaveStateInfoField>().get<PCSX::SaveStates::Version>().value = 5;
    PCSX::Protobuf::OutSlice slice;
    head.serialize(&slice);
    // Bulk after the header, like the memory fields of a real state.
    return slice.finalize() + std::string(100000, '\x5a');
}

PCSX::IO<PCSX::File> wrap(const std::string& data, bool gzip) {
    PCSX::IO<PCSX::File> out(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    if (gzip) {
        PCSX::IO<PCSX::File> z(new PCSX::ZWriter(out, PCSX::ZWriter::GZIP));
        z->write(data.data(), data.size());
        z->close();
    } else {
        out->write(data.data(), data.size());
    }
    out->rSeek(0, SEEK_SET);
    return out;
}

}  // namespace

TEST(SaveStateMagic, GzippedStateIsRecognised) {
    auto file = wrap(encodeHead("PCSX-Redux SaveState v5"), true);
    EXPECT_TRUE(PCSX::SaveStates::looksLikeSaveState(file));
    // The caller goes on to probe the same file for other formats.
    uint8_t first;
    EXPECT_EQ(file->readAt(&first, 1, 0), 1);
    EXPECT_EQ(first, 0x1f);
}

TEST(SaveStateMagic, UncompressedStateIsNotRecognised) {
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(encodeHead("PCSX-Redux SaveState v5"), false)));
}

TEST(SaveStateMagic, OtherGzipIsNotRecognised) {
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(encodeHead("Something Else v5"), true)));
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(std::string(4096, '\0'), true)));
}

TEST(SaveStateMagic, ShortFilesAreNotRecognised) {
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap("", false)));
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(std::string("\x1f\x8b", 2), false)));
}
