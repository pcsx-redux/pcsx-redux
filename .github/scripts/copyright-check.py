#!/usr/bin/env python3
# Checks the copyright years of the tree.
#
# A file header carries one year, the year the file was written or last
# substantially rewritten, never a span. Spans live only at project level, in
# LICENSES.md and the boot banner, and end at the current year.
#
# Usage:
#   copyright-check.py check [--base REF] [--date YYYY-MM-DD]
#   copyright-check.py bump [--date YYYY-MM-DD]
#
# check fails on a span in a file header, on a project span that does not end
# at the current year, on a file added since REF whose header is neither the
# current year nor that of a commit since REF that wrote it, and on a
# translation whose format specifiers do not match its msgid (msgfmt
# --check-format). With --base it also prints a notice, never a
# failure, for a changed file that differs from its state at the start of the
# year by more than 70% of its lines, suggesting the header moves to the
# current year. During January a project span one year behind is a warning, so
# the yearly bump has time to land.
#
# bump rewrites the project spans to end at the current year.

import argparse
import datetime
import glob
import os
import re
import subprocess
import sys

HOLDER = "PCSX-Redux authors"
HEADER_LINES = 30
REWRITE_THRESHOLD = 0.7

# Project-level spans: path -> regex whose group 1 is the end year.
PROJECT_SPANS = {
    "LICENSES.md": re.compile(r"Copyright \(C\) 2019-(\d{4}) \[PCSX-Redux authors\]"),
    "src/core/r3000a.cc": re.compile(r'_\("Copyright \(C\) 2019-%i PCSX-Redux authors\\n"\), (\d{4})\)'),
}

YEAR = r"(?:\d{4}|%i)"
HEADER_RE = re.compile(r"Copyright\s*\([cC]\)\s*(\d{4})(\s*[-,]\s*" + YEAR + r")*\s+" + re.escape(HOLDER))

ANNOTATE = os.environ.get("GITHUB_ACTIONS") == "true"
failures = 0


def report(kind, path, line, message):
    global failures
    if kind == "error":
        failures += 1
    path = path.encode("utf-8", "surrogateescape").decode("utf-8", "backslashreplace")
    where = f"{path}:{line}" if line else path
    if ANNOTATE:
        location = f"file={path},line={line}" if line else f"file={path}"
        # The log shows the message only, so it names the file as well.
        print(f"::{kind} {location}::{where}: {message}")
    else:
        print(f"{kind}: {where}: {message}")


def git(*args):
    return subprocess.run(["git", *args], check=True, capture_output=True, text=True).stdout


def paths(*args):
    out = subprocess.run(["git", *args], check=True, capture_output=True).stdout
    return [os.fsdecode(p) for p in out.split(b"\0") if p]


def read_text(path):
    try:
        with open(path, encoding="utf-8") as f:
            return f.read()
    except (UnicodeDecodeError, IsADirectoryError, FileNotFoundError):
        return None


def header_year(lines):
    for line in lines[:HEADER_LINES]:
        m = HEADER_RE.search(line)
        if m:
            return int(m.group(1))
    return None


def check_spans(files):
    for path in files:
        if path.endswith(".po"):
            continue
        text = read_text(path)
        if text is None:
            continue
        project = PROJECT_SPANS.get(path)
        for n, line in enumerate(text.splitlines()[:HEADER_LINES], 1):
            m = HEADER_RE.search(line)
            if m and m.group(2) and not (project and project.search(line)):
                report("error", path, n, f"a file header carries one year, not a span: {m.group(0)}")


def check_project_spans(year, january):
    for path, regex in PROJECT_SPANS.items():
        text = read_text(path)
        found = False
        for n, line in enumerate((text or "").splitlines(), 1):
            m = regex.search(line)
            if not m:
                continue
            found = True
            end = int(m.group(1))
            if end == year:
                continue
            kind = "warning" if january and end == year - 1 else "error"
            report(kind, path, n, f"the project copyright span ends at {end}, not {year}")
        if not found:
            report("error", path, None, "the project copyright span was not found")


def check_translations():
    pos = sorted(glob.glob("i18n/*.po"))
    if not pos:
        report("error", "i18n", None, "no translation files found")
    for path in pos:
        r = subprocess.run(["msgfmt", "--check-format", "-o", os.devnull, path], capture_output=True, text=True)
        if r.returncode != 0:
            for line in r.stderr.splitlines():
                m = re.match(re.escape(path) + r":(\d+): (.*)", line)
                if m:
                    report("error", path, int(m.group(1)), m.group(2))
            report("error", path, None, "msgfmt --check-format failed")


def check_changes(base, year):
    # A renamed file isn't a new one and keeps its year.
    added = paths("diff", "-z", "--find-renames", "--name-only", "--diff-filter=A", f"{base}...HEAD")
    for path in added:
        text = read_text(path)
        if text is None:
            continue
        found = header_year(text.splitlines())
        if found is None or found == year:
            continue
        # A branch can be older than the year: what its commits wrote last year keeps last year.
        log = ("log", "--follow", "--format=%ad", "--date=format:%Y", f"{base}..HEAD")
        written = git("--literal-pathspecs", *log, "--", path).split()
        if str(found) not in written:
            report("error", path, None, f"a new file's header carries the year it was written, {year}, not {found}")

    start = git("rev-list", "-1", f"--before={year}-01-01T00:00:00Z", base).strip()
    if not start:
        return
    modified = paths("diff", "-z", "--no-renames", "--name-only", "--diff-filter=M", f"{base}...HEAD")
    for path in modified:
        text = read_text(path)
        if text is None:
            continue
        current = header_year(text.splitlines())
        if current is None or current == year:
            continue
        try:
            old = git("show", f"{start}:{path}")
        except subprocess.CalledProcessError:
            continue
        old_lines = len(old.splitlines())
        stat = git("diff", "--numstat", start, "HEAD", "--", path).split()
        if not old_lines or len(stat) < 2 or stat[1] == "-":
            continue
        ratio = int(stat[1]) / old_lines
        if ratio > REWRITE_THRESHOLD:
            report(
                "notice",
                path,
                None,
                f"{ratio:.0%} of this file changed since the start of {year}; "
                f"if this is a substantial rewrite, its header year moves to {year}",
            )


def bump(year):
    for path, regex in PROJECT_SPANS.items():
        text = read_text(path)
        def replace(m):
            start, end = m.start(1) - m.start(0), m.end(1) - m.start(0)
            return m.group(0)[:start] + str(year) + m.group(0)[end:]

        new = regex.sub(replace, text)
        if new != text:
            with open(path, "w", encoding="utf-8") as f:
                f.write(new)
            print(f"{path}: span now ends at {year}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=["check", "bump"])
    parser.add_argument("--base", help="ref the change is compared against, for new and rewritten files")
    parser.add_argument("--date", type=datetime.date.fromisoformat, help="today, default from the UTC clock")
    args = parser.parse_args()

    today = args.date or datetime.datetime.now(datetime.timezone.utc).date()
    year = today.year
    os.chdir(git("rev-parse", "--show-toplevel").strip())

    if args.mode == "bump":
        bump(year)
        return 0

    files = paths("ls-files", "-z")
    check_spans(files)
    check_project_spans(year, today.month == 1)
    check_translations()
    if args.base:
        check_changes(args.base, year)
    print(f"copyright-check: {len(files)} files, {failures} error(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
