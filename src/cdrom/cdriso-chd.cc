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

#include <libchdr/cdrom.h>
#include <libchdr/chd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "cdrom/cdriso.h"

namespace {

constexpr char c_chdMagic[8] = {'M', 'C', 'o', 'm', 'p', 'r', 'H', 'D'};
constexpr size_t c_maxCacheHunks = 16;
constexpr size_t c_maxCacheBytes = 1024 * 1024;

struct ParsedChdTrack {
    uint32_t trackNo = 0;
    int trackType = CD_TRACK_MODE2_RAW;
    int subType = CD_SUB_NONE;
    uint32_t frames = 0;
    uint32_t pregap = 0;
    uint32_t postgap = 0;
    bool pregapInFile = false;
};

bool parseTrackType(const char* typeStr, int& outType) {
    if (strcmp(typeStr, "MODE1") == 0) {
        outType = CD_TRACK_MODE1;
    } else if (strcmp(typeStr, "MODE1_RAW") == 0) {
        outType = CD_TRACK_MODE1_RAW;
    } else if (strcmp(typeStr, "MODE2") == 0) {
        outType = CD_TRACK_MODE2;
    } else if (strcmp(typeStr, "MODE2_FORM1") == 0) {
        outType = CD_TRACK_MODE2_FORM1;
    } else if (strcmp(typeStr, "MODE2_FORM2") == 0) {
        outType = CD_TRACK_MODE2_FORM2;
    } else if (strcmp(typeStr, "MODE2_FORM_MIX") == 0) {
        outType = CD_TRACK_MODE2_FORM_MIX;
    } else if (strcmp(typeStr, "MODE2_RAW") == 0) {
        outType = CD_TRACK_MODE2_RAW;
    } else if (strcmp(typeStr, "AUDIO") == 0) {
        outType = CD_TRACK_AUDIO;
    } else {
        return false;
    }
    return true;
}

bool hasChdExtension(const std::filesystem::path& path) {
    auto ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".chd";
}

bool parseSubType(const char* subTypeStr, int& outSubType) {
    if (strcmp(subTypeStr, "NONE") == 0) {
        outSubType = CD_SUB_NONE;
    } else if (strcmp(subTypeStr, "RW") == 0) {
        outSubType = CD_SUB_NORMAL;
    } else if (strcmp(subTypeStr, "RW_RAW") == 0) {
        outSubType = CD_SUB_RAW;
    } else {
        return false;
    }
    return true;
}

}  // namespace

struct PCSX::CDRIso::ChdState {
    struct Track {
        int trackType = CD_TRACK_MODE2_RAW;
        int subType = CD_SUB_NONE;
        uint32_t chdStartFrame = 0;
        uint32_t chdFrames = 0;
        uint32_t postgap = 0;
        uint32_t discIndex0Lba = 0;
        uint32_t discStoredStartLba = 0;
        uint32_t discEndLba = 0;
    };

    struct CacheSlot {
        uint32_t hunkNum = std::numeric_limits<uint32_t>::max();
        uint64_t lastUsed = 0;
        std::vector<uint8_t> data;
    };

    IO<File> file;
    int64_t readPos = 0;
    core_file coreFile = {};
    chd_file* chd = nullptr;

    uint32_t hunkBytes = 0;
    uint32_t totalHunks = 0;
    uint32_t framesPerHunk = 0;
    size_t maxCacheSlots = 1;
    uint64_t cacheTick = 0;
    std::vector<CacheSlot> cache;
    std::array<Track, MAXTRACKS> tracks = {};

    ~ChdState() {
        if (chd) {
            chd_close(chd);
            chd = nullptr;
        }
    }

    static uint64_t coreFsize(core_file* cf) {
        auto* self = static_cast<ChdState*>(cf->argp);
        if (!self || !self->file || self->file->failed()) return static_cast<uint64_t>(-1);
        ssize_t sz = self->file->size();
        return sz < 0 ? static_cast<uint64_t>(-1) : static_cast<uint64_t>(sz);
    }

