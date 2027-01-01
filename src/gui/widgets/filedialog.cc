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

#include "gui/widgets/filedialog.h"

#include "GL/gl3w.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>

#include <map>
#endif

void* PCSX::Widgets::FileDialogBase::CreateTexture(uint8_t* data, int w, int h, char fmt) {
    GLuint tex;

    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, (fmt == 0) ? GL_BGRA : GL_RGBA, GL_UNSIGNED_BYTE, data);
    glGenerateMipmap(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, 0);

    return (void*)tex;
}

void PCSX::Widgets::FileDialogBase::setDeleteTexture() {
    DeleteTexture = [](void* tex) {
        GLuint texID = reinterpret_cast<uintptr_t>(tex);
        glDeleteTextures(1, &texID);
    };
}

void PCSX::Widgets::FileDialogBase::restoreFavorites() {
    for (const auto& fav : m_favorites) {
        AddFavorite(fav);
    }
}

void PCSX::Widgets::FileDialogBase::saveFavorites() {
    m_favorites.clear();
    for (const auto& fav : GetFavorites()) {
        m_favorites.push_back(fav);
    }
}

#ifdef __EMSCRIPTEN__
namespace {
int s_nextRequest = 0;
std::map<int, std::vector<std::filesystem::path>> s_answers;
}  // namespace

// Called by the page, with a line for each path.
extern "C" EMSCRIPTEN_KEEPALIVE void pcsxAnswerFileDialog(int request, const char* paths) {
    auto& answer = s_answers[request];
    std::string_view rest = paths;
    while (!rest.empty()) {
        auto end = rest.find('\n');
        answer.emplace_back(rest.substr(0, end));
        rest = end == rest.npos ? "" : rest.substr(end + 1);
    }
}

void PCSX::Widgets::FileDialogBase::askPage(const char* title, bool save, bool many, const std::string& name) {
    if (m_request >= 0) s_answers.erase(m_request);
    m_request = s_nextRequest++;
    // clang-format off
    if (save) {
        EM_ASM({ Module["pcsxSaveFile"]($0, UTF8ToString($1), UTF8ToString($2)); }, m_request, title, name.c_str());
    } else {
        EM_ASM({ Module["pcsxPickFiles"]($0, $1); }, m_request, many);
    }
    // clang-format on
}

std::optional<std::vector<std::filesystem::path>> PCSX::Widgets::FileDialogBase::pageAnswer() {
    auto answer = s_answers.find(m_request);
    if (answer == s_answers.end()) return std::nullopt;
    auto paths = std::move(answer->second);
    s_answers.erase(answer);
    m_request = -1;
    return paths;
}
#endif
