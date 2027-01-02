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

#pragma once

#include <GL/gl3w.h>
#include <stdarg.h>

#include <algorithm>
#include <functional>
#include <magic_enum/magic_enum_all.hpp>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/system.h"
#include "core/ui.h"
#include "fmt/printf.h"
#include "gui/fonts.h"
#include "gui/notifiers.h"
#include "gui/offscreen-buffers.h"
#include "gui/widgets/about.h"
#include "gui/widgets/alloc_tracker.h"
#include "gui/widgets/assembly.h"
#include "gui/widgets/breakpoints.h"
#include "gui/widgets/call_profiler.h"
#include "gui/widgets/callstacks.h"
#include "gui/widgets/cdrom-viewer.h"
#include "gui/widgets/console.h"
#include "gui/widgets/cputrace.h"
#include "gui/widgets/dalos.h"
#include "gui/widgets/dynarec_disassembly.h"
#include "gui/widgets/emulation-config.h"
#include "gui/widgets/events.h"
#include "gui/widgets/filedialog.h"
#include "gui/widgets/free-camera.h"
#include "gui/widgets/gpudump.h"
#include "gui/widgets/gpulogger.h"
#include "gui/widgets/handlers.h"
#include "gui/widgets/heap_viewer.h"
#include "gui/widgets/hwevents.h"
#include "gui/widgets/hwregs.h"
#include "gui/widgets/interrupts-scaler.h"
#include "gui/widgets/isobrowser.h"
#include "gui/widgets/kernellog.h"
#include "gui/widgets/log.h"
#include "gui/widgets/luaeditor.h"
#include "gui/widgets/luainspector.h"
#include "gui/widgets/memcard_manager.h"
#include "gui/widgets/msan_viewer.h"
#include "gui/widgets/named_savestates.h"
#include "gui/widgets/network.h"
#include "gui/widgets/patches.h"
#include "gui/widgets/pio-cart.h"
#include "gui/widgets/pocketstation.h"
#include "gui/widgets/ram-viewer.h"
#include "gui/widgets/registers.h"
#include "gui/widgets/savestate_thumbnail.h"
#include "gui/widgets/scope_profiler.h"
#include "gui/widgets/shader-editor.h"
#include "gui/widgets/sio1.h"
#include "gui/widgets/spulogger.h"
#include "gui/widgets/spusamples.h"
#include "gui/widgets/vram-viewer.h"
#include "imgui.h"
#include "imgui_md/imgui_md.h"
#include "imgui_memory_editor/imgui_memory_editor.h"
#include "support/eventbus.h"
#include "support/settings.h"
#include "support/version.h"
#include "widgets/memory_observer.h"
#include "widgets/typed_debugger.h"
#include "widgets/ui-config.h"
#include "widgets/updater.h"
#include "widgets/uvfiles.h"

#if defined(__APPLE__)
#define GL_SHADER_VERSION "#version 410\n"
#else
#define GL_SHADER_VERSION "#version 300 es\n"
#endif

struct SDL_Window;
struct SDL_GLContextState;
typedef SDL_GLContextState *SDL_GLContext;
struct ImGuiDockNode;
struct ImGuiViewport;
namespace tvg {
struct GlCanvas;
struct Scene;
}  // namespace tvg

namespace PCSX {

class GUI;
extern GUI *g_gui;

enum class LogClass : unsigned;

class GUI final : public UI {
    friend class Widgets::UIConfig;

