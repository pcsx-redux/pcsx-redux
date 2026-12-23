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

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/cdrom.h"
#include "core/gpu.h"
#include "core/psxemulator.h"
#include "core/screenshot.h"
#include "core/sstate.h"
#include "core/system.h"
#include "fmt/format.h"
#include "gui/gui.h"
#include "support/uvfile.h"
#include "support/zfile.h"

bool PCSX::GUI::getSaveStateExists(uint32_t slot) {
    if (slot >= 10) {
        return false;
    }
    auto saveFilename = buildSaveStateFilename(slot);
    return saveStateExists(saveFilename);
}

std::string PCSX::GUI::getSaveStatePrefix(bool includeSeparator) {
    // the ID of the game. Every savestate is marked with the ID of the game it's from.
    const auto gameID = g_emulator->m_cdrom->getCDRomID();
    // Check if the game has a non-NULL ID or a game hasn't been loaded. Some stuff like PS-X
    // EXEs don't have proper IDs
    if (!gameID.empty()) {
        // For games with an ID of SLUS00213 for example, this will generate a state named
        // SLUS00213.sstate
        return fmt::format("{}{}", gameID, includeSeparator ? "_" : "");
    } else {
        // For games without IDs, identify them via filename
        const auto& iso = g_emulator->m_cdrom->getIso()->getIsoPath().filename();
        const auto lastFile = iso.empty() ? "BIOS" : iso.string();
        return fmt::format("{}{}", lastFile, includeSeparator ? "_" : "");
    }
}

std::string PCSX::GUI::getSaveStatePostfix() { return ".sstate"; }

static std::filesystem::path resolveOutputDir(const std::filesystem::path& setting) {
    std::filesystem::path dir = setting.empty() ? PCSX::g_system->getPersistentDir() : setting;
    // Callers prepend this to relative names, so a relative result would get prefixed twice.
    if (dir.is_relative()) {
        std::error_code ec;
        auto abs = std::filesystem::absolute(dir, ec);
        if (!ec) dir = abs;
    }
    return dir;
}

std::filesystem::path PCSX::GUI::getSaveStateDir() {
    return resolveOutputDir(g_emulator->settings.get<Emulator::SettingSaveStateDir>().value);
}

std::filesystem::path PCSX::GUI::getScreenshotDir() {
    return resolveOutputDir(g_emulator->settings.get<Emulator::SettingScreenshotDir>().value);
}

std::string PCSX::GUI::buildSaveStateFilename(int i) {
    return fmt::format("{}{}{}", getSaveStatePrefix(false), getSaveStatePostfix(), i);
}

std::string PCSX::GUI::buildSaveStateFilename(std::string saveStateName) {
    return fmt::format("{}{}{}", getSaveStatePrefix(true), saveStateName, getSaveStatePostfix());
}

std::string PCSX::GUI::buildGlobalSaveStateFilename() { return fmt::format(f_("global{}"), getSaveStatePostfix()); }

void PCSX::GUI::setLuaSaveStates(Lua L) {
    static constexpr int c_global = -1;
    // The file of the state the script asks for: a slot of the menu, SaveStates.GLOBAL, or a name.
    static constexpr auto getFilename = [](GUI* gui, Lua L, bool create) -> std::filesystem::path {
        if (L.type(1) == LUA_TNUMBER) {
            const auto slot = L.tonumber(1);
            if (slot == c_global) return gui->buildGlobalSaveStateFilename();
            if (slot >= 0 && slot <= 9 && slot == int(slot)) return gui->buildSaveStateFilename(int(slot));
        } else if (L.type(1) == LUA_TSTRING) {
            const auto name = L.tostring(1);
            using Named = Widgets::NamedSaveStates;
            const bool valid =
                std::all_of(name.begin(), name.end(), [](char c) { return Named::TextFilters::isValid(c); });
            if (!name.empty() && name.size() < Named::NAMED_SAVE_STATE_LENGTH_MAX && valid) {
                if (create) return Named::createSaveStatePath(gui, name);
                return gui->getSaveStateDir() / gui->getSaveStatePrefix(false) / (name + getSaveStatePostfix());
            }
        }
        return {};
    };
    auto declare = [this, L](const char* name, bool (GUI::*function)(std::filesystem::path)) mutable {
        L.declareFunc(
            name,
            [this, function](Lua L) -> int {
                const auto filename = getFilename(this, L, function == &GUI::saveSaveState);
                if (filename.empty()) {
                    return L.error("A save state is a slot from 0 to 9, SaveStates.GLOBAL, or a name fit for a file");
                }
                L.push((this->*function)(filename));
                return 1;
            },
            -1);
    };
    L.getfieldtable("SaveStates");
    L.push(lua_Number(c_global));
    L.setfield("GLOBAL");
    declare("save", &GUI::saveSaveState);
    declare("load", &GUI::loadSaveState);
    declare("delete", &GUI::deleteSaveState);
    declare("exists", &GUI::saveStateExists);
    L.declareFunc(
        "names",
        [this](Lua L) -> int {
            L.newtable();
            int index = 1;
            for (const auto& [path, name] : getNamedSaveStates()) {
                L.push(lua_Number(index++));
                L.push(name);
                L.settable();
            }
            return 1;
        },
        -1);
    L.pop();
}

