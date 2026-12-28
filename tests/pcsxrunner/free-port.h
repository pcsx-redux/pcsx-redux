/***************************************************************************
 *   Copyright (C) 2024 PCSX-Redux authors                                 *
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

#include <string>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "uv.h"

// A port nothing on the host is bound to right now, the way the servers bind it (0.0.0.0), so
// concurrent test processes and services on the host don't collide on a fixed one. Falls back to
// the given port if the probe fails.
inline std::string freePort(int fallback) {
    int port = fallback;
    uv_loop_t loop;
    if (uv_loop_init(&loop) != 0) return std::to_string(port);
    uv_tcp_t tcp;
    uv_tcp_init(&loop, &tcp);
    sockaddr_in addr;
    uv_ip4_addr("0.0.0.0", 0, &addr);
    if (uv_tcp_bind(&tcp, reinterpret_cast<const sockaddr*>(&addr), 0) == 0) {
        sockaddr_storage name;
        int len = sizeof(name);
        if (uv_tcp_getsockname(&tcp, reinterpret_cast<sockaddr*>(&name), &len) == 0 && name.ss_family == AF_INET) {
            port = ntohs(reinterpret_cast<sockaddr_in*>(&name)->sin_port);
        }
    }
    uv_close(reinterpret_cast<uv_handle_t*>(&tcp), nullptr);
    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);
    return std::to_string(port);
}

// The Lua side reads the port back from FREE_PORT.
inline std::string testPortGlobal(const std::string& port) { return "FREE_PORT = " + port; }

// For -exec: runs a Lua file which reads the port. -dofile runs its files before anything in -exec.
inline std::string testPortDofile(const std::string& port, const std::string& file) {
    return testPortGlobal(port) + " dofile '" + file + "'";
}
