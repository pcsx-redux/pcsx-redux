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

#include <stdint.h>

#include <string>
#include <string_view>
#include <vector>

#include "support/file.h"
#include "support/zfile.h"
#include "support/zip-internal.h"

namespace PCSX::Tests {

struct ZipMember {
    std::string name;
    std::string contents;
    bool deflate = false;
    bool streamed = false;  // sizes only in the directory, as when writing to a pipe
    uint16_t flags = 0;
    uint16_t method = 0xffff;
};

inline std::string deflated(std::string_view contents) {
    IO<File> out(new BufferFile(FileOps::READWRITE));
    IO<File> z(new ZWriter(out, ZWriter::RAW));
    z->write(contents.data(), contents.size());
    z->close();
    return out->readStringAt(out->size(), 0);
}

inline IO<File> makeZip(const std::vector<ZipMember>& members, std::string_view prefix = "",
                        std::string_view comment = "") {
    IO<File> out(new BufferFile(FileOps::READWRITE));
    out->writeString(prefix);
    std::vector<uint32_t> offsets;
    auto fill = [](auto& header, const ZipMember& member, size_t packedSize) {
        header.template get<GPFlag>().value = member.flags | (member.streamed ? 8 : 0);
        header.template get<CompressionMethod>().value =
            member.method != 0xffff ? member.method : (member.deflate ? 8 : 0);
        header.template get<FilenameLength>().value = member.name.size();
        header.template get<CompressedSize>().value = packedSize;
        header.template get<UncompressedSize>().value = member.contents.size();
    };
    std::vector<size_t> sizes;
    for (auto& member : members) {
        const std::string packed = member.deflate ? deflated(member.contents) : member.contents;
        sizes.push_back(packed.size());
        offsets.push_back(out->wTell() - prefix.size());
        LocalFileHeader header;
        header.reset();
        header.get<Signature>().value = 0x04034b50;
        fill(header, member, packed.size());
        if (member.streamed) {
            header.get<CompressedSize>().value = 0;
            header.get<UncompressedSize>().value = 0;
        }
        header.get<ExtraFieldLength>().value = 5;  // the directory has none
        header.serialize(out);
        out->writeString(member.name);
        out->writeString("extra");
        out->writeString(packed);
        if (member.streamed) out->writeString("descriptor, 16b.");
    }
    const uint32_t start = out->wTell() - prefix.size();
    for (size_t i = 0; i < members.size(); i++) {
        CentralDirectoryFileHeader header;
        header.reset();
        header.get<Signature>().value = 0x02014b50;
        fill(header, members[i], sizes[i]);
        header.get<RelativeOffsetOfLocalHeader>().value = offsets[i];
        header.serialize(out);
        out->writeString(members[i].name);
    }
    EndOfCentralDirectory end;
    end.reset();
    end.get<Signature>().value = 0x06054b50;
    end.get<EntriesOnDisk>().value = members.size();
    end.get<Entries>().value = members.size();
    end.get<CentralDirectoryOffset>().value = start;
    end.get<CentralDirectorySize>().value = out->wTell() - prefix.size() - start;
    end.get<CommentLength>().value = comment.size();
    end.serialize(out);
    out->writeString(comment);
    return out;
}

}  // namespace PCSX::Tests
