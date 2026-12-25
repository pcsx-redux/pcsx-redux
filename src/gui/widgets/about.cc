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

#include "gui/widgets/about.h"

#include <GL/gl3w.h>

#include <ctime>

#include "clip/clip.h"
#include "core/system.h"
#include "fmt/chrono.h"
#include "gui/gui.h"
#include "imgui.h"
#include "support/imgui-helpers.h"

bool PCSX::Widgets::About::draw(const char* title, GUI* gui) {
    ImGui::SetNextWindowPos(ImVec2(200, 100), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(880, 600), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(title, &m_show)) {
        ImGui::End();
        return false;
    }

    bool changed = false;

    ImGui::TextUnformatted("PCSX-Redux");
    ImGui::Separator();
    auto someString = [](const char* str, GLenum index) {
        const char* value = (const char*)glGetString(index);
        ImGui::TextWrapped("%s: %s", str, value);
    };
    if (ImGui::BeginTabBar("AboutTabs", ImGuiTabBarFlags_None)) {
        if (ImGui::BeginTabItem(_("Version"))) {
            auto& version = g_system->getVersion();
            if (version.failed()) {
                ImGui::BeginDisabled();
            }
            if (version.failed()) {
                ImGui::EndDisabled();
                ImGui::TextUnformatted(_("No version information.\n\nProbably built from source."));
            } else {
                if (ImGui::Button(_("Copy to clipboard"))) {
                    if (version.buildId.has_value()) {
                        clip::set_text(fmt::format(
                            "Version: {}\nBuild: {}\nChangeset: {}\nDate & time: {:%Y-%m-%d %H:%M:%S}", version.version,
                            version.buildId.value(), version.changeset, *std::localtime(&version.timestamp)));
                    } else {
                        clip::set_text(fmt::format("Version: {}\nChangeset: {}\nDate & time: {:%Y-%m-%d %H:%M:%S}",
                                                   version.version, version.changeset,
                                                   *std::localtime(&version.timestamp)));
                    }
                }
                ImGui::Text(_("Version: %s"), version.version.c_str());
                if (version.buildId.has_value()) {
                    ImGui::Text(_("Build: %i"), version.buildId.value());
                }
                ImGui::TextUnformatted(_("Changeset:"));
                ImGui::SameLine();
                if (ImGui::SmallButton(version.changeset.c_str())) {
                    gui->openUrl(fmt::format("https://github.com/pcsx-redux/pcsx-redux/commit/{}", version.changeset));
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(_("Copy"))) clip::set_text(version.changeset);
                std::tm tm = *std::localtime(&version.timestamp);
                std::string timestamp = fmt::format("{:%Y-%m-%d %H:%M:%S}", tm);
                ImGui::Text(_("Date & time: %s"), timestamp.c_str());
            }
            ImGui::EndTabItem();
        }
        ImGuiTabItemFlags flag = 0;
        if (m_aboutSelectAuthors) {
            flag |= ImGuiTabItemFlags_SetSelected;
            m_aboutSelectAuthors = false;
        }
        if (ImGui::BeginTabItem(_("Authors"), nullptr, flag)) {
            ImGui::BeginChild("Authors", ImVec2(0, 0), true);
            ImGui::TextUnformatted(
#include "AUTHORS"
            );
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(_("Licenses"))) {
            ImGui::BeginChild("Licenses", ImVec2(0, 0), true);

            GUI::MarkDown md(gui, {{"AUTHORS", [this]() { m_aboutSelectAuthors = true; }}});
            std::string_view text =
#include "LICENSES.md"
                ;
            md.print(text);

            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(_("OpenGL information"))) {
            if (gui->reportGLErrors()) {
                ImGui::TextUnformatted(_("OpenGL error reporting: enabled"));
            } else {
                ImGui::TextUnformatted(_("OpenGL error reporting: disabled"));
                if (!glDebugMessageCallback) {
                    ImGuiHelpers::ShowHelpMarker(
                        _("OpenGL error reporting has been disabled because your OpenGL driver is too old. Error "
                          "reporting requires at least OpenGL 4.3. Please update your graphics drivers, or "
                          "contact your GPU vendor for up to date OpenGL drivers. Disabled OpenGL error reporting "
                          "won't have a negative impact on the performance of this software, but user code such "
                          "as the shader editor won't be able to properly report problems accurately."));
                }
            }

            changed |= ImGui::Checkbox(_("Enable OpenGL error reporting"),
                                       &g_emulator->settings.get<Emulator::SettingGLErrorReporting>().value);
            ImGuiHelpers::ShowHelpMarker(
                _("OpenGL error reporting is necessary for properly reporting OpenGL problems. "
                  "However it requires OpenGL 4.3+ and might have performance repercussions on "
                  "some computers. (Requires a restart of the emulator)"));
            changed |=
                ImGui::SliderInt(_("OpenGL error reporting severity"),
                                 &g_emulator->settings.get<Emulator::SettingGLErrorReportingSeverity>().value, 0, 3);

            ImGui::Text(_("Core profile: %s"), gui->hasCoreProfile() ? _("yes") : _("no"));
            someString(_("Vendor"), GL_VENDOR);
            someString(_("Renderer"), GL_RENDERER);
            someString(_("Version"), GL_VERSION);
            someString(_("Shading language version"), GL_SHADING_LANGUAGE_VERSION);
            GLint textureUnits;
            glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &textureUnits);
            ImGui::Text(_("Texture units: %d"), textureUnits);
            GLint n, i;
            glGetIntegerv(GL_NUM_EXTENSIONS, &n);
            ImGui::TextUnformatted(_("Extensions:"));
            ImGui::BeginChild("GLextensions", ImVec2(0, 0), true);
            for (i = 0; i < n; i++) {
                const char* extension = (const char*)glGetStringi(GL_EXTENSIONS, i);
                ImGui::Text("%s", extension);
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        gui->aboutFFmpegTab();
        ImGui::EndTabBar();
    }
    ImGui::End();
    return changed;
}