    static size_t coreFread(void* buffer, size_t size, size_t count, core_file* cf) {
        auto* self = static_cast<ChdState*>(cf->argp);
        if (!self || !self->file || self->file->failed() || size == 0 || count == 0) return 0;
        if (count > std::numeric_limits<size_t>::max() / size) return 0;
        if (self->readPos < 0) return 0;
        size_t totalBytes = size * count;
        ssize_t got = self->file->readAt(buffer, totalBytes, static_cast<size_t>(self->readPos));
        if (got <= 0) return 0;
        self->readPos += got;
        return static_cast<size_t>(got) / size;
    }

    static int coreFseek(core_file* cf, int64_t offset, int whence) {
        auto* self = static_cast<ChdState*>(cf->argp);
        if (!self || !self->file || self->file->failed()) return -1;
        int64_t newPos = 0;
        switch (whence) {
            case SEEK_SET:
                newPos = offset;
                break;
            case SEEK_CUR:
                newPos = self->readPos + offset;
                break;
            case SEEK_END: {
                ssize_t sz = self->file->size();
                if (sz < 0) return -1;
                newPos = static_cast<int64_t>(sz) + offset;
                break;
            }
            default:
                return -1;
        }
        if (newPos < 0) return -1;
        self->readPos = newPos;
        return 0;
    }

    static int coreFclose(core_file*) {
        // CDRIso owns m_cdHandle via IO<File>; do not close it here.
        return 0;
    }

    const uint8_t* readHunk(uint32_t hunkNum) {
        if (!chd || hunkNum >= totalHunks) return nullptr;

        for (auto& slot : cache) {
            if (slot.hunkNum == hunkNum) {
                slot.lastUsed = ++cacheTick;
                return slot.data.data();
            }
        }

        CacheSlot* target = nullptr;
        if (cache.size() < maxCacheSlots) {
            cache.emplace_back();
            target = &cache.back();
            target->data.resize(hunkBytes);
        } else {
            target = &cache[0];
            for (size_t i = 1; i < cache.size(); i++) {
                if (cache[i].lastUsed < target->lastUsed) {
                    target = &cache[i];
                }
            }
        }

        chd_error err = chd_read(chd, hunkNum, target->data.data());
        if (err != CHDERR_NONE) {
            target->hunkNum = std::numeric_limits<uint32_t>::max();
            PCSX::g_system->printf(_("CHD read error at hunk %u: %s\n"), hunkNum, chd_error_string(err));
            return nullptr;
        }

        target->hunkNum = hunkNum;
        target->lastUsed = ++cacheTick;
        return target->data.data();
    }
};

void PCSX::CDRIso::ChdStateDeleter::operator()(ChdState* state) const { delete state; }

