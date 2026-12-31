/***************************************************************************
 *   Copyright (C) 2020 PCSX-Redux authors                                 *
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

#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "imgui.h"
#include "lua/completion.h"
#include "support/settings.h"

namespace PCSX {
class GUI;
namespace Widgets {

class Console {
  public:
    typedef Setting<bool, TYPESTRING("AutoScroll"), true> AutoScroll;
    typedef Setting<bool, TYPESTRING("Mono"), true> Mono;
    typedef Settings<AutoScroll, Mono> ViewSettings;

    Console(bool& show, ViewSettings& view) : m_show(show), m_view(view) {}
    void setCmdExec(std::function<void(const std::string&)> cmdExec) { m_cmdExec = cmdExec; }

    // Tab completes the last name with this. It gets the text up to the cursor.
    void setCompleter(std::function<LuaCompletion(std::string_view)> completer) { m_completer = std::move(completer); }

    void addLog(const std::string& str) { m_items.push_back(std::make_pair(LineType::NORMAL, str)); }
    void addLog(std::string&& str) { m_items.push_back(std::make_pair(LineType::NORMAL, std::move(str))); }
    void addError(const std::string& str) { m_items.push_back(std::make_pair(LineType::ERRORMSG, str)); }
    void addError(std::string&& str) { m_items.push_back(std::make_pair(LineType::ERRORMSG, std::move(str))); }

    void draw(const char* title, GUI* gui);

    bool& m_show;

  private:
    static int TextEditCallbackStub(ImGuiInputTextCallbackData* data) {
        Console* console = (Console*)data->UserData;
        return console->TextEditCallback(data);
    }

    int TextEditCallback(ImGuiInputTextCallbackData* data);
    void complete(ImGuiInputTextCallbackData* data);

    std::string InputBuf;
    enum class LineType {
        NORMAL,
        COMMAND,
        ERRORMSG,
    };
    std::vector<std::pair<LineType, std::string>> m_items;
    std::vector<std::string> m_history;
    int m_historyPos = -1;  // -1: new line, 0..History.Size-1 browsing history.
    ViewSettings& m_view;
    bool& m_autoScroll = m_view.get<AutoScroll>().value;
    bool m_scrollToBottom = false;
    bool& m_mono = m_view.get<Mono>().value;
    std::function<void(const std::string&)> m_cmdExec;
    std::function<LuaCompletion(std::string_view)> m_completer;
};

}  // namespace Widgets
}  // namespace PCSX
