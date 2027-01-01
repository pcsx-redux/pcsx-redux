/***************************************************************************
 *   Copyright (C) 2027 PCSX-Redux authors                                 *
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

#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "support/file.h"

namespace PCSX {

// What the rest of the emulator does with save states as a whole. Their contents are in core/sstate.h,
// which costs the compiler more than a gigabyte of memory: include that one only to read or write their fields.
namespace SaveStates {

std::string save();
// Replaces the emulator state right now. Only safe with nothing of the
// emulation left on the stack; use loadSafe() from anywhere else.
bool load(std::string_view data);
// Loads if it's safe to do so, queues it for the main loop otherwise. This is
// what every user-facing entry point wants: the Lua bindings, the GUI menu and
// hotkey, and the web server all reach for a load from callbacks that run in
// the middle of Counters::update() and R3000Acpu::branchTest(). Returns false
// if the data does not parse as a save state, or if a load done right away
// failed. A queued load that parsed fine is applied by the main loop.
bool loadSafe(std::string&& data);
// True when the file is a save state, compressed or not: what the GUI writes is, and what
// PCSX.createSaveState() returns to Lua isn't.
bool looksLikeSaveState(IO<File> file);
// The contents of a save state file for load() or loadSafe(), decompressed if needed. Empty
// if it can't be read. This doesn't check that it is a save state.
std::optional<std::string> readFile(IO<File> file);

// The picture of the screen a save state carries, as packed RGB bytes.
struct Picture {
    uint32_t width = 0;
    uint32_t height = 0;
    std::string rgb;
};
// Only reads the start of the file, compressed or not. Empty for anything which isn't a
// save state, and for the ones from before the thumbnail was filled in.
std::optional<Picture> readThumbnail(IO<File> file);

/* The emulator's state in memory. capture() and restore() are save() and load() without the
   protobuf encoding: the message owns a copy of every field, pulled from the live state by the
   one and pushed back by the other. restore() doesn't reset the cpu the way load() does, so the
   icache and a delayed load come back as they were; it invalidates the code cache itself. Like
   load(), it's only safe with nothing of the emulation left on the stack. The message has
   references to members of the emulator, so neither call is valid once that is gone. */
class Snapshot {
  public:
    Snapshot();
    ~Snapshot();
    void capture();
    void restore();

  private:
    struct Contents;
    std::unique_ptr<Contents> m_contents;
};

// Writes the protobuf schema of a save state.
void dumpSchema(std::ostream& stream);

}  // namespace SaveStates

}  // namespace PCSX
