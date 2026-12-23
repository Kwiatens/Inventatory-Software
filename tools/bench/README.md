# Inventory storage benchmark

A measuring tool for the inventory database, not a test. It is off by default, never runs in CI,
and does not change how the application works. Linux only for now (it clones files with a
reflink when the filesystem supports it).

It runs the same functions the App runs, in the same order, on generated inventories:

| Scenario | What the App does | Mirrors |
|---|---|---|
| `open` | Start, or switch to a workspace | `App::loadState()` |
| `edit` | Change one quantity and save, 20 times in a row | `App::saveInventoryState()` |
| `write-variants` | The same change written three ways, to split live rows, movements and history | `InventoryStore::save`, `saveWithMovements`, `saveWithCommit` |
| `noop-save` | Save with no stock change (after a label print, at quit, before a workspace switch) | `App::saveState()` |
| `scan` | 100 Scan R1 events in the inbox, applied one per UI tick | `App::processDeviceSyncEvents()` |
| `import` | 500 new parts saved at once | `App::saveInventoryState()` with source `import` |
| `undo` | Ctrl+Z after one edit | `App::undoLastInventoryChange()` |
| `restore` | History: select an older commit, restore its snapshot | `App::applyHistoryRevert()` |
| `backup` | Backup, then restore it: validate, pre-restore backup, restore, reopen | `App::backupData()`, `App::restoreData()` |
| `lookup` | Scan R1 lookup of a part, short and long name | `lookupDeviceItem()` |
| `micro` | Single functions, to name where the time goes | core functions |
| `search` | One keystroke in the Stock search box | `App::computeStockSearchMatches()` |
| `bom` | A 100-line parts list matched against the inventory | `App::refreshBomAnalysis()` |

Supplier lookups, printing and the terminal UI are not part of any timing.

## Build and run

```
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release -DINVENTATORY_BUILD_BENCHMARKS=ON
cmake --build build-bench -j4 --target inventatory_bench
tools/bench/run_benchmarks.sh build-bench/inventatory_bench build-bench/benchdata bench-out 2000x10 2000x200
python3 tools/bench/summarize.py bench-out
```

A config is `<parts>x<commits>`. With no config the script runs the quick matrix (100x10, 500x10,
2000x10, 500x200, 2000x200). Plan for around 11 minutes on the measured Linux machine with existing
templates. `FULL=1` adds long histories at up to 10,000 parts and a 50,000-part stress case.
It can take hours and uses multi-gigabyte databases.
`REPEATS=5` changes the number of repeats (default 2; `scan` always runs once),
`SCENARIOS="edit scan"` limits the scenarios. Give each run a new output directory. The data
directory keeps reusable database templates. Each scenario gets its own scratch directory,
which the runner removes when the scenario finishes.

One scenario by hand:

```
build-bench/inventatory_bench generate t.db 2000 200 1
build-bench/inventatory_bench scan t.db work 3
```

`inventatory_bench upgrade old.db` upgrades a database from an older schema version in place, then opens
it as the App does. Use a copy.

## Reading the output

Each raw timing row is `scenario,stage,sample,milliseconds`. `total` measures the timed storage
steps. In `scan`, `ui_thread_per_event` measures the storage work on the UI thread, once per event.
`#meta` rows give the peak memory of the process (`peak_rss_kb`) and file sizes.

`status.csv` records each scenario outcome. `backup_payload_limit` means backup creation hit
the app's payload limit. An unexpected `error` makes the runner exit with status 1 after the
matrix finishes. See `failures.txt` and the raw stderr files for details. The summary shows a
failed scenario's outcome without including its partial timings.

The generated parts are deterministic for a seed and carry the metadata a supplier import leaves,
about 1.5 kB per part as stored in history, close to a real workspace.
