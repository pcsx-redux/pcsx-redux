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

// this function tries to get the .ccd file of the given .img
// the necessary data is put into the ti (trackinformation)-array
bool PCSX::CDRIso::parseccd(const char *isofileString) {
    std::filesystem::path ccdname, isofile = MAKEU8(isofileString);
    IO<File> fi;
    char linebuf[256];
    unsigned int t, pregapStart = 0;
    bool hasPregap = false;

    m_numtracks = 0;

    // copy name of the iso and change extension from .img to .ccd
    ccdname = isofile;
    ccdname.replace_extension("ccd");

    fi.setFile(m_files.open(ccdname));
    if (fi->failed()) return false;

    for (auto &i : m_ti) {
        i = {};
    }

    auto endTrack = [this](unsigned track, uint32_t end) {
        const uint32_t start = m_ti[track].start_offset / IEC60908b::FRAMESIZE_RAW;
        m_ti[track].length = IEC60908b::MSF(end > start ? end - start : 0);
    };

    while (fi->gets(linebuf, sizeof(linebuf))) {
        if (!strncmp(linebuf, "[TRACK", 6)) {
            if (m_numtracks + 1 >= MAXTRACKS) {
                PCSX::g_system->printf("too many tracks in ccd\n");
                clearTracks();
                return false;
            }
            m_numtracks++;
            hasPregap = false;
        } else if (m_numtracks == 0) {
            continue;
        } else if (!strncmp(linebuf, "MODE=", 5)) {
            if (sscanf(linebuf, "MODE=%u", &t) != 1) continue;
            m_ti[m_numtracks].type = ((t == 0) ? TrackType::CDDA : TrackType::DATA);
        } else if (!strncmp(linebuf, "INDEX 0=", 8)) {
            if (sscanf(linebuf, "INDEX 0=%u", &pregapStart) != 1) continue;
            hasPregap = m_numtracks > 1;
        } else if (!strncmp(linebuf, "INDEX 1=", 8)) {
            if (sscanf(linebuf, "INDEX 1=%u", &t) != 1) continue;
            m_ti[m_numtracks].start = IEC60908b::MSF(t + 150);
            // The image has the pregap too, and the length of a track includes its own.
            const uint32_t pregap = hasPregap && (pregapStart < t) ? t - pregapStart : 0;
            m_ti[m_numtracks].pregapInFile = pregap;
            m_ti[m_numtracks].pregap = IEC60908b::MSF(pregap);
            m_ti[m_numtracks].start_offset = (t - pregap) * 2352;

            // If we've already seen another track, this is its end
            if (m_numtracks > 1) endTrack(m_numtracks - 1, t - pregap);
        }
    }

    // Fill out the last track's end based on size
    if (m_numtracks >= 1) {
        m_cdHandle->rSeek(0, SEEK_END);
        endTrack(m_numtracks, m_cdHandle->rTell() / PCSX::IEC60908b::FRAMESIZE_RAW);
    }

    return true;
}