    typedef Setting<bool, TYPESTRING("Fullscreen"), false> Fullscreen;
    typedef Setting<bool, TYPESTRING("FullWindowRender"), true> FullWindowRender;
    typedef Setting<bool, TYPESTRING("ShowMenu")> ShowMenu;
    typedef Setting<bool, TYPESTRING("ShowLog")> ShowLog;
    typedef Setting<bool, TYPESTRING("ShowLuaConsole")> ShowLuaConsole;
    typedef Setting<bool, TYPESTRING("ShowLuaInspector")> ShowLuaInspector;
    typedef Setting<bool, TYPESTRING("ShowLuaEditor")> ShowLuaEditor;
    typedef Setting<bool, TYPESTRING("ShowMainVRAMViewer")> ShowMainVRAMViewer;
    typedef Setting<bool, TYPESTRING("ShowCLUTVRAMViewer")> ShowCLUTVRAMViewer;
    typedef Setting<bool, TYPESTRING("ShowVRAMViewer1")> ShowVRAMViewer1;
    typedef Setting<bool, TYPESTRING("ShowVRAMViewer2")> ShowVRAMViewer2;
    typedef Setting<bool, TYPESTRING("ShowVRAMViewer3")> ShowVRAMViewer3;
    typedef Setting<bool, TYPESTRING("ShowVRAMViewer4")> ShowVRAMViewer4;
    typedef Setting<bool, TYPESTRING("ShowMemoryObserver")> ShowMemoryObserver;
    typedef Setting<bool, TYPESTRING("ShowTypedDebugger")> ShowTypedDebugger;
    typedef Setting<bool, TYPESTRING("ShowPatches")> ShowPatches;
    typedef Setting<bool, TYPESTRING("ShowMemcardManager")> ShowMemcardManager;
    typedef Setting<bool, TYPESTRING("ShowRegisters")> ShowRegisters;
    typedef Setting<bool, TYPESTRING("ShowAssembly")> ShowAssembly;
    typedef Setting<bool, TYPESTRING("ShowDisassembly")> ShowDisassembly;
    typedef Setting<bool, TYPESTRING("ShowCpuTrace")> ShowCpuTrace;
    typedef Setting<bool, TYPESTRING("ShowHWEvents")> ShowHWEvents;
    typedef Setting<bool, TYPESTRING("ShowBreakpoints")> ShowBreakpoints;
    typedef Setting<bool, TYPESTRING("ShowNamedSaveStates")> ShowNamedSaveStates;
    typedef Setting<bool, TYPESTRING("ShowEvents")> ShowEvents;
    typedef Setting<bool, TYPESTRING("ShowHandlers")> ShowHandlers;
    typedef Setting<bool, TYPESTRING("ShowKernelLog")> ShowKernelLog;
    typedef Setting<bool, TYPESTRING("ShowCallstacks")> ShowCallstacks;
    typedef Setting<bool, TYPESTRING("ShowCallProfiler")> ShowCallProfiler;
    typedef Setting<bool, TYPESTRING("ShowSIO1")> ShowSIO1;
    typedef Setting<bool, TYPESTRING("ShowNetwork")> ShowNetwork;
    typedef Setting<bool, TYPESTRING("ShowIsoBrowser")> ShowIsoBrowser;
    typedef Setting<bool, TYPESTRING("ShowDalos")> ShowDalos;
    typedef Setting<bool, TYPESTRING("ShowGPULogger")> ShowGPULogger;
    typedef Setting<bool, TYPESTRING("ShowGPUDump")> ShowGPUDump;
    typedef Setting<bool, TYPESTRING("ShowSPULogger")> ShowSPULogger;
    typedef Setting<bool, TYPESTRING("SPULoggerEnabled")> SPULoggerEnabled;
    typedef Setting<bool, TYPESTRING("ShowSPUSamples")> ShowSPUSamples;
    typedef Setting<bool, TYPESTRING("ShowRAMViewer")> ShowRAMViewer;
    typedef Setting<bool, TYPESTRING("ShowCDRomViewer")> ShowCDRomViewer;
    typedef Setting<bool, TYPESTRING("ShowHeapViewer")> ShowHeapViewer;
    typedef Setting<bool, TYPESTRING("ShowScopeProfiler")> ShowScopeProfiler;
    typedef Setting<bool, TYPESTRING("ShowPocketStationLCD")> ShowPocketStationLCD;
    typedef Setting<bool, TYPESTRING("ShowAllocTracker")> ShowAllocTracker;
    typedef Setting<bool, TYPESTRING("ShowHWRegs")> ShowHWRegs;
    typedef Setting<bool, TYPESTRING("ShowMsanViewer")> ShowMsanViewer;
    typedef Setting<bool, TYPESTRING("ShowEmulationConfig")> ShowEmulationConfig;
    typedef Setting<bool, TYPESTRING("ShowUIConfig")> ShowUIConfig;
    typedef Setting<bool, TYPESTRING("ShowSystemConfig")> ShowSystemConfig;
    typedef Setting<bool, TYPESTRING("ShowInterruptsScaler")> ShowInterruptsScaler;
    typedef Setting<bool, TYPESTRING("ShowFreeCamera")> ShowFreeCamera;
    typedef Setting<bool, TYPESTRING("ShowUvFiles")> ShowUvFiles;
    typedef Setting<bool, TYPESTRING("ShowAbout")> ShowAbout;
    typedef Setting<bool, TYPESTRING("ShowImGuiDemo")> ShowImGuiDemo;
    typedef Setting<bool, TYPESTRING("ShowImPlotDemo")> ShowImPlotDemo;
    typedef Setting<bool, TYPESTRING("ShowOutputShaderEditor")> ShowOutputShaderEditor;
    typedef Setting<bool, TYPESTRING("ShowOffscreenShaderEditor")> ShowOffscreenShaderEditor;
    typedef Setting<bool, TYPESTRING("ShowPadsConfig")> ShowPadsConfig;
    typedef Setting<bool, TYPESTRING("ShowGPUConfig")> ShowGPUConfig;
    typedef Setting<bool, TYPESTRING("ShowGPUDebug")> ShowGPUDebug;
    typedef Setting<bool, TYPESTRING("ShowSPUConfig")> ShowSPUConfig;
    typedef Setting<bool, TYPESTRING("ShowSPUDebug")> ShowSPUDebug;
    typedef Setting<bool, TYPESTRING("ShowSPUScopes")> ShowSPUScopes;
    typedef Setting<int, TYPESTRING("WindowPosX"), 0> WindowPosX;
    typedef Setting<int, TYPESTRING("WindowPosY"), 0> WindowPosY;
    typedef Setting<int, TYPESTRING("WindowSizeX"), 1280> WindowSizeX;
    typedef Setting<int, TYPESTRING("WindowSizeY"), 800> WindowSizeY;
    typedef Setting<bool, TYPESTRING("WindowMaximized"), false> WindowMaximized;
    typedef SettingString<TYPESTRING("WindowTitle"), TYPESTRING("PCSX-Redux")> WindowTitle;
    typedef SettingPath<TYPESTRING("WindowIcon")> WindowIcon;
    typedef Setting<int, TYPESTRING("IdleSwapInterval"), 1> IdleSwapInterval;
    typedef Setting<int, TYPESTRING("MainFontSize"), 16> MainFontSize;
    typedef Setting<int, TYPESTRING("MonoFontSize"), 16> MonoFontSize;
    typedef Setting<int, TYPESTRING("GUITheme"), 0> GUITheme;
    typedef Setting<bool, TYPESTRING("AllowMouseCaptureToggle"), false> AllowMouseCaptureToggle;
    typedef Setting<bool, TYPESTRING("RawMouseMotion"), false> EnableRawMouseMotion;
    typedef Setting<bool, TYPESTRING("WidescreenRatio"), false> WidescreenRatio;
    typedef Setting<bool, TYPESTRING("ShowPIOCartConfig"), false> ShowPIOCartConfig;
    typedef Setting<bool, TYPESTRING("ShowMemoryEditor1")> ShowMemoryEditor1;
    typedef Setting<bool, TYPESTRING("ShowMemoryEditor2")> ShowMemoryEditor2;
    typedef Setting<bool, TYPESTRING("ShowMemoryEditor3")> ShowMemoryEditor3;
    typedef Setting<bool, TYPESTRING("ShowMemoryEditor4")> ShowMemoryEditor4;
    typedef Setting<bool, TYPESTRING("ShowMemoryEditor5")> ShowMemoryEditor5;
    typedef Setting<bool, TYPESTRING("ShowMemoryEditor6")> ShowMemoryEditor6;
    typedef Setting<bool, TYPESTRING("ShowMemoryEditor7")> ShowMemoryEditor7;
    typedef Setting<bool, TYPESTRING("ShowMemoryEditor8")> ShowMemoryEditor8;
    typedef Setting<bool, TYPESTRING("ShowParallelPortEditor")> ShowParallelPortEditor;
    typedef Setting<bool, TYPESTRING("ShowScratchpadEditor")> ShowScratchpadEditor;
    typedef Setting<bool, TYPESTRING("ShowHWRegsEditor")> ShowHWRegsEditor;
    typedef Setting<bool, TYPESTRING("ShowBiosEditor")> ShowBiosEditor;
    typedef Setting<bool, TYPESTRING("ShowVRAMEditor")> ShowVRAMEditor;
    typedef Setting<bool, TYPESTRING("ShowSPURAMEditor")> ShowSPURAMEditor;
    typedef Setting<size_t, TYPESTRING("MemoryEditor1Addr"), 0> MemoryEditor1Addr;
    typedef Setting<size_t, TYPESTRING("MemoryEditor2Addr"), 0> MemoryEditor2Addr;
    typedef Setting<size_t, TYPESTRING("MemoryEditor3Addr"), 0> MemoryEditor3Addr;
    typedef Setting<size_t, TYPESTRING("MemoryEditor4Addr"), 0> MemoryEditor4Addr;
    typedef Setting<size_t, TYPESTRING("MemoryEditor5Addr"), 0> MemoryEditor5Addr;
    typedef Setting<size_t, TYPESTRING("MemoryEditor6Addr"), 0> MemoryEditor6Addr;
    typedef Setting<size_t, TYPESTRING("MemoryEditor7Addr"), 0> MemoryEditor7Addr;
    typedef Setting<size_t, TYPESTRING("MemoryEditor8Addr"), 0> MemoryEditor8Addr;
    typedef Setting<size_t, TYPESTRING("ParallelPortEditorAddr"), 0> ParallelPortEditorAddr;
    typedef Setting<size_t, TYPESTRING("ScratchpadEditorAddr"), 0> ScratchpadEditorAddr;
    typedef Setting<size_t, TYPESTRING("HWRegsEditorAddr"), 0> HWRegsEditorAddr;
    typedef Setting<size_t, TYPESTRING("BiosEditorAddr"), 0> BiosEditorAddr;
    typedef Setting<size_t, TYPESTRING("VRAMEditorAddr"), 0> VRAMEditorAddr;
    typedef Setting<size_t, TYPESTRING("SPURAMEditorAddr"), 0> SPURAMEditorAddr;
    // What the widgets' own menus and checkboxes choose. Each widget declares its options, and the group
    // named after it holds them, as gui.Views.<widget>.<option>.
    typedef SettingNested<TYPESTRING("Registers"), Widgets::Registers::ViewSettings> RegistersView;
    typedef SettingNested<TYPESTRING("RAMViewer"), Widgets::RAMViewer::ViewSettings> RAMViewerView;
    typedef SettingNested<TYPESTRING("Log"), Widgets::Log::ViewSettings> LogView;
    typedef SettingNested<TYPESTRING("MainVRAMViewer"), Widgets::VRAMViewer::ViewSettings> MainVRAMViewerView;
    typedef SettingNested<TYPESTRING("CLUTVRAMViewer"), Widgets::VRAMViewer::ViewSettings> CLUTVRAMViewerView;
    typedef SettingNested<TYPESTRING("VRAMViewer1"), Widgets::VRAMViewer::ViewSettings> VRAMViewer1View;
    typedef SettingNested<TYPESTRING("VRAMViewer2"), Widgets::VRAMViewer::ViewSettings> VRAMViewer2View;
    typedef SettingNested<TYPESTRING("VRAMViewer3"), Widgets::VRAMViewer::ViewSettings> VRAMViewer3View;
    typedef SettingNested<TYPESTRING("VRAMViewer4"), Widgets::VRAMViewer::ViewSettings> VRAMViewer4View;
    typedef SettingNested<TYPESTRING("CDRomViewer"), Widgets::CDRomViewer::ViewSettings> CDRomViewerView;
    typedef SettingNested<TYPESTRING("MemoryObserver"), Widgets::MemoryObserver::ViewSettings> MemoryObserverView;
    typedef SettingNested<TYPESTRING("TypedDebugger"), Widgets::TypedDebugger::ViewSettings> TypedDebuggerView;
    typedef SettingNested<TYPESTRING("MemcardManager"), Widgets::MemcardManager::ViewSettings> MemcardManagerView;
    typedef SettingNested<TYPESTRING("Assembly"), Widgets::Assembly::ViewSettings> AssemblyView;
    typedef SettingNested<TYPESTRING("Disassembly"), Widgets::Disassembly::ViewSettings> DisassemblyView;
    typedef SettingNested<TYPESTRING("IsoBrowser"), Widgets::IsoBrowser::ViewSettings> IsoBrowserView;
    typedef SettingNested<TYPESTRING("LuaConsole"), Widgets::Console::ViewSettings> LuaConsoleView;
    typedef SettingNested<TYPESTRING("LuaInspector"), Widgets::LuaInspector::ViewSettings> LuaInspectorView;
    typedef SettingNested<TYPESTRING("LuaEditor"), Widgets::LuaEditor::ViewSettings> LuaEditorView;
    typedef SettingNested<TYPESTRING("SPULogger"), Widgets::SPULogger::ViewSettings> SPULoggerView;
    typedef SettingNested<TYPESTRING("ScopeProfiler"), Widgets::ScopeProfiler::ViewSettings> ScopeProfilerView;
    typedef SettingNested<TYPESTRING("MsanViewer"), Widgets::MsanViewer::ViewSettings> MsanViewerView;
    typedef SettingNested<TYPESTRING("OutputShaderEditor"), Widgets::ShaderEditor::ViewSettings> OutputShaderEditorView;
    typedef SettingNested<TYPESTRING("OffscreenShaderEditor"), Widgets::ShaderEditor::ViewSettings>
        OffscreenShaderEditorView;
    struct MemoryEditorOptions {
        typedef Setting<int, TYPESTRING("Columns"), 16> Columns;
        typedef Setting<bool, TYPESTRING("DataPreview"), true> DataPreview;
        typedef Setting<bool, TYPESTRING("HexII"), false> HexII;
        typedef Setting<bool, TYPESTRING("Ascii"), true> Ascii;
        typedef Setting<bool, TYPESTRING("GreyOutZeroes"), true> GreyOutZeroes;
        typedef Setting<bool, TYPESTRING("UpperCase"), false> UpperCase;
        typedef Settings<Columns, DataPreview, HexII, Ascii, GreyOutZeroes, UpperCase> ViewSettings;
    };
    typedef SettingNested<TYPESTRING("MemoryEditor1"), MemoryEditorOptions::ViewSettings> MemoryEditor1View;
    typedef SettingNested<TYPESTRING("MemoryEditor2"), MemoryEditorOptions::ViewSettings> MemoryEditor2View;
    typedef SettingNested<TYPESTRING("MemoryEditor3"), MemoryEditorOptions::ViewSettings> MemoryEditor3View;
    typedef SettingNested<TYPESTRING("MemoryEditor4"), MemoryEditorOptions::ViewSettings> MemoryEditor4View;
    typedef SettingNested<TYPESTRING("MemoryEditor5"), MemoryEditorOptions::ViewSettings> MemoryEditor5View;
    typedef SettingNested<TYPESTRING("MemoryEditor6"), MemoryEditorOptions::ViewSettings> MemoryEditor6View;
    typedef SettingNested<TYPESTRING("MemoryEditor7"), MemoryEditorOptions::ViewSettings> MemoryEditor7View;
    typedef SettingNested<TYPESTRING("MemoryEditor8"), MemoryEditorOptions::ViewSettings> MemoryEditor8View;
    typedef SettingNested<TYPESTRING("ParallelPortEditor"), MemoryEditorOptions::ViewSettings> ParallelPortEditorView;
    typedef SettingNested<TYPESTRING("ScratchpadEditor"), MemoryEditorOptions::ViewSettings> ScratchpadEditorView;
    typedef SettingNested<TYPESTRING("HWRegsEditor"), MemoryEditorOptions::ViewSettings> HWRegsEditorView;
    typedef SettingNested<TYPESTRING("BiosEditor"), MemoryEditorOptions::ViewSettings> BiosEditorView;
    typedef SettingNested<TYPESTRING("VRAMEditor"), MemoryEditorOptions::ViewSettings> VRAMEditorView;
    typedef SettingNested<TYPESTRING("SPURAMEditor"), MemoryEditorOptions::ViewSettings> SPURAMEditorView;
    typedef SettingNested<
        TYPESTRING("Views"),
        Settings<RegistersView, RAMViewerView, LogView, MainVRAMViewerView, CLUTVRAMViewerView, VRAMViewer1View,
                 VRAMViewer2View, VRAMViewer3View, VRAMViewer4View, CDRomViewerView, MemoryObserverView,
                 TypedDebuggerView, MemcardManagerView, AssemblyView, DisassemblyView, IsoBrowserView, LuaConsoleView,
                 LuaInspectorView, LuaEditorView, SPULoggerView, ScopeProfilerView, MsanViewerView,
                 OutputShaderEditorView, OffscreenShaderEditorView, MemoryEditor1View, MemoryEditor2View,
                 MemoryEditor3View, MemoryEditor4View, MemoryEditor5View, MemoryEditor6View, MemoryEditor7View,
                 MemoryEditor8View, ParallelPortEditorView, ScratchpadEditorView, HWRegsEditorView, BiosEditorView,
                 VRAMEditorView, SPURAMEditorView>>
        Views;
    Settings<Fullscreen, FullWindowRender, ShowMenu, ShowLog, WindowPosX, WindowPosY, WindowSizeX, WindowSizeY,
             WindowMaximized, IdleSwapInterval, ShowLuaConsole, ShowLuaInspector, ShowLuaEditor, ShowMainVRAMViewer,
             ShowCLUTVRAMViewer, ShowVRAMViewer1, ShowVRAMViewer2, ShowVRAMViewer3, ShowVRAMViewer4, ShowMemoryObserver,
             ShowTypedDebugger, ShowPatches, ShowMemcardManager, ShowRegisters, ShowAssembly, ShowDisassembly,
             ShowCpuTrace, ShowHWEvents, ShowBreakpoints, ShowNamedSaveStates, ShowEvents, ShowHandlers, ShowKernelLog,
             ShowCallstacks, ShowSIO1, ShowNetwork, ShowIsoBrowser, ShowGPULogger, ShowGPUDump, ShowRAMViewer,
             ShowCDRomViewer, ShowHeapViewer, ShowScopeProfiler, ShowPocketStationLCD, ShowAllocTracker, ShowHWRegs,
             MainFontSize, MonoFontSize, GUITheme, AllowMouseCaptureToggle, EnableRawMouseMotion, WidescreenRatio,
             ShowPIOCartConfig, ShowMemoryEditor1, ShowMemoryEditor2, ShowMemoryEditor3, ShowMemoryEditor4,
             ShowMemoryEditor5, ShowMemoryEditor6, ShowMemoryEditor7, ShowMemoryEditor8, ShowParallelPortEditor,
             ShowScratchpadEditor, ShowHWRegsEditor, ShowBiosEditor, ShowVRAMEditor, MemoryEditor1Addr,
             MemoryEditor2Addr, MemoryEditor3Addr, MemoryEditor4Addr, MemoryEditor5Addr, MemoryEditor6Addr,
             MemoryEditor7Addr, MemoryEditor8Addr, ParallelPortEditorAddr, ScratchpadEditorAddr, HWRegsEditorAddr,
             BiosEditorAddr, VRAMEditorAddr, ShowSPURAMEditor, SPURAMEditorAddr, ShowSPULogger, SPULoggerEnabled,
             ShowSPUSamples, ShowDalos, ShowMsanViewer, WindowTitle, WindowIcon, ShowCallProfiler, ShowEmulationConfig,
             ShowUIConfig, ShowSystemConfig, ShowInterruptsScaler, ShowFreeCamera, ShowUvFiles, ShowAbout,
             ShowImGuiDemo, ShowImPlotDemo, ShowOutputShaderEditor, ShowOffscreenShaderEditor, ShowPadsConfig,
             ShowGPUConfig, ShowGPUDebug, ShowSPUConfig, ShowSPUDebug, ShowSPUScopes, Views>
        settings;
    template <typename View>
    View &view() {
        return settings.get<Views>().get<View>();
    }

