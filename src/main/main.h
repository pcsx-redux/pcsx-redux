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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

int pcsxMain(int argc, char** argv);

class MainInvoker {
  public:
    template <typename... Args>
    MainInvoker(Args... args) : m_args{"pcsx-redux", findPath(args)...} {}

    // Called by every invoke() with the arguments about to be used, which it can change.
    static void setArgsHook(std::function<void(std::vector<std::string>&)> hook) { s_argsHook = std::move(hook); }

    int invoke() {
        auto args = m_args;
        if (s_argsHook) s_argsHook(args);
        fprintf(stderr, "Starting PCSX-Redux test with arguments:\n");
        std::vector<char*> argv;
        for (auto& arg : args) {
            fprintf(stderr, "  %s\n", arg.c_str());
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
        int r = pcsxMain(args.size(), argv.data());
        fprintf(stderr, "PCSX-Redux test finished with exit code %d\n", r);
        return r;
    }

  private:
    inline static std::function<void(std::vector<std::string>&)> s_argsHook;
    std::vector<std::string> m_args;

    // An argument that names a file here or in a directory above becomes its full path.
    static std::string findPath(const std::string& arg) {
        auto cwd = std::filesystem::current_path();
        while (true) {
            auto maybe = cwd / arg;
            // An argument can be a whole Lua script, too long to be a file name.
            std::error_code ec;
            if (std::filesystem::exists(maybe, ec)) return reinterpret_cast<const char*>(maybe.u8string().c_str());
            auto parent = cwd.parent_path();
            if (parent.empty() || (parent == cwd)) return arg;
            cwd = parent;
        }
    }
};