PCSX::CDRIso::ChdResult PCSX::CDRIso::handlechd() {
    if (!m_cdHandle || m_cdHandle->failed()) return ChdResult::NOT_CHD;

    char magic[sizeof(c_chdMagic)];
    if (m_cdHandle->readAt(magic, sizeof(magic), 0) != static_cast<ssize_t>(sizeof(magic)) ||
        memcmp(magic, c_chdMagic, sizeof(c_chdMagic)) != 0) {
        if (hasChdExtension(m_isoPath)) {
            PCSX::g_system->printf(_("\nCHD error: invalid or truncated CHD header.\n"));
            return ChdResult::FAILED;
        }
        return ChdResult::NOT_CHD;
    }

    std::unique_ptr<ChdState, ChdStateDeleter> state(new ChdState());
    state->file = m_cdHandle;
    state->readPos = 0;
    state->coreFile.argp = state.get();
    state->coreFile.fsize = &ChdState::coreFsize;
    state->coreFile.fread = &ChdState::coreFread;
    state->coreFile.fclose = &ChdState::coreFclose;
    state->coreFile.fseek = &ChdState::coreFseek;

    chd_error err = chd_open_core_file(&state->coreFile, CHD_OPEN_READ, nullptr, &state->chd);
    if (err == CHDERR_REQUIRES_PARENT) {
        PCSX::g_system->printf(_("\nCHD error: differencing (parent/delta) CHD images are not supported.\n"));
        return ChdResult::FAILED;
    }
    if (err != CHDERR_NONE) {
        PCSX::g_system->printf(_("\nCHD error: failed to open image (%s).\n"), chd_error_string(err));
        return ChdResult::FAILED;
    }

    const chd_header* header = chd_get_header(state->chd);
    if (!header || header->hunkbytes == 0 || (header->hunkbytes % CD_FRAME_SIZE) != 0 ||
        (header->version >= 5 && header->unitbytes != CD_FRAME_SIZE)) {
        PCSX::g_system->printf(_("\nCHD error: not a CD-ROM image (hunkbytes=%u, unitbytes=%u).\n"),
                               header ? header->hunkbytes : 0, header ? header->unitbytes : 0);
        return ChdResult::FAILED;
    }

    state->hunkBytes = header->hunkbytes;
    state->totalHunks = header->totalhunks;
    state->framesPerHunk = header->hunkbytes / CD_FRAME_SIZE;
    state->maxCacheSlots = std::clamp<size_t>(c_maxCacheBytes / state->hunkBytes, 1, c_maxCacheHunks);

    std::vector<ParsedChdTrack> parsedTracks;
    char metaBuf[256];
    uint32_t resultLen = 0;

    for (uint32_t idx = 0;; idx++) {
        err = chd_get_metadata(state->chd, CDROM_TRACK_METADATA2_TAG, idx, metaBuf, sizeof(metaBuf) - 1, &resultLen,
                               nullptr, nullptr);
        bool isV2 = true;
        if (err == CHDERR_METADATA_NOT_FOUND && idx == 0) {
            err = chd_get_metadata(state->chd, CDROM_TRACK_METADATA_TAG, idx, metaBuf, sizeof(metaBuf) - 1, &resultLen,
                                   nullptr, nullptr);
            isV2 = false;
        } else if (err == CHDERR_METADATA_NOT_FOUND && !parsedTracks.empty()) {
            // Check whether we started with CHTR (v1) instead of CHT2 (v2)
            break;
        }
        if (err == CHDERR_METADATA_NOT_FOUND) break;
        if (err != CHDERR_NONE) {
            PCSX::g_system->printf(_("\nCHD error: failed to read CD-ROM track metadata (%s).\n"),
                                   chd_error_string(err));
            return ChdResult::FAILED;
        }

        auto parseEntry = [&](bool v2) -> bool {
            metaBuf[std::min<size_t>(resultLen, sizeof(metaBuf) - 1)] = '\0';
            ParsedChdTrack pt;
            char typeStr[32] = {};
            char subTypeStr[32] = {};
            char pgTypeStr[32] = {};
            char pgSubStr[32] = {};
            if (v2) {
                int matched = sscanf(
                    metaBuf, "TRACK:%u TYPE:%31s SUBTYPE:%31s FRAMES:%u PREGAP:%u PGTYPE:%31s PGSUB:%31s POSTGAP:%u",
                    &pt.trackNo, typeStr, subTypeStr, &pt.frames, &pt.pregap, pgTypeStr, pgSubStr, &pt.postgap);
                if (matched != 8) return false;
                pt.pregapInFile = (pt.pregap > 0 && pgTypeStr[0] == 'V');
            } else {
                int matched = sscanf(metaBuf, "TRACK:%u TYPE:%31s SUBTYPE:%31s FRAMES:%u", &pt.trackNo, typeStr,
                                     subTypeStr, &pt.frames);
                if (matched != 4) return false;
            }
            if (!parseTrackType(typeStr, pt.trackType) || !parseSubType(subTypeStr, pt.subType)) return false;
            if (pt.trackNo == 0 || pt.trackNo >= MAXTRACKS || pt.frames == 0) return false;
            if (pt.pregapInFile && pt.pregap > pt.frames) return false;
            parsedTracks.push_back(pt);
            return true;
        };

        if (!parseEntry(isV2)) {
            PCSX::g_system->printf(_("\nCHD error: malformed CD-ROM track metadata.\n"));
            return ChdResult::FAILED;
        }

        if (!isV2) {
            // Continue reading remaining CHTR entries
            for (uint32_t v1Idx = 1;; v1Idx++) {
                err = chd_get_metadata(state->chd, CDROM_TRACK_METADATA_TAG, v1Idx, metaBuf, sizeof(metaBuf) - 1,
                                       &resultLen, nullptr, nullptr);
                if (err == CHDERR_METADATA_NOT_FOUND) break;
                if (err != CHDERR_NONE || !parseEntry(false)) {
                    PCSX::g_system->printf(_("\nCHD error: malformed CD-ROM track metadata.\n"));
                    return ChdResult::FAILED;
                }
            }
            break;
        }
    }

    if (parsedTracks.empty()) {
        // Distinguish GD-ROM / DVD / HDD CHDs for a clearer error message.
        if (chd_get_metadata(state->chd, GDROM_TRACK_METADATA_TAG, 0, metaBuf, sizeof(metaBuf), &resultLen, nullptr,
                             nullptr) == CHDERR_NONE ||
            chd_get_metadata(state->chd, GDROM_OLD_METADATA_TAG, 0, metaBuf, sizeof(metaBuf), &resultLen, nullptr,
                             nullptr) == CHDERR_NONE) {
            PCSX::g_system->printf(_("\nCHD error: GD-ROM images are not supported (CD-ROM only).\n"));
        } else if (chd_get_metadata(state->chd, DVD_METADATA_TAG, 0, metaBuf, sizeof(metaBuf), &resultLen, nullptr,
                                    nullptr) == CHDERR_NONE) {
            PCSX::g_system->printf(_("\nCHD error: DVD images are not supported (CD-ROM only).\n"));
        } else {
            PCSX::g_system->printf(_("\nCHD error: image does not contain CD-ROM track metadata.\n"));
        }
        return ChdResult::FAILED;
    }

    std::sort(parsedTracks.begin(), parsedTracks.end(),
              [](const ParsedChdTrack& a, const ParsedChdTrack& b) { return a.trackNo < b.trackNo; });

    for (size_t i = 0; i < parsedTracks.size(); i++) {
        if (parsedTracks[i].trackNo != i + 1) {
            PCSX::g_system->printf(_("\nCHD error: non-contiguous or duplicate track numbers.\n"));
            return ChdResult::FAILED;
        }
    }

    uint64_t totalAvailableFrames =
        std::min(static_cast<uint64_t>(state->totalHunks) * state->framesPerHunk, header->logicalbytes / CD_FRAME_SIZE);
    uint64_t currentChdFrame = 0;
    uint32_t currentDiscLba = 0;
    bool hasSubchannels = false;
    bool hasRawSubchannels = false;

    for (const auto& pt : parsedTracks) {
        uint32_t pregapInFile = pt.pregapInFile ? pt.pregap : 0;
        uint32_t pregapVirtual = pt.pregapInFile ? 0 : pt.pregap;
        uint64_t logicalTrackLen64 = static_cast<uint64_t>(pregapVirtual) + pt.frames + pt.postgap;
        uint64_t discEndLba64 = static_cast<uint64_t>(currentDiscLba) + logicalTrackLen64;

        const uint64_t maxMsfLba = IEC60908b::MSF(99, 59, 74).toLBA();
        if (discEndLba64 + 150 > maxMsfLba) {
            PCSX::g_system->printf(_("\nCHD error: track %u disc LBA overflows supported MSF range.\n"), pt.trackNo);
            return ChdResult::FAILED;
        }

        if (currentChdFrame > totalAvailableFrames || pt.frames > totalAvailableFrames - currentChdFrame ||
            currentChdFrame + pt.frames > std::numeric_limits<uint32_t>::max()) {
            PCSX::g_system->printf(_("\nCHD error: track %u extends past end of CHD data.\n"), pt.trackNo);
            return ChdResult::FAILED;
        }

        uint32_t logicalTrackLen = static_cast<uint32_t>(logicalTrackLen64);

        auto& trk = state->tracks[pt.trackNo];
        trk.trackType = pt.trackType;
        trk.subType = pt.subType;
        trk.chdStartFrame = static_cast<uint32_t>(currentChdFrame);
        trk.chdFrames = pt.frames;
        trk.postgap = pt.postgap;
        trk.discIndex0Lba = currentDiscLba;
        trk.discStoredStartLba = currentDiscLba + pregapVirtual;
        trk.discEndLba = static_cast<uint32_t>(discEndLba64);

        auto& ti = m_ti[pt.trackNo];
        ti.type = (pt.trackType == CD_TRACK_AUDIO) ? TrackType::CDDA : TrackType::DATA;
        ti.cddatype = (pt.trackType == CD_TRACK_AUDIO) ? trackinfo::BIN : trackinfo::NONE;
        ti.start = IEC60908b::MSF(currentDiscLba + pt.pregap + 150);
        ti.pregap = IEC60908b::MSF(pt.pregap);
        ti.pregapInFile = pregapInFile;
        ti.pregapVirtual = pregapVirtual;
        ti.length = IEC60908b::MSF(logicalTrackLen);
        // Sentinel for cdread_chd(): non-zero base indicates a direct track read from readCDDA().
        ti.start_offset = pt.trackNo;

        if (pt.subType != CD_SUB_NONE) {
            hasSubchannels = true;
            if (pt.subType == CD_SUB_RAW) hasRawSubchannels = true;
        }

        currentDiscLba = static_cast<uint32_t>(discEndLba64);
        uint64_t paddedFrames =
            (static_cast<uint64_t>(pt.frames) + CD_TRACK_PADDING - 1) & ~static_cast<uint64_t>(CD_TRACK_PADDING - 1);
        currentChdFrame += paddedFrames;
    }

    m_numtracks = static_cast<unsigned>(parsedTracks.size());
    m_ti[1].handle = m_cdHandle;
    m_cddaBigEndian = true;
    m_subChanMixed = hasSubchannels;
    m_subChanRaw = hasRawSubchannels;
    m_chd = std::move(state);

    return ChdResult::OK;
}