bool PCSX::GUI::saveSaveState(std::filesystem::path filename) {
    if (filename.is_relative()) {
        filename = getSaveStateDir() / filename;
    }
    // TODO: yeet this to libuv's threadpool.
    IO<UvFile> file(new UvFile(filename, FileOps::TRUNCATE));
    bool success = !file->failed();
    if (success) {
        ZWriter save(file, ZWriter::GZIP);
        save.writeString(SaveStates::save());
        save.close();
    }
    // The writes are queued; only the close reports whether they landed.
    if (file->closeAndWait() != 0) success = false;
    if (success) {
        addNotice(fmt::format(f_("State saved to {}"), filename.filename().string()), NoticeKind::Info);
    } else {
        addNotice(fmt::format(f_("Failed to save state to {}"), filename.filename().string()), NoticeKind::Error);
    }
    return success;
}

bool PCSX::GUI::loadSaveState(std::filesystem::path filename) {
    if (filename.is_relative()) {
        filename = getSaveStateDir() / filename;
    }
    ZReader save(new PosixFile(filename));
    if (save.failed()) {
        addNotice(fmt::format(f_("Failed to load state from {}"), filename.filename().string()), NoticeKind::Error);
        return false;
    }
    std::ostringstream os;
    constexpr unsigned buff_size = 1 << 16;
    char* buff = new char[buff_size];
    bool error = false;

    while (!save.eof()) {
        auto cnt = save.read(buff, buff_size);
        if (cnt == 0) break;
        if (cnt < 0) {
            error = true;
            break;
        }
        os.write(buff, cnt);
    }

    save.close();
    delete[] buff;

    if (error || !SaveStates::loadSafe(os.str())) {
        addNotice(fmt::format(f_("Failed to load state from {}"), filename.filename().string()), NoticeKind::Error);
        return false;
    }
    addNotice(fmt::format(f_("State loaded from {}"), filename.filename().string()), NoticeKind::Info);
    return true;
}

bool PCSX::GUI::deleteSaveState(std::filesystem::path filename) {
    if (filename.is_relative()) {
        filename = getSaveStateDir() / filename;
    }
    std::error_code ec;
    return std::filesystem::remove(filename, ec);
}

bool PCSX::GUI::saveSaveStateSlot(uint32_t slot) { return saveSaveState(buildSaveStateFilename(slot)); }

bool PCSX::GUI::loadSaveStateSlot(uint32_t slot) { return loadSaveState(buildSaveStateFilename(slot)); }

bool PCSX::GUI::deleteSaveStateSlot(uint32_t slot) { return deleteSaveState(buildSaveStateFilename(slot)); }

bool PCSX::GUI::saveStateExists(std::filesystem::path filename) {
    if (filename.is_relative()) {
        filename = getSaveStateDir() / filename;
    }
    ZReader save(new PosixFile(filename));
    return !save.failed();
}

std::vector<std::pair<std::filesystem::path, std::string>> PCSX::GUI::getNamedSaveStates() {
    return m_namedSaveStates.getNamedSaveStates(this);
}

void PCSX::GUI::saveScreenShot() {
    std::filesystem::path path =
        getScreenshotDir() / (getSaveStatePrefix(true) + PCSX::ScreenShot::getDateString() + ".png");
    auto screenshot = g_emulator->m_gpu->takeScreenShot();
    clip::image img = PCSX::ScreenShot::convertScreenshotToImage(std::move(screenshot));
    auto pathStr = path.u8string();
    // The PNG writer takes UTF-8 on every platform.
    std::string utf8Path(reinterpret_cast<const char*>(pathStr.c_str()), pathStr.size());
    bool success = PCSX::ScreenShot::writeImagePNG(utf8Path, std::move(img));

    if (success) {
        auto successMsg = fmt::format(f_("Screenshot saved to {}\n"), utf8Path);
        g_system->log(LogClass::UI, std::move(successMsg));
        addNotice(fmt::format(f_("Screenshot saved to {}"), path.filename().string()), NoticeKind::Info);
    } else {
        addNotice(_("Failed to save screenshot"), NoticeKind::Error);
    }
}
