/***************************************************************************
 *   Copyright (C) 2007 Ryan Schultz, PCSX-df Team, PCSX team              *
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

#include "core/psxemulator.h"

struct ADPCM_Decode_t {
    int32_t y0 = 0, y1 = 0;  // the last two samples
    int32_t fraction = 0;    // six more bits of each, y0's lowest
};

struct xa_decode_t {
    int freq = 0;
    int nbits = 0;
    int stereo = 0;
    int emphasis = 0;
    int nsamples = 0;
    ADPCM_Decode_t left, right;
    uint8_t header = 0;  // the last block's parameters, for one whose copies disagree
    short pcm[16384];
};

int32_t xa_decode_sector(xa_decode_t *xdp, unsigned char *sectorp, int is_first_sector);
void xa_decode_reset(xa_decode_t *xdp);
