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
#include <string.h>

#include <filesystem>
#include <string>

#include "cdrom/ppf.h"
#include "gtest/gtest.h"
#include "support/file.h"

namespace {

constexpr std::string_view c_text = "hello from the diz";

// One 4-byte patch at byte 16 of LBA 0, then a file_id.diz trailer:
// "@BEGIN_FILE_ID.DIZ", the text, "@END_FILE_ID.DIZ", and the text length (2 bytes in PPF3, 4 in PPF2).
std::filesystem::path writePPF(bool ppf3) {
    auto iso = std::filesystem::temp_directory_path() / (ppf3 ? "pcsx-redux-ppf3-diz.bin" : "pcsx-redux-ppf2-diz.bin");
    auto path = iso;
    path.replace_extension("ppf");
    PCSX::IO<PCSX::File> f(new PCSX::PosixFile(path, PCSX::FileOps::TRUNCATE));
    std::string description(50, ' ');
    if (ppf3) {
        f->writeString("PPF30");
        f->write<uint8_t>(2);
        f->writeString(description);
        f->write<uint8_t>(0);  // image type
        f->write<uint8_t>(0);  // no block check
        f->write<uint8_t>(0);  // no undo data
        f->write<uint8_t>(0);  // padding
        f->write<uint64_t>(16);
    } else {
        f->writeString("PPF20");
        f->write<uint8_t>(1);
        f->writeString(description);
        f->write<uint32_t>(0);  // image size
        f->writeString(std::string(1024, '\0'));
        f->write<uint32_t>(16);
    }
    f->write<uint8_t>(4);
    f->writeString("ABCD");
    f->writeString("@BEGIN_FILE_ID.DIZ");
    f->writeString(c_text);
    f->writeString("@END_FILE_ID.DIZ");
    if (ppf3) {
        f->write<uint16_t>(c_text.size());
    } else {
        f->write<uint32_t>(c_text.size());
    }
    f->close();
    return iso;
}

void check(bool ppf3) {
    auto iso = writePPF(ppf3);
    PCSX::PPF ppf;
    ASSERT_TRUE(ppf.load(iso));
    EXPECT_EQ(ppf.m_fileIdDiz, c_text);

    uint8_t sector[2352] = {};
    ppf.maybePatchSector(sector, PCSX::IEC60908b::MSF(150));
    EXPECT_EQ(std::string(reinterpret_cast<char*>(sector + 16), 4), "ABCD");

    // Read as a patch record, the trailer's first bytes would name this sector.
    uint32_t bogus;
    memcpy(&bogus, "@BEG", 4);
    uint8_t other[2352] = {};
    uint8_t zero[2352] = {};
    ppf.maybePatchSector(other, PCSX::IEC60908b::MSF(bogus / 2352 + 150));
    EXPECT_EQ(memcmp(other, zero, sizeof(other)), 0);

    auto path = iso;
    path.replace_extension("ppf");
    std::filesystem::remove(path);
}

}  // namespace

TEST(PPF, FileIdDizPPF3) { check(true); }
TEST(PPF, FileIdDizPPF2) { check(false); }
