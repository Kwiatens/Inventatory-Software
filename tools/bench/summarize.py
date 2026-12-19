#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
# SPDX-License-Identifier: GPL-3.0-only
"""Summarizes run_benchmarks.sh output: median, p95 and max per config, scenario and stage.

    python3 tools/bench/summarize.py <out-dir>

Writes <out-dir>/summary.csv and <out-dir>/meta.csv and prints the summary.
"""
import csv
import math
import pathlib
import re
import statistics
import sys


SUMMARY_FIELDS = [
    "config", "scenario", "stage", "outcome", "exit_code", "n",
    "median_ms", "p95_ms", "max_ms", "sum_ms",
]


def percentile(values, fraction):
    ordered = sorted(values)
    if not ordered:
        return math.nan
    rank = max(0, math.ceil(fraction * len(ordered)) - 1)
    return ordered[rank]


def config_key(name):
    items, commits = name.split("x")
    return int(items), int(commits)


def scenario_outcomes(out):
    status_path = out / "status.csv"
    if status_path.exists():
        with status_path.open(newline="") as handle:
            return {
                (r["config"], r["scenario"]): (r["outcome"], r["exit_code"])
                for r in csv.DictReader(handle)
            }
    if (out / "status.csv.tmp").exists():
        sys.exit(f"Benchmark run did not finish: {out}")

    print("Legacy output has no run status file. Check its provenance before comparing timings.", file=sys.stderr)
    failures = out / "failures.txt"
    outcomes = {}
    if failures.exists():
        for line in failures.read_text().splitlines():
            match = re.fullmatch(r"FAILED (\d+x\d+) ([a-z-]+): (.*)", line)
            if match:
                config, scenario, detail = match.groups()
                outcome = "error"
                if scenario == "backup" and detail == "inventatory_bench: backup failed: Backup source payload is too large: inventory.db":
                    outcome = "backup_payload_limit"
                outcomes[(config, scenario)] = (outcome, "")
    return outcomes


def main():
    out = pathlib.Path(sys.argv[1])
    outcomes = scenario_outcomes(out)
    has_status = (out / "status.csv").exists()
    samples = {}
    metas = []
    for path in sorted((out / "raw").glob("*.csv")):
        match = re.match(r"(generate-)?(\d+x\d+)(?:-(.+))?\.csv$", path.name)
        if not match:
            continue
        config = match.group(2)
        source = "generate" if match.group(1) else match.group(3)
        if source != "generate":
            result = outcomes.get((config, source))
            if (result and result[0] != "ok") or (has_status and not result):
                continue
        for line in path.read_text().splitlines():
            parts = line.split(",")
            if parts[0] == "#meta":
                metas.append((config, source, parts[1], parts[2]))
            elif len(parts) == 4:
                samples.setdefault((config, parts[0], parts[1]), []).append(float(parts[3]))

    rows = []
    for (config, scenario, stage), values in samples.items():
        # A runner scenario can also emit a nested timing, such as backup-reopen.
        rows.append({
            "config": config,
            "scenario": scenario,
            "stage": stage,
            "outcome": "ok",
            "exit_code": 0 if has_status else "",
            "n": len(values),
            "median_ms": round(statistics.median(values), 3),
            "p95_ms": round(percentile(values, 0.95), 3),
            "max_ms": round(max(values), 3),
            "sum_ms": round(sum(values), 3),
        })
    for (config, scenario), (outcome, exit_code) in outcomes.items():
        if outcome != "ok":
            rows.append({
                "config": config,
                "scenario": scenario,
                "stage": "",
                "outcome": outcome,
                "exit_code": exit_code,
                "n": 0,
            })
    rows.sort(key=lambda r: (config_key(r["config"]), r["scenario"], r["stage"]))
    with open(out / "summary.csv", "w", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=SUMMARY_FIELDS)
        writer.writeheader()
        writer.writerows(rows)
    with open(out / "meta.csv", "w", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(["config", "source", "key", "value"])
        writer.writerows(sorted(metas, key=lambda m: (config_key(m[0]), m[1], m[2])))
    for r in rows:
        if r["outcome"] != "ok":
            print(f"{r['config']:>10} {r['scenario']:>15} {r['outcome']}")
            continue
        print(f"{r['config']:>10} {r['scenario']:>15} {r['stage']:<28} n={r['n']:<4} "
              f"med={r['median_ms']:>10.2f} p95={r['p95_ms']:>10.2f} max={r['max_ms']:>10.2f}")


if __name__ == "__main__":
    main()
