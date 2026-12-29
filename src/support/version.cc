/*

MIT License

Copyright (c) 2022 PCSX-Redux authors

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

#include "support/version.h"

#ifndef __EMSCRIPTEN__
#include <uv.h>

#include "support/uvfile.h"
#endif

#include <algorithm>
#include <memory>
#include <string_view>
#include <utility>

#include "json.hpp"
#include "support/container-file.h"

void PCSX::VersionInfo::loadFromFile(IO<File> file) {
    clear();
    if (file->failed()) return;
    nlohmann::json json;
    FileAsContainer container(file);
    json = nlohmann::json::parse(container.begin(), container.end());

    try {
        version = json["version"].template get<std::string>();
        changeset = json["changeset"].template get<std::string>();
        timestamp = json["timestamp"].template get<std::time_t>();
    } catch (...) {
        clear();
        return;
    }
    auto getString = [&json](const std::string& key) -> std::string {
        try {
            return json["updateInfo"][0][key].template get<std::string>();
        } catch (...) {
            return "";
        }
    };
    try {
        buildId = json["buildId"];
    } catch (...) {
        buildId = std::nullopt;
    }
    updateMethod = getString("method");
    updateChannel = getString("channel");
    updateCatalog = getString("updateCatalog");
    updateInfoBase = getString("updateInfoBase");
    updateStorageUrl = getString("updateStorageUrl");
}

// v1 wasm has no updater; version-wasm.cc supplies the stubs.
#ifndef __EMSCRIPTEN__

static bool isChangeset(const std::string& s) {
    return !s.empty() && s.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

PCSX::Update::ChangelogPage PCSX::Update::parseChangelogPage(const std::string& page, const std::string& running,
                                                             std::string& next, std::vector<Change>& changes) {
    // The message of a merge commit is this line, an empty one, then the title of the pull request.
    static constexpr std::string_view c_merge = "Merge pull request #";
    const auto commits = nlohmann::json::parse(page, nullptr, false);
    if (!commits.is_array()) return ChangelogPage::Invalid;
    try {
        for (const auto& commit : commits) {
            // The list also has the commits of the branches, which can be merges of pull requests in a fork.
            if (commit.at("sha").get<std::string>() != next) continue;
            if (next == running) return ChangelogPage::Last;
            const auto& parents = commit.at("parents");
            next = parents.empty() ? "" : parents.at(0).at("sha").get<std::string>();
            const auto message = commit.at("commit").at("message").get<std::string>();
            if (!message.starts_with(c_merge)) continue;
            unsigned number = 0;
            for (size_t i = c_merge.size(); i < message.size() && message[i] >= '0' && message[i] <= '9'; i++) {
                number = number * 10 + (message[i] - '0');
            }
            const auto title = message.find("\n\n");
            if (number == 0 || title == std::string::npos) continue;
            const auto end = message.find('\n', title + 2);
            changes.push_back({number, message.substr(title + 2, end == std::string::npos ? end : end - title - 2)});
        }
    } catch (const nlohmann::json::exception&) {
        return ChangelogPage::Invalid;
    }
    return commits.empty() ? ChangelogPage::Last : ChangelogPage::More;
}

namespace {

// Asks GitHub for the commits up to a build, newest first, a page at a time. Each request keeps this alive.
struct ChangelogRequest : public std::enable_shared_from_this<ChangelogRequest> {
    static constexpr unsigned c_maxPages = 5;

    static PCSX::UvHttpRequest::Request request(std::string url) {
        PCSX::UvHttpRequest::Request ret;
        ret.url = std::move(url);
        // GitHub refuses requests without a user agent.
        ret.headers = {"User-Agent: PCSX-Redux", "Accept: application/vnd.github+json"};
        ret.timeoutMs = 20000;
        return ret;
    }
    void start(const std::string& manifestUrl) {
        PCSX::UvHttpRequest::start(request(manifestUrl), m_loop, [self = shared_from_this()](auto&& response) {
            const auto update = nlohmann::json::parse(response.body, nullptr, false);
            try {
                self->m_target = update.at("manifest").at("changeset").template get<std::string>();
            } catch (const nlohmann::json::exception&) {
            }
            // It goes in addresses, one of which the user can open through the shell.
            if (!isChangeset(self->m_target)) {
                self->m_callback(std::move(self->m_changelog));
                return;
            }
            self->m_changelog.url =
                "https://github.com/pcsx-redux/pcsx-redux/compare/" + self->m_running + "..." + self->m_target;
            self->m_next = self->m_target;
            self->nextPage();
        });
    }
    void nextPage() {
        m_page++;
        const auto url = "https://api.github.com/repos/pcsx-redux/pcsx-redux/commits?per_page=100&sha=" + m_target +
                         "&page=" + std::to_string(m_page);
        PCSX::UvHttpRequest::start(request(url), m_loop, [self = shared_from_this()](auto&& response) {
            using Page = PCSX::Update::ChangelogPage;
            auto& changelog = self->m_changelog;
            const auto page = response.status == 200 ? PCSX::Update::parseChangelogPage(response.body, self->m_running,
                                                                                        self->m_next, changelog.changes)
                                                     : Page::Invalid;
            if (page == Page::More && self->m_page < c_maxPages) {
                self->nextPage();
                return;
            }
            // What the first pages said is still worth showing when a later one fails.
            changelog.success = page != Page::Invalid || self->m_page > 1;
            changelog.complete = page == Page::Last;
            self->m_callback(std::move(changelog));
        });
    }

    std::string m_running;
    std::string m_target;
    std::string m_next;
    uv_loop_t* m_loop;
    std::function<void(PCSX::Update::Changelog&&)> m_callback;
    PCSX::Update::Changelog m_changelog;
    unsigned m_page = 0;
};

}  // namespace

bool PCSX::Update::downloadChangelog(const VersionInfo& versionInfo, std::function<void(Changelog&&)> callback,
                                     uv_loop_t* loop) {
    if (versionInfo.updateMethod != "appdistrib" || !isChangeset(versionInfo.changeset)) return false;
    auto request = std::make_shared<ChangelogRequest>();
    request->m_running = versionInfo.changeset;
    request->m_loop = loop;
    request->m_callback = std::move(callback);
    request->start(versionInfo.updateInfoBase + "manifest-" + std::to_string(m_updateId) + ".json");
    return true;
}

float PCSX::Update::progress() {
    auto download = m_download.asA<UvFile>();
    if (download && !download->failed()) return download->cacheProgress();
    return 0.0f;
}

bool PCSX::Update::downloadUpdateInfo(const VersionInfo& versionInfo, std::function<void(bool)> callback,
                                      uv_loop_t* loop) {
    if (versionInfo.failed() || !versionInfo.hasUpdateInfo()) return false;
    m_hasUpdate = false;
    if (versionInfo.updateMethod == "appdistrib") {
        m_download = new UvFile(
            versionInfo.updateCatalog,
            [this, callback, version = versionInfo.buildId]() {
                if (m_download->failed()) {
                    callback(false);
                    return;
                }
                try {
                    FileAsContainer container(m_download);
                    nlohmann::json catalog;
                    catalog = nlohmann::json::parse(container.begin(), container.end());
                    if (!catalog.is_object() || !catalog["builds"].is_array()) {
                        callback(false);
                        return;
                    }
                    auto builds = catalog["builds"];
                    std::sort(builds.begin(), builds.end(),
                              [](const nlohmann::json& a, const nlohmann::json& b) { return a["id"] > b["id"]; });
                    auto latest = builds[0];
                    if (latest["id"] == version) {
                        callback(false);
                        return;
                    }
                    m_updateId = latest["id"];
                } catch (...) {
                    callback(false);
                    return;
                }
                callback(true);
                m_download.reset();
            },
            loop, UvFile::DOWNLOAD_URL);
        return true;
    } else if (versionInfo.updateMethod == "appcenter") {
        m_download = new UvFile(
            versionInfo.updateCatalog,
            [this, callback, version = versionInfo.version]() {
                if (m_download->failed()) {
                    callback(false);
                    return;
                }
                try {
                    FileAsContainer container(m_download);
                    nlohmann::json catalog;
                    catalog = nlohmann::json::parse(container.begin(), container.end());
                    if (!catalog.is_array()) {
                        callback(false);
                        return;
                    }
                    std::sort(catalog.begin(), catalog.end(),
                              [](const nlohmann::json& a, const nlohmann::json& b) { return a["id"] > b["id"]; });
                    auto latest = catalog[0];
                    if (latest["version"] == version) {
                        callback(false);
                        return;
                    }
                    m_updateId = latest["id"].template get<unsigned>();
                    m_updateVersion = latest["version"].template get<std::string>();
                } catch (...) {
                    callback(false);
                    return;
                }
                callback(true);
                m_download.reset();
            },
            loop, UvFile::DOWNLOAD_URL);
        return true;
    } else {
        return false;
    }
}

bool PCSX::Update::downloadAndApplyUpdate(const VersionInfo& versionInfo, std::function<void(bool)> callback,
                                          uv_loop_t* loop) {
    if (versionInfo.failed() || !versionInfo.hasUpdateInfo()) return false;
    m_hasUpdate = false;
    if (versionInfo.updateMethod == "appdistrib") {
        m_download = new UvFile(
            versionInfo.updateInfoBase + "manifest-" + std::to_string(m_updateId) + ".json",
            [this, loop, callback, updateStorageUrl = versionInfo.updateStorageUrl]() {
                if (m_download->failed()) {
                    callback(false);
                    return;
                }
                std::string url;
                try {
                    FileAsContainer container(m_download);
                    nlohmann::json update;
                    update = nlohmann::json::parse(container.begin(), container.end());
                    auto& manifest = update["manifest"];
                    m_updateVersion = manifest["version"].template get<std::string>();
                    url = updateStorageUrl + update["path"].template get<std::string>();
                } catch (...) {
                    callback(false);
                    return;
                }
                m_download = new UvFile(
                    url,
                    [this, callback]() {
                        if (m_download->failed()) {
                            callback(false);
                            return;
                        }
                        m_hasUpdate = true;
                        callback(true);
                    },
                    loop, UvFile::DOWNLOAD_URL);
            },
            loop, UvFile::DOWNLOAD_URL);
        return true;
    } else if (versionInfo.updateMethod == "appcenter") {
        m_download = new UvFile(
            versionInfo.updateInfoBase + std::to_string(m_updateId),
            [this, loop, callback]() {
                if (m_download->failed()) {
                    callback(false);
                    return;
                }
                std::string url;
                try {
                    FileAsContainer container(m_download);
                    nlohmann::json update;
                    update = nlohmann::json::parse(container.begin(), container.end());
                    url = update["download_url"].template get<std::string>();
                } catch (...) {
                    callback(false);
                    return;
                }
                m_download = new UvFile(
                    url,
                    [this, callback]() {
                        if (m_download->failed()) {
                            callback(false);
                            return;
                        }
                        m_hasUpdate = true;
                        callback(true);
                    },
                    loop, UvFile::DOWNLOAD_URL);
            },
            loop, UvFile::DOWNLOAD_URL);
        return true;
    } else {
        return false;
    }
}

bool PCSX::Update::getDownloadUrl(const VersionInfo& versionInfo, std::function<void(std::string)> callback,
                                  uv_loop_t* loop) {
    if (versionInfo.failed() || !versionInfo.hasUpdateInfo()) return false;
    m_hasUpdate = false;
    if (versionInfo.updateMethod == "appdistrib") {
        m_download = new UvFile(
            versionInfo.updateInfoBase + "manifest-" + std::to_string(m_updateId) + ".json",
            [this, callback, updateStorageUrl = versionInfo.updateStorageUrl]() {
                if (m_download->failed()) {
                    callback("");
                    return;
                }
                std::string url;
                try {
                    FileAsContainer container(m_download);
                    nlohmann::json update;
                    update = nlohmann::json::parse(container.begin(), container.end());
                    auto& manifest = update["manifest"];
                    m_updateVersion = manifest["version"].template get<std::string>();
                    url = updateStorageUrl + update["path"].template get<std::string>();
                } catch (...) {
                    callback("");
                    return;
                }
                callback(url);
            },
            loop, UvFile::DOWNLOAD_URL);
        return true;
    } else if (versionInfo.updateMethod == "appcenter") {
        m_download = new UvFile(
            versionInfo.updateInfoBase + std::to_string(m_updateId),
            [this, callback]() {
                if (m_download->failed()) {
                    callback("");
                    return;
                }
                std::string url;
                try {
                    FileAsContainer container(m_download);
                    nlohmann::json update;
                    update = nlohmann::json::parse(container.begin(), container.end());
                    url = update["download_url"].template get<std::string>();
                } catch (...) {
                    callback("");
                    return;
                }
                callback(url);
            },
            loop, UvFile::DOWNLOAD_URL);
        return true;
    } else {
        return false;
    }
}

// All these defines need to be matching what we see in version-{platform}.cc
#if (!defined(__APPLE__) || !defined(__MACH__)) && !defined(__linux__) && !defined(_WIN32) && !defined(_WIN64)
bool PCSX::Update::applyUpdate(const std::filesystem::path& binDir) {
    throw std::runtime_error("No platform support for updates");
    return false;
}
#endif

#endif
