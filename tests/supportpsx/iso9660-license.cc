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

#include <vector>

#include "gtest/gtest.h"
#include "support/file.h"
#include "supportpsx/iso9660-builder.h"

namespace {

bool writeLicense(std::vector<uint8_t> license) {
    PCSX::IO<PCSX::File> out(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::ISO9660Builder builder(out);
    return builder.writeLicense(new PCSX::BufferFile(license.data(), license.size()));
}

}  // namespace

TEST(ISO9660License, TellsWhetherTheFileIsALicense) {
    std::vector<uint8_t> image(2352 * 16);
    EXPECT_FALSE(writeLicense(image));
    image[0x24e2] = 'L';
    EXPECT_TRUE(writeLicense(image));
    EXPECT_TRUE(writeLicense(std::vector<uint8_t>(2336 * 12)));
    EXPECT_FALSE(writeLicense(std::vector<uint8_t>(1000, 'X')));
    EXPECT_FALSE(writeLicense({}));
}

TEST(ISO9660License, IsLicenseLeavesTheFileUsable) {
    std::vector<uint8_t> image(2352 * 16);
    PCSX::IO<PCSX::File> file(new PCSX::BufferFile(image.data(), image.size()));
    EXPECT_FALSE(PCSX::ISO9660Builder::isLicense(file));
    image[0x24e2] = 'L';
    EXPECT_TRUE(PCSX::ISO9660Builder::isLicense(file));
    EXPECT_EQ(file->rTell(), 0);
    EXPECT_FALSE(PCSX::ISO9660Builder::isLicense(new PCSX::FailedFile()));
}

TEST(ISO9660License, NoFileIsNotAnError) {
    PCSX::IO<PCSX::File> out(new PCSX::BufferFile(PCSX::FileOps::READWRITE));
    PCSX::ISO9660Builder builder(out);
    EXPECT_TRUE(builder.writeLicense());
    EXPECT_TRUE(builder.writeLicense(new PCSX::FailedFile()));
    EXPECT_EQ(out->size(), 2352 * 16);
}
