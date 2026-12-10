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

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string_view>

#include "cdrom/cdriso.h"
#include "support/uvfile.h"

bool PCSX::CDRIso::LoadSBI(const char *filename) {
    IO<File> sbihandle(new UvFile(filename));
    char buffer[16];

    if (sbihandle->failed()) return false;
    if (g_emulator->settings.get<Emulator::SettingFullCaching>()) {
        sbihandle.asA<UvFile>()->startCaching();
    }

    // init
    sbicount = 0;

    // 4-byte SBI header, then records of a 3-byte MSF, a format byte, and a payload whose size the format
    // picks: 10 bytes of SubQ for format 1, a 3-byte MSF for formats 2 and 3.
    sbihandle->read(buffer, 4);
    while (sbicount < 255) {
        uint8_t record[4];
        if (sbihandle->read(record, 4) != 4) break;
        size_t payload;
        switch (record[3]) {
            case 1:
                payload = 10;
                break;
            case 2:
            case 3:
                payload = 3;
                break;
            default:
                PCSX::g_system->printf(_("Unknown SBI record format %u in %s, ignoring the rest of the file.\n"),
                                       record[3], filename);
                payload = 0;
                break;
        }
        if (payload == 0) break;
        if (sbihandle->read(buffer, payload) != static_cast<ssize_t>(payload)) break;
        memcpy(sbitime[sbicount++], record, 3);
    }

    PCSX::g_system->printf(_("Loaded SBI file: %s.\n"), filename);

    return true;
}

bool PCSX::CDRIso::CheckSBI(const uint8_t *time) {
    int lcv;

    // both BCD format
    for (lcv = 0; lcv < sbicount; lcv++) {
        if (time[0] == sbitime[lcv][0] && time[1] == sbitime[lcv][1] && time[2] == sbitime[lcv][2]) return true;
    }

    return false;
}

void PCSX::CDRIso::UnloadSBI() { sbicount = 0; }

// Boot names, read from SYSTEM.CNF, of the discs redump.org publishes an SBI file for: their LibCrypt
// sectors are only known through it. Missing: the French Mulan and Les Cochons de Guerre, the Italian
// Tarzan and the German Italian Job. Sorted, for binary_search.
static constexpr std::string_view c_libCryptDiscs[] = {
    "SCES00311", "SCES01431", "SCES01444", "SCES01492", "SCES01493", "SCES01494", "SCES01495", "SCES01516",
    "SCES01517", "SCES01519", "SCES01564", "SCES01695", "SCES01700", "SCES01701", "SCES01702", "SCES01703",
    "SCES01704", "SCES01763", "SCES01882", "SCES01909", "SCES01979", "SCES02005", "SCES02006", "SCES02007",
    "SCES02028", "SCES02029", "SCES02030", "SCES02031", "SCES02104", "SCES02105", "SCES02182", "SCES02185",
    "SCES02222", "SCES02264", "SCES02290", "SCES02365", "SCES02366", "SCES02367", "SCES02368", "SCES02369",
    "SCES02430", "SCES02431", "SCES02432", "SCES02487", "SCES02488", "SCES02489", "SCES02490", "SCES02491",
    "SCES02544", "SCES02545", "SCES02546", "SCES02834", "SCES02835", "SLES00017", "SLES00995", "SLES01041",
    "SLES01226", "SLES01241", "SLES01301", "SLES01362", "SLES01545", "SLES01715", "SLES01733", "SLES01906",
    "SLES01907", "SLES01943", "SLES02024", "SLES02025", "SLES02026", "SLES02027", "SLES02061", "SLES02071",
    "SLES02080", "SLES02081", "SLES02082", "SLES02083", "SLES02084", "SLES02086", "SLES02112", "SLES02113",
    "SLES02118", "SLES02207", "SLES02208", "SLES02209", "SLES02210", "SLES02211", "SLES02292", "SLES02293",
    "SLES02328", "SLES02329", "SLES02330", "SLES02355", "SLES02395", "SLES02529", "SLES02530", "SLES02531",
    "SLES02532", "SLES02533", "SLES02538", "SLES02558", "SLES02559", "SLES02560", "SLES02561", "SLES02562",
    "SLES02563", "SLES02572", "SLES02573", "SLES02681", "SLES02688", "SLES02689", "SLES02698", "SLES02700",
    "SLES02704", "SLES02705", "SLES02706", "SLES02707", "SLES02722", "SLES02724", "SLES02733", "SLES02754",
    "SLES02755", "SLES02756", "SLES02763", "SLES02767", "SLES02824", "SLES02830", "SLES02831", "SLES02839",
    "SLES02857", "SLES02858", "SLES02859", "SLES02861", "SLES02965", "SLES02966", "SLES02967", "SLES02968",
    "SLES02969", "SLES02975", "SLES02977", "SLES02978", "SLES03061", "SLES03062", "SLES03189", "SLES03191",
    "SLES03241", "SLES03242", "SLES03245", "SLES03324", "SLES03489", "SLES03519", "SLES03520", "SLES03521",
    "SLES03522", "SLES03523", "SLES03530", "SLES03603", "SLES03605", "SLES12080", "SLES12081", "SLES12082",
    "SLES12083", "SLES12084", "SLES12328", "SLES12329", "SLES12330", "SLES12558", "SLES12559", "SLES12560",
    "SLES12561", "SLES12562", "SLES12965", "SLES12966", "SLES12967", "SLES12968", "SLES12969", "SLES22080",
    "SLES22081", "SLES22082", "SLES22083", "SLES22084", "SLES22328", "SLES22329", "SLES22330", "SLES22965",
    "SLES22966", "SLES22967", "SLES22968", "SLES22969", "SLES32080", "SLES32081", "SLES32082", "SLES32083",
    "SLES32084", "SLES32965", "SLES32966", "SLES32967", "SLES32968", "SLES32969",
};

bool PCSX::CDRIso::isLibCryptDisc(std::string_view id) {
    return std::binary_search(std::begin(c_libCryptDiscs), std::end(c_libCryptDiscs), id);
}

bool PCSX::CDRIso::opensbifile(const char *isoname) {
    char sbiname[MAXPATHLEN];

    strncpy(sbiname, isoname, sizeof(sbiname));
    sbiname[MAXPATHLEN - 1] = '\0';
    if (strlen(sbiname) >= 4) {
        strcpy(sbiname + strlen(sbiname) - 4, ".sbi");
    } else {
        return false;
    }

    return LoadSBI(sbiname);
}
