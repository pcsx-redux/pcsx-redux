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

#include "gtest/gtest.h"
#include "support/version.h"

using Page = PCSX::Update::ChangelogPage;

// The shape of GitHub's answer, with the fields the list doesn't use left out.
static const char* c_page = R"json([
    {"sha": "aaa4", "commit": {"message": "Merge pull request #3045 from someone/a-branch\n\nBrowser build: boot flags\n\nMore text."},
     "parents": [{"sha": "aaa2"}, {"sha": "bbb2"}]},
    {"sha": "bbb2", "commit": {"message": "Merge pull request #7 from someone/their-own\n\nIn a fork"},
     "parents": [{"sha": "bbb1"}, {"sha": "bbb0"}]},
    {"sha": "bbb1", "commit": {"message": "A commit of that branch"}, "parents": [{"sha": "0001"}]},
    {"sha": "aaa2", "commit": {"message": "Merge pull request #3049 from someone/other\n\nSIO: baud timer"},
     "parents": [{"sha": "aaa1"}]},
    {"sha": "aaa1", "commit": {"message": "A direct commit"}, "parents": [{"sha": "0001"}]},
    {"sha": "0001", "commit": {"message": "Merge pull request #3027 from someone/old\n\nIn the running build"},
     "parents": [{"sha": "0000"}, {"sha": "ccc1"}]}
])json";

TEST(Changelog, ListsThePullRequestsUpToTheRunningBuild) {
    std::vector<PCSX::Update::Change> changes;
    std::string next = "aaa4";
    EXPECT_EQ(PCSX::Update::parseChangelogPage(c_page, "0001", next, changes), Page::Last);
    ASSERT_EQ(changes.size(), 2);
    EXPECT_EQ(changes[0].number, 3045);
    EXPECT_EQ(changes[0].title, "Browser build: boot flags");
    EXPECT_EQ(changes[1].number, 3049);
    EXPECT_EQ(changes[1].title, "SIO: baud timer");
}

TEST(Changelog, GoesOnWhenTheRunningBuildIsNotOnThePage) {
    std::vector<PCSX::Update::Change> changes;
    std::string next = "aaa4";
    EXPECT_EQ(PCSX::Update::parseChangelogPage(c_page, "0002", next, changes), Page::More);
    EXPECT_EQ(changes.size(), 3);
    EXPECT_EQ(next, "0000");
    EXPECT_EQ(PCSX::Update::parseChangelogPage("[]", "0002", next, changes), Page::Last);
    EXPECT_EQ(changes.size(), 3);
}

TEST(Changelog, RefusesOtherAnswers) {
    std::vector<PCSX::Update::Change> changes;
    std::string next = "aaa4";
    EXPECT_EQ(PCSX::Update::parseChangelogPage("", "0001", next, changes), Page::Invalid);
    EXPECT_EQ(PCSX::Update::parseChangelogPage(R"({"message": "API rate limit exceeded"})", "0001", next, changes),
              Page::Invalid);
    EXPECT_EQ(PCSX::Update::parseChangelogPage(R"([{"sha": 1}])", "0001", next, changes), Page::Invalid);
    EXPECT_EQ(PCSX::Update::parseChangelogPage(R"([{"sha": "aaa4"}])", "0001", next, changes), Page::Invalid);
    EXPECT_TRUE(changes.empty());
}
