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

#include "gui/fonts.h"

#include <cmath>
#include <filesystem>
#include <utility>

#include "core/system.h"
#include "gui/gui.h"

ImFont* PCSX::Fonts::load(const PCSX::u8string& name, int size, ImGuiIO& io, bool combine) {
    auto backup = GUI::setImguiUserErrorHandler([](const char*) {});
    ImFontConfig cfg;
    cfg.MergeMode = combine;
    cfg.Flags |= ImFontFlags_NoLoadError;
    ImFont* ret = nullptr;
    std::filesystem::path path = name;
    g_system->findResource(
        [&ret, fonts = io.Fonts, size, &cfg](const std::filesystem::path& filename) mutable {
            ret = fonts->AddFontFromFileTTF(reinterpret_cast<const char*>(filename.u8string().c_str()), size, &cfg);
            return ret != nullptr;
        },
        path, "fonts", std::filesystem::path("third_party") / "noto");
    GUI::setImguiUserErrorHandler(std::move(backup));
    return ret;
}

void PCSX::Fonts::reloadIfNeeded(int mainSize, int monoSize) {
    if (!m_needsReload) return;
    m_needsReload = false;
    auto& io = ImGui::GetIO();
    auto scales = m_allScales;
    if (scales.empty()) scales.emplace(1.0f);

    // ImGui v1.92 retired ImGui_ImplOpenGL3_{Destroy,Create}FontsTexture and
    // ImFontAtlas::Build() in favour of the dynamic-texture protocol; the
    // backend pulls fresh glyphs from the atlas as it grows. We still
    // rebuild the per-scale font map below so each pinned scale has a
    // matching ImFont with the right LegacySize ready for PushFont; actual
    // per-size glyph data is allocated lazily inside ImFontBaked when those
    // fonts are first rendered.
    m_mainFonts.clear();
    m_monoFonts.clear();

    io.Fonts->Clear();
    io.Fonts->AddFontDefault();
    for (auto& scale : scales) {
        m_mainFonts[scale] = load(MAKEU8("NotoSans-Regular.ttf"), mainSize * scale, io, false);
        for (auto& e : g_system->getLocaleExtra()) {
            load(e, mainSize * scale, io, true);
        }
        // try loading the japanese font for memory card manager
        m_hasJapanese = load(MAKEU8("NotoSansCJKjp-Regular.otf"), mainSize * scale, io, true);
        m_monoFonts[scale] = load(MAKEU8("NotoMono-Regular.ttf"), monoSize * scale, io, false);
        // NotoMono has no U+2713 (cester's pass mark) and no CJK; merge them in from the japanese font.
        load(MAKEU8("NotoSansCJKjp-Regular.otf"), monoSize * scale, io, true);
    }
    // Pick the font matching the current DPI scale as the default; in
    // v1.92 ImGui draws frames at Style.FontSizeBase unless overridden by
    // PushFont, so we have to push that size up to match or the default
    // frame text would render at the smallest pinned scale.
    ImFont* mainFont = getMain();
    io.FontDefault = mainFont;
    if (mainFont) ImGui::GetStyle().FontSizeBase = mainFont->LegacySize;
}

ImFont* PCSX::Fonts::findClosest(const std::map<float, ImFont*>& fonts) {
    if (fonts.empty()) return ImGui::GetIO().Fonts[0].Fonts[0];
    float scale = m_currentScale;
    auto it = fonts.find(scale);
    if (it != fonts.end()) return it->second;

    m_needsReload = true;
    float currentDistance = 9999.0f;
    ImFont* currentFont = nullptr;
    for (auto& font : fonts) {
        float d = fabs(font.first - scale);
        if (d < currentDistance) {
            currentDistance = d;
            currentFont = font.second;
        }
    }

    return currentFont;
}

void PCSX::Fonts::setScale(float scale) {
    if (scale <= 0.0f) return;
    m_currentScale = scale;
    // Track this scale so the font reload pass bakes glyphs pre-sized for it;
    // if it's a previously-unseen scale, request a reload so the per-scale font
    // map gets a matching entry. v1.92's dynamic font system also handles
    // unbaked sizes lazily via PushFont(font, size), but the pre-baked path
    // still avoids a same-frame atlas grow on viewport DPI flips.
    if (m_allScales.insert(scale).second) {
        m_needsReload = true;
        return;
    }
    // Already-pinned scale: no font reload needed, but the default frame font
    // and base size still have to track the new closest-scale match. v1.92
    // draws default-context frames at Style.FontSizeBase, so we have to keep
    // it in sync with the active main font's LegacySize on every DPI flip,
    // not only the first one.
    if (ImGui::GetCurrentContext()) {
        ImFont* mainFont = getMain();
        if (mainFont) {
            ImGui::GetIO().FontDefault = mainFont;
            ImGui::GetStyle().FontSizeBase = mainFont->LegacySize;
        }
    }
}
