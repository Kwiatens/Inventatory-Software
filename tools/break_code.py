#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
# SPDX-License-Identifier: GPL-3.0-only
"""Breaks the code on purpose, one small change at a time, and checks that a test notices.

tests/breaks/*.toml lists the decisions that can lose a user's stock, orders, scans, projects,
backups, credentials or money. Each entry names the decision, what the user would lose, and a small
change to the code that gets it wrong. This tool makes the change in a copy of the repository, builds
the tests, runs the area that should notice, and puts the code back.

  tools/break_code.py                       every break
  tools/break_code.py --only save           the breaks whose id contains "save"
  tools/break_code.py --check               only check that every change still fits the code
  tools/break_code.py --table --results breaks.log
                                            print the decisions as a Markdown table, with the test that
                                            caught each break in the runs written with --log breaks.log
  tools/break_code.py --shard 2/4 --copy build-breaks-2 --jobs 1
                                            the second quarter, to run four of them next to each other

A break ends as one of:

  CAUGHT      a test failed, with its name and the check that failed
  SURVIVED    no test noticed. Write one, or give the entry a reason in `accepted`
  ACCEPTED    no test noticed, and the entry says why that is all right
  NO BUILD    the broken code does not compile, so the entry proves nothing
  STALE       the code has changed and `old` is not in the file exactly once

Exit code 0 means that every break was caught or accepted. Needs Python 3.11. The tests want an
unlocked keyring, see docs/testing.md.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FIELDS = {"id", "decision", "loss", "file", "old", "new", "run"}
FAILED = re.compile(r"Assertion failed: (.*?) at \S*?([\w.]+:\d+) \(in test ([\w/]+)\)", re.S)


def load_breaks(folder: Path) -> list[dict]:
    breaks, seen = [], set()
    for path in sorted(folder.glob("*.toml")):
        for entry in tomllib.loads(path.read_text(encoding="utf-8")).get("break", []):
            missing = FIELDS - entry.keys()
            if missing:
                sys.exit(f"{path.name}: {entry.get('id', '?')} has no {', '.join(sorted(missing))}")
            if entry["id"] in seen:
                sys.exit(f"{path.name}: the id {entry['id']} is used twice")
            seen.add(entry["id"])
            breaks.append(entry | {"list": path.stem})
    return breaks


def place(entry: dict, root: Path) -> tuple[int, int]:
    """How often `old` is in the file, and the line of the first place."""
    text = (root / entry["file"]).read_text(encoding="utf-8")
    return text.count(entry["old"]), text[: text.find(entry["old"])].count("\n") + 1


def run_tests(build: Path, areas: list[str], timeout: int, variables: dict | None = None) -> str | None:
    """The first thing that went wrong, or None when every test passed."""
    for area in areas:
        for program in ("inventatory_tests", "inventatory_app_tests"):
            if not (build / program).exists():
                continue
            command = [str(build / program)] + ([] if area == "all" else ["--area", area])
            try:
                done = subprocess.run(command, cwd=build, capture_output=True, text=True, errors="replace",
                                      timeout=timeout, env=os.environ | (variables or {}))
            except subprocess.TimeoutExpired as expired:
                last = re.findall(r"\[ RUN  \] (\S+)", (expired.stdout or b"").decode(errors="replace"))
                return f"{last[-1] if last else area}: no end after {timeout} s"
            if done.returncode in (0, 77):
                continue
            if match := FAILED.search(done.stderr):
                return f"{match[3]} ({match[2]}): {' '.join(match[1].split())[:140]}"
            last = re.findall(r"\[ RUN  \] (\S+)", done.stdout)
            if last or done.returncode < 0:
                return f"{last[-1] if last else program}: exit code {done.returncode}"
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--breaks", type=Path, default=ROOT / "tests" / "breaks", help="folder with the lists")
    parser.add_argument("--only", nargs="*", default=[""], metavar="TEXT",
                        help="run the breaks whose list or id contains one of these texts")
    parser.add_argument("--shard", default="1/1", help="every Nth break, for example 2/4")
    parser.add_argument("--check", action="store_true", help="only check that every change still fits the code")
    parser.add_argument("--table", action="store_true", help="print the decisions as a Markdown table")
    parser.add_argument("--results", type=Path, nargs="*", default=[], help="logs of earlier runs, for --table")
    parser.add_argument("--copy", type=Path, default=ROOT / "build-breaks", help="folder for the copy and its build")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--timeout", type=int, default=120, help="seconds for one area")
    parser.add_argument("--cmake", action="append", default=[], help="extra argument for the first cmake run")
    parser.add_argument("--log", type=Path, help="also append every result to this file")
    args = parser.parse_args()
    breaks = [b for b in load_breaks(args.breaks) if any(text in f"{b['list']}/{b['id']}" for text in args.only)]
    part, parts = (int(number) for number in args.shard.split("/"))
    breaks = breaks[part - 1::parts]

    if args.table:
        results = {}
        for path in args.results:
            for line in path.read_text(encoding="utf-8").splitlines():
                name, _, result = line.partition(" => ")
                results[name] = result  # the newest run of a break counts
        print("| Decision | Code | What the user would lose | Protected by |\n|---|---|---|---|")
        for entry in breaks:
            result = results.get(f"{entry['list']}/{entry['id']}", "not tried")
            caught = re.match(r"CAUGHT: ([\w/]+)", result)
            protected = f"`{caught[1]}`" if caught else entry.get("accepted") or result.split(":")[0]
            print(f"| {entry['decision']} | `{entry['file']}:{place(entry, ROOT)[1]}` | {entry['loss']} | {protected} |")
        return 0

    def report(entry: dict, result: str, detail: str = "") -> None:
        line = f"{entry['list']}/{entry['id']} => {result}{': ' + detail if detail else ''}"
        print(line, flush=True)
        if args.log:
            with args.log.open("a", encoding="utf-8") as log:
                log.write(line + "\n")

    stale = [b for b in breaks if place(b, ROOT)[0] != 1]
    for entry in stale:
        report(entry, "STALE", f"found {place(entry, ROOT)[0]} times in {entry['file']}")
    if args.check:
        print(f"{len(breaks) - len(stale)} of {len(breaks)} breaks fit the code")
        return 1 if stale else 0

    # The copy holds the files as they are now, so tests that are not committed yet count too. It does not
    # keep their dates: a changed file with an old date would not be built again.
    copy = args.copy.resolve()
    source, build = copy / "source", copy / "build"
    source.mkdir(parents=True, exist_ok=True)
    listed = subprocess.run(["git", "ls-files", "-co", "--exclude-standard"], cwd=ROOT, check=True,
                            capture_output=True, text=True).stdout
    subprocess.run(["rsync", "-rlp", "--checksum", "--delete", "--files-from=-", f"{ROOT}/", f"{source}/"], check=True,
                   input="\n".join(name for name in listed.splitlines() if (ROOT / name).exists()), text=True)
    if not (build / "CMakeCache.txt").exists():
        subprocess.run(["cmake", "-S", str(source), "-B", str(build), "-DCMAKE_BUILD_TYPE=Debug", *args.cmake],
                       check=True, stdout=subprocess.DEVNULL)
    build_command = ["cmake", "--build", str(build), "-j", str(args.jobs), "--target", "inventatory_tests"]
    if "inventatory_app_tests" in (source / "CMakeLists.txt").read_text(encoding="utf-8"):
        build_command.append("inventatory_app_tests")

    def builds() -> bool:
        return subprocess.run(build_command, capture_output=True).returncode == 0

    if subprocess.run(build_command, stdout=subprocess.DEVNULL).returncode != 0:
        sys.exit("The unbroken code does not build")
    if problem := run_tests(build, ["all"], args.timeout * 5):
        sys.exit(f"A test already fails without a break: {problem}")

    failed = bool(stale)
    for entry in breaks:
        if entry in stale:
            continue
        path = source / entry["file"]
        original = path.read_text(encoding="utf-8")
        try:
            path.write_text(original.replace(entry["old"], entry["new"]), encoding="utf-8")
            if not builds():
                report(entry, "NO BUILD")
                failed = True
                continue
            areas = [area.strip() for area in entry["run"].split(",")]
            caught = run_tests(build, areas, args.timeout, entry.get("env"))
            if caught is None and areas != ["all"]:
                caught = run_tests(build, ["all"], args.timeout * 5)
            if caught:
                report(entry, "CAUGHT", caught)
            elif entry.get("accepted"):
                report(entry, "ACCEPTED", entry["accepted"])
            else:
                report(entry, "SURVIVED", entry["decision"])
                failed = True
        finally:
            path.write_text(original, encoding="utf-8")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