    // imgui can't handle more than one "instance", so...
    void (*m_onChangedViewportOldCallback)(ImGuiViewport *viewport) = nullptr;
    void (*m_destroyWindowOldCallback)(ImGuiViewport *viewport) = nullptr;
    void glErrorCallback(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *message);
    bool m_onlyLogGLErrors = false;
    std::vector<std::string> m_glErrors;

  public:
    struct MarkDown : public imgui_md {
        static void newFrame() { m_id = 0; }
        MarkDown(GUI *gui);
        MarkDown(GUI *gui, std::map<std::string_view, std::function<void()>> &&customURLs);
        int print(const std::string_view text);
        void open_url() const override;
        bool get_image(image_info &nfo) const override;
        void BLOCK_CODE(const MD_BLOCK_CODE_DETAIL *d, bool e);
        void SPAN_CODE(bool e) override;

      private:
        std::map<std::string_view, std::function<void()>> m_customURLs;
        GUI *m_gui;
        static unsigned m_id;
    };
    static void openUrl(std::string_view url);
    // Sets what gets called when ImGui reports a misuse of its API, and returns what was there.
    typedef std::function<void(const char *)> ImguiUserErrorHandler;
    static ImguiUserErrorHandler setImguiUserErrorHandler(ImguiUserErrorHandler &&handler);
    void setOnlyLogGLErrors(bool value) { m_onlyLogGLErrors = value; }
    class ScopedOnlyLog {
      public:
        ScopedOnlyLog(GUI *gui) : m_gui(gui), m_previous(gui->m_onlyLogGLErrors) { gui->setOnlyLogGLErrors(true); }
        ~ScopedOnlyLog() { m_gui->setOnlyLogGLErrors(m_previous); }

