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
#if defined(_WIN32) || defined(_WIN64)

#include "support/md5.h"
#include "support/uvfile.h"
#include "support/version.h"
#include "support/windowswrapper.h"
#include "support/zip.h"

// Turns text into a PowerShell single-quoted literal, in which nothing gets expanded. Only quotes need
// doubling, and PowerShell also takes the typographic ones, U+2018 to U+201B, as single quotes.
static std::string psQuote(std::string_view text) {
    std::string ret = "'";
    while (!text.empty()) {
        size_t len = 1;
        bool quote = text[0] == '\'';
        if (text.size() >= 3 && text.starts_with("\xe2\x80") && text[2] >= '\x98' && text[2] <= '\x9b') {
            len = 3;
            quote = true;
        }
        ret += text.substr(0, len);
        if (quote) ret += text.substr(0, len);
        text.remove_prefix(len);
    }
    return ret + "'";
}

static std::string psQuote(const std::filesystem::path& path) {
    auto text = path.u8string();
    return psQuote(std::string_view(reinterpret_cast<const char*>(text.data()), text.size()));
}

namespace {

// Removes the staging directory on every way out taken before the script is known to be running. From
// then on, the script removes it.
struct StagingCleanup {
    ~StagingCleanup() {
        if (!armed) return;
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    const std::filesystem::path dir;
    bool armed = true;
};

}  // namespace

bool PCSX::Update::canFullyApply() { return true; }

bool PCSX::Update::applyUpdate(const std::filesystem::path& binDir) {
    if (!m_hasUpdate) return false;
    ZipArchive zip(m_download);
    if (zip.failed()) return false;

    // Everything this run stages goes in a directory of its own, so that two instances updating at the
    // same time cannot overwrite each other's files after they have been checked.
    std::error_code ec;
    auto tmp = std::filesystem::temp_directory_path(ec);
    if (ec) return false;
    tmp /= fmt::format("pcsx-redux-update-{}-{}", GetCurrentProcessId(), GetTickCount64());
    if (!std::filesystem::create_directory(tmp, ec)) return false;
    StagingCleanup cleanup{tmp};

    IO<File> script(new PosixFile(tmp / "pcsx-redux-update.ps1", FileOps::TRUNCATE));
    if (script->failed()) return false;

    // The byte order mark makes PowerShell read the script as UTF-8 instead of the system code page.
    script->writeString("\xef\xbb\xbf");
    script->writeString("$staging = ");
    script->writeString(psQuote(tmp));
    script->writeString("\n");
    // The finally block runs on every way out, exit included, and removes the staging directory.
    script->writeString("try {\n");
    // Without the marker the emulator keeps waiting, and so would this script, on the emulator. Failing to
    // create it has to end the script.
    script->writeString("New-Item -Path \"$staging\\pcsx-redux-update.started\" -ItemType File -ErrorAction Stop ");
    script->writeString("| Out-Null\n");
    script->writeString("Write-Host \"Waiting for PCSX-Redux to close in order to self-update...\"\n");
    script->writeString("Wait-Process -Id ");
    script->writeString(std::to_string(GetCurrentProcessId()));
    script->writeString(" -ErrorAction SilentlyContinue\n");
    script->writeString("$Confirmation = Read-Host -Prompt \"Proceed with the upgrade (y/n)?\"\n");
    script->writeString("if ($Confirmation -ne \"y\") {\n");
    script->writeString("    Write-Host \"Cancelling update.\"\n");
    script->writeString("    exit 1\n");
    script->writeString("}\n");
    script->writeString("Write-Host \"Self-updating...\"\n");

    zip.listAllDirectories([&script, &binDir](const std::string_view& name) {
        script->writeString("New-Item -Force -Path ");
        script->writeString(psQuote(binDir));
        script->writeString(" -Name ");
        script->writeString(psQuote(name));
        script->writeString(" -ItemType \"directory\"");
        script->writeString("\n");
    });

    script->writeString("$failed = $False\n");

    unsigned count = 0;
    zip.listAllFiles([&zip, &script, &tmp, &binDir, &count](std::string_view name) {
        auto filename = tmp / ("pcsx-update-file-" + std::to_string(count++) + ".tmp");
        IO<File> out(new UvFile(filename, FileOps::TRUNCATE));
        IO<File> in(zip.openFile(std::string(name)));
        Slice data = in->read(in->size());
        uint8_t digest[16];
        MD5 md5;
        md5.update(data);
        md5.finish(digest);
        out->write(std::move(data));
        script->writeString("$expectedhash = \"");
        for (unsigned i = 0; i < 16; i++) {
            script->writeString(fmt::format("{:02X}", digest[i]));
        }
        script->writeString("\"\n");
        script->writeString("$filehash = Get-FileHash -Algorithm MD5 -LiteralPath ");
        script->writeString(psQuote(filename));
        script->writeString("\n");
        script->writeString("if (-not ($filehash.Hash -eq $expectedhash)) {\n");
        script->writeString("    Write-Host \"Error: file hash mismatch for\" ");
        script->writeString(psQuote(name));
        script->writeString("\n");
        script->writeString("    $failed = $True\n");
        script->writeString("}\n");
    });

    script->writeString("if ($failed) {\n");
    script->writeString("    Write-Host \"Corruption detected, cancelling update.\"\n");
    script->writeString("    Write-Host \"Retry the update, or download from website.\"\n");
    script->writeString("    Read-Host -Prompt \"Press Enter to exit\"\n");
    script->writeString("    exit 1\n");
    script->writeString("}\n");

    // Each file is swapped in by renaming the current one aside first, which Windows allows even for a
    // running executable, then copying the new one in. If any step fails, every file already swapped is
    // put back, so the install is either fully updated or left as it was, and the user is told.
    script->writeString("$binDir = ");
    script->writeString(psQuote(binDir));
    script->writeString("\n");
    script->writeString("$files = @()\n");
    count = 0;
    zip.listAllFiles([&script, &tmp, &binDir, &count](const std::string_view& name) {
        auto filename = tmp / ("pcsx-update-file-" + std::to_string(count++) + ".tmp");
        script->writeString("$files += ,@(");
        script->writeString(psQuote(filename));
        script->writeString(", ");
        script->writeString(psQuote(binDir / name));
        script->writeString(")\n");
    });
    script->writeString(
        "$marker = Join-Path $binDir \"pcsx-redux-update.recovery\"\n"
        "try {\n"
        "    New-Item -Path $marker -ItemType File -ErrorAction Stop | Out-Null\n"
        "} catch {\n"
        "    Write-Host \"Cannot start the update: another update is running, or a previous one was interrupted\"\n"
        "    Write-Host \"or could not restore all files. Any .pcsx-update-old files in the folder below are\"\n"
        "    Write-Host \"the previous version: rename them back if needed, delete pcsx-redux-update.recovery,\"\n"
        "    Write-Host \"then update again.\"\n"
        "    Write-Host $binDir\n"
        "    Read-Host -Prompt \"Press Enter to exit\"\n"
        "    exit 1\n"
        "}\n"
        "$replaced = @()\n"
        "foreach ($f in $files) {\n"
        "    $src = $f[0]; $dst = $f[1]; $old = $dst + \".pcsx-update-old\"\n"
        "    try {\n"
        "        Remove-Item -Force -LiteralPath ($dst + \".pcsx-update-failed\") -ErrorAction SilentlyContinue\n"
        "        if (Test-Path -LiteralPath $old) { Remove-Item -Force -LiteralPath $old -ErrorAction Stop }\n"
        "        $existed = Test-Path -LiteralPath $dst\n"
        "        if ($existed) { Move-Item -Force -LiteralPath $dst -Destination $old -ErrorAction Stop }\n"
        "        $replaced += ,@($dst, $old, $existed)\n"
        "        Copy-Item -Force -LiteralPath $src -Destination $dst -ErrorAction Stop\n"
        "    } catch {\n"
        "        Write-Host \"Error: could not replace $dst : $_\"\n"
        "        $failed = $True\n"
        "        break\n"
        "    }\n"
        "}\n"
        "$restoreFailed = $False\n"
        "if ($failed) {\n"
        "    Write-Host \"Update failed, restoring the previous version.\"\n"
        "    [array]::Reverse($replaced)\n"
        "    foreach ($r in $replaced) {\n"
        "        $dst = $r[0]; $old = $r[1]; $bad = $dst + \".pcsx-update-failed\"\n"
        "        try {\n"
        "            if (Test-Path -LiteralPath $dst) {\n"
        "                if (Test-Path -LiteralPath $bad) { Remove-Item -Force -LiteralPath $bad -ErrorAction Stop }\n"
        "                Move-Item -Force -LiteralPath $dst -Destination $bad -ErrorAction Stop\n"
        "                Remove-Item -Force -LiteralPath $bad -ErrorAction SilentlyContinue\n"
        "            }\n"
        "            if ($r[2]) { Move-Item -Force -LiteralPath $old -Destination $dst -ErrorAction Stop }\n"
        "        } catch {\n"
        "            Write-Host \"Error: could not restore $dst from $old : $_\"\n"
        "            $restoreFailed = $True\n"
        "        }\n"
        "    }\n"
        "} else {\n"
        "    foreach ($r in $replaced) {\n"
        "        if ($r[2]) { Remove-Item -Force -LiteralPath $r[1] -ErrorAction SilentlyContinue }\n"
        "    }\n"
        "}\n"
        "if (-not $restoreFailed) {\n"
        "    try {\n"
        "        Remove-Item -Force -LiteralPath $marker -ErrorAction Stop\n"
        "    } catch {\n"
        "        Write-Host \"Warning: could not delete $marker : $_\"\n"
        "        Write-Host \"The files are all in place; delete it by hand before the next update.\"\n"
        "    }\n"
        "}\n"
        "if ($restoreFailed) {\n"
        "    Write-Host \"The previous version could not be fully restored. Its files are kept with\"\n"
        "    Write-Host \"a .pcsx-update-old extension in the folder below: rename them back,\"\n"
        "    Write-Host \"or download from website.\"\n"
        "    Write-Host $binDir\n"
        "    Read-Host -Prompt \"Press Enter to exit\"\n"
        "    exit 1\n"
        "}\n"
        "if ($failed) {\n"
        "    Write-Host \"Retry the update after closing every PCSX-Redux window, or download from website.\"\n"
        "    Read-Host -Prompt \"Press Enter to exit\"\n"
        "    exit 1\n"
        "}\n");

    script->writeString("Set-Location -LiteralPath $binDir\n");

    script->writeString("Start-Process -FilePath \"pcsx-redux.exe\"\n");
    script->writeString("} finally {\n");
    script->writeString("    Remove-Item -Recurse -Force -LiteralPath $staging -ErrorAction SilentlyContinue\n");
    script->writeString("}\n");

    script->close();

    std::wstring cmd = L"cmd.exe /c powershell.exe -ExecutionPolicy Bypass -file \"";
    cmd += (tmp / "pcsx-redux-update.ps1").wstring();
    cmd += L"\"";
    PROCESS_INFORMATION processInformation = {0};
    STARTUPINFOW startupInfo = {0};
    startupInfo.cb = sizeof(startupInfo);
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &startupInfo,
                        &processInformation)) {
        return false;
    }
    CloseHandle(processInformation.hThread);

    // The script waits for this process to exit, so it can only end first if it did not start or got
    // interrupted. Either way, there is no update going on, and no marker to wait for.
    const auto started = tmp / "pcsx-redux-update.started";
    bool running = true;
    while (running && !std::filesystem::exists(started, ec)) {
        running = WaitForSingleObject(processInformation.hProcess, 10) == WAIT_TIMEOUT;
    }
    CloseHandle(processInformation.hProcess);
    if (!running) return false;
    cleanup.armed = false;

    return true;
}

#endif
