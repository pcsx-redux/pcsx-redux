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

#include "gpu/soft/soft.h"

#include <algorithm>
#include <array>

#include "gpu/soft/pixel-writer.h"
#include "gpu/soft/raster-state.h"

void PCSX::SoftGPU::SoftRenderer::texturePage(GPU::TPage *prim) {
    m_globalTextAddrX = prim->tx << 6;
    // GP0(E1h) bit 11 picks the second megabyte. m_vramYMask drops it while GP1(09h) bit 0 is clear, and with only
    // one megabyte fitted that half of VRAM reads as open bus.
    m_globalTextAddrY = (prim->ty | (prim->texDisable ? 2 : 0)) << 8;

    if (m_useDither == 2) {
        m_ditherMode = true;
    } else {
        if (prim->dither) {
            m_ditherMode = m_useDither != 0;
        } else {
            m_ditherMode = false;
        }
    }

    m_globalTextTP = prim->texDepth;

    m_globalTextABR = prim->blendFunction;
}

void PCSX::SoftGPU::SoftRenderer::twindow(GPU::TWindow *prim) {
    uint32_t YAlign, XAlign;

    // Texture window size is determined by the least bit set of the relevant 5 bits
    if (prim->y & 0x01) {
        m_textureWindow.y1 = 8;  // xxxx1
    } else if (prim->y & 0x02) {
        m_textureWindow.y1 = 16;  // xxx10
    } else if (prim->y & 0x04) {
        m_textureWindow.y1 = 32;  // xx100
    } else if (prim->y & 0x08) {
        m_textureWindow.y1 = 64;  // x1000
    } else if (prim->y & 0x10) {
        m_textureWindow.y1 = 128;  // 10000
    } else {
        m_textureWindow.y1 = 256;  // 00000
    }

    if (prim->x & 0x01) {
        m_textureWindow.x1 = 8;  // xxxx1
    } else if (prim->x & 0x02) {
        m_textureWindow.x1 = 16;  // xxx10
    } else if (prim->x & 0x04) {
        m_textureWindow.x1 = 32;  // xx100
    } else if (prim->x & 0x08) {
        m_textureWindow.x1 = 64;  // x1000
    } else if (prim->x & 0x10) {
        m_textureWindow.x1 = 128;  // 10000
    } else {
        m_textureWindow.x1 = 256;  // 00000
    }

    // Re-calculate the bit field, because we can't trust what is passed in the data
    YAlign = (uint32_t)(32 - (m_textureWindow.y1 >> 3));
    XAlign = (uint32_t)(32 - (m_textureWindow.x1 >> 3));

    // Absolute position of the start of the texture window
    m_textureWindow.y0 = (int16_t)((prim->h & YAlign) << 3);
    m_textureWindow.x0 = (int16_t)((prim->w & XAlign) << 3);

    // Bit-substitution form consumed by the templated Sampler<TexMode>
    // paths. Hardware applies the window as
    //   filtered = (raw & ~(mask * 8)) | ((offset * 8) & (mask * 8))
    // not as "wrap raw within a power-of-2 region", so the mask field's
    // full 5-bit value participates and offset bits outside the mask
    // region are discarded. Verified on SCPH-5501 via gpu-raster-phase15
    // wt_mask01_off07_x0 / wt_mask03_off1f_x0.
    m_textureWindowMaskU = (uint8_t)((prim->x & 0x1f) << 3);
    m_textureWindowMaskV = (uint8_t)((prim->y & 0x1f) << 3);
    m_textureWindowOffU = (uint8_t)(((prim->w & 0x1f) << 3) & m_textureWindowMaskU);
    m_textureWindowOffV = (uint8_t)(((prim->h & 0x1f) << 3) & m_textureWindowMaskV);
}

void PCSX::SoftGPU::SoftRenderer::drawingAreaStart(GPU::DrawingAreaStart *prim) {
    m_drawX = prim->x;
    m_drawY = prim->y;
}

void PCSX::SoftGPU::SoftRenderer::drawingAreaEnd(GPU::DrawingAreaEnd *prim) {
    m_drawW = prim->x;
    m_drawH = prim->y;
}

void PCSX::SoftGPU::SoftRenderer::drawingOffset(GPU::DrawingOffset *prim) {
    m_softDisplay.DrawOffset.x = prim->x;
    m_softDisplay.DrawOffset.y = prim->y;
}

void PCSX::SoftGPU::SoftRenderer::maskBit(GPU::MaskBit *prim) {
    if (prim->set) {
        m_setMask16 = 0x8000;
        m_setMask32 = 0x80008000;
    } else {
        m_setMask16 = 0;
        m_setMask32 = 0;
    }
    m_checkMask = prim->check;
}

