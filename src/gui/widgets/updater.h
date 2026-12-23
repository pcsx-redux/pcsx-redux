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

#pragma once

#include <memory>
#include <optional>

#include "support/version.h"

namespace PCSX {

class GUI;

namespace Widgets {

class Updater {
  public:
    void checkForUpdate();
    bool draw(GUI* gui);

  private:
    void drawChangelog(GUI* gui);

    Update m_update;
    bool m_updateAvailable = false;
    bool m_updateDownloading = false;
    // Null until the user asks for the list, empty until GitHub has answered. Shared with the request.
    std::shared_ptr<std::optional<Update::Changelog>> m_changelog;
};

}  // namespace Widgets

}  // namespace PCSX