      private:
        GUI *m_gui = nullptr;
        const bool m_previous;
    };
    std::vector<std::string> getGLerrors() { return std::move(m_glErrors); }
    GUI(std::vector<std::string> &favorites);
    ~GUI() {
        assert(g_gui == this);
        g_gui = nullptr;
    }
    void init(std::function<void()> applyArguments) override;
    void setLua(Lua L);
    void close();
    void update(bool vsync = false);
    void flip() { m_offscreenBuffers.flip(); }
    void setViewport();
    void setFullscreen(bool fullscreen);
    void setRawMouseMotion();
    // How far the mouse moved this frame, without the window's edges getting in the way of a captured mouse.
    ImVec2 getMouseMotion();
    // Whether the mouse is over the picture's window, and where it is on the picture: 0 to 1 from left to right and
    // from top to bottom, or outside of that.
    bool isMouseOverOutput() const { return m_mouseOverOutput; }
    ImVec2 getMouseOnPicture() const;
    // For a frame of the emulation that comes without an update(): it must not see motion again that was read.
    void spendMouseMotion() { m_mouseMotionSpent = m_mouseMotionRead; }
    bool addLog(LogClass logClass, const std::string &msg) {
        return m_log.addLog(magic_enum::enum_integer(logClass), msg);
    }
    void addLuaLog(const std::string &msg, bool error) {
        if (error) {
            m_luaConsole.addError(msg);
        } else {
            m_luaConsole.addLog(msg);
        }
    }
    void addNotification(const std::string &notification) { m_notifier.notify(notification); }

