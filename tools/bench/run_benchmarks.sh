#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
# SPDX-License-Identifier: GPL-3.0-only
#
# Runs the storage benchmark matrix of plan section 6, one process at a time.
#
#   tools/bench/run_benchmarks.sh <inventatory_bench> <data-dir> <out-dir> [configs...]
#
# A config is <items>x<commits>, for example 2000x200. Templates are generated once into
# <data-dir> and reused; every scenario works in its own scratch directory.
# <out-dir> must be a new directory. Raw CSV goes to <out-dir>/raw/.
# Then run tools/bench/summarize.py <out-dir>.
set -euo pipefail

if [ "$#" -lt 3 ]; then
  echo "Usage: $0 <inventatory_bench> <data-dir> <new-out-dir> [configs...]" >&2
  exit 2
fi

bench=$1
data=$2
out=$3
shift 3
configs=("$@")
if [ ${#configs[@]} -eq 0 ]; then
  if [ "${FULL:-0}" = 1 ]; then
    # The extended matrix includes multi-gigabyte fixtures and can take hours.
    configs=(100x10 100x200 100x1000 500x10 500x200 500x1000 2000x10 2000x200 10000x10 10000x200 50000x10)
  else
    configs=(100x10 500x10 2000x10 500x200 2000x200)
  fi
fi
repeats=${REPEATS:-2}
read -r -a scenarios <<< "${SCENARIOS:-open edit write-variants noop-save scan import undo restore backup lookup micro search bom}"

declare -A seen_configs=() seen_scenarios=()
for config in "${configs[@]}"; do
  if [[ ! "$config" =~ ^[1-9][0-9]*x[1-9][0-9]*$ || ${seen_configs[$config]+yes} ]]; then
    echo "Invalid or duplicate benchmark config: $config" >&2
    exit 2
  fi
  seen_configs[$config]=1
done
for scenario in "${scenarios[@]}"; do
  if [[ ! "$scenario" =~ ^[a-z][a-z-]*$ || ${seen_scenarios[$scenario]+yes} ]]; then
    echo "Invalid or duplicate benchmark scenario: $scenario" >&2
    exit 2
  fi
  seen_scenarios[$scenario]=1
done
if [[ ! "$repeats" =~ ^[1-9][0-9]*$ || ${#scenarios[@]} -eq 0 ]]; then
  echo "Set REPEATS to a positive integer and select at least one scenario." >&2
  exit 2
fi

mkdir -p -- "$data" "$(dirname -- "$out")"
if ! mkdir -- "$out"; then
  echo "Choose a new benchmark output directory." >&2
  exit 2
fi
mkdir -- "$out/raw"
scratch=$(mktemp -d -- "$data/.bench-work.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
printf 'config,scenario,outcome,exit_code\n' > "$out/status.csv.tmp"
failed=0
{
  echo "date: $(date -Is)"
  echo "host: $(uname -srm)"
  echo "cpu: $(lscpu | sed -n 's/^Model name: *//p')"
  echo "data_dir: $data ($(findmnt -no FSTYPE,OPTIONS -T "$data"))"
  echo "repeats: $repeats"
  echo "configs: ${configs[*]}"
  echo "scenarios: ${scenarios[*]}"
} > "$out/environment.txt"

for config in "${configs[@]}"; do
  items=${config%x*}
  commits=${config#*x}
  template="$data/t${items}x${commits}.db"
  if [ ! -f "$template" ]; then
    echo "generate $config"
    "$bench" generate "$scratch/template.db" "$items" "$commits" 1 > "$out/raw/generate-$config.csv"
    mv -T -- "$scratch/template.db" "$template"
  fi
  for scenario in "${scenarios[@]}"; do
    # Limit repeats for the expensive stress-case scenarios.
    if { [ "$items" -ge 50000 ] && [[ "$scenario" =~ ^(edit|scan|write-variants|micro)$ ]]; } || [ "$scenario" = scan ]; then
      reps=1
    else
      reps=$repeats
    fi
    echo "run $config $scenario"
    work=$(mktemp -d -- "$scratch/scenario.XXXXXXXX")
    raw="$out/raw/$config-$scenario"
    outcome=ok
    status=0
    "$bench" "$scenario" "$template" "$work" "$reps" > "$raw.csv" 2> "$raw.err" || status=$?
    if [ "$status" -ne 0 ]; then
      detail=$(tail -n 1 -- "$raw.err")
      if [[ "$scenario" == backup && "$status" -eq 2 &&
            "$detail" == "inventatory_bench: backup failed: Backup source payload is too large: inventory.db" ]]; then
        outcome=backup_payload_limit
      else
        outcome=error
        failed=1
      fi
      printf '%s %s %s: %s\n' "$outcome" "$config" "$scenario" "${detail:-exit $status}" | tee -a "$out/failures.txt"
    fi
    printf '%s,%s,%s,%s\n' "$config" "$scenario" "$outcome" "$status" >> "$out/status.csv.tmp"
    rm -rf -- "$work"
  done
done
mv -- "$out/status.csv.tmp" "$out/status.csv"
exit "$failed"
