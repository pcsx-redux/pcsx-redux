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

#include <filesystem>
#include <string>
#include <vector>

// The directory gtest writes its XML report to, given the value of --gtest_output or GTEST_OUTPUT:
// the path itself if it ends with a separator or is an existing directory, its parent otherwise.
// Empty unless the value is xml: followed by a path.
std::filesystem::path testReportDirectory(const std::string& output);

// Same, for the value this run was started with. Valid once gtest is initialized.
std::filesystem::path testReportDirectory();

// Adds the arguments that make a guest test write its XML report to a file in this directory, named
// after the executable of -loadexe and the CPU core. Does nothing for a run without -loadexe, or one
// with PCDRV options or guest arguments of its own.
void addTestReport(std::vector<std::string>& args, const std::filesystem::path& directory);