    using NoticeKind = PCSX::NoticeKind;
    void addNotice(const std::string &notice, NoticeKind kind) { m_passiveNotifier.notify(notice, kind); }

    void magicOpen(const char *path);

    static const char *glErrorToString(GLenum error) {
        static const std::map<GLenum, const char *> glErrorMap = {
            {GL_NO_ERROR, "GL_NO_ERROR"},
            {GL_INVALID_ENUM, "GL_INVALID_ENUM"},
            {GL_INVALID_VALUE, "GL_INVALID_VALUE"},
            {GL_INVALID_OPERATION, "GL_INVALID_OPERATION"},
            {GL_INVALID_FRAMEBUFFER_OPERATION, "GL_INVALID_FRAMEBUFFER_OPERATION"},
            {GL_OUT_OF_MEMORY, "GL_OUT_OF_MEMORY"},
            {GL_STACK_UNDERFLOW, "GL_STACK_UNDERFLOW"},
            {GL_STACK_OVERFLOW, "GL_STACK_OVERFLOW"},
        };
        auto f = glErrorMap.find(error);
        if (f == glErrorMap.end()) return "Unknown error";
        return f->second;
    }

    void saveCfg();
    // Back to the size the window has by default.
    void resetWindowSize();
    bool isMenuShown() const { return m_showMenu; }
    // What Esc does.
    void toggleMenu();

  private:
    void centreWindow();
    void resetSettings();
    bool m_settingsNuked = false;
    bool m_showResetSettings = false;

    void startFrame();
    void endFrame();
    void notifyControllerHotplug(bool connected, const char *name, int port);
    void announceConnectedControllers();
    bool drawMainMenuBar(ImGuiContext *context, ImGuiID dockspaceId, bool &showOpenIsoFileDialog,
                         bool &showOpenBinaryDialog, bool &showOpenArchiveDialog);
    void drawResetSettingsModal();
    void drawOutputWindow(ImGuiContext *context, ImGuiID dockspaceId, ImGuiDockNode *dockspaceNode, int w, int h,
                          float renderRatio);
    void initMemoryEditors();
    void drawMemoryEditors();

  public:
    const ImVec2 &getRenderSize() { return m_renderSize; }
    void aboutFFmpegTab();