void PCSX::SoftGPU::SoftRenderer::drawRect(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t col) {
    int16_t j, i, dx, dy;

    if (y0 > y1) return;
    if (x0 > x1) return;

    if (x1 < m_drawX) return;
    if (y1 < m_drawY) return;
    if (x0 > m_drawW) return;
    if (y0 > m_drawH) return;

    x1 = std::min(x1, static_cast<int16_t>(m_drawW + 1));
    y1 = std::min(y1, static_cast<int16_t>(m_drawH + 1));
    x0 = std::max(x0, static_cast<int16_t>(m_drawX));
    y0 = std::max(y0, static_cast<int16_t>(m_drawY));

    if (y0 >= m_vramHeight) return;
    if (x0 >= VRAM_WIDTH) return;

    if (y1 > m_vramHeight) y1 = m_vramHeight;
    if (x1 > VRAM_WIDTH) x1 = VRAM_WIDTH;

    dx = x1 - x0;
    dy = y1 - y0;

    if (dx == 1 && dy == 1 && x0 == 1020 && y0 == 511) {
        // interlace hack - fix me
        static int iCheat = 0;
        col += iCheat;
        iCheat ^= 1;
    }

    RasterState rs = makeBaseRasterState();

    using Writer = PixelWriter<false, GPU::Shading::Flat, WriteMode::Default>;

    if (dx & 1) {
        // slow fill
        for (i = 0; i < dy; i++) {
            for (j = 0; j < dx; j++) Writer::scalar(rs, x0 + j, y0 + i, col);
        }
    } else {
        // fast fill
        uint16_t *DSTPtr;
        uint16_t LineOffset;
        uint32_t lcol = m_setMask32 | (((uint32_t)(col)) << 16) | col;
        dx >>= 1;
        DSTPtr = m_vram16 + (VRAM_WIDTH * y0) + x0;
        LineOffset = 512 - dx;

        if (!m_checkMask && !m_drawSemiTrans) {
            for (i = 0; i < dy; i++) {
                if (rs.rowSkipped(y0 + i)) {
                    DSTPtr += dx * 2;
                } else {
                    for (j = 0; j < dx; j++) {
                        *PixelPair32Ptr(DSTPtr) = lcol;
                        DSTPtr += 2;
                    }
                }
                DSTPtr += LineOffset * 2;
            }
        } else {
            for (i = 0; i < dy; i++) {
                for (j = 0; j < dx; j++) Writer::packed(rs, x0 + (j << 1), y0 + i, lcol);
            }
        }
    }
}

void PCSX::SoftGPU::SoftRenderer::fillArea(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t col) {
    int16_t j, i, dx, dy;

    if (y0 > y1) return;
    if (x0 > x1) return;

    if (y0 >= m_vramHeight) return;
    if (x0 >= VRAM_WIDTH) return;

    if (y1 > m_vramHeight) y1 = m_vramHeight;
    if (x1 > VRAM_WIDTH) x1 = VRAM_WIDTH;

    dx = x1 - x0;
    dy = y1 - y0;
    // GP0(02h) is not exempt from the 480i row skip (see RasterState::skipParity).
    const int8_t skipParity = m_skipParity;
    auto rowSkipped = [skipParity](int y) { return ((y & 1) ^ skipParity) == 0; };
    if (dx & 1) {
        uint16_t *DSTPtr;
        uint16_t LineOffset;

        DSTPtr = m_vram16 + (VRAM_WIDTH * y0) + x0;
        LineOffset = VRAM_WIDTH - dx;

        for (i = 0; i < dy; i++) {
            if (rowSkipped(y0 + i)) {
                DSTPtr += dx;
            } else {
                for (j = 0; j < dx; j++) *DSTPtr++ = col;
            }
            DSTPtr += LineOffset;
        }
    } else {
        uint16_t *DSTPtr;
        uint16_t LineOffset;
        uint32_t lcol = (((int32_t)col) << 16) | col;

        dx >>= 1;
        DSTPtr = m_vram16 + (VRAM_WIDTH * y0) + x0;
        LineOffset = 512 - dx;

        for (i = 0; i < dy; i++) {
            if (rowSkipped(y0 + i)) {
                DSTPtr += dx * 2;
            } else {
                for (j = 0; j < dx; j++) {
                    *PixelPair32Ptr(DSTPtr) = lcol;
                    DSTPtr += 2;
                }
            }
            DSTPtr += LineOffset * 2;
        }
    }
}