ssize_t PCSX::CDRIso::cdread_chd(IO<File>, unsigned int base, void* dest_, int sector) {
    if (!m_chd || sector < 0) return -1;

    uint8_t* dest = reinterpret_cast<uint8_t*>(dest_);
    uint32_t trackNum = 0;
    uint32_t frameInTrack = 0;
    uint32_t discLba = 0;

    if (base != 0) {
        // Direct track-relative read from readCDDA() (base holds the 1-based track index).
        if (base > m_numtracks) return -1;
        trackNum = base;
        const auto& trk = m_chd->tracks[trackNum];
        frameInTrack = static_cast<uint32_t>(sector);
        discLba = trk.discStoredStartLba + frameInTrack;
        if (frameInTrack >= trk.chdFrames) {
            if (frameInTrack < trk.chdFrames + trk.postgap) {
                memset(dest, 0, IEC60908b::FRAMESIZE_RAW);
                return IEC60908b::FRAMESIZE_RAW;
            }
            return -1;
        }
    } else {
        // Disc-relative LBA read from readTrack() or readSectors().
        uint32_t lba = static_cast<uint32_t>(sector);
        for (unsigned t = 1; t <= m_numtracks; t++) {
            const auto& trk = m_chd->tracks[t];
            if (lba >= trk.discIndex0Lba && lba < trk.discEndLba) {
                trackNum = t;
                break;
            }
        }
        if (trackNum == 0) return -1;

        const auto& trk = m_chd->tracks[trackNum];
        discLba = lba;
        if (lba < trk.discStoredStartLba || lba >= trk.discStoredStartLba + trk.chdFrames) {
            // Virtual pregap or postgap: return silence/zeros.
            memset(dest, 0, IEC60908b::FRAMESIZE_RAW);
            if (dest == m_cdbuffer && !m_subHandle) m_subChanMissing = true;
            return IEC60908b::FRAMESIZE_RAW;
        }
        frameInTrack = lba - trk.discStoredStartLba;
    }

    const auto& trk = m_chd->tracks[trackNum];
    uint32_t chdFrame = trk.chdStartFrame + frameInTrack;
    uint32_t hunkNum = chdFrame / m_chd->framesPerHunk;
    uint32_t frameInHunk = chdFrame % m_chd->framesPerHunk;

    const uint8_t* hunk = m_chd->readHunk(hunkNum);
    if (!hunk) return -1;

    const uint8_t* frame = hunk + static_cast<size_t>(frameInHunk) * CD_FRAME_SIZE;

    switch (trk.trackType) {
        case CD_TRACK_MODE1_RAW:
        case CD_TRACK_MODE2_RAW:
        case CD_TRACK_AUDIO:
            memcpy(dest, frame, IEC60908b::FRAMESIZE_RAW);
            break;

        case CD_TRACK_MODE1:
            memcpy(dest, IEC60908b::SYNC, sizeof(IEC60908b::SYNC));
            IEC60908b::MSF(discLba + 150).toBCD(dest + 12);
            dest[15] = 1;
            memcpy(dest + 16, frame, 2048);
            memset(dest + 2064, 0, 288);
            IEC60908b::computeEDCECC(dest);
            break;

        case CD_TRACK_MODE2:
        case CD_TRACK_MODE2_FORM_MIX:
            memcpy(dest, IEC60908b::SYNC, sizeof(IEC60908b::SYNC));
            IEC60908b::MSF(discLba + 150).toBCD(dest + 12);
            dest[15] = 2;
            memcpy(dest + 16, frame, 2336);
            break;

        case CD_TRACK_MODE2_FORM1:
            memcpy(dest, IEC60908b::SYNC, sizeof(IEC60908b::SYNC));
            IEC60908b::MSF(discLba + 150).toBCD(dest + 12);
            dest[15] = 2;
            dest[16] = dest[20] = 0;
            dest[17] = dest[21] = 0;
            dest[18] = dest[22] = 8;
            dest[19] = dest[23] = 0;
            memcpy(dest + 24, frame, 2048);
            IEC60908b::computeEDCECC(dest);
            break;

        case CD_TRACK_MODE2_FORM2:
            memcpy(dest, IEC60908b::SYNC, sizeof(IEC60908b::SYNC));
            IEC60908b::MSF(discLba + 150).toBCD(dest + 12);
            dest[15] = 2;
            dest[16] = dest[20] = 0;
            dest[17] = dest[21] = 0;
            dest[18] = dest[22] = 0x20;
            dest[19] = dest[23] = 0;
            memcpy(dest + 24, frame, 2324);
            memset(dest + 2348, 0, 4);
            IEC60908b::computeEDCECC(dest);
            break;

        default:
            return -1;
    }

    if (dest == m_cdbuffer) {
        if (trk.subType == CD_SUB_NORMAL) {
            memcpy(m_subbuffer.raw, frame + CD_MAX_SECTOR_DATA, IEC60908b::SUB_FRAMESIZE);
            m_subChanMissing = false;
        } else if (trk.subType == CD_SUB_RAW) {
            memcpy(m_subbuffer.raw, frame + CD_MAX_SECTOR_DATA, IEC60908b::SUB_FRAMESIZE);
            decodeRawSubData();
            m_subChanMissing = false;
        } else if (!m_subHandle) {
            m_subChanMissing = true;
        }
    }

    return IEC60908b::FRAMESIZE_RAW;
}