  private:
    SDL_Window *m_window = nullptr;
    ImVec2 m_capturedMotion;
    bool m_mouseMotionRead = false, m_mouseMotionSpent = false;
    bool m_captureChordHeld = false;
    std::vector<std::string> m_droppedFiles;
    bool m_dropping = false;
    void openDroppedFiles();
    bool m_screenSaverBlocked = false;
    uint64_t m_screenSaverTime = 0;
    void updateScreenSaver();
    SDL_GLContext m_glContext = nullptr;
    bool m_hasCoreProfile = false;
    int &m_windowPosX = settings.get<WindowPosX>().value;
    int &m_windowPosY = settings.get<WindowPosY>().value;
    int &m_windowSizeX = settings.get<WindowSizeX>().value;
    int &m_windowSizeY = settings.get<WindowSizeY>().value;
    bool &m_windowMaximized = settings.get<WindowMaximized>().value;
    GLuint m_VRAMTexture = 0;
    struct TvgViewport {
        tvg::GlCanvas *canvas = nullptr;
        tvg::Scene *root = nullptr;
        tvg::Scene *transient = nullptr;
        void *glContext = nullptr;
        int width = 0;
        int height = 0;
    };
    std::map<unsigned, TvgViewport> m_tvgViewports;
    bool m_tvgInitialized = false;
    TvgViewport *getTvgViewport(unsigned viewportId);
    void renderTvgViewport(ImGuiViewport *viewport, SDL_Window *window);
    void destroyTvgViewport(unsigned viewportId, SDL_Window *window);

    OffscreenBuffers m_offscreenBuffers;

    ImVec4 m_backgroundColor = ImColor(114, 144, 154);
    ImVec2 m_framebufferSize = ImVec2(1, 1);  // Size of the SDL window framebuffer (in pixels)
    ImVec2 m_renderSize = ImVec2(1, 1);
    ImVec2 m_outputWindowSize = ImVec2(1, 1);

    bool &m_fullscreen = {settings.get<Fullscreen>().value};

    bool &m_fullWindowRender = {settings.get<FullWindowRender>().value};
    bool &m_showMenu = {settings.get<ShowMenu>().value};
    int &m_idleSwapInterval = {settings.get<IdleSwapInterval>().value};
    // Sleeps out an idle frame that the swap interval should have held back and didn't: drivers can
    // be set to ignore it.
    void paceIdleFrame();
    uint64_t m_lastIdleFrame = 0;
    bool m_showThemes = false;
    bool &m_showDemo = {settings.get<ShowImGuiDemo>().value};
    bool &m_showImPlotDemo = {settings.get<ShowImPlotDemo>().value};
    bool &m_showHandles = {settings.get<ShowUvFiles>().value};
    Widgets::UvFiles m_uvFiles = {m_showHandles};
    bool &m_showAbout = {settings.get<ShowAbout>().value};
    bool &m_showInterruptsScaler = {settings.get<ShowInterruptsScaler>().value};
    Widgets::InterruptsScaler m_interruptsScaler = {m_showInterruptsScaler};
    bool &m_showFreeCamera = {settings.get<ShowFreeCamera>().value};
    Widgets::FreeCamera m_freeCamera = {m_showFreeCamera};
    bool m_turboEnabled = false;
    bool m_outputWindowFocused = false;
    bool m_mouseOverOutput = false;
    ImVec2 m_picturePos = ImVec2(0, 0);
    ImVec2 m_pictureSize = ImVec2(1, 1);
    Widgets::Log m_log = {settings.get<ShowLog>().value, view<LogView>()};
    struct MemoryEditorWrapper {
        MemoryEditorWrapper(GUI *gui, bool &show, size_t &offsetAddr, MemoryEditorOptions::ViewSettings &view,
                            size_t baseAddr = 0x0000)
            : m_show(show), m_offsetAddr(offsetAddr), m_view(view), m_baseAddr(baseAddr) {
            editor.PushMonoFont = [gui]() { gui->useMonoFont(); };
        }
        bool &m_show;
        size_t &m_offsetAddr;
        MemoryEditorOptions::ViewSettings &m_view;
        const size_t m_baseAddr;
        MemoryEditor editor{m_show, m_baseAddr, m_offsetAddr};
        std::function<const char *()> title;