// The GPU draws a textured rectangle in pairs of pixels, counted from the rectangle's own first column. The first
// pixel of a pair is the texel at U, through the texture window. The second is the texel right of it, without going
// through the window again; where that one is in the next texture cache line, the first texel is used twice. It
// only shows when U starts on an odd texel. With the X flip, U starts on the odd texel of its pair and counts down.
// Measured on SCPH-5501 and SCPH-9002; SCPH-1000 differs only in ignoring the flips, and that is not modelled.
template <PCSX::SoftGPU::TexMode Tex>
void PCSX::SoftGPU::SoftRenderer::drawSprite(int16_t x, int16_t y, int16_t w, int16_t h, int16_t u, int16_t v,
                                             int16_t clX, int16_t clY, bool xflip, bool yflip) {
    if (w <= 0 || h <= 0) return;

    // Clip to draw area (m_drawW / m_drawH are inclusive bottom-right).
    const int32_t x0 = std::max<int32_t>(x, m_drawX);
    const int32_t y0 = std::max<int32_t>(y, m_drawY);
    const int32_t x1 = std::min<int32_t>(x + w, m_drawW + 1);
    const int32_t y1 = std::min({y + h, m_drawH + 1, m_vramHeight});
    if (x0 >= x1 || y0 >= y1) return;

    RasterState rs = makeTexturedRasterState<Tex>(m_drawX, m_drawY, m_drawW, m_drawH, clX, clY);
    const int32_t yAdj = Sampler<Tex>::yAdjust(rs);

    // The texel column of each pixel, texture window included, so that the sampler has none left to apply.
    static constexpr int32_t c_cacheLineMask = Tex == TexMode::Clut4 ? 15 : Tex == TexMode::Clut8 ? 7 : 3;
    std::array<int32_t, 1024> texelX;
    for (int32_t col = x0; col < x1; col++) {
        const int32_t i = col - x;
        auto window = [&rs](int32_t t) { return (t & rs.texMaskX) | rs.texWindowX0; };
        int32_t t;
        if (xflip) {
            t = window((u | 1) - i);
        } else if ((u & 1) && (i & 1)) {
            t = window(u + i - 1);
            if (((t + 1) & c_cacheLineMask) != 0) t++;
        } else {
            t = window(u + i);
        }
        texelX[col - x0] = t << 16;
    }
    rs.texMaskX = 0xff;
    rs.texWindowX0 = 0;

    auto draw = [&]<WriteMode Mode>() {
        using Writer = PixelWriter<true, GPU::Shading::Flat, Mode>;
        for (int32_t row = y0; row < y1; row++) {
            const int32_t posY = (yflip ? v - (row - y) : v + (row - y)) * 0x10000;
            const int32_t *texel = texelX.data();
            int32_t col = x0;
            // Packed pairs of texels while at least two columns remain.
            for (; col + 1 < x1; col += 2, texel += 2) {
                Writer::packed(rs, col, row, Sampler<Tex>::packed(rs, yAdj, texel[0], posY, texel[1] - texel[0], 0));
            }
            if (col < x1) Writer::scalar(rs, col, row, Sampler<Tex>::scalar(rs, yAdj, texel[0], posY));
        }
    };
    if (!m_checkMask && !m_drawSemiTrans) {
        // Solid fast path: direct VRAM write, packed pairs where the row length permits. This is shared by
        // non-blended rectangles regardless of whether the GP0 command was a semi-transparent variant.
        draw.template operator()<WriteMode::Solid>();
    } else {
        draw.template operator()<WriteMode::Default>();
    }
}

// Explicit instantiations: one rectangle blitter per texture mode.
template void PCSX::SoftGPU::SoftRenderer::drawSprite<PCSX::SoftGPU::TexMode::Clut4>(int16_t, int16_t, int16_t, int16_t,
                                                                                     int16_t, int16_t, int16_t, int16_t,
                                                                                     bool, bool);
template void PCSX::SoftGPU::SoftRenderer::drawSprite<PCSX::SoftGPU::TexMode::Clut8>(int16_t, int16_t, int16_t, int16_t,
                                                                                     int16_t, int16_t, int16_t, int16_t,
                                                                                     bool, bool);
template void PCSX::SoftGPU::SoftRenderer::drawSprite<PCSX::SoftGPU::TexMode::Direct15>(int16_t, int16_t, int16_t,
                                                                                        int16_t, int16_t, int16_t,
                                                                                        int16_t, int16_t, bool, bool);
