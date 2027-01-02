/***************************************************************************
 *   Copyright (C) 2019 PCSX-Redux authors                                 *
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

// These need to go first
#include "support/windowswrapper.h"
#ifdef _WIN32
#include <shellapi.h>
#endif

// And only then we can load the rest
#define IMGUI_DEFINE_MATH_OPERATORS
#include <GL/gl3w.h>
#include <SDL3/SDL.h>
#include <assert.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <exception>
#include <fstream>
#include <iomanip>
#include <magic_enum/magic_enum_all.hpp>
#include <type_traits>
#include <unordered_set>
#include <utility>

#include "clip/clip.h"
#include "core/callstacks.h"
#include "core/cdrom.h"
#include "core/cdromlogger.h"
#include "core/debug.h"
#include "core/gpu.h"
#include "core/gpulogger.h"
#include "core/pad.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/ramlogger.h"
#include "core/screenshot.h"
#include "core/sio1.h"
#include "core/spu.h"
#include "core/sstate-api.h"
#include "fmt/chrono.h"
#include "gui/gui-platform.h"
#include "gui/gui.h"
#include "gui/luaimguiextra.h"
#include "gui/luaimplot.h"
#include "gui/luatvg.h"
#include "gui/memeditor-route.h"
#include "gui/resources.h"
#include "gui/shaders/crt-lottes.h"
#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "imgui_impl_sdl3.h"
#include "imgui_internal.h"
#include "imgui_stdlib.h"
#include "implot/implot.h"
#include "implot/implot_internal.h"
#include "json.hpp"
#include "lua/extra.h"
#include "lua/glffi.h"
#include "lua/luafile.h"
#include "lua/luawrapper.h"
#include "spu/overlay.h"
#include "support/imgui-helpers.h"
#include "support/mem4g.h"
#include "support/strings-helpers.h"
#include "supportpsx/binloader.h"
#include "thorvg/inc/thorvg.h"
#include "tracy/Tracy.hpp"

#ifdef _WIN32
extern "C" {
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) DWORD AmdPowerXpressRequestHighPerformance = 1;
}

void PCSX::GUI::openUrl(std::string_view url) {
    std::string storage = std::string(url);
    ShellExecuteA(0, 0, storage.c_str(), 0, 0, SW_SHOW);
}
#elif defined(__APPLE__) && defined(__MACH__)
#include <stdlib.h>
void PCSX::GUI::openUrl(std::string_view url) {
    auto cmd = fmt::format("open {}", url);
    system(cmd.c_str());
}
#elif defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
void PCSX::GUI::openUrl(std::string_view url) {
    std::string storage = std::string(url);
    // clang-format off
    EM_ASM({ Module["pcsxOpenUrl"]?.(UTF8ToString($0)); }, storage.c_str());
    // clang-format on
}
#else
#include <stdlib.h>
void PCSX::GUI::openUrl(std::string_view url) {
    auto cmd = fmt::format("xdg-open {}", url);
    system(cmd.c_str());
}
#endif

PCSX::GUI::GUI(std::vector<std::string>& favorites)
    : m_listener(g_system->m_eventBus),
      m_typedDebugger(settings.get<ShowTypedDebugger>().value, view<TypedDebuggerView>(), favorites),
      m_memcardManager(settings.get<ShowMemcardManager>().value, view<MemcardManagerView>(), favorites),
      m_assembly(settings.get<ShowAssembly>().value, view<AssemblyView>(), favorites),
      m_cpuTrace(settings.get<ShowCpuTrace>().value, favorites),
      m_hwEvents(settings.get<ShowHWEvents>().value, favorites),
      m_openIsoFileDialog(l_("Open Disk Image"), favorites),
      m_openBinaryDialog(l_("Open Binary"), favorites),
      m_openArchiveDialog(l_("Open Archive"), favorites),
      m_isoBrowser(
          settings.get<ShowIsoBrowser>().value, view<IsoBrowserView>(), favorites, [this]() { useMonoFont(); },
          [this](const std::string& name, IO<File> file) { m_dalos.addSource(name, file); }),
      m_emulationConfig(m_showCfg, m_idleSwapInterval, favorites),
      m_uiConfig(m_showUiCfg),
      m_systemConfig(m_showSysCfg),
      m_pioCart(settings.get<ShowPIOCartConfig>().value, favorites),
      m_gpuDump(settings.get<ShowGPUDump>().value, favorites),
      m_gpuLogger(settings.get<ShowGPULogger>().value, favorites),
      m_spuLoggerWidget(settings.get<ShowSPULogger>().value, view<SPULoggerView>(),
                        settings.get<SPULoggerEnabled>().value, favorites),
      m_spuSamplesWidget(settings.get<ShowSPUSamples>().value, favorites) {
    assert(g_gui == nullptr);
    g_gui = this;
}

using json = nlohmann::json;

static PCSX::GUI::ImguiUserErrorHandler s_imguiUserErrorFunctor = nullptr;
PCSX::GUI::ImguiUserErrorHandler PCSX::GUI::setImguiUserErrorHandler(ImguiUserErrorHandler&& handler) {
    return std::exchange(s_imguiUserErrorFunctor, std::move(handler));
}
static void thrower(const char* msg) { throw std::runtime_error(msg); }
extern "C" void pcsxStaticImguiUserError(const char* msg) {
    if (s_imguiUserErrorFunctor) {
        s_imguiUserErrorFunctor(msg);
    } else {
        thrower(msg);
    }
}

extern "C" void pcsxStaticImguiAssert(int exp, const char* msg) {
    if (!exp) thrower(msg);
}

static SDL_Window* getSDLWindowFromImGuiViewport(ImGuiViewport* viewport) {
    // imgui_impl_sdl3 stores the window's ID in PlatformHandle, not its pointer.
    return SDL_GetWindowFromID(static_cast<SDL_WindowID>(reinterpret_cast<intptr_t>(viewport->PlatformHandle)));
}

PCSX::GUI* PCSX::g_gui = nullptr;

// Sink for ThorVG's TVGERR / TVGLOG, wired in third_party/thorvg-config/config.h.
// Only errors are kept. TVGLOG is informational chatter (loader probing, missing
// optional font tables, ...) that fires on every load and would otherwise end up
// on stdout with -stdout.
void pcsxThorVGLog(bool error, const char* tag, const char* file, int line, const char* fmt, ...) {
    if (!error) return;
    va_list args, copy;
    va_start(args, fmt);
    va_copy(copy, args);
    int len = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    std::string buffer(len > 0 ? len : 0, '\0');
    if (len > 0) vsnprintf(buffer.data(), len + 1, fmt, args);
    va_end(args);
    if (!PCSX::g_system) {
        fprintf(stderr, "[ThorVG error] %s (%s:%d): %s\n", tag, file, line, buffer.c_str());
        return;
    }
    auto base = std::filesystem::path(file).filename().string();
    PCSX::g_system->log(PCSX::LogClass::UI, "[ThorVG error] %s (%s:%d): %s\n", tag, base, line, buffer);
}

void PCSX::GUI::setFullscreen(bool fullscreen) {
    m_fullscreen = m_inFullscreen = fullscreen;
    if (fullscreen) {
        // At startup, the window manager may still be placing the window.
        SDL_SyncWindow(m_window);
        // Snapshot windowed pos/size before the transition so we can restore them.
        SDL_GetWindowPosition(m_window, &m_windowPosX, &m_windowPosY);
        SDL_GetWindowSize(m_window, &m_windowSizeX, &m_windowSizeY);
        // No fullscreen mode set -> SDL gives us borderless desktop fullscreen,
        // which is the shape glfwSetWindowMonitor(..., GLFW_DONT_CARE) produced.
        SDL_SetWindowFullscreenMode(m_window, nullptr);
        SDL_SetWindowFullscreen(m_window, true);
    } else {
        SDL_SetWindowFullscreen(m_window, false);
        SDL_SetWindowPosition(m_window, m_windowPosX, m_windowPosY);
        SDL_SetWindowSize(m_window, m_windowSizeX, m_windowSizeY);
    }
}

void PCSX::GUI::resetWindowSize() { SDL_SetWindowSize(m_window, WindowSizeX().value, WindowSizeY().value); }

void PCSX::GUI::toggleMenu() {
    if (!g_emulator->settings.get<Emulator::SettingKioskMode>().value) m_showMenu = !m_showMenu;
}

void PCSX::GUI::centreWindow() {
    // Centre once sized, as resizing keeps the top-left corner. Read the result back so that
    // setFullscreen() restores this position instead of the unset 0, 0.
    SDL_SetWindowPosition(m_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    SDL_SyncWindow(m_window);
    SDL_GetWindowPosition(m_window, &m_windowPosX, &m_windowPosY);
}

ImVec2 PCSX::GUI::getMouseMotion() {
    if (m_mouseMotionSpent) return {};
    m_mouseMotionRead = true;
    // While the mouse is captured, SDL still keeps its position inside the window, so the difference between
    // two positions stops at the edges.
    return SDL_GetWindowRelativeMouseMode(m_window) ? m_capturedMotion : ImGui::GetIO().MouseDelta;
}

void PCSX::GUI::openDroppedFiles() {
    if (m_droppedFiles.empty()) return;
    // One file is opened. Of several, that is the sheet that names the others. A .ccd isn't one: Redux finds it
    // from the .img.
    const std::string* toOpen = &m_droppedFiles.front();
    for (auto extension : {".toc", ".mds", ".cue"}) {
        for (const auto& file : m_droppedFiles) {
            auto lowerCase = file;
            for (auto& c : lowerCase) c = std::tolower(static_cast<unsigned char>(c));
            if (StringsHelpers::endsWith(lowerCase, extension)) toOpen = &file;
        }
    }
    magicOpen(toOpen->c_str());
    m_droppedFiles.clear();
}

void PCSX::GUI::updateScreenSaver() {
    // Blocking it can take a round trip to the desktop, so not at each step of a debugging session.
    constexpr uint64_t c_settleTime = 1000;
    const auto now = SDL_GetTicks();
    if (g_system->running() == m_screenSaverBlocked) {
        m_screenSaverTime = now;
    } else if (now - m_screenSaverTime > c_settleTime) {
        m_screenSaverBlocked = !m_screenSaverBlocked;
        if (m_screenSaverBlocked) {
            SDL_DisableScreenSaver();
        } else {
            SDL_EnableScreenSaver();
        }
    }
}

void PCSX::GUI::setRawMouseMotion() {
    // SDL3 relative-mouse-mode covers cursor-hide + raw motion in one call,
    // collapsing GLFW's two-step (CURSOR_DISABLED + RAW_MOUSE_MOTION) flow.
    SDL_SetWindowRelativeMouseMode(m_window, isRawMouseMotionEnabled());
}

void LoadImguiBindings(lua_State* lState);

void PCSX::GUI::glErrorCallback(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length,
                                const GLchar* message) {
    const auto severityFilter = g_emulator->settings.get<Emulator::SettingGLErrorReportingSeverity>().value;
    switch (severity) {
        case GL_DEBUG_SEVERITY_MEDIUM:
            if (severityFilter >= 3) return;
            break;
        case GL_DEBUG_SEVERITY_LOW:
            if (severityFilter >= 2) return;
            break;
        case GL_DEBUG_SEVERITY_NOTIFICATION:
            if (severityFilter >= 1) return;
            break;
    }
    static auto sourceToString = [](GLenum source) -> const char* {
        switch (source) {
            case GL_DEBUG_SOURCE_API:
                return "API";
            case GL_DEBUG_SOURCE_WINDOW_SYSTEM:
                return "Window System";
            case GL_DEBUG_SOURCE_SHADER_COMPILER:
                return "Shader Compiler";
            case GL_DEBUG_SOURCE_THIRD_PARTY:
                return "Third Party";
            case GL_DEBUG_SOURCE_APPLICATION:
                return "Application";
            case GL_DEBUG_SOURCE_OTHER:
                return "Other";
            default:
                return "Unknown";
        }
    };

    static auto typeToString = [](GLenum type) -> const char* {
        switch (type) {
            case GL_DEBUG_TYPE_ERROR:
                return "Error";
            case GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR:
                return "Deprecated Behavior";
            case GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR:
                return "Undefined Behavior";
            case GL_DEBUG_TYPE_PORTABILITY:
                return "Portability";
            case GL_DEBUG_TYPE_PERFORMANCE:
                return "Performance";
            case GL_DEBUG_TYPE_MARKER:
                return "Marker";
            case GL_DEBUG_TYPE_PUSH_GROUP:
                return "Push Group";
            case GL_DEBUG_TYPE_POP_GROUP:
                return "Pop Group";
            case GL_DEBUG_TYPE_OTHER:
                return "Other";
            default:
                return "Unknown";
        }
    };
    static auto severityToString = [](GLenum severity) -> const char* {
        switch (severity) {
            case GL_DEBUG_SEVERITY_HIGH:
                return "High";
            case GL_DEBUG_SEVERITY_MEDIUM:
                return "Medium";
            case GL_DEBUG_SEVERITY_LOW:
                return "Low";
            case GL_DEBUG_SEVERITY_NOTIFICATION:
                return "Notification";
            default:
                return "Unknown";
        }
    };
    std::string fullmessage =
        fmt::format("Got OpenGL callback from \"{}\", type \"{}\", severity {}: {}\n", sourceToString(source),
                    typeToString(type), severityToString(severity), message);
    if (m_onlyLogGLErrors && (type == GL_DEBUG_TYPE_ERROR)) {
        m_glErrors.push_back(std::move(fullmessage));
    } else {
#ifdef _WIN32
        if (!m_onlyLogGLErrors && IsDebuggerPresent()) __debugbreak();
#endif
        g_system->log(LogClass::UI, std::move(fullmessage));
        if (type == GL_DEBUG_TYPE_ERROR) throw std::runtime_error("Got an OpenGL error");
    }
}

void PCSX::GUI::setLua(Lua L) {
    setLuaCommon(L);
    LoadImguiBindings(L.getState());
    LuaFFI::open_imguiextra(this, L);
    LuaFFI::open_implot(L);
    LuaFFI::open_gl(L);
    LuaFFI::open_tvg(this, L);
    {
        static int lualoader = 1;
        static const char* guiextra = (
#include "gui/extra.lua"
        );
        L.load(guiextra, "src:gui/extra.lua");
    }
    // Optional Lua helpers shipped as resources. Missing or broken ones are
    // only logged; the widgets using them check they exist before calling.
    g_system->findResource(
        [&L](const std::filesystem::path& filename) {
            IO<File> file(new PosixFile(filename));
            if (file->failed()) return false;
            try {
                L.load(file->readString(file->size()), "resources:fileviewers.lua");
            } catch (...) {
                g_system->log(LogClass::UI, "Unable to load %s\n", filename.string());
            }
            return true;
        },
        "fileviewers.lua", "resources", "resources");
    L.getfieldtable("PCSX", LUA_GLOBALSINDEX);
    L.getfieldtable("settings");
    L.push("gui");
    settings.pushValue(L);
    L.settable();
    L.pop();
    auto setText = [this](Lua L, Widgets::ShaderEditor* editor,
                          void (Widgets::ShaderEditor::*setText)(std::string_view)) -> int {
        if (L.gettop() != 1) {
            return L.error(_("One argument needed to the setText* functions"));
        }
        std::optional<std::string> text;
        if (L.istable(-1)) {
            L.getfield("_type");
            if (L.tostring(-1) == "File") {
                L.pop();
                L.getfield("_wrapper");
                auto wrapper = *L.topointer<LuaFFI::LuaFile*>(-1);
                text = wrapper->file->readStringAt(wrapper->file->size(), 0);
            }
            L.pop();
        }
        if (!text.has_value()) {
            text = L.tostring(-1);
        }
        if (!text.has_value()) {
            return L.error(
                _("The argument to the setText* functions need to be convertible to a string, or be a File object"));
        }
        (editor->*setText)(text.value());
        auto status = editor->compile(this);
        if (!status.isOk()) {
            return L.error(fmt::format(f_("Error compiling new shader code: {}"), status.getError()));
        }
        return 0;
    };
    L.getfieldtable("GUI");
    setLuaSaveStates(L);
    L.getfieldtable("OffscreenShader");
    L.declareFunc(
        "setDefaults",
        [this](Lua L) -> int {
            m_offscreenShaderEditor.setDefaults();
            auto status = m_offscreenShaderEditor.compile(this);
            if (!status.isOk()) {
                m_offscreenShaderEditor.setFallbacks();
                m_offscreenShaderEditor.compile(this);
            }
            return 0;
        },
        -1);
    L.declareFunc(
        "setTextVS",
        [this, setText](Lua L) { return setText(L, &m_offscreenShaderEditor, &Widgets::ShaderEditor::setTextVS); }, -1);
    L.declareFunc(
        "setTextPS",
        [this, setText](Lua L) { return setText(L, &m_offscreenShaderEditor, &Widgets::ShaderEditor::setTextPS); }, -1);
    L.declareFunc(
        "setTextL",
        [this, setText](Lua L) { return setText(L, &m_offscreenShaderEditor, &Widgets::ShaderEditor::setTextL); }, -1);
    L.pop();
    L.getfieldtable("OutputShader");
    L.declareFunc(
        "setDefaults",
        [this](Lua L) -> int {
            m_outputShaderEditor.setDefaults();
            auto status = m_outputShaderEditor.compile(this);
            if (!status.isOk()) {
                m_outputShaderEditor.setFallbacks();
                m_outputShaderEditor.compile(this);
            }
            return 0;
        },
        -1);
    L.declareFunc(
        "setTextVS",
        [this, setText](Lua L) { return setText(L, &m_outputShaderEditor, &Widgets::ShaderEditor::setTextVS); }, -1);
    L.declareFunc(
        "setTextPS",
        [this, setText](Lua L) { return setText(L, &m_outputShaderEditor, &Widgets::ShaderEditor::setTextPS); }, -1);
    L.declareFunc(
        "setTextL",
        [this, setText](Lua L) { return setText(L, &m_outputShaderEditor, &Widgets::ShaderEditor::setTextL); }, -1);
    L.pop();
    L.pop();
    L.pop();
    auto offscreenStatus = m_offscreenShaderEditor.compile(this);
    auto outputStatus = m_outputShaderEditor.compile(this);
    if (!offscreenStatus.isOk() || !outputStatus.isOk()) {
        m_offscreenShaderEditor.setFallbacks();
        m_outputShaderEditor.setFallbacks();
        offscreenStatus = m_offscreenShaderEditor.compile(this);
        outputStatus = m_outputShaderEditor.compile(this);
    }
    if (!offscreenStatus.isOk() || !outputStatus.isOk()) {
        g_system->log(LogClass::UI, "Failed to compile output shaders. You won't be able to see anything");
        g_system->log(LogClass::UI, "%s", offscreenStatus.getError());
        g_system->log(LogClass::UI, "%s", outputStatus.getError());
    }
}

void PCSX::GUI::setDefaultShaders() {
    m_offscreenShaderEditor.setDefaults();
    auto offscreenStatus = m_offscreenShaderEditor.compile(this);
    m_outputShaderEditor.setDefaults();
    auto outputStatus = m_outputShaderEditor.compile(this);

    if (!offscreenStatus.isOk() || !outputStatus.isOk()) {
        m_offscreenShaderEditor.setFallbacks();
        m_outputShaderEditor.setFallbacks();
        offscreenStatus = m_offscreenShaderEditor.compile(this);
        outputStatus = m_outputShaderEditor.compile(this);
    }
    if (!offscreenStatus.isOk() || !outputStatus.isOk()) {
        g_system->log(LogClass::UI, "Failed to compile output shaders. You won't be able to see anything");
        g_system->log(LogClass::UI, "%s", offscreenStatus.getError());
        g_system->log(LogClass::UI, "%s", outputStatus.getError());
    }

    m_offscreenShaderEditor.reset(this);
    m_outputShaderEditor.reset(this);
}

void PCSX::GUI::init(std::function<void()> applyArguments) {
    int result;

    s_imguiUserErrorFunctor = [this](const char* msg) {
        m_gotImguiUserError = true;
        m_imguiUserError = msg;
    };
    bool luaStdout = g_system->getArgs().isLuaStdoutEnabled();
    m_luaConsole.setCompleter([](std::string_view code) { return completeLua(*g_emulator->m_lua, code); });
    m_luaConsole.setCmdExec([this, luaStdout](const std::string& cmd) {
        ScopedOnlyLog scopedOnlyLog(this);
        try {
            System::setCrashReportTag("user_lua", "console");
            g_emulator->m_lua->load(cmd, "console:", false);
            g_emulator->m_lua->pcall();
            for (const auto& error : m_glErrors) {
                m_luaConsole.addError(error);
                if (luaStdout) {
                    fputs(error.c_str(), stderr);
                    fputc('\n', stderr);
                }
            }
            m_glErrors.clear();
        } catch (std::exception& e) {
            m_luaConsole.addError(e.what());
            if (luaStdout) {
                fputs(e.what(), stderr);
                fputc('\n', stderr);
            }
        }
    });

    // SDL asks X11 compositors to step aside for every window, not only a fullscreen one.
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        throw std::runtime_error(std::string("Failed to initialize SDL: ") + SDL_GetError());
    }
    // It also blocks the screensaver from the start. updateScreenSaver() does it only while a game runs.
    SDL_EnableScreenSaver();

    m_listener.listen<Events::Quitting>([this](const auto& event) { saveCfg(); });
    m_listener.listen<Events::ExecutionFlow::Pause>([this](const auto& event) {
        SDL_GL_SetSwapInterval(m_idleSwapInterval);
        SDL_SetWindowRelativeMouseMode(m_window, false);
    });
    // There is no iso while the listeners of IsoMounted run for the one that was taken out.
    auto discPath = []() {
        const auto iso = g_emulator->m_cdrom->getIso();
        return iso ? iso->getIsoPath() : std::filesystem::path();
    };
    // A hard reset clears VRAM, but while paused nothing presents it, so the last frame would linger.
    m_listener.listen<Events::ExecutionFlow::Reset>([this, discPath](const auto& event) {
        if (event.hard) m_presentAfterHardReset = true;
        // The samples of the previous game would otherwise stay listed. A disc swapped while a game runs
        // is still that game, so another disc only counts once the machine restarts on it.
        const auto disc = discPath();
        if (event.hard || !m_exeToLoad.empty() || (m_startedDisc && *m_startedDisc != disc)) {
            m_spuSamplesWidget.clear(g_emulator->m_spuLogger.get());
        }
        m_startedDisc = disc;
    });
    m_listener.listen<Events::ExecutionFlow::SaveStateBiosMismatch>([this](const auto& event) {
        addNotice(
            fmt::format(f_("This state uses a different BIOS: {} replaces {}"), event.stateBios, event.currentBios),
            NoticeKind::Warning);
    });
    m_listener.listen<Events::ExecutionFlow::Run>([this, discPath](const auto& event) {
        m_enableSplashScreen = false;
        if (!m_startedDisc) m_startedDisc = discPath();

#ifdef __EMSCRIPTEN__
        // In a browser the swap interval picks the main loop's scheduler: 0 is setTimeout(0),
        // which runs as fast as the page allows. Stay on requestAnimationFrame; main.cc paces
        // emulated time against the clock.
        SDL_GL_SetSwapInterval(1);
#else
        SDL_GL_SetSwapInterval(0);
#endif
        setRawMouseMotion();
    });

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    m_hasCoreProfile = true;

    // SDL_WINDOW_HIGH_PIXEL_DENSITY makes window-coords vs pixel-coords meaningful
    // on macOS Retina + Windows per-monitor DPI; required for the Fonts::setScale path.
    const SDL_WindowFlags windowFlags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    m_window = SDL_CreateWindow(settings.get<WindowTitle>().c_str(), 1280, 800, windowFlags);
    if (m_window) {
        m_glContext = SDL_GL_CreateContext(m_window);
    }

    // SDL splits window and GL context creation, so the 3.0 fallback has to
    // cover both: a 3.3-core context can fail to materialize even after the
    // window itself succeeded. On platforms where the pixel format binds at
    // window creation (Win32 WGL is the strict case) a clean retry needs a
    // fresh window too, so we destroy and recreate both.
    if (!m_window || !m_glContext) {
        g_system->log(LogClass::UI, "SDL failed to create OpenGL 3.3 core context, retrying with any 3.0 profile\n");
        if (m_glContext) {
            SDL_GL_DestroyContext(m_glContext);
            m_glContext = nullptr;
        }
        if (m_window) {
            SDL_DestroyWindow(m_window);
            m_window = nullptr;
        }

        SDL_GL_ResetAttributes();
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        // No profile mask -> any profile.
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
        m_hasCoreProfile = false;

        m_window = SDL_CreateWindow(settings.get<WindowTitle>().c_str(), 1280, 800, windowFlags);
        if (m_window) {
            m_glContext = SDL_GL_CreateContext(m_window);
        }
    }

    if (!m_window) {
        throw std::runtime_error(std::string("Unable to create main window: ") + SDL_GetError());
    }
    if (!m_glContext) {
        throw std::runtime_error(std::string("Unable to create GL context: ") + SDL_GetError());
    }
    SDL_GL_MakeCurrent(m_window, m_glContext);
    SDL_GL_SetSwapInterval(0);

    // Drop and resize events flow through SDL_PollEvent in startFrame() now.
    // ImGui_ImplSDL3_ProcessEvent gets first crack at every event for
    // mouse/keyboard/text dispatch.

    auto setIconFromPng = [this](const uint8_t* data, uint32_t size) -> bool {
        clip::image img;
        if (!img.import_from_png(data, size)) return false;
        int x = img.spec().width;
        int y = img.spec().height;
        // SDL_CreateSurfaceFrom needs a non-const pixel pointer; clip::image::data()
        // is non-const, so the cast below is benign.
        SDL_Surface* iconSurface = SDL_CreateSurfaceFrom(x, y, SDL_PIXELFORMAT_RGBA32, img.data(), x * 4);
        if (!iconSurface) return false;
        bool success = SDL_SetWindowIcon(m_window, iconSurface);
        SDL_DestroySurface(iconSurface);
        return success;
    };
    Resources::loadIcon([&setIconFromPng](const uint8_t* data, uint32_t size) { setIconFromPng(data, size); });

    result = gl3wInit();
    if (result) {
        throw std::runtime_error("Unable to initialize OpenGL layer. Check OpenGL drivers.");
    }
    gl3wFillCppThrowers();
    if (gl3wIsCppThrower(reinterpret_cast<GL3WglProc>(glDebugMessageCallback))) {
        glDebugMessageCallback = nullptr;
    }

    m_tvgInitialized = tvg::Initializer::init() == tvg::Result::Success;
    if (m_tvgInitialized) {
        g_system->findResource(
            [](auto path) -> bool {
                return tvg::Text::load((const char*)(path.u8string().c_str())) == tvg::Result::Success;
            },
            MAKEU8("NotoSans-Regular.ttf"), "fonts", std::filesystem::path("third_party") / "noto");
    } else {
        g_system->log(LogClass::UI, "Warning: Unable to initialize ThorVG.\n");
    }

    // Setup ImGui binding
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();
    auto& io = ImGui::GetIO();
    {
        io.IniFilename = nullptr;
        auto& emuSettings = g_emulator->settings;
        if (loadSettings()) {
            if (!g_system->getArgs().isUIResetRequested() && (m_settingsJson.count("imgui") == 1) &&
                m_settingsJson["imgui"].is_string()) {
                std::string imguicfg = m_settingsJson["imgui"];
                ImGui::LoadIniSettingsFromMemory(imguicfg.c_str(), imguicfg.size());
            }
            if ((m_settingsJson.count("gui") == 1 && m_settingsJson["gui"].is_object())) {
                settings.deserialize(m_settingsJson["gui"]);
            }
            if ((m_settingsJson.count("loggers") == 1 && m_settingsJson["loggers"].is_object())) {
                m_log.deserialize(m_settingsJson["loggers"]);
            }
            SDL_SetWindowTitle(m_window, settings.get<WindowTitle>().c_str());
            if (!settings.get<WindowIcon>().empty()) {
                // A relative path is anchored in the persistent directory, like the memory cards.
                std::filesystem::path iconPath = settings.get<WindowIcon>().value;
                if (iconPath.is_relative()) iconPath = g_system->getPersistentDir() / iconPath;
                std::ifstream iconFile(iconPath, std::ios::binary);
                std::vector<uint8_t> iconData((std::istreambuf_iterator<char>(iconFile)),
                                              std::istreambuf_iterator<char>());
                if (iconData.empty() || !setIconFromPng(iconData.data(), iconData.size())) {
                    g_system->log(LogClass::UI, "Unable to load the window icon %s, using the default one\n",
                                  iconPath.string());
                }
            }
            auto& windowSizeX = settings.get<WindowSizeX>();
            auto& windowSizeY = settings.get<WindowSizeY>();
            if (windowSizeX <= 0 || g_system->getArgs().isUIResetRequested()) {
                windowSizeX.reset();
            }
            if (windowSizeY <= 0 || g_system->getArgs().isUIResetRequested()) {
                windowSizeY.reset();
            }
#ifdef __EMSCRIPTEN__
            // The window can't be resized in a page, but older versions saved the size of the screen
            // when the page was left while full-screen.
            windowSizeX.reset();
            windowSizeY.reset();
            // Full screen needs a tap or a key. Asking for it here fails, and keeps SDL from asking again.
            settings.get<Fullscreen>().reset();
#endif
            if (g_system->getArgs().isUIResetRequested()) {
                settings.get<WindowPosX>().reset();
                settings.get<WindowPosY>().reset();
            }

            // 0, 0 is the unset default; negative coordinates are valid on monitors left of or above
            // the primary one.
            const bool hasSavedPosition =
                (settings.get<WindowPosX>().value != 0) || (settings.get<WindowPosY>().value != 0);
            if (hasSavedPosition) {
                SDL_SetWindowPosition(m_window, settings.get<WindowPosX>(), settings.get<WindowPosY>());
            }
            if (settings.get<WindowMaximized>().value) {
                SDL_MaximizeWindow(m_window);
            } else {
                SDL_SetWindowSize(m_window, windowSizeX, windowSizeY);
            }
            if (!hasSavedPosition && !settings.get<WindowMaximized>().value) centreWindow();
        } else {
            centreWindow();
            saveCfg();
        }

        applyArguments();
        finishLoadSettings();

        if (!g_system->getArgs().isUpdateDisabled() && emuSettings.get<PCSX::Emulator::SettingAutoUpdate>() &&
            !g_system->getVersion().failed() && g_system->getVersion().hasUpdateInfo()) {
            m_updater.checkForUpdate();
        }

        setFullscreen(m_fullscreen);
        const auto currentTheme = emuSettings.get<Emulator::SettingGUITheme>().value;  // On boot: reload GUI theme
        applyTheme(currentTheme);
    }
    if (!g_system->running()) SDL_GL_SetSwapInterval(m_idleSwapInterval);

    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    if (g_system->getArgs().isViewportsEnabled()) {
        io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    }
    io.ConfigFlags |= ImGuiConfigFlags_DpiEnableScaleViewports;
    // io.ConfigFlags |= ImGuiConfigFlags_DpiEnableScaleFonts;

    ImGui_ImplSDL3_InitForOpenGL(m_window, m_glContext);
    ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
#ifdef __EMSCRIPTEN__
    // The keys are the system's, not the ones of the system this was built on.
    // clang-format off
    io.ConfigMacOSXBehaviors = EM_ASM_INT({ return /^(Mac|iP)/.test(navigator.platform) ? 1 : 0; });
    // clang-format on
    // SDL has no clipboard in a browser, only a string of its own. clip's gets out of the page.
    platform_io.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) { clip::set_text(text); };
    platform_io.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* {
        static std::string clipboard;
        return clip::get_text(clipboard) ? clipboard.c_str() : nullptr;
    };
#endif
    m_onChangedViewportOldCallback = platform_io.Platform_OnChangedViewport;
    platform_io.Platform_OnChangedViewport = [](ImGuiViewport* viewport) {
        if (g_gui->m_onChangedViewportOldCallback) g_gui->m_onChangedViewportOldCallback(viewport);
        g_gui->m_fonts.setScale(viewport->DpiScale);
    };
    m_destroyWindowOldCallback = platform_io.Platform_DestroyWindow;
    platform_io.Platform_DestroyWindow = [](ImGuiViewport* viewport) {
        g_gui->destroyTvgViewport(viewport->ID, getSDLWindowFromImGuiViewport(viewport));
        if (g_gui->m_destroyWindowOldCallback) g_gui->m_destroyWindowOldCallback(viewport);
    };
    // Some bad GPU drivers (*cough* Intel) don't like mixed shaders versions,
    // and will silently fail to execute them.
    // This is just a bad heuristic to try and keep it the same version.
    ImGui_ImplOpenGL3_Init(m_hasCoreProfile ? GL_SHADER_VERSION : nullptr);

    if (glDebugMessageCallback &&
        (g_emulator->settings.get<Emulator::SettingGLErrorReporting>() || g_system->getArgs().isTestModeEnabled())) {
        m_reportGLErrors = true;
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glEnable(GL_DEBUG_OUTPUT);
        GLDEBUGPROC callback = [](GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length,
                                  const GLchar* message, const void* userParam) {
            GUI* self = reinterpret_cast<GUI*>(const_cast<void*>(userParam));
            self->glErrorCallback(source, type, id, severity, length, message);
        };
        glDebugMessageCallback(callback, this);
    } else {
        g_system->log(LogClass::UI,
                      _("Warning: OpenGL error reporting disabled. See About dialog for more information.\n"));
    }

    glDisable(GL_CULL_FACE);
    // The depth test isn't supposed to be enabled by default, but
    // it seems to be anyway on some drivers, so let's kill it there.
    glDisable(GL_DEPTH_TEST);
    // offscreen stuff
    m_offscreenBuffers.init();

    m_mainVRAMviewer.setMain();
    m_mainVRAMviewer.setTitle(l_("Main VRAM Viewer"));
    m_clutVRAMviewer.setTitle(l_("CLUT VRAM selector"));
    m_memcardManager.initTextures();

    unsigned counter = 1;
    for (auto& viewer : m_VRAMviewers) {
        viewer.setTitle([counter]() { return _("Vram Viewer #") + std::to_string(counter); });
        counter++;
    }

    m_clutVRAMviewer.setClutDestination(&m_mainVRAMviewer);

    initMemoryEditors();

    m_offscreenShaderEditor.init();
    m_outputShaderEditor.init();

    m_listener.listen<Events::GUI::JumpToMemory>([this](auto& event) {
        const uint32_t size = event.size;
        const uint32_t editorNum = event.editorNum;
        auto changeDataType = [](MemoryEditor* editor, int size) {
            bool isSigned = false;
            switch (editor->PreviewDataType) {
                case ImGuiDataType_S8:
                case ImGuiDataType_S16:
                case ImGuiDataType_S32:
                case ImGuiDataType_S64:
                    isSigned = true;
                    break;
            }
            switch (size) {
                case 1:
                    editor->PreviewDataType = isSigned ? ImGuiDataType_S8 : ImGuiDataType_U8;
                    break;
                case 2:
                    editor->PreviewDataType = isSigned ? ImGuiDataType_S16 : ImGuiDataType_U16;
                    break;
                case 4:
                    editor->PreviewDataType = isSigned ? ImGuiDataType_S32 : ImGuiDataType_U32;
                    break;
            }
        };
        const auto route = MemEditorRoute::route(event.address);
        auto go = [&](MemoryEditorWrapper& wrapper) {
            wrapper.m_show = true;
            wrapper.editor.GotoAddrAndHighlight(route.offset, route.offset + size);
            changeDataType(&wrapper.editor, size);
        };
        switch (route.target) {
            case MemEditorRoute::Target::MainRam:
                if (editorNum < 8) go(m_mainMemEditors[editorNum]);
                break;
            case MemEditorRoute::Target::ParallelPort:
                go(m_parallelPortEditor);
                break;
            case MemEditorRoute::Target::Scratchpad:
                go(m_scratchPadEditor);
                break;
            case MemEditorRoute::Target::HardwareRegisters:
                go(m_hwrEditor);
                break;
            case MemEditorRoute::Target::Bios:
                go(m_biosEditor);
                break;
            case MemEditorRoute::Target::None:
                break;
        }
    });

    startFrame();
    m_offscreenBuffers.swap();
    flip();
}

void PCSX::GUI::close() {
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
    // Tear down all GL-backed resources (ThorVG canvases) BEFORE
    // dropping the GL context they live in.
    while (!m_tvgViewports.empty()) destroyTvgViewport(m_tvgViewports.begin()->first, m_window);
    if (m_tvgInitialized) tvg::Initializer::term();
    m_tvgInitialized = false;
    if (m_glContext) {
        SDL_GL_DestroyContext(m_glContext);
        m_glContext = nullptr;
    }
    if (m_window) {
        SDL_DestroyWindow(m_window);
        m_window = nullptr;
    }
    SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS);
}

void PCSX::GUI::saveCfg() {
    if (g_system->getArgs().isTestModeEnabled()) return;
    // The settings have been wiped, and we're on our way to a reboot. Writing them back out now would
    // simply undo the wipe: this gets called on quit, on layout changes, and whenever a config widget
    // reports a change, so all three would race the reset otherwise.
    if (m_settingsNuked) return;
    syncWindowFlags();
    std::filesystem::path cfgTmpPath = g_system->getPersistentDir() / "pcsx.json.tmp";
    std::filesystem::path cfgPath = g_system->getPersistentDir() / "pcsx.json";
    {
        std::ofstream cfg(cfgTmpPath);
        json j;

        const SDL_WindowFlags flags = SDL_GetWindowFlags(m_window);
        if (m_fullscreen || (flags & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_FULLSCREEN))) {
            m_windowPosX = settings.get<WindowPosX>();
            m_windowPosY = settings.get<WindowPosY>();
            m_windowSizeX = settings.get<WindowSizeX>();
            m_windowSizeY = settings.get<WindowSizeY>();
            m_windowMaximized = settings.get<WindowMaximized>();
        } else {
            SDL_GetWindowPosition(m_window, &m_windowPosX, &m_windowPosY);
            SDL_GetWindowSize(m_window, &m_windowSizeX, &m_windowSizeY);
            m_windowMaximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
        }

        j["imgui"] = ImGui::SaveIniSettingsToMemory(nullptr);
        j["SPU"] = PCSX::g_emulator->m_spu->getCfg();
        j["emulator"] = PCSX::g_emulator->settings.serialize();
        j["gui"] = settings.serialize();
        j["loggers"] = m_log.serialize();
        j["pads"] = PCSX::g_emulator->m_pads->getCfg();
        cfg << std::setw(2) << j << std::endl;
        if (!cfg) {
            g_system->log(LogClass::UI, "Couldn't write %s, the settings aren't saved\n", cfgTmpPath.string());
            return;
        }
    }
#ifndef __EMSCRIPTEN__
    // Renaming can't leave half a file behind. A symbolic link or a read-only file goes through the copy below.
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(cfgPath, ec);
    const bool exists = std::filesystem::exists(status);
    const bool writable = (status.permissions() & std::filesystem::perms::owner_write) != std::filesystem::perms::none;
    if (!exists || (std::filesystem::is_regular_file(status) && writable)) {
        if (exists) std::filesystem::permissions(cfgTmpPath, status.permissions(), ec);
        std::filesystem::rename(cfgTmpPath, cfgPath, ec);
        if (!ec) return;
    }
#endif
    std::error_code copyError;
    if (std::filesystem::copy_file(cfgTmpPath, cfgPath, std::filesystem::copy_options::overwrite_existing, copyError)) {
        std::filesystem::remove(cfgTmpPath, copyError);
    } else {
        g_system->log(LogClass::UI, "Couldn't write %s, the settings aren't saved: %s\n", cfgPath.string(),
                      copyError.message());
    }
}

void PCSX::GUI::resetSettings() {
    // Resetting the live settings objects in place isn't enough: the ImGui layout belongs to the current
    // context, and a fair amount of the emulator settings are only ever acted upon during startup. So the
    // wipe happens on disk, and the reboot below is what actually reloads everything from defaults, as it
    // tears down and recreates both the emulator and the UI.
    m_settingsNuked = true;
    std::filesystem::path cfgTmpPath = g_system->getPersistentDir() / "pcsx.json.tmp";
    std::filesystem::path cfgPath = g_system->getPersistentDir() / "pcsx.json";
    std::error_code ec;
    std::filesystem::remove(cfgTmpPath, ec);
    // An empty object rather than no file at all: every consumer already falls back to its defaults on a
    // missing key, and keeping the file around preserves the portable mode detection, which keys off of
    // the mere existence of pcsx.json in the current directory.
    {
        std::ofstream cfg(cfgPath);
        cfg << "{}" << std::endl;
    }
    // The shader editors keep their sources next to the settings, one set of files per base name. Rather
    // than hardcoding the list of editors, which would quietly go stale the moment another one is added,
    // key off of the vertex shaders actually present: every base has one, and nothing else uses that
    // extension, so the companion files can be derived from it.
    auto persistentDir = g_system->getPersistentDir();
    std::vector<std::filesystem::path> shaderBases;
    for (const auto& entry : std::filesystem::directory_iterator(persistentDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() == ".vert") shaderBases.push_back(entry.path());
    }
    for (auto& base : shaderBases) {
        for (auto extension : {"vert", "frag", "lua", "json"}) {
            auto toRemove = std::filesystem::path(base).replace_extension(extension);
            // Guard against a stray pcsx.vert deriving the settings file we just wrote.
            if (toRemove == cfgPath) continue;
            std::filesystem::remove(toRemove, ec);
        }
    }
    g_system->quit(0x12eb007);
}

void PCSX::GUI::startFrame() {
    ZoneScoped;
    tick();
    SDL_Event event;
    // A high-resolution wheel turns one notch into several SDL wheel events (1/8 of a notch each
    // on Wayland with axis_value120). ImGui's input trickling stops draining its queue at the
    // first mouse move that follows a wheel event, so fed one by one they get spread over many
    // frames and a fast scroll keeps going long after the wheel stopped. Merge the wheel events
    // of a frame into one, and hand it to ImGui before any other non-motion event so ordering
    // against clicks and keys is kept.
    SDL_Event pendingWheel;
    bool hasPendingWheel = false;
    auto flushWheel = [&]() {
        if (!hasPendingWheel) return;
        ImGui_ImplSDL3_ProcessEvent(&pendingWheel);
        hasPendingWheel = false;
    };
    m_capturedMotion = {};
    m_mouseMotionRead = m_mouseMotionSpent = false;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_MOUSE_WHEEL) {
            if (hasPendingWheel &&
                (pendingWheel.wheel.windowID != event.wheel.windowID || pendingWheel.wheel.which != event.wheel.which ||
                 pendingWheel.wheel.direction != event.wheel.direction)) {
                flushWheel();
            }
            if (!hasPendingWheel) {
                pendingWheel = event;
                hasPendingWheel = true;
            } else {
                pendingWheel.wheel.x += event.wheel.x;
                pendingWheel.wheel.y += event.wheel.y;
                pendingWheel.wheel.integer_x += event.wheel.integer_x;
                pendingWheel.wheel.integer_y += event.wheel.integer_y;
                pendingWheel.wheel.mouse_x = event.wheel.mouse_x;
                pendingWheel.wheel.mouse_y = event.wheel.mouse_y;
                pendingWheel.wheel.timestamp = event.wheel.timestamp;
            }
            continue;
        }
        if (event.type != SDL_EVENT_MOUSE_MOTION) flushWheel();
        ImGui_ImplSDL3_ProcessEvent(&event);
        switch (event.type) {
            case SDL_EVENT_QUIT:
                g_system->quit();
                break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                if (event.window.windowID == SDL_GetWindowID(m_window)) g_system->quit();
                break;
            case SDL_EVENT_WINDOW_RESIZED:
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                if (event.window.windowID == SDL_GetWindowID(m_window)) m_setupScreenSize = true;
                break;
            case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
                // Force a font/scale rebuild when the window crosses to a display
                // with different DPI. This is the case GLFW didn't fire and is the
                // recurring high-DPI bug we're fixing in this phase.
                if (event.window.windowID == SDL_GetWindowID(m_window)) {
                    m_fonts.setScale(SDL_GetWindowDisplayScale(m_window));
                    m_setupScreenSize = true;
                }
                break;
            case SDL_EVENT_MOUSE_MOTION:
                m_capturedMotion.x += event.motion.xrel;
                m_capturedMotion.y += event.motion.yrel;
                break;
            case SDL_EVENT_DROP_BEGIN:
                m_droppedFiles.clear();
                m_dropping = true;
                break;
            case SDL_EVENT_DROP_FILE:
                if (event.drop.data) m_droppedFiles.emplace_back(event.drop.data);
                break;
            case SDL_EVENT_DROP_COMPLETE:
                m_dropping = false;
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP: {
                const int action = event.type == SDL_EVENT_KEY_UP ? 0 : event.key.repeat ? 2 : 1;
                g_system->m_eventBus->signal(Events::Keyboard{static_cast<int>(event.key.key),
                                                              static_cast<int>(event.key.scancode), action,
                                                              static_cast<int>(event.key.mod)});
                break;
            }
            case SDL_EVENT_GAMEPAD_ADDED:
            case SDL_EVENT_GAMEPAD_REMOVED: {
                // gui drains the SDL queue; pad.cc cannot see these via PeepEvents.
                const bool added = event.type == SDL_EVENT_GAMEPAD_ADDED;
                const SDL_JoystickID jid = event.gdevice.which;
                const char* name = SDL_GetGamepadNameForID(jid);
                int port = 0;
                if (g_emulator && g_emulator->m_pads) {
                    // Port is known before close on remove, after map on add.
                    if (!added) port = g_emulator->m_pads->portForController(jid);
                    g_emulator->m_pads->rescanGamepads();
                    if (added) port = g_emulator->m_pads->portForController(jid);
                }
                notifyControllerHotplug(added, name, port);
                break;
            }
            default:
                break;
        }
    }
    flushWheel();
    // The web page's file picker sends a single file, with nothing around it.
    if (!m_dropping) openDroppedFiles();
    updateScreenSaver();

    if (m_setupScreenSize) {
        const float renderRatio = settings.get<WidescreenRatio>() ? 9.0f / 16.0f : 3.0f / 4.0f;
        int w, h;

        SDL_GetWindowSizeInPixels(m_window, &w, &h);
        // Make width/height be 1 at minimum
        w = std::max<int>(w, 1);
        h = std::max<int>(h, 1);
        m_framebufferSize = ImVec2(w, h);
        m_renderSize = m_fullWindowRender ? ImVec2(w, h) : m_outputWindowSize;
        ImGuiHelpers::normalizeDimensions(m_renderSize, renderRatio);

        m_offscreenBuffers.resize(m_renderSize);
        if (m_clearTextures || m_enableSplashScreen) {
            m_clearTextures = false;
            m_offscreenBuffers.fill(getSplashScreen(m_renderSize.x, m_renderSize.y).get());
        }
        m_setupScreenSize = false;
    }

    auto& io = ImGui::GetIO();

    m_fonts.reloadIfNeeded(std::max(settings.get<MainFontSize>().value, 1),
                           std::max(settings.get<MonoFontSize>().value, 1));

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    MarkDown::newFrame();
    if (io.WantSaveIniSettings) {
        io.WantSaveIniSettings = false;
        saveCfg();
    }
    m_offscreenBuffers.bind();

    // A Lua script changed the setting.
    if (m_fullscreen != m_inFullscreen) setFullscreen(m_fullscreen);

    // Kiosk mode has the fullscreen keys of a game and no other hotkeys.
    if (g_emulator->settings.get<Emulator::SettingKioskMode>().value) {
#ifndef __EMSCRIPTEN__
        const bool toggle = (io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_Enter, false)) ||
                            ImGui::IsKeyPressed(ImGuiKey_F11, false);
        if (toggle || (m_fullscreen && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) setFullscreen(!m_fullscreen);
#endif
        return;
    }

    // Check hotkeys (TODO: Make configurable)
    // Not when a text box or an editor has a use for the key.
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, ImGuiInputFlags_None, ImGuiKeyOwner_NoOwner)) {
        toggleMenu();
    }
    if (io.KeyAlt) {
        if (ImGui::IsKeyPressed(ImGuiKey_Enter)) setFullscreen(!m_fullscreen);
    }
    const bool captureChord = io.KeyAlt && io.KeyCtrl;
    if (captureChord && !m_captureChordHeld && allowMouseCaptureToggle()) {
        isRawMouseMotionEnabled() = !isRawMouseMotionEnabled();
        setRawMouseMotion();
    }
    m_captureChordHeld = captureChord;

    if (ImGui::IsKeyPressed(ImGuiKey_F1)) {  // Save to quick-save slot
        saveSaveState(buildSaveStateFilename(0));
    }

    if (ImGui::IsKeyPressed(ImGuiKey_F2)) {  // Load from quick-save slot
        const auto saveStateName = buildSaveStateFilename(0);
        loadSaveState(saveStateName);
    }

    if (!g_system->running()) {
        if (ImGui::IsKeyPressed(ImGuiKey_F10)) {
            g_emulator->m_debug->stepOver();
        } else if (ImGui::IsKeyPressed(ImGuiKey_F11)) {
            if (ImGui::GetIO().KeyShift) {
                g_emulator->m_debug->stepOut();
            } else {
                g_emulator->m_debug->stepIn();
            }
        } else if (ImGui::IsKeyPressed(ImGuiKey_Pause) || ImGui::IsKeyPressed(ImGuiKey_F5)) {
            g_system->resume();
        } else if (ImGui::IsKeyPressed(ImGuiKey_F7)) {
            g_emulator->frameStep();
        }
    } else {
        if (ImGui::IsKeyPressed(ImGuiKey_Pause) || ImGui::IsKeyPressed(ImGuiKey_F6)) g_system->pause();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F8)) {
        if (ImGui::GetIO().KeyShift) {
            g_system->hardReset();
        } else {
            g_system->softReset();
        }
    }
    // Rewind: holding the key auto-repeats, stepping further back through the ring. Not while a
    // text field has focus, where Backspace is just Backspace.
    if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Backspace)) {
        g_emulator->rewindState();
    }

    if (ImGui::IsKeyPressed(ImGuiKey_F12)) {
        saveScreenShot();
    }

    // Tab is also a text and navigation key: leave it alone while a widget or editor (Lua console, assembler,
    // memory editor...) owns the keyboard. Keyboard navigation is enabled, so a focused Output window also
    // reports WantCaptureKeyboard; that one is where the user is playing, so let it through.
    const bool keyboardCaptured = io.WantCaptureKeyboard && !m_outputWindowFocused;
    if (!keyboardCaptured && ImGui::IsKeyPressed(ImGuiKey_Tab)) {
        m_turboEnabled = !m_turboEnabled;
        g_emulator->setTurbo(m_turboEnabled);
    }
}

void PCSX::GUI::setViewport() { glViewport(0, 0, m_renderSize.x, m_renderSize.y); }

void PCSX::GUI::syncWindowFlags() {
    // The first start saves the settings from init(), before there is a GPU.
    if (!g_emulator->m_gpu) return;
    unsigned index = 0;
    auto sync = [this, &index](bool& flag, bool& setting) {
        assert(index < std::size(m_syncedWindowFlags));
        bool& synced = m_syncedWindowFlags[index++];
        // A change on the settings side (loading them, or Lua) wins over the window's own flag.
        if (!m_windowFlagsLoaded || setting != synced) {
            flag = setting;
        } else {
            setting = flag;
        }
        synced = setting;
    };
    sync(m_outputShaderEditor.m_show, settings.get<ShowOutputShaderEditor>().value);
    sync(m_offscreenShaderEditor.m_show, settings.get<ShowOffscreenShaderEditor>().value);
    sync(g_emulator->m_pads->m_showCfg, settings.get<ShowPadsConfig>().value);
    sync(g_emulator->m_gpu->m_showCfg, settings.get<ShowGPUConfig>().value);
    sync(g_emulator->m_gpu->m_showDebug, settings.get<ShowGPUDebug>().value);
    sync(g_emulator->m_spu->m_showCfg, settings.get<ShowSPUConfig>().value);
    sync(g_emulator->m_spu->m_showDebug, settings.get<ShowSPUDebug>().value);
    sync(g_emulator->m_spu->m_showScope, settings.get<ShowSPUScopes>().value);
    m_windowFlagsLoaded = true;
}

void PCSX::GUI::endFrame() {
    constexpr float renderRatio = 3.0f / 4.0f;
    const int w = m_framebufferSize.x;
    const int h = m_framebufferSize.y;

    auto& io = ImGui::GetIO();
    if (ImGui::IsKeyPressed(ImGuiKey_PrintScreen, false) && io.KeyCtrl) {
        auto screenshot = g_emulator->m_gpu->takeScreenShot();
        clip::image img = PCSX::ScreenShot::convertScreenshotToImage(std::move(screenshot));
        clip::set_image(img);
    }
    // bind back the output frame buffer
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    auto& emuSettings = PCSX::g_emulator->settings;
    auto& debugSettings = emuSettings.get<Emulator::SettingDebugSettings>();

    bool changed = false;

    syncWindowFlags();

    m_offscreenShaderEditor.configure(this);
    m_outputShaderEditor.configure(this);

    ImGuiID dockspaceId = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_PassthruCentralNode);
    ImGuiContext* context = ImGui::GetCurrentContext();
    ImGuiDockNode* dockspaceNode = ImGui::DockContextFindNodeByID(context, dockspaceId);
    drawOutputWindow(context, dockspaceId, dockspaceNode, w, h, renderRatio);

    bool showOpenIsoFileDialog = false;
    bool showOpenBinaryDialog = false;
    bool showOpenArchiveDialog = false;

    if (m_showMenu || !m_fullWindowRender || !PCSX::g_system->running()) {
        changed |=
            drawMainMenuBar(context, dockspaceId, showOpenIsoFileDialog, showOpenBinaryDialog, showOpenArchiveDialog);
    }

    auto& isoPath = g_emulator->settings.get<Emulator::SettingIsoPath>();

    if (showOpenIsoFileDialog) {
        if (!isoPath.empty()) {
            m_openIsoFileDialog.m_currentPath = isoPath.value;
        }
        m_openIsoFileDialog.openDialog();
    }
    if (m_openIsoFileDialog.draw()) {
        isoPath.value = m_openIsoFileDialog.m_currentPath;
        changed = true;
        std::vector<PCSX::u8string> fileToOpen = m_openIsoFileDialog.selected();
        if (!fileToOpen.empty()) {
            openDiscImage(reinterpret_cast<const char*>(fileToOpen[0].c_str()));
        }
    }

    if (showOpenBinaryDialog) {
        if (!isoPath.empty()) {
            m_openBinaryDialog.m_currentPath = isoPath.value;
        }
        m_openBinaryDialog.openDialog();
    }
    if (m_openBinaryDialog.draw()) {
        isoPath.value = m_openBinaryDialog.m_currentPath;
        changed = true;
        std::vector<PCSX::u8string> fileToOpen = m_openBinaryDialog.selected();
        if (!fileToOpen.empty()) {
            m_exeToLoad.set(fileToOpen[0]);
            std::filesystem::path p = fileToOpen[0];
            g_system->log(LogClass::UI, "Scheduling to load %s and soft reseting.\n", p.string());
            g_system->softReset();
        }
    }

    if (showOpenArchiveDialog) {
        if (!isoPath.empty()) {
            m_openArchiveDialog.m_currentPath = isoPath.value;
        }
        m_openArchiveDialog.openDialog();
    }
    if (m_openArchiveDialog.draw()) {
        isoPath.value = m_openArchiveDialog.m_currentPath;
        changed = true;
        std::vector<PCSX::u8string> fileToOpen = m_openArchiveDialog.selected();
        if (!fileToOpen.empty()) {
            IO<File> file = new PosixFile(fileToOpen[0]);
            openArchivedDisc(reinterpret_cast<const char*>(fileToOpen[0].c_str()));
            try {
                auto& archive = LuaFFI::addArchive(*g_emulator->m_lua, file);
                if (!archive.failed()) {
                    g_system->log(LogClass::UI, "Added %s to our list of loaded archives.\n",
                                  reinterpret_cast<const char*>(fileToOpen[0].c_str()));
                }
            } catch (...) {
            }
        }
    }

    drawDiscPicker();

    if (m_showDemo) ImGui::ShowDemoWindow();
    if (m_showImPlotDemo) ImPlot::ShowDemoWindow();

    ImGui::SetNextWindowPos(ImVec2(10, 20), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(1024, 512), ImGuiCond_FirstUseEver);
    if (m_mainVRAMviewer.m_show) m_mainVRAMviewer.draw(this, g_emulator->m_gpu->getVRAMTexture());
    if (m_clutVRAMviewer.m_show) m_clutVRAMviewer.draw(this, g_emulator->m_gpu->getVRAMTexture());
    for (auto& viewer : m_VRAMviewers) {
        if (viewer.m_show) {
            viewer.draw(this, g_emulator->m_gpu->getVRAMTexture());
        }
    }

    if (m_ramViewer.m_show) {
        auto* ramLogger = g_emulator->m_ramLogger.get();
        if (!ramLogger->isEnabled()) ramLogger->enable();
        ramLogger->uploadRAM();
        ramLogger->uploadHeatmaps();
        m_ramViewer.draw(this);
    } else {
        auto* ramLogger = g_emulator->m_ramLogger.get();
        if (ramLogger->isEnabled()) ramLogger->disable();
    }

    if (m_cdromViewer.m_show) {
        auto* cdromLogger = g_emulator->m_cdromLogger.get();
        if (!cdromLogger->isEnabled()) cdromLogger->enable();
        cdromLogger->uploadHeatmaps();
        m_cdromViewer.draw(this);
    } else {
        auto* cdromLogger = g_emulator->m_cdromLogger.get();
        if (cdromLogger->isEnabled()) cdromLogger->disable();
    }

    if (m_log.m_show) {
        ImGui::SetNextWindowPos(ImVec2(10, 540), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(1200, 250), ImGuiCond_FirstUseEver);
        changed |= m_log.draw(this, _("Logs"));
    }

    if (m_luaConsole.m_show) {
        ImGui::SetNextWindowPos(ImVec2(15, 545), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(1200, 250), ImGuiCond_FirstUseEver);
        m_luaConsole.draw(_("Lua Console"), this);
    }

    if (m_luaInspector.m_show) {
        ImGui::SetNextWindowPos(ImVec2(20, 550), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(1200, 250), ImGuiCond_FirstUseEver);
        m_luaInspector.draw(_("Lua Inspector"), *g_emulator->m_lua, this);
    }
    if (m_luaEditor.m_show) {
        m_luaEditor.draw(_("Lua Editor"), this);
    }
    if (m_events.m_show) {
        m_events.draw(g_emulator->m_mem->getMemoryAsFile(), _("Kernel events"));
    }
    if (m_handlers.m_show) {
        m_handlers.draw(reinterpret_cast<const uint32_t*>(g_emulator->m_mem->m_wram), _("Kernel handlers"));
    }
    if (m_kernelLog.m_show) {
        changed |= m_kernelLog.draw(g_emulator->m_cpu.get(), _("Kernel Calls"));
    }
    if (m_callstacks.m_show) {
        m_callstacks.draw(_("Callstacks"), this);
    }
    if (m_callProfiler.m_show) {
        m_callProfiler.draw(_("Profiler"), this);
    }

    drawMemoryEditors();

    if (m_memcardManager.m_show) {
        changed |= m_memcardManager.draw(this, _("Memory Card Manager"));
    }

    if (m_registers.m_show) {
        m_registers.draw(this, &g_emulator->m_cpu->m_regs, _("Registers"));
    }

    if (m_assembly.m_show) {
        changed |= m_assembly.draw(this, &g_emulator->m_cpu->m_regs, g_emulator->m_mem.get(), _("Assembly"));
    }

    if (m_disassembly.m_show && g_emulator->m_cpu->isDynarec()) {
        m_disassembly.draw(this, _("DynaRec Disassembler"));
    }

    m_cpuTrace.draw(this, _("CPU Trace"));
    m_hwEvents.draw(this, _("Hardware Events"));

    if (m_breakpoints.m_show) {
        m_breakpoints.draw(_("Breakpoints"));
    }

    if (m_patches.m_show) {
        m_patches.draw(_("Patches"));
    }

    if (m_namedSaveStates.m_show) {
        m_namedSaveStates.draw(this, _("Named Save States"));
    }

    if (m_memoryObserver.m_show) {
        m_memoryObserver.draw(_("Memory Observer"));
    }

    if (m_msanViewer.m_show) {
        m_msanViewer.draw(this, g_emulator->m_mem.get(), _("MSAN Viewer"));
    }

    if (m_typedDebugger.m_show) {
        m_typedDebugger.draw(_("Typed Debugger"), this);
    }

    if (m_showAbout) changed |= m_about.draw(_("About"), this);
    if (m_showInterruptsScaler) m_interruptsScaler.draw();
    if (m_showFreeCamera) m_freeCamera.draw();

    if (m_outputShaderEditor.m_show && m_outputShaderEditor.draw(this, _("Output Video"))) {
        // maybe throttle this?
        m_outputShaderEditor.compile(this);
    }

    if (m_offscreenShaderEditor.m_show && m_offscreenShaderEditor.draw(this, _("Offscreen Render"))) {
        // maybe throttle this?
        m_offscreenShaderEditor.compile(this);
    }

    if (m_pioCart.m_show) {
        changed |= m_pioCart.draw(_("PIO Cartridge Configuration"));
    }

    if (m_hwRegs.m_show) {
        m_hwRegs.draw(this, g_emulator->m_mem.get(), _("HW Registers"));
    }

    if (m_sio1.m_show) {
        m_sio1.draw(this, &PCSX::g_emulator->m_sio1->m_regs, _("SIO1 Debug"));
    }

    if (m_isoBrowser.m_show) {
        m_isoBrowser.draw(g_emulator->m_cdrom.get(), _("ISO Browser"));
    }
    m_isoBrowser.drawChildren();

    if (m_network.m_show) changed |= m_network.draw(this, _("Network"));
    if (m_dalos.m_show) {
        m_dalos.draw(_("Dalos Canvas"));
    }
    m_dalos.fileViewers().draw();

    if (m_showCfg) changed |= m_emulationConfig.draw(this);
    if (g_emulator->m_spu->m_showCfg) changed |= g_emulator->m_spu->configure();
    g_emulator->m_spu->debug();
    changed |= g_emulator->m_pads->configure(this);

    if (g_emulator->m_gpu->m_showCfg) changed |= g_emulator->m_gpu->configure();
    if (g_emulator->m_gpu->m_showDebug) g_emulator->m_gpu->debug();
    if (m_gpuLogger.m_show) m_gpuLogger.draw(g_emulator->m_gpuLogger.get(), _("GPU Logger"), !g_system->running());
    if (m_gpuDump.m_show) m_gpuDump.draw(_("GPU Dump"));
    // Pushed unconditionally: capture follows the setting, not whether the window is open.
    m_spuLoggerWidget.syncEnabled(g_emulator->m_spuLogger.get());
    if (m_spuLoggerWidget.m_show) m_spuLoggerWidget.draw(g_emulator->m_spuLogger.get(), _("SPU Logger"));
    if (m_spuSamplesWidget.m_show) {
        m_spuSamplesWidget.draw(g_emulator->m_spuLogger.get(), g_emulator->m_spu->getSpuRam(), _("SPU Samples"));
    } else {
        m_spuSamplesWidget.stopPreview();
    }
    if (m_heapViewer.m_show) m_heapViewer.draw(g_emulator->m_mem.get(), _("PSYQo Heap Viewer"));
    if (m_scopeProfiler.m_show) m_scopeProfiler.draw(_("PSYQo Scope Profiler"), this);
    if (m_allocTrackerViewer.m_show) m_allocTrackerViewer.draw(_("Allocator Tracker"));

    if (m_pocketStationLCD.m_show) {
        // Show whichever slot has a PocketStation (slot 0 takes precedence). The card is passed
        // rather than the device because the window also drives that slot's dock control.
        unsigned psSlot = 0;
        if (g_emulator->m_sio->getPocketstation(0) == nullptr) psSlot = 1;
        PCSX::MemoryCard* psCard =
            g_emulator->m_sio->getPocketstation(psSlot) != nullptr ? g_emulator->m_sio->getMemoryCard(psSlot) : nullptr;
        m_pocketStationLCD.draw(psCard, psSlot, _("PocketStation LCD"));
    }

    if (m_showUiCfg) changed |= m_uiConfig.draw(this);

    if (m_showSysCfg) changed |= m_systemConfig.draw();

    changed |= m_updater.draw(this);

    if (m_showHandles) m_uvFiles.draw();

    auto L = *g_emulator->m_lua;
    L.getfield("DrawImguiFrame", LUA_GLOBALSINDEX);
    if (!L.isnil()) {
        ScopedOnlyLog scopedOnlyLog(this);
        auto reportGLErrors = [this]() {
            const auto errors = getGLerrors();
            for (const auto& error : errors) {
                m_luaConsole.addError(error);
                if (g_system->getArgs().isLuaStdoutEnabled()) {
                    fputs(error.c_str(), stderr);
                    fputc('\n', stderr);
                }
            }
            return !errors.empty();
        };
        try {
            L.pcall();
            if (reportGLErrors()) throw("OpenGL error while running Lua code");
        } catch (...) {
            // Those that came before a Lua error, or the next shader callback gets them.
            reportGLErrors();
            L.push("DrawImguiFrame");
            L.push();
            L.settable(LUA_GLOBALSINDEX);
        }
        // A script that errors (or forgets to close) between ImPlot Begin* and End* leaves ImPlot's
        // current plot/subplot set, and the next native BeginPlot would then throw its mismatch assert.
        // Calling End* here is unsafe since the enclosing ImGui window may already be gone, so just drop
        // the dangling state; ImGui's own error recovery takes care of the ID stack.
        ImPlotContext* gp = ImPlot::GetCurrentContext();
        if (gp && (gp->CurrentPlot || gp->CurrentSubplot || gp->CurrentAlignmentH || gp->CurrentAlignmentV)) {
            ImPlot::ResetCtxForNextPlot(gp);
            ImPlot::ResetCtxForNextSubplot(gp);
            ImPlot::ResetCtxForNextAlignedPlots(gp);
            gp->CurrentItems = nullptr;
        }
    } else {
        L.pop();
    }
    m_notifier.draw();
    m_passiveNotifier.draw();

    drawResetSettingsModal();

    ImGui::Render();
    glViewport(0, 0, w, h);
    if (m_fullWindowRender) {
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    } else {
        glClearColor(m_backgroundColor.x, m_backgroundColor.y, m_backgroundColor.z, m_backgroundColor.w);
    }
    GUIPlatform::clearDepth(0.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
    renderTvgViewport(platform_io.Viewports[0], m_window);

    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
        ImGui::UpdatePlatformWindows();
        // Skip the main viewport (index 0), which is always fully handled by the application!
        for (int i = 1; i < platform_io.Viewports.Size; i++) {
            ImGuiViewport* viewport = platform_io.Viewports[i];
            if (viewport->Flags & ImGuiViewportFlags_IsMinimized) continue;
            if (platform_io.Platform_RenderWindow) platform_io.Platform_RenderWindow(viewport, nullptr);
            if (platform_io.Renderer_RenderWindow) platform_io.Renderer_RenderWindow(viewport, nullptr);
            renderTvgViewport(viewport, getSDLWindowFromImGuiViewport(viewport));
            if (platform_io.Platform_SwapBuffers) platform_io.Platform_SwapBuffers(viewport, nullptr);
            if (platform_io.Renderer_SwapBuffers) platform_io.Renderer_SwapBuffers(viewport, nullptr);
        }
        SDL_GL_MakeCurrent(m_window, m_glContext);
    }
    GUIPlatform::presentFrame(m_window);
    // Per-frame paints are dropped whether or not their viewport got rendered this frame.
    for (auto& [id, vp] : m_tvgViewports) vp.transient->remove();

    if (changed) saveCfg();
    if (m_gotImguiUserError) {
        g_system->log(LogClass::UI, "Got ImGui User Error: %s\n", m_imguiUserError.c_str());
        m_gotImguiUserError = false;
        L.push();
        L.setfield("DrawImguiFrame", LUA_GLOBALSINDEX);
    }

    FrameMark;
}

void PCSX::GUI::notifyControllerHotplug(bool connected, const char* name, int port) {
    if (!name || !*name) name = _("Unknown controller");
    if (port > 0) {
        addNotice(fmt::format(connected ? f_("Controller connected: {} (port {})")
                                        : f_("Controller disconnected: {} (port {})"),
                              name, port),
                  NoticeKind::Info);
    } else {
        addNotice(fmt::format(connected ? f_("Controller connected: {}") : f_("Controller disconnected: {}"), name),
                  NoticeKind::Info);
    }
}

void PCSX::GUI::announceConnectedControllers() {
    if (!g_emulator || !g_emulator->m_pads) return;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (!ids) return;
    for (int i = 0; i < count; i++) {
        notifyControllerHotplug(true, SDL_GetGamepadNameForID(ids[i]), g_emulator->m_pads->portForController(ids[i]));
    }
    SDL_free(ids);
}

void PCSX::GUI::paceIdleFrame() {
    if (m_idleSwapInterval <= 0) return;
    const auto mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(m_window));
    const float refreshRate = (mode && (mode->refresh_rate > 0.0f)) ? mode->refresh_rate : 60.0f;
    const auto period = static_cast<uint64_t>(m_idleSwapInterval * 1000000000.0 / refreshRate);
    const uint64_t elapsed = SDL_GetTicksNS() - m_lastIdleFrame;
    // A swap that does wait can return a little early, and sleeping then could miss the next refresh.
    if (elapsed < (period * 9 / 10)) SDL_DelayNS(period - elapsed);
    m_lastIdleFrame = SDL_GetTicksNS();
}

void PCSX::GUI::update(bool vsync) {
    glDisable(GL_SCISSOR_TEST);
    endFrame();
#ifndef __EMSCRIPTEN__
    // A queued save state load also reads as not running, in the middle of the emulation.
    if (!g_system->running() && !g_system->hasPendingSaveStateLoad()) paceIdleFrame();
#endif
    // Pads init after GUI::init, so the first update() is when already-connected
    // controllers can be announced. Flush the ADDED events SDL queued at subsystem
    // init so startFrame doesn't notice them again.
    if (!m_announcedStartupControllers) {
        m_announcedStartupControllers = true;
        SDL_FlushEvents(SDL_EVENT_GAMEPAD_ADDED, SDL_EVENT_GAMEPAD_REMOVED);
        announceConnectedControllers();
    }
    startFrame();
    if (m_presentAfterHardReset) {
        m_presentAfterHardReset = false;
        g_emulator->m_gpu->presentFromGui();
        flip();
    }
    // At all times, either the emulated GPU core or the GUI have full control of the host GPU & the GL context
    // We do this by having the emulated GPU have it most of the time, then let the GUI steal it when it needs it.
    // And in the line afterwards, the GUI gives the GL context back to the emulated GPU.
    g_emulator->m_gpu->setOpenGLContext();
}

void PCSX::GUI::magicOpen(const char* pathStr) {
    std::filesystem::path path = pathStr;
    bool success = false;
    IO<File> file = new PosixFile(path);

    // Is this a save state ?
    if (SaveStates::looksLikeSaveState(file)) {
        loadSaveState(std::filesystem::absolute(path));
        return;
    }
    file->rSeek(0, SEEK_SET);

    // Is this something that looks like a binary we can load ?
    try {
        BinaryLoader::Info info;
        std::map<uint32_t, std::string> symbols;
        success = BinaryLoader::load(file, new Mem4G(), info, symbols);
        if (success) success = info.pc.has_value();
    } catch (...) {
        success = false;
    }

    if (success) {
        m_exeToLoad.set(path.u8string());
        g_system->log(LogClass::UI, "Scheduling to load %s and soft reseting.\n", path.string());
        g_system->softReset();
        return;
    }

    // Is this something that looks like a bios maybe ?
    if (file->size() == 512 * 1024) {
        // bit of a crude way to check if it's a bios, but it's good enough
        // we're assuming all bioses start with setting the timings for the
        // bios bus, which is basically these instructions:

        //     li    $t0, (19 << 16) | 0x243f
        //     sw    $t0, SBUS_DEV2_CTRL
        //     nop

        // this code translates to the following bytes:
        static constexpr uint8_t biosSignature[] = {0x13, 0x00, 0x08, 0x3c, 0x3f, 0x24, 0x08, 0x35, 0x80, 0x1f,
                                                    0x01, 0x3c, 0x10, 0x10, 0x28, 0xac, 0x00, 0x00, 0x00, 0x00};
        // we could potentially also check the rest, but I think some bioses
        // may differ there, so we'll just check the first 20 bytes for now

        uint8_t buffer[sizeof(biosSignature)];
        file->readAt(buffer, sizeof(buffer), 0);

        if (memcmp(buffer, biosSignature, sizeof(biosSignature)) == 0) {
            g_system->hardReset();
            g_system->log(LogClass::UI, "Temporary overriding bios with %s and hard resetting.\n", path.string());
            file->readAt(g_emulator->m_mem->m_bios, 512 * 1024, 0);
            return;
        }
    }

    // Maybe it's a SoundFont carrying SPU sample replacements ?
    if (file->size() >= 12) {
        uint8_t header[12];
        if (file->readAt(header, sizeof(header), 0) == ssize_t(sizeof(header)) && memcmp(header, "RIFF", 4) == 0 &&
            memcmp(header + 8, "sfbk", 4) == 0) {
            std::vector<uint8_t> data(file->size());
            if (file->readAt(data.data(), data.size(), 0) == ssize_t(data.size())) {
                unsigned skipped = 0;
                auto overlay = SPU::Overlay::fromSF2(data.data(), data.size(), &skipped);
                if (overlay && overlay->size() > 0) {
                    g_system->log(LogClass::UI,
                                  "Loaded %s as SPU sample overlay: %u replacements, %u samples skipped.\n",
                                  path.string(), unsigned(overlay->size()), skipped);
                    g_emulator->m_spu->setOverlay(std::move(overlay));
                } else {
                    g_system->log(LogClass::UI,
                                  "%s is a SoundFont with no SPU sample replacements, keeping the current overlay.\n",
                                  path.string());
                }
                return;
            }
        }
    }

    // Maybe it's a zip file to add to our list of Lua archive ?
    {
        uint32_t signature = file->readAt<uint32_t>(0);
        try {
            switch (signature) {
                case 0x02014b50:
                case 0x04034b50:
                case 0x06054b50: {
                    openArchivedDisc(path);
                    auto& archive = LuaFFI::addArchive(*g_emulator->m_lua, file);
                    if (!archive.failed()) {
                        g_system->log(LogClass::UI, "Added %s to our list of loaded archives.\n", path.string());
                        return;
                    }
                    break;
                }
            }
        } catch (...) {
        }
    }

    // Iso loader is last because its detection is the most broken at the moment.
    mountDisc(path);
}

// Where the disc is in its archive, as several can have the same name in different directories.
static std::string discLabel(const std::filesystem::path& disc) {
    auto member = PCSX::splitMemberPath(disc);
    std::string label = member ? member->name : disc.filename().generic_string();
    // ImGui has its own use for this.
    for (size_t pos; (pos = label.find("##")) != std::string::npos;) label.replace(pos, 2, "# #");
    return label;
}

void PCSX::GUI::pickDisc(std::vector<std::filesystem::path>&& discs) {
    m_discsToPickFrom = std::move(discs);
    m_pickingOver = g_emulator->m_cdrom->getIso();
}

void PCSX::GUI::drawDiscPicker() {
    if (m_discsToPickFrom.empty()) return;
    const auto title = fmt::format("{}###DiscPicker", _("Which disc?"));
    // Waits for its turn, as opening it closes what is open.
    if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) ImGui::OpenPopup("###DiscPicker");
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextUnformatted(_("There are several discs in this archive."));
    // Another disc has been opened since.
    bool done = m_pickingOver.lock() != g_emulator->m_cdrom->getIso();
    for (auto& disc : m_discsToPickFrom) {
        // Two discs can have the same label.
        ImGui::PushID(&disc);
        if (ImGui::Selectable(discLabel(disc).c_str(), false, ImGuiSelectableFlags_NoAutoClosePopups)) {
            swapDisc(disc);
            done = true;
        }
        ImGui::PopID();
    }
    ImGui::Separator();
    ImGui::TextUnformatted(_("The others are in the menu File, Discs."));
    if (ImGui::Button(_("Cancel"))) done = true;
    if (done) {
        m_discsToPickFrom.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void PCSX::GUI::drawArchivedDiscsMenu() {
    auto iso = g_emulator->m_cdrom->getIso();
    if (!iso || !iso->getFiles().inArchive()) return;
    const auto& archive = iso->getFiles().archivePath();
    // The archive can be another one with the same path each time it gets opened.
    if (m_archivedDiscsOf.lock() != iso) {
        m_archivedDiscsOf = iso;
        m_archivedDiscs.clear();
        m_archivedDiscs = ImageFiles::findDiscs(archive);
    }
    if (m_archivedDiscs.size() < 2) return;
    if (!ImGui::BeginMenu(_("Discs"))) return;
    const auto current = iso->getIsoPath();
    for (auto& disc : m_archivedDiscs) {
        const bool inDrive = disc == current;
        ImGui::PushID(&disc);
        if (ImGui::MenuItem(discLabel(disc).c_str(), nullptr, inDrive) && !inDrive) {
            swapDisc(disc);
        }
        ImGui::PopID();
    }
    ImGui::EndMenu();
}