        void MenuItem() { ImGui::MenuItem(title(), nullptr, &m_show); }
        // The editor keeps its options in its own fields, so they're copied from the settings and back.
        void drawWindow(size_t size) {
            typedef MemoryEditorOptions O;
            editor.Cols = std::clamp(m_view.get<O::Columns>().value, 4, 32);
            editor.OptShowDataPreview = m_view.get<O::DataPreview>();
            editor.OptShowHexII = m_view.get<O::HexII>();
            editor.OptShowAscii = m_view.get<O::Ascii>();
            editor.OptGreyOutZeroes = m_view.get<O::GreyOutZeroes>();
            editor.OptUpperCaseHex = m_view.get<O::UpperCase>();
            editor.DrawWindow(title(), size);
            m_view.get<O::Columns>() = editor.Cols;
            m_view.get<O::DataPreview>() = editor.OptShowDataPreview;
            m_view.get<O::HexII>() = editor.OptShowHexII;
            m_view.get<O::Ascii>() = editor.OptShowAscii;
            m_view.get<O::GreyOutZeroes>() = editor.OptGreyOutZeroes;
            m_view.get<O::UpperCase>() = editor.OptUpperCaseHex;
        }
        void draw(void *mem, size_t size) {
            editor.ReadFn = [mem](size_t off) -> ImU8 { return ((ImU8 *)mem)[off]; };
            editor.WriteFn = [mem](size_t off, ImU8 d) { ((ImU8 *)mem)[off] = d; };
            editor.Cache.BulkReadFn = [mem](void *dest, size_t off, size_t len) {
                memcpy(dest, (ImU8 *)mem + off, len);
            };
            drawWindow(size);
        }
        void draw(IO<File> file, size_t size) {
            IO<File> sub(new SubFile(file, m_baseAddr, size, FileOps::READWRITE));
            editor.ReadFn = [sub](size_t off) mutable -> ImU8 {
                ImU8 b;
                sub->readAt(&b, 1, off);
                return b;
            };
            editor.WriteFn = [sub](size_t off, ImU8 d) mutable { sub->writeAt(&d, 1, off); };
            editor.Cache.BulkReadFn = [sub](void *dest, size_t off, size_t len) mutable {
                sub->readAt(dest, len, off);
            };
            drawWindow(size);
        }
    };
    std::string m_stringHolder;
    const size_t wramBaseAddr = 0x80000000;
    MemoryEditorWrapper m_mainMemEditors[8] = {
        {this, settings.get<ShowMemoryEditor1>().value, settings.get<MemoryEditor1Addr>().value,
         view<MemoryEditor1View>(), wramBaseAddr},
        {this, settings.get<ShowMemoryEditor2>().value, settings.get<MemoryEditor2Addr>().value,
         view<MemoryEditor2View>(), wramBaseAddr},
        {this, settings.get<ShowMemoryEditor3>().value, settings.get<MemoryEditor3Addr>().value,
         view<MemoryEditor3View>(), wramBaseAddr},
        {this, settings.get<ShowMemoryEditor4>().value, settings.get<MemoryEditor4Addr>().value,
         view<MemoryEditor4View>(), wramBaseAddr},
        {this, settings.get<ShowMemoryEditor5>().value, settings.get<MemoryEditor5Addr>().value,
         view<MemoryEditor5View>(), wramBaseAddr},
        {this, settings.get<ShowMemoryEditor6>().value, settings.get<MemoryEditor6Addr>().value,
         view<MemoryEditor6View>(), wramBaseAddr},
        {this, settings.get<ShowMemoryEditor7>().value, settings.get<MemoryEditor7Addr>().value,
         view<MemoryEditor7View>(), wramBaseAddr},
        {this, settings.get<ShowMemoryEditor8>().value, settings.get<MemoryEditor8Addr>().value,
         view<MemoryEditor8View>(), wramBaseAddr},
    };
    MemoryEditorWrapper m_parallelPortEditor = {this, settings.get<ShowParallelPortEditor>().value,
                                                settings.get<ParallelPortEditorAddr>().value,
                                                view<ParallelPortEditorView>(), 0x1f000000};
    MemoryEditorWrapper m_scratchPadEditor = {this, settings.get<ShowScratchpadEditor>().value,
                                              settings.get<ScratchpadEditorAddr>().value, view<ScratchpadEditorView>(),
                                              0x1f800000};
    MemoryEditorWrapper m_hwrEditor = {this, settings.get<ShowHWRegsEditor>().value,
                                       settings.get<HWRegsEditorAddr>().value, view<HWRegsEditorView>(), 0x1f801000};
    MemoryEditorWrapper m_biosEditor = {this, settings.get<ShowBiosEditor>().value,
                                        settings.get<BiosEditorAddr>().value, view<BiosEditorView>(), 0xbfc00000};
    MemoryEditorWrapper m_vramEditor = {this, settings.get<ShowVRAMEditor>().value,
                                        settings.get<VRAMEditorAddr>().value, view<VRAMEditorView>()};
    MemoryEditorWrapper m_spuRamEditor = {this, settings.get<ShowSPURAMEditor>().value,
                                          settings.get<SPURAMEditorAddr>().value, view<SPURAMEditorView>()};
    Widgets::MemoryObserver m_memoryObserver = {settings.get<ShowMemoryObserver>().value, view<MemoryObserverView>()};
    Widgets::TypedDebugger m_typedDebugger;
    Widgets::Patches m_patches = {settings.get<ShowPatches>().value};
    Widgets::MemcardManager m_memcardManager;
    Widgets::Registers m_registers = {settings.get<ShowRegisters>().value, view<RegistersView>()};
    Widgets::Assembly m_assembly;
    Widgets::Disassembly m_disassembly = {settings.get<ShowDisassembly>().value, view<DisassemblyView>()};
    Widgets::CpuTrace m_cpuTrace;
    Widgets::HWEvents m_hwEvents;
    Widgets::FileDialog<> m_openIsoFileDialog;
    Widgets::FileDialog<> m_openBinaryDialog;
    Widgets::FileDialog<> m_openArchiveDialog;

    void pickDisc(std::vector<std::filesystem::path> &&discs) override;
    void drawDiscPicker();
    void drawArchivedDiscsMenu();
    std::vector<std::filesystem::path> m_discsToPickFrom;
    // The discs next to the one in the drive, and the archive this was read from.
    std::vector<std::filesystem::path> m_archivedDiscs;
    std::weak_ptr<CDRIso> m_archivedDiscsOf;
    // What was in the drive when the question came up.
    std::weak_ptr<CDRIso> m_pickingOver;
    Widgets::NamedSaveStates m_namedSaveStates = {settings.get<ShowNamedSaveStates>().value};
    Widgets::SaveStateThumbnail m_saveStateThumbnail;
    Widgets::Breakpoints m_breakpoints = {settings.get<ShowBreakpoints>().value};
    Widgets::IsoBrowser m_isoBrowser;
    Widgets::Network m_network = {settings.get<ShowNetwork>().value};
    Widgets::Dalos m_dalos = {settings.get<ShowDalos>().value};

    bool &m_showCfg = {settings.get<ShowEmulationConfig>().value};
    Widgets::EmulationConfig m_emulationConfig;
    bool &m_showUiCfg = {settings.get<ShowUIConfig>().value};
    bool &m_showSysCfg = {settings.get<ShowSystemConfig>().value};
    Widgets::UIConfig m_uiConfig;
    Widgets::SystemConfig m_systemConfig;

    Widgets::VRAMViewer m_mainVRAMviewer = {settings.get<ShowMainVRAMViewer>().value, view<MainVRAMViewerView>()};
    Widgets::VRAMViewer m_clutVRAMviewer = {settings.get<ShowCLUTVRAMViewer>().value, view<CLUTVRAMViewerView>()};
    Widgets::VRAMViewer m_VRAMviewers[4] = {{settings.get<ShowVRAMViewer1>().value, view<VRAMViewer1View>()},
                                            {settings.get<ShowVRAMViewer2>().value, view<VRAMViewer2View>()},
                                            {settings.get<ShowVRAMViewer3>().value, view<VRAMViewer3View>()},
                                            {settings.get<ShowVRAMViewer4>().value, view<VRAMViewer4View>()}};

    Widgets::RAMViewer m_ramViewer = {settings.get<ShowRAMViewer>().value, view<RAMViewerView>()};
    Widgets::CDRomViewer m_cdromViewer = {settings.get<ShowCDRomViewer>().value, view<CDRomViewerView>()};
    Widgets::LuaEditor m_luaEditor = {settings.get<ShowLuaEditor>().value, view<LuaEditorView>()};

