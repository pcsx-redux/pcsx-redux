/***************************************************************************
 *   Copyright (C) 2023 PCSX-Redux authors                                 *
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
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "core/system.h"
#include "json.hpp"
#include "lua/luawrapper.h"

namespace PCSX {

enum class LogClass : unsigned;

class UI {
  public:
    UI();
    virtual ~UI() = default;
    virtual void addNotification(const std::string &notification) = 0;
    virtual bool addLog(LogClass logClass, const std::string &msg) = 0;
    virtual void addLuaLog(const std::string &msg, bool error) = 0;
    virtual void init(std::function<void()> applyArguments) = 0;
    virtual void setLua(Lua L) = 0;
    virtual void close() = 0;
    // For a function which ends the process: gives back what outlives it, such as the state of the terminal.
    virtual void runLast(std::function<void()> last) { last(); }
    virtual void update(bool vsync = false) = 0;

    // Puts a disc image in the drive, which can be an archive with one or several in it.
    void openDiscImage(const std::filesystem::path &path);
    // The same with an archive which may not have any disc. Returns false in that case.
    bool openArchivedDisc(const std::filesystem::path &archive);

    struct {
        bool empty() const { return filename.empty(); }
        void set(const PCSX::u8string &newfilename) {
            filename = newfilename;
            forcePsExe = false;
            pauseAfterLoad = !g_system->running();
            if (!empty()) {
                g_system->resume();
            }
        }
        PCSX::u8string &&get() { return std::move(filename); }
        bool hasToPause() { return pauseAfterLoad; }
        // The emulator runs until the file is loaded, and pauses then.
        bool loadingToPause() const { return !empty() && pauseAfterLoad; }
        void dontPause() { pauseAfterLoad = false; }
        bool forcePsExe = false;

      private:
        PCSX::u8string filename;
        bool pauseAfterLoad = true;
    } m_exeToLoad;

  protected:
    static void mountDisc(const std::filesystem::path &path);
    static void swapDisc(const std::filesystem::path &path);
    // Without anybody to ask, the first one it is.
    virtual void pickDisc(std::vector<std::filesystem::path> &&discs);

    using json = nlohmann::json;
    json m_settingsJson;
    EventBus::Listener m_listener;

    bool loadSettings();
    void finishLoadSettings();
    void setLuaCommon(Lua L);
    void tick();

  private:
    void shellReached();
};

}  // namespace PCSX
