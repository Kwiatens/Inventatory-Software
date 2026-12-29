#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
# SPDX-License-Identifier: GPL-3.0-only
"""Checks the C++ code with clang-format and clang-tidy, the same way as CI does.

    pip install -r tools/lint-requirements.txt      the versions that CI uses
    python3 tools/lint.py format                    lists what is formatted differently
    python3 tools/lint.py format --fix              and formats it
    python3 tools/lint.py tidy build                needs a build directory made with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    python3 tools/lint.py tidy build src/core       only the files whose path contains "src/core"

The rules are in .clang-format and .clang-tidy. clang-tidy can only check what the build directory compiles, so on Linux
it leaves out the code for Windows. It lists the files it left out.
"""

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FOLDERS = ("src", "tests", "tools")
GENERATED = {"src/label_printer/symbols/RackSymbolsData.generated.cpp"}
JOBS = min(4, os.cpu_count() or 1)


def tool(name: str) -> str:
    pinned = re.search(rf"^{name}==(\S+)", (ROOT / "tools/lint-requirements.txt").read_text(), re.M).group(1)
    path = shutil.which(name)
    if path is None:
        sys.exit(f"{name} isn't installed. Run: pip install -r tools/lint-requirements.txt")
    found = re.search(r"version (\S+)", subprocess.run([path, "--version"], capture_output=True, text=True).stdout)
    if found is None or not pinned.startswith(found.group(1)):
        sys.exit(f"{path} is {found.group(1) if found else 'unknown'}, but CI uses {pinned}. "
                 "Run: pip install -r tools/lint-requirements.txt")
    return path


def sources(wanted: str = "") -> list[str]:
    listed = subprocess.run(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard", *FOLDERS],
                            cwd=ROOT, capture_output=True, encoding="utf-8", check=True).stdout.split("\0")
    return [name for name in listed
            if name.endswith((".cpp", ".h")) and name not in GENERATED and wanted in name and (ROOT / name).exists()]


def check_format(fix: bool) -> int:
    program = tool("clang-format")
    command = [program, "-i"] if fix else [program, "--dry-run", "--Werror"]
    return subprocess.run([*command, *sources()], cwd=ROOT).returncode


def check_tidy(build: Path, wanted: str) -> int:
    program = tool("clang-tidy")
    build = build.resolve()
    database = build / "compile_commands.json"
    if not database.exists():
        sys.exit(f"{database} doesn't exist. Run: cmake -S . -B {build} -DCMAKE_EXPORT_COMPILE_COMMANDS=ON")
    compiled = {Path(entry["file"]).resolve() for entry in json.loads(database.read_text())}
    programs = [name for name in sources(wanted) if name.endswith(".cpp")]
    files = [name for name in programs if ROOT / name in compiled]
    left_out = [name for name in programs if ROOT / name not in compiled]
    if left_out:
        print("Not checked, because this build doesn't compile them:", *left_out, sep="\n  ")
    if not files:
        sys.exit("Nothing to check")

    def check(name: str) -> tuple[int, str]:
        result = subprocess.run([program, "-p", str(build), "--quiet", name], cwd=ROOT, capture_output=True,
                                encoding="utf-8", errors="replace")
        return result.returncode, result.stdout if result.returncode == 0 else result.stdout + result.stderr

    failed = 0
    shown = set()
    with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
        for code, text in pool.map(check, files):
            failed += code != 0
            # A finding in a header comes back with every file that includes it.
            for finding in re.split(r"(?m)^(?=.+:\d+:\d+: (?:error|warning): )", text):
                if finding.strip() and finding not in shown:
                    shown.add(finding)
                    print(finding.rstrip())
    print(f"clang-tidy: {len(files)} files, {failed} with findings")
    return 1 if failed else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("format").add_argument("--fix", action="store_true")
    tidy = commands.add_parser("tidy")
    tidy.add_argument("build", type=Path)
    tidy.add_argument("files", nargs="?", default="")
    options = parser.parse_args()
    return check_format(options.fix) if options.command == "format" else check_tidy(options.build, options.files)


if __name__ == "__main__":
    sys.exit(main())
