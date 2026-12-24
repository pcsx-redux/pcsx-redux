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

TEST(SaveStateMagic, UncompressedStateIsRecognised) {
    EXPECT_TRUE(PCSX::SaveStates::looksLikeSaveState(wrap(encodeHead("PCSX-Redux SaveState v5"), false)));
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(encodeHead("Something Else v5"), false)));
}

// Tools which decode a state, edit it and encode it again don't have to keep the order of the fields.
TEST(SaveStateMagic, FieldsCanBeInAnyOrder) {
    const std::string memory = std::string("\x1a\xa0\x8d\x06", 4) + std::string(100000, '\0');
    for (bool gzip : {true, false}) {
        EXPECT_TRUE(PCSX::SaveStates::looksLikeSaveState(wrap(memory + encodeHead("PCSX-Redux SaveState v5"), gzip)));
        EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(memory, gzip)));
        const std::string small("\x22\x01x", 3);
        EXPECT_TRUE(PCSX::SaveStates::looksLikeSaveState(
            wrap(memory + small + small + encodeHead("PCSX-Redux SaveState v5"), gzip)));
    }
}

TEST(SaveStateFile, ReadsCompressedAndRawStates) {
    const auto data = encodeHead("PCSX-Redux SaveState v5") + std::string(300000, 'x');
    for (bool gzip : {true, false}) EXPECT_TRUE(PCSX::SaveStates::readFile(wrap(data, gzip)) == data);
}

TEST(SaveStateFile, RejectsWhatCantBeRead) {
    EXPECT_FALSE(PCSX::SaveStates::readFile(new PCSX::PosixFile("does-not-exist.sstate")));
    EXPECT_FALSE(PCSX::SaveStates::readFile(wrap(std::string("\x1f\x8b") + std::string(1000, 'x'), false)));
}

TEST(SaveStateFile, RejectsTruncatedCompressedStates) {
    std::string data = encodeHead("PCSX-Redux SaveState v5");
    for (unsigned i = 0; i < 300000; i++) data += char((i * 2654435761u) >> 24);
    auto file = wrap(data, true);
    const std::string gzipped = file->readString(file->size());
    EXPECT_TRUE(PCSX::SaveStates::readFile(wrap(gzipped, false)) == data);
    EXPECT_FALSE(PCSX::SaveStates::readFile(wrap(gzipped.substr(0, gzipped.size() / 2), false)));
}

TEST(SaveStateMagic, OtherGzipIsNotRecognised) {
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(encodeHead("Something Else v5"), true)));
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(std::string(4096, '\0'), true)));
}

TEST(SaveStateMagic, ShortFilesAreNotRecognised) {
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap("", false)));
    EXPECT_FALSE(PCSX::SaveStates::looksLikeSaveState(wrap(std::string("\x1f\x8b", 2), false)));
}

namespace {

typedef PCSX::Protobuf::Message<TYPESTRING("SaveState"), PCSX::SaveStates::SaveStateInfoField,
                                PCSX::SaveStates::ThumbnailField>
    StateWithThumbnail;

std::string encodeThumbnail(uint32_t width, uint32_t height, size_t planeSize) {
    using namespace PCSX::SaveStates;
    StateWithThumbnail state;
    state.get<SaveStateInfoField>().get<VersionString>().value = "PCSX-Redux SaveState v5";
    state.get<ThumbnailField>().get<Width>().value = width;
    state.get<ThumbnailField>().get<Height>().value = height;
    state.get<ThumbnailField>().get<Red>().value = std::string(planeSize, 'r');
    state.get<ThumbnailField>().get<Green>().value = std::string(planeSize, 'g');
    state.get<ThumbnailField>().get<Blue>().value = std::string(planeSize, 'b');
    PCSX::Protobuf::OutSlice slice;
    state.serialize(&slice);
    return slice.finalize() + std::string(100000, '\x5a');
}

}  // namespace

TEST(SaveStateThumbnail, ReadsCompressedAndRawStates) {
    for (bool gzip : {true, false}) {
        auto picture = PCSX::SaveStates::readThumbnail(wrap(encodeThumbnail(160, 120, 160 * 120), gzip));
        ASSERT_TRUE(picture.has_value());
        EXPECT_EQ(picture->width, 160);
        EXPECT_EQ(picture->height, 120);
        ASSERT_EQ(picture->rgb.size(), 160 * 120 * 3);
        EXPECT_EQ(picture->rgb.substr(0, 3), "rgb");
        EXPECT_EQ(picture->rgb.substr(picture->rgb.size() - 3), "rgb");
    }
}

TEST(SaveStateThumbnail, RejectsWhatDoesNotHoldAPicture) {
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap(encodeHead("PCSX-Redux SaveState v5"), true)));
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap(encodeThumbnail(0, 0, 0), true)));
    // Planes which don't match the dimensions.
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap(encodeThumbnail(160, 120, 100), true)));
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap(encodeThumbnail(65536, 65536, 0), true)));
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap("", false)));
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap(std::string("\x1f\x8b", 2), false)));
}

// A length close to 2^64 used to wrap around in the bounds check, and pass it.
TEST(SaveStateThumbnail, RejectsHugeLengths) {
    const std::string huge = std::string(9, '\xff') + "\x01";
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap("\x0a" + huge + std::string(200, 'x'), false)));
    auto data = encodeThumbnail(1, 1, 1);
    auto red = data.find("\x1a\x01r");
    ASSERT_NE(red, std::string::npos);
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap(data.replace(red, 2, "\x1a" + huge), false)));
}

TEST(SaveStateThumbnail, RejectsUnknownWireTypes) {
    // Field 1 with wire type 7, which doesn't exist.
    auto data = encodeHead("PCSX-Redux SaveState v5").substr(0, 29) + std::string("\x12\x02\x0f\x01", 4);
    EXPECT_FALSE(PCSX::SaveStates::readThumbnail(wrap(data + std::string(200, 'x'), false)));
}