    Widgets::Events m_events = {settings.get<ShowEvents>().value};
    Widgets::Handlers m_handlers = {settings.get<ShowHandlers>().value};
    Widgets::KernelLog m_kernelLog = {settings.get<ShowKernelLog>().value};

    Widgets::CallStacks m_callstacks = {settings.get<ShowCallstacks>().value};
    Widgets::CallProfiler m_callProfiler = {settings.get<ShowCallProfiler>().value};

    Widgets::PIOCart m_pioCart;
    Widgets::GPUDump m_gpuDump;
    Widgets::SIO1 m_sio1 = {settings.get<ShowSIO1>().value};

    Widgets::GPULogger m_gpuLogger;
    Widgets::SPULogger m_spuLoggerWidget;
    Widgets::SPUSamples m_spuSamplesWidget;
    Widgets::HeapViewer m_heapViewer{settings.get<ShowHeapViewer>().value};
    Widgets::ScopeProfiler m_scopeProfiler{settings.get<ShowScopeProfiler>().value, view<ScopeProfilerView>()};
    Widgets::PocketStationLCD m_pocketStationLCD{settings.get<ShowPocketStationLCD>().value};
    Widgets::AllocTrackerViewer m_allocTrackerViewer{settings.get<ShowAllocTracker>().value};
    Widgets::HWRegs m_hwRegs{settings.get<ShowHWRegs>().value};
    Widgets::MsanViewer m_msanViewer{settings.get<ShowMsanViewer>().value, view<MsanViewerView>()};
    Widgets::About m_about{m_showAbout};

    EventBus::Listener m_listener;

  public:
    bool saveSaveState(std::filesystem::path filename);
    bool loadSaveState(std::filesystem::path filename);
    bool deleteSaveState(std::filesystem::path filename);
    bool saveSaveStateSlot(uint32_t slot);
    bool loadSaveStateSlot(uint32_t slot);
    bool deleteSaveStateSlot(uint32_t slot);
    std::string getSaveStatePrefix(bool includeSeparator);
    static std::string getSaveStatePostfix();
    std::filesystem::path getSaveStateDir();
    std::filesystem::path getScreenshotDir();
    bool getSaveStateExists(uint32_t slot);
    std::vector<std::pair<std::filesystem::path, std::string>> getNamedSaveStates();
    std::string buildSaveStateFilename(int i);
    std::string buildSaveStateFilename(std::string name);
    // The one save state that all the games share.
    std::string buildGlobalSaveStateFilename();
    // Adds PCSX.GUI.SaveStates, with the PCSX.GUI table on the top of the stack.
    void setLuaSaveStates(Lua L);
    bool saveStateExists(std::filesystem::path filename);
    void saveScreenShot();
    bool reportGLErrors() { return m_reportGLErrors; }
    bool hasCoreProfile() { return m_hasCoreProfile; }

  private:
    void applyTheme(int theme);
    void cherryTheme();
    void monoTheme();
    void draculaTheme();
    void oliveTheme();

    Notifier m_notifier = {l_("Notification")};
    PassiveNotifier m_passiveNotifier;
    Widgets::Console m_luaConsole = {settings.get<ShowLuaConsole>().value, view<LuaConsoleView>()};
    Widgets::LuaInspector m_luaInspector = {settings.get<ShowLuaInspector>().value, view<LuaInspectorView>()};

    bool m_gotImguiUserError = false;
    bool m_reportGLErrors = false;
    std::string m_imguiUserError;

    Fonts m_fonts;
    Widgets::ShaderEditor m_outputShaderEditor = {"output", &view<OutputShaderEditorView>()};

    // The shader editors, the GPU, the SPU and the pads keep their windows' visibility in their own
    // flags, and the GPU only exists once the emulator is initialized, after the settings were read.
    // Each frame copies whichever side changed since the previous frame onto the other one; the first
    // frame copies the settings into the flags.
    void syncWindowFlags();
    bool m_windowFlagsLoaded = false;
    bool m_syncedWindowFlags[8] = {};

    Widgets::Updater m_updater;
    bool m_enableSplashScreen = true;

    void setDefaultShaders();
    std::unique_ptr<uint32_t[]> getSplashScreen(uint32_t destWidth, uint32_t destHeight);

  public:
    bool hasJapanese() { return m_fonts.hasJapanese(); }
    bool m_setupScreenSize = true;
    bool m_announcedStartupControllers = false;
    bool m_clearTextures = true;
    bool m_presentAfterHardReset = false;
    Widgets::ShaderEditor m_offscreenShaderEditor = {"offscreen", &view<OffscreenShaderEditorView>()};
    std::optional<std::filesystem::path> m_startedDisc;  // what the machine last started with
    ImFont *getMainFont() { return m_fonts.getMain(); }
    ImFont *getMonoFont() { return m_fonts.getMono(); }
    // ImGui v1.92's PushFont takes a size. We pass the closest-matching font's
    // LegacySize (the size that was passed to AddFontFromFileTTF) so the
    // per-scale font map continues to drive rendering size, matching pre-1.92
    // PushFont(font) semantics. Passing 0.0f instead would mean "keep current
    // size" which would render the larger DPI-baked font at the previous
    // smaller base size, defeating the per-scale map entirely.
    void useMainFont() {
        ImFont *f = getMainFont();
        ImGui::PushFont(f, f ? f->LegacySize : 0.0f);
    }
    void useMonoFont() {
        ImFont *f = getMonoFont();
        ImGui::PushFont(f, f ? f->LegacySize : 0.0f);
    }

    bool &allowMouseCaptureToggle() { return settings.get<AllowMouseCaptureToggle>().value; }
    bool &isRawMouseMotionEnabled() { return settings.get<EnableRawMouseMotion>().value; }

    // Returns the root scene drawn on top of the given viewport, in ImGui coordinates.
    tvg::Scene *getTvgViewportScene(unsigned viewportId);
    void drawBezierArrow(float width, ImVec2 start, ImVec2 c1, ImVec2 c2, ImVec2 end,
                         ImVec4 innerColor = {1.0f, 1.0f, 1.0f, 1.0f}, ImVec4 outerColor = {0.5f, 0.5f, 0.5f, 1.0f});
};  // namespace PCSX

}  // namespace PCSX
