#!/usr/bin/env python3
# Renders every JUnit or Catch2 XML file under a directory as a markdown table,
# for $GITHUB_STEP_SUMMARY. Usage: test-summary.py <results-dir> [title]
# A file that does not parse (a run that crashed mid-write) is reported as a
# failure, never skipped.

import html
import os
import sys
import xml.etree.ElementTree as ET


def cell(text):
    text = " ".join((text or "").split())
    if len(text) > 300:
        text = text[:297] + "..."
    return html.escape(text, quote=False).replace("|", "\\|")


def render(r):
    report = r[0][:-4] if r[0].endswith(".xml") else r[0]
    return f"| {r[2]} | {cell(report)} | {cell(r[1])} | {cell(r[3])} | {cell(r[4])} |"


def outcome(case):
    for tag, label in (("failure", "FAIL"), ("error", "ERROR")):
        node = case.find(tag)
        if node is not None:
            return label, (node.text or "").strip() or node.get("message") or ""
    skipped = case.find("skipped")
    if skipped is not None:
        return "SKIP", skipped.get("message") or skipped.text or ""
    if case.get("result") == "skipped" or case.get("status") == "notrun":
        return "SKIP", ""
    return "PASS", ""


def text(node):
    return " ".join((node.text or "").split())


def catch2_outcome(case):
    result = case.find("OverallResult")
    if result is None:
        return "ERROR", "no OverallResult"
    if result.get("success") == "false":
        failed = [text(e.find("Original")) for e in case.iter("Expression")
                  if e.get("success") == "false" and e.find("Original") is not None]
        failed += [text(f) for f in case.iter("Failure")]
        return "FAIL", "; ".join(failed)
    if result.get("skips", "0") != "0":
        return "SKIP", "; ".join(text(s) for s in case.iter("Skip"))
    return "PASS", ""


def collect(directory):
    rows = []
    for root, _, files in os.walk(directory):
        for name in sorted(files):
            if not name.endswith(".xml"):
                continue
            path = os.path.join(root, name)
            source = os.path.relpath(path, directory)
            try:
                tree = ET.parse(path)
            except ET.ParseError as e:
                rows.append((source, "", "ERROR", "", f"unreadable result file: {e}"))
                continue
            top = tree.getroot()
            if top.tag == "Catch2TestRun":
                for case in top.iter("TestCase"):
                    status, message = catch2_outcome(case)
                    rows.append((source, top.get("name") or "", status, case.get("name") or "", message))
                continue
            for suite in top.iter("testsuite"):
                for case in suite.findall("testcase"):
                    status, message = outcome(case)
                    group = case.get("classname") or suite.get("name") or ""
                    rows.append((source, group, status, case.get("name") or "", message))
    return rows


def main():
    directory = sys.argv[1]
    title = sys.argv[2] if len(sys.argv) > 2 else "Test results"
    rows = collect(directory) if os.path.isdir(directory) else []
    out = [f"## {title}", ""]
    if not rows:
        out.append(f"No test results found in `{directory}`.")
        print("\n".join(out))
        return
    counts = {}
    for row in rows:
        counts[row[2]] = counts.get(row[2], 0) + 1
    out.append(", ".join(f"{counts.get(k, 0)} {k.lower()}" for k in ("PASS", "FAIL", "ERROR", "SKIP")))
    out.append("")
    header = ["| Result | Report | Suite | Test | Message |", "|---|---|---|---|---|"]
    bad = [r for r in rows if r[2] in ("FAIL", "ERROR")]
    if bad:
        out.append("### Failures")
        out.append("")
        out += header
        out += [render(r) for r in bad]
        out.append("")
    out.append(f"<details><summary>All {len(rows)} tests</summary>")
    out.append("")
    out += header
    out += [render(r) for r in rows]
    out.append("")
    out.append("</details>")
    print("\n".join(out))


if __name__ == "__main__":
    main()
