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

#define IMGUI_DEFINE_MATH_OPERATORS

#include <SDL3/SDL.h>

#include <numbers>

#include "gui/gui.h"
#include "imgui.h"
#include "support/bezier.h"
#include "thorvg/inc/thorvg.h"

PCSX::GUI::TvgViewport* PCSX::GUI::getTvgViewport(unsigned viewportId) {
    if (!m_tvgInitialized) return nullptr;
    auto [it, inserted] = m_tvgViewports.try_emplace(viewportId);
    auto& vp = it->second;
    if (inserted) {
        vp.root = tvg::Scene::gen();
        vp.root->ref();
        vp.transient = tvg::Scene::gen();
        vp.transient->ref();
    }
    return &vp;
}

tvg::Scene* PCSX::GUI::getTvgViewportScene(unsigned viewportId) {
    auto vp = getTvgViewport(viewportId);
    return vp ? vp->root : nullptr;
}

void PCSX::GUI::renderTvgViewport(ImGuiViewport* viewport, SDL_Window* window) {
    auto it = m_tvgViewports.find(viewport->ID);
    if (it == m_tvgViewports.end()) return;
    auto& vp = it->second;

    int winWidth = 0, winHeight = 0, fbWidth = 0, fbHeight = 0;
    SDL_GetWindowSize(window, &winWidth, &winHeight);
    SDL_GetWindowSizeInPixels(window, &fbWidth, &fbHeight);
    if ((winWidth <= 0) || (winHeight <= 0) || (fbWidth <= 0) || (fbHeight <= 0)) return;

    auto glContext = SDL_GL_GetCurrentContext();
    if (!vp.canvas) {
        vp.canvas = tvg::GlCanvas::gen();
        if (!vp.canvas) return;
        vp.canvas->add(vp.root);
        vp.canvas->add(vp.transient);
    }
    if ((vp.glContext != glContext) || (vp.width != fbWidth) || (vp.height != fbHeight)) {
        if (vp.canvas->target(nullptr, nullptr, glContext, 0, fbWidth, fbHeight, tvg::ColorSpace::ABGR8888S) !=
            tvg::Result::Success) {
            return;
        }
        vp.glContext = glContext;
        vp.width = fbWidth;
        vp.height = fbHeight;
    }

    // Paints are expressed in ImGui coordinates, which are absolute when multi-viewports are enabled.
    float scale = float(fbWidth) / float(winWidth);
    tvg::Matrix m = {scale, 0.0f, -viewport->Pos.x * scale, 0.0f, scale, -viewport->Pos.y * scale, 0.0f, 0.0f, 1.0f};
    vp.root->transform(m);
    vp.transient->transform(m);

    vp.canvas->update();
    if (vp.canvas->draw(false) == tvg::Result::Success) vp.canvas->sync();
}

void PCSX::GUI::destroyTvgViewport(unsigned viewportId, SDL_Window* window) {
    auto it = m_tvgViewports.find(viewportId);
    if (it == m_tvgViewports.end()) return;
    auto& vp = it->second;
    if (vp.canvas) {
        // The canvas releases its GL objects on destruction, so its context needs to be current.
        auto previousWindow = SDL_GL_GetCurrentWindow();
        auto previousContext = SDL_GL_GetCurrentContext();
        bool switchContext = window && vp.glContext && (previousContext != vp.glContext);
        if (switchContext) SDL_GL_MakeCurrent(window, static_cast<SDL_GLContext>(vp.glContext));
        delete vp.canvas;
        if (switchContext) SDL_GL_MakeCurrent(previousWindow, previousContext);
    }
    vp.root->unref();
    vp.transient->unref();
    m_tvgViewports.erase(it);
}

void PCSX::GUI::drawBezierArrow(float width, ImVec2 start, ImVec2 c1, ImVec2 c2, ImVec2 end, ImVec4 innerColor,
                                ImVec4 outerColor) {
    auto vp = getTvgViewport(ImGui::GetWindowViewport()->ID);
    if (!vp) return;
    float angle = Bezier::angle(start, c1, c2, end, 1.0f);

    auto drawArrow = [&](float w, ImVec4 color, float headLength, float headNotch, float headWidth) {
        uint8_t r = color.x * 255, g = color.y * 255, b = color.z * 255, a = color.w * 255;

        // The butt of the arrow.
        auto butt = tvg::Shape::gen();
        butt->appendCircle(start.x, start.y, w / 2.0f, w / 2.0f);
        butt->fill(r, g, b, a);
        vp->transient->add(butt);

        // The shaft of the arrow itself.
        auto shaft = tvg::Shape::gen();
        shaft->moveTo(start.x, start.y);
        shaft->cubicTo(c1.x, c1.y, c2.x, c2.y, end.x, end.y);
        shaft->strokeWidth(w);
        shaft->strokeFill(r, g, b, a);
        shaft->strokeCap(tvg::StrokeCap::Butt);
        vp->transient->add(shaft);

        // The arrowhead.
        float bump = w / 1.5f;
        auto head = tvg::Shape::gen();
        head->moveTo(0.0f, 0.0f);
        head->lineTo(-bump * headLength, bump * headWidth);
        head->lineTo(-bump * headNotch, 0.0f);
        head->lineTo(-bump * headLength, -bump * headWidth);
        head->close();
        head->strokeWidth(w);
        head->strokeFill(r, g, b, a);
        head->strokeCap(tvg::StrokeCap::Butt);
        head->rotate(angle * 180.0f / std::numbers::pi_v<float>);
        head->translate(end.x, end.y);
        vp->transient->add(head);
    };

    drawArrow(width * 2.0f, outerColor, 2.0f, 1.6f, 1.0f);
    drawArrow(width, innerColor, 3.55f, 2.85f, 1.65f);
}
