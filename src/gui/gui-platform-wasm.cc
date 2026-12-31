/*

MIT License

Copyright (c) 2024 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#ifdef __EMSCRIPTEN__

#include <GL/gl3w.h>
#include <SDL3/SDL.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5_webgl.h>

#include <deque>
#include <filesystem>
#include <string>

#include "core/pad.h"
#include "core/psxemulator.h"
#include "core/r3000a.h"
#include "core/sio.h"
#include "core/spu.h"
#include "core/system.h"
#include "gui/gui-platform.h"
#include "gui/gui.h"
#include "support/zip.h"

namespace PCSX {
namespace GUIPlatform {

// glClearDepth takes a double and is desktop-GL only; ES3 and WebGL2 have only
// the float form, glClearDepthf. gl3w resolves the desktop name to NULL there,
// which now lands in a typed thrower and surfaces as "gl function not loaded" -
// the two occurrences were exactly the two call sites in gui.cc that now go
// through GUIPlatform::clearDepth.
void clearDepth(double d) { glClearDepthf(static_cast<float>(d)); }

void presentFrame(SDL_Window* window) {
    SDL_GL_SwapWindow(window);
    // Nothing in the SDL or EGL path presents a frame in a browser: emscripten's
    // eglSwapBuffers is a no-op, and a WebGL canvas is normally composited only
    // when the owning thread's task ENDS.
    //
    // This call was written for a world that no longer exists: main() ran on a
    // proxied pthread whose loop never returned, so nothing ever presented -
    // measured with a four-arm oracle in which an identical program drew 208,800
    // frames to a canvas that stayed black, while the same program with one
    // `return` after 300 frames came up magenta. -sOFFSCREEN_FRAMEBUFFER plus an
    // explicit commit_frame was the escape hatch.
    //
    // main() is on the browser's main thread now and the frame body returns
    // every frame, so the ordinary composite path should present on its own and
    // this call may be redundant - or may be presenting twice. UNMEASURED. The
    // test is one build with this call and both -sOFFSCREEN_FRAMEBUFFER and
    // -sGL_SUPPORT_EXPLICIT_SWAP_CONTROL dropped, then look at the canvas.
    emscripten_webgl_commit_frame();
}

}  // namespace GUIPlatform
}  // namespace PCSX

// Called by the page shell once it has copied a picked or dropped file into the virtual
// filesystem. Posting it as a drop event hands it to the same place a desktop drop goes,
// GUI::magicOpen, on the next frame rather than from inside a browser callback.
extern "C" EMSCRIPTEN_KEEPALIVE void pcsxOpenFile(const char* path) {
    // A pushed event does not own the string it points to, and two loads can be queued before
    // the next frame polls them, so every path stays alive for the life of the page. That is
    // one short string per load.
    static std::deque<std::string> s_paths;
    SDL_Event event = {};
    event.type = SDL_EVENT_DROP_FILE;
    event.drop.data = s_paths.emplace_back(path).c_str();
    SDL_PushEvent(&event);
}

// The files in a zip archive that can be read, a line for each, and nothing at all when it isn't one. For the page to
// say what to boot in it, so this gets called before main().
extern "C" EMSCRIPTEN_KEEPALIVE const char* pcsxListArchive(const char* path) {
    static std::string s_names;
    PCSX::ZipArchive archive(PCSX::IO<PCSX::File>(new PCSX::PosixFile(path)));
    s_names.clear();
    if (archive.failed()) return "";
    archive.listAllFiles([&archive](std::string_view name) {
        if ((name.find('\n') == name.npos) && archive.locate(std::string(name))) s_names += std::string(name) + '\n';
    });
    if (s_names.empty()) s_names = "\n";
    return s_names.c_str();
}

// The page's audio latency control: the SPU's LatencyMargin setting, in milliseconds, the same
// value as the slider in the SPU configuration window.
extern "C" EMSCRIPTEN_KEEPALIVE int pcsxGetLatencyMargin() { return PCSX::g_emulator->m_spu->getLatencyMargin(); }

extern "C" EMSCRIPTEN_KEEPALIVE void pcsxSetLatencyMargin(int ms) {
    PCSX::g_emulator->m_spu->setLatencyMargin(ms);
    if (PCSX::g_gui) PCSX::g_gui->saveCfg();
}

// Starts the emulation, for a page that waited for a tap first.
extern "C" EMSCRIPTEN_KEEPALIVE void pcsxResume() {
    // The tap can come before the program is loaded.
    if (PCSX::g_gui) PCSX::g_gui->m_exeToLoad.dontPause();
    PCSX::g_system->resume();
}

// Stops it, and says why on the screen if there is something to say.
extern "C" EMSCRIPTEN_KEEPALIVE void pcsxPause(const char* why) {
    PCSX::g_system->pause();
    if (PCSX::g_gui && *why) PCSX::g_gui->addNotice(why, PCSX::NoticeKind::Info);
}

// Gives the window its size in the page back, after full screen. SDL takes the space the canvas has on
// the page for it, which is less where the page is narrow, and the canvas then has another size.
extern "C" EMSCRIPTEN_KEEPALIVE void pcsxRestoreWindow() {
    if (PCSX::g_gui) PCSX::g_gui->resetWindowSize();
}

// Whether a program runs, which is not yet so while the BIOS only does to load one that will wait.
extern "C" EMSCRIPTEN_KEEPALIVE bool pcsxIsRunning() {
    return PCSX::g_system->running() && !(PCSX::g_gui && PCSX::g_gui->m_exeToLoad.loadingToPause());
}

// The emulated CPU's clock, for the page to tell how fast the emulation goes. A number in JavaScript holds it
// exactly for eight years of play.
extern "C" EMSCRIPTEN_KEEPALIVE double pcsxGetCycles() {
    return double(uint64_t(PCSX::g_emulator->m_cpu->m_regs.cycle));
}

// Whether the menu bar is there, which Esc and the touch pad's MENU switch.
extern "C" EMSCRIPTEN_KEEPALIVE bool pcsxIsMenuShown() { return PCSX::g_gui && PCSX::g_gui->isMenuShown(); }

extern "C" EMSCRIPTEN_KEEPALIVE void pcsxToggleMenu() {
    if (PCSX::g_gui) PCSX::g_gui->toggleMenu();
}

// The buttons held on the page's touch pad, see Pads::setTouchButtons.
extern "C" EMSCRIPTEN_KEEPALIVE void pcsxSetTouchButtons(int pressed) {
    PCSX::g_emulator->m_pads->setTouchButtons(pressed);
}

// Where the page finds the save states and the file of memory card 1 or 2, to save them somewhere else.
extern "C" EMSCRIPTEN_KEEPALIVE const char* pcsxGetSaveStateDir() {
    static std::string s_path;
    s_path = PCSX::g_gui->getSaveStateDir().string();
    return s_path.c_str();
}

extern "C" EMSCRIPTEN_KEEPALIVE const char* pcsxGetMemoryCardPath(int card) {
    static std::string s_path;
    auto& settings = PCSX::g_emulator->settings;
    std::filesystem::path path = card == 1 ? settings.get<PCSX::Emulator::SettingMcd1>().value
                                           : settings.get<PCSX::Emulator::SettingMcd2>().value;
    if (path.is_relative()) path = PCSX::g_system->getPersistentDir() / path;
    s_path = path.string();
    return s_path.c_str();
}

// Puts what is in a file on memory card 1 or 2, which is written out from then on. The emulator holds the cards in
// memory, so writing to the card's own file would not do it. The card stays as it is if the file isn't one.
extern "C" EMSCRIPTEN_KEEPALIVE bool pcsxReplaceMemoryCard(int card, const char* path) {
    auto& sio = *PCSX::g_emulator->m_sio;
    if (!sio.loadMcd(PCSX::u8string(reinterpret_cast<const char8_t*>(path)), card)) return false;
    sio.saveMcd(card);
    return true;
}

// Called by the page when it is hidden or about to go away. The settings file lives in the
// IndexedDB-backed persistent directory, so writing it is what makes it survive a reload.
extern "C" EMSCRIPTEN_KEEPALIVE void pcsxSaveSettings() {
    if (PCSX::g_gui) PCSX::g_gui->saveCfg();
}

#endif  // __EMSCRIPTEN__
