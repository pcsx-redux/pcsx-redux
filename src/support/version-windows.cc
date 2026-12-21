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

    IO<File> script(new PosixFile(tmp / "pcsx-redux-update.ps1", FileOps::TRUNCATE));
    if (script->failed()) return false;

    script->writeString("$staging = \"");
    script->writeString(tmp.string());
    script->writeString("\"\n");
    // The finally block runs on every way out, exit included, and removes the staging directory.
    script->writeString("try {\n");
    script->writeString("New-Item -Path \"$staging\\pcsx-redux-update.started\" -ItemType File | Out-Null\n");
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
        script->writeString("New-Item -Force -Path \"");
        script->writeString(binDir.string());
        script->writeString("\" -Name \"");
        script->writeString(name);
        script->writeString("\" -ItemType \"directory\"");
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
        script->writeString("$filehash = Get-FileHash -Algorithm MD5 -Path \"");
        script->writeString(filename.string());
        script->writeString("\"\n");
        script->writeString("if (-not ($filehash.Hash -eq $expectedhash)) {\n");
        script->writeString("    Write-Host \"Error: file hash mismatch for ");
        script->writeString(name);
        script->writeString("\"\n");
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
    script->writeString("$binDir = \"");
    script->writeString(binDir.string());
    script->writeString("\"\n");
    script->writeString("$files = @()\n");
    count = 0;
    zip.listAllFiles([&script, &tmp, &binDir, &count](const std::string_view& name) {
        auto filename = tmp / ("pcsx-update-file-" + std::to_string(count++) + ".tmp");
        script->writeString("$files += ,@(\"");
        script->writeString(filename.string());
        script->writeString("\", \"");
        script->writeString((binDir / name).string());
        script->writeString("\")\n");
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

    script->writeString("Set-Location -Path \"");
    script->writeString(binDir.string());
    script->writeString("\"\n");

    script->writeString("Start-Process -FilePath \"pcsx-redux.exe\"\n");
    script->writeString("} finally {\n");
    script->writeString("    Remove-Item -Recurse -Force -LiteralPath $staging -ErrorAction SilentlyContinue\n");
    script->writeString("}\n");

    script->close();

    std::string cmd;
    cmd = "cmd.exe /c powershell.exe -ExecutionPolicy Bypass -file \"";
    cmd += (tmp / "pcsx-redux-update.ps1").string();
    cmd += "\"";
#ifdef UNICODE
    int needed;
    wchar_t* str;

    needed = MultiByteToWideChar(CP_UTF8, 0, cmd.c_str(), -1, nullptr, 0);
    if (needed <= 0) return false;
    str = (wchar_t*)_malloca(needed * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, cmd.c_str(), -1, str, needed);
#else
    char* str = cmd.c_str();
#endif
    PROCESS_INFORMATION processInformation = {0};
    STARTUPINFO startupInfo = {0};
    CreateProcess(NULL, str, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &startupInfo, &processInformation);

#ifdef UNICODE
    _freea(str);
#endif

    while (!std::filesystem::exists(tmp / "pcsx-redux-update.started"));

    return true;
}

#endif
