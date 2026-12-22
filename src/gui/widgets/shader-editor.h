/***************************************************************************
 *   Copyright (C) 2021 PCSX-Redux authors                                 *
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

#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "GL/gl3w.h"
#include "gui/widgets/zep.h"
#include "lua/luawrapper.h"
#include "support/opengl.h"
#include "support/settings.h"

namespace PCSX {

class GUI;

namespace Widgets {

class ShaderEditor {
  public:
    typedef Setting<bool, TYPESTRING("AutoCompile"), true> AutoCompile;
    typedef Setting<bool, TYPESTRING("AutoSave"), true> AutoSave;
    typedef Setting<bool, TYPESTRING("ShowAll"), false> ShowAll;
    typedef Settings<AutoCompile, AutoSave, ShowAll> ViewSettings;

    ShaderEditor(const std::string& base, const std::string_view& dVS, const std::string_view& dPS,
                 const std::string_view& dL);
    // Without a view, the options only last as long as the editor.
    ShaderEditor(const std::string& base, ViewSettings* view = nullptr);
    OpenGL::Status compile(GUI* gui, const std::vector<std::string_view>& mandatoryAttributes = {});
    bool isProgramCompiled() { return m_shaderProgram != 0; }
    GLuint getProgram() { return m_shaderProgram; }

    ~ShaderEditor();

    bool m_show = false;

    void setText(std::string_view VS, std::string_view PS, std::string_view L) {
        setTextVS(VS);
        setTextPS(PS);
        setTextL(L);
    }

    void setTextVS(std::string_view VS) {
        m_vertexShaderEditor.setText(std::string(VS));
        m_invokerLoaded = false;
    }
    void setTextPS(std::string_view PS) {
        m_pixelShaderEditor.setText(std::string(PS));
        m_invokerLoaded = false;
    }
    void setTextL(std::string_view L) {
        m_luaEditor.setText(std::string(L));
        m_invokerLoaded = false;
    }

    void setDefaults();
    void setFallbacks();
    void init();
    void reset(GUI*);

    bool draw(GUI*, const char* title);
    void renderWithImgui(GUI* gui, ImTextureID textureID, const ImVec2& srcSize, const ImVec2& dstSize);
    void render(GUI*, GLuint textureID, const ImVec2& srcLoc, const ImVec2& srcSize, const ImVec2& dstSize,
                std::initializer_list<lua_Number> extraArgs = {});

    void setConfigure(bool configure = true);
    void configure(GUI*);

  private:
    std::string getVertexText() { return m_vertexShaderEditor.getText(); }
    std::string getPixelText() { return m_pixelShaderEditor.getText(); }
    std::string getLuaText() { return m_luaEditor.getText(); }

    void getRegistry(Lua L);

    void imguiCB(const ImDrawList* parentList, const ImDrawCmd* cmd);

    const std::string m_baseFilename;
    // The built-in sources. A shader identical to its built-in source is not
    // persisted, so a stale copy cannot outlive a change to the built-in one.
    std::string m_defaultVS, m_defaultPS, m_defaultL;
    void persist(std::filesystem::path f, const char* extension, const std::string& text, const std::string& builtIn);

    ZepEditor m_vertexShaderEditor = {"VertexShader.vert"};
    ZepEditor m_pixelShaderEditor = {"PixelShader.frag"};
    ZepEditor m_luaEditor = {"LuaInvoker.lua"};
    GLuint m_shaderProgram = 0;
    std::string m_errorMessage;
    std::vector<std::string> m_lastLuaErrors;
    bool m_displayError = false;
    ViewSettings m_ownView;
    ViewSettings& m_view = m_ownView;
    bool& m_autocompile = m_view.get<AutoCompile>().value;
    bool& m_autosave = m_view.get<AutoSave>().value;
    bool& m_showAll = m_view.get<ShowAll>().value;
    // The Lua invoker draws the output, so it has to run once even without auto compile.
    bool m_invokerLoaded = false;
    bool m_setupVAO = true;

    static lua_Number s_index;
    const lua_Number m_index;

    OpenGL::VertexArray m_vao;
    OpenGL::VertexBuffer m_vbo = 0;
    GLint m_imguiProjMtxLoc = -1;  // -1 = not found
    GLint m_shaderProjMtxLoc = -1;
    GLint m_imguiProgram = 0;

    GUI* m_cachedGui = nullptr;

    struct VertexData {
        float positions[2];
        float textures[2];
        float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    };

    VertexData m_quadVertices[4];
};

}  // namespace Widgets
}  // namespace PCSX
