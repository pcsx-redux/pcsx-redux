/***************************************************************************
 *   Copyright (C) 2022 PCSX-Redux authors                                 *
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

#include "cdrom/cdriso.h"
#include "core/cdrom.h"
#include "support/uvfile.h"

#include <string.h>

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

// What follows the keyword on a FILE or DATAFILE line: "name" [#offset] [start] [length]
struct FileLine {
    std::string name;
    uint32_t offset = 0;
    std::vector<std::string> times;
};

std::optional<FileLine> parseFileLine(std::string_view line) {
    const auto open = line.find('"');
    if (open == std::string_view::npos) return {};
    const auto close = line.find('"', open + 1);
    if (close == std::string_view::npos) return {};
    FileLine ret;
    ret.name = line.substr(open + 1, close - open - 1);
    line.remove_prefix(close + 1);
    while (true) {
        const auto start = line.find_first_not_of(" \t\r");
        if (start == std::string_view::npos) break;
        line.remove_prefix(start);
        const auto token = line.substr(0, line.find_first_of(" \t\r"));
        line.remove_prefix(token.size());
        if (token.starts_with("//")) break;
        if (token.starts_with('#')) {
            const auto result = std::from_chars(token.data() + 1, token.data() + token.size(), ret.offset);
            if (result.ec != std::errc()) return {};
        } else {
            ret.times.emplace_back(token);
        }
    }
    return ret;
}

}  // namespace

// this function tries to get the .toc file of the given .bin
// the necessary data is put into the ti (trackinformation)-array
bool PCSX::CDRIso::parsetoc(const char *isofileStr) {
    std::filesystem::path isofile = MAKEU8(isofileStr);
    std::filesystem::path tocname, filename;
    IO<File> fi;
    char linebuf[256], tmp[256];
    char *token;
    bool isToc = true;
    unsigned int t, sector_offs, sector_size;
    unsigned int current_zero_gap = 0;

    m_numtracks = 0;

    // copy name of the iso and change extension from .bin to .toc
    tocname = isofile;
    tocname.replace_extension("toc");

    fi.setFile(new UvFile(tocname));
    if (g_emulator->settings.get<Emulator::SettingFullCaching>()) {
        fi.asA<UvFile>()->startCaching();
    }
    if (fi->failed()) {
        // try changing extension to .cue (to satisfy some stupid tutorials)
        tocname.replace_extension("cue");
        isToc = false;
        fi.setFile(new UvFile(tocname));
        if (g_emulator->settings.get<Emulator::SettingFullCaching>()) {
            fi.asA<UvFile>()->startCaching();
        }
        if (fi->failed()) {
            // if filename is image.toc.bin, try removing .bin (for Brasero)
            tocname = isofile;
            isToc = true;
            tocname.replace_extension("");
            if (tocname.extension() == ".toc") {
                fi.setFile(new UvFile(tocname));
                if (g_emulator->settings.get<Emulator::SettingFullCaching>()) {
                    fi.asA<UvFile>()->startCaching();
                }
                if (fi->failed()) return false;

            } else {
                return false;
            }
        }
    }

    filename = tocname.parent_path();

    for (auto &i : m_ti) {
        i = {};
    }
    m_cddaBigEndian = true;  // cdrdao uses big-endian for CD Audio

    sector_size = PCSX::IEC60908b::FRAMESIZE_RAW;
    sector_offs = 2 * 75;

    auto giveUp = [this](const char *what) {
        PCSX::g_system->printf("bad toc: %s\n", what);
        clearTracks();
        return false;
    };

    // A FILE or DATAFILE line without a length goes on to the end of the file.
    auto lengthFrom = [this, &sector_size](size_t offset) {
        const size_t size = m_ti[1].handle ? m_ti[1].handle->size() : m_cdHandle->size();
        return IEC60908b::MSF((size - std::min(offset, size)) / sector_size);
    };

    // parse the .toc file
    while (fi->gets(linebuf, sizeof(linebuf))) {
        // search for tracks
        strncpy(tmp, linebuf, sizeof(linebuf));
        token = strtok(tmp, " ");

        if (token == NULL) continue;

        // An actual cue sheet has none of the headers a toc starts with. The cue parser had its go at it.
        if (!strncmp(token, "CD_", 3)) isToc = true;
        if (!isToc && (!strcmp(token, "TRACK") || !strcmp(token, "FILE"))) {
            clearTracks();
            return false;
        }

        if (!strcmp(token, "TRACK")) {
            sector_offs += current_zero_gap;
            current_zero_gap = 0;

            // get type of track
            token = strtok(NULL, " ");
            if (token == NULL) return giveUp("track without a type");
            if (m_numtracks + 1 >= MAXTRACKS) return giveUp("too many tracks");
            m_numtracks++;

            if (!strncmp(token, "MODE2_RAW", 9)) {
                m_ti[m_numtracks].type = TrackType::DATA;
                // assume data track on 0:2:0
                m_ti[m_numtracks].start = IEC60908b::MSF(0, 2, 0);

                // check if this image contains mixed subchannel data
                token = strtok(NULL, " ");
                if (token != NULL && !strncmp(token, "RW", 2)) {
                    sector_size = PCSX::IEC60908b::FRAMESIZE_RAW + PCSX::IEC60908b::SUB_FRAMESIZE;
                    m_subChanMixed = true;
                    if (!strncmp(token, "RW_RAW", 6)) m_subChanRaw = true;
                }
            } else if (!strncmp(token, "AUDIO", 5)) {
                m_ti[m_numtracks].type = TrackType::CDDA;
            }
        } else if (m_numtracks == 0) {
            continue;
        } else if (!strcmp(token, "DATAFILE")) {
            auto file = parseFileLine(linebuf);
            if (!file) return giveUp("DATAFILE line");
            if (m_ti[m_numtracks].type == TrackType::CDDA) {
                if (file->times.size() > 1) return giveUp("DATAFILE line");
                t = file->offset;
                m_ti[m_numtracks].start_offset = t;
                t = t / sector_size + sector_offs;
                m_ti[m_numtracks].start = IEC60908b::MSF(t);
                m_ti[m_numtracks].length =
                    file->times.empty() ? lengthFrom(file->offset) : IEC60908b::MSF(file->times[0]);
            } else {
                m_ti[m_numtracks].handle.setFile(new UvFile(filename / MAKEU8(file->name.c_str())));
                if (!file->times.empty()) {
                    m_ti[m_numtracks].length = IEC60908b::MSF(file->times[0]);
                } else {
                    // no length means the whole file
                    m_ti[m_numtracks].length = IEC60908b::MSF(m_ti[m_numtracks].handle->size() / sector_size);
                }
                if (g_emulator->settings.get<Emulator::SettingFullCaching>()) {
                    m_ti[m_numtracks].handle.asA<UvFile>()->startCaching();
                }
            }
        } else if (!strcmp(token, "FILE")) {
            auto file = parseFileLine(linebuf);
            if (!file || file->times.empty() || (file->times.size() > 2)) return giveUp("FILE line");
            m_ti[m_numtracks].start = IEC60908b::MSF(file->times[0]);
            t = file->offset;
            t += m_ti[m_numtracks].start.toLBA() * sector_size;
            m_ti[m_numtracks].start_offset = t;
            t = t / sector_size + sector_offs;
            m_ti[m_numtracks].start = IEC60908b::MSF(t);
            m_ti[m_numtracks].length =
                file->times.size() == 1 ? lengthFrom(m_ti[m_numtracks].start_offset) : IEC60908b::MSF(file->times[1]);
        } else if (!strcmp(token, "ZERO") || !strcmp(token, "SILENCE")) {
            // skip unneeded optional fields
            while ((token = strtok(NULL, " ")) != NULL) {
                if (strchr(token, ':') != NULL) break;
            }
            if (token != NULL) {
                current_zero_gap = IEC60908b::MSF(token).toLBA();
            }
            if (m_numtracks > 1) {
                t = m_ti[m_numtracks - 1].start_offset;
                t /= sector_size;
                m_pregapOffset = t + m_ti[m_numtracks - 1].length.toLBA();
            }
        } else if (!strcmp(token, "START")) {
            token = strtok(NULL, " ");
            if (token != NULL && strchr(token, ':')) {
                t = IEC60908b::MSF(token).toLBA();
                m_ti[m_numtracks].start_offset += (t - current_zero_gap) * sector_size;
                t += m_ti[m_numtracks].start.toLBA();
                m_ti[m_numtracks].start = IEC60908b::MSF(t);
            }
        }
    }
    if (m_numtracks == 0) {
        clearTracks();
        return false;
    }
    if (m_ti[1].handle) {
        m_cdHandle.setFile(new SubFile(m_ti[1].handle, 0, m_ti[1].handle->size()));
    }

    return true;
}
