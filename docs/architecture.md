# Architecture

How the desktop app is put together: who owns what, which thread may touch it, and how long it
lives. Read this before you change a workflow. Rules for contributors are in
[AGENTS.md](../AGENTS.md).

## The parts

`App` (`src/App.h`) is the running program. It holds the open inventory and the state of every
page, and its functions are the workflows. They live in `src/app/<area>/` and
`src/ui/pages/`, in the file named after the job. Where the user is on the pages, and what they have
typed and not saved yet, is in `PageState`. Projects and imports have a struct of their own on top:
`ProjectsPage` and `ImportReview`.

Some jobs have a class of their own, because they have state that nobody else should touch:

| Class | Owns | Used from |
| --- | --- | --- |
| `InventorySaver` | the copy of the inventory that is on disk, the save that waits, when to retry | main loop |
| `PrinterJobs` | the printer queue and the one job that runs | any thread may add, the main loop does the rest |
| `ScannerLink` | everything the scanner's server threads may see | server threads and main loop |
| `ScanFirmwareCourier` | the firmware package on offer to the scanner | server threads and main loop |
| `LocalHttpServer` | sockets, sign-in and replay protection for the scanner | its own threads |
| `BackgroundController` | the tray icon and the one-instance rule | its own thread, reports through flags |

`src/core/` has the models, the database and the scanner protocol. It knows nothing about `App`.

## Threads

There is one main loop. It draws, handles keys, and every 100 ms calls
`App::processBackgroundWork()`, which collects what the other threads have finished. **Only the
main loop touches `App`.** So `App` needs no locks.

| Thread | Gets | Gives back |
| --- | --- | --- |
| Scanner server | a pointer to `ScannerLink` | scans in the database, contacts in `ScannerLink` |
| Printer | a copy of the job | a result, collected by `processPrinterWork()` |
| Lookups, imports, updates | copies of what they need | a `std::future`, collected by its own `process...()` |
| Bluetooth pairing | a pointer to the Bluetooth service, a copy of the request | a `std::future` |
| Tray and signals | two atomic flags of `App` | "quit" or "show the window" |
| Ticker | the atomic `running_` | the 100 ms tick, which the screen runs on the main loop |

A new background job follows the same pattern: copy the input, return a value, collect it on the
main loop. Do not capture `this`.

## Lifetimes

**The program.** `App`, from `main()` to exit. On exit the threads that produce work stop first,
then the last save runs.

**The open folder.** `WorkspaceContext` holds its paths and a number, the generation. Settings,
restore and the recovery screen can replace the folder while a lookup is on its way. Background
work therefore carries the generation it started with, and `workspaceIsCurrent()` drops a result
from another folder. The pages start over in `App::startPagesOver()`, which `loadState()` calls once
the new inventory is in. State that names items, racks or projects belongs in it: a restored backup
has the same ids, so anything left over would act on the wrong stock.

**One edit.** From the key press until the inventory is on disk. If the save fails, the edit stays in
`App::store_`, and `InventorySaver` remembers what still has to be saved.

**A change that can be discarded.** An import or an undo whose save failed can still be taken back. It
keeps an `InventoryBefore`, the inventory from just before it. Once any save has worked,
the change is on disk and only History can revert it, so `InventorySaver::takeBack()` refuses.

## Three workflows, from start to end

### An edit

1. A page changes `store_` and calls `App::saveInventoryState()` (`AppPersistence.cpp`).
2. `InventorySaver::save()` compares it with the copy on disk and writes the difference. Counts,
   movement, history and "Last built" go into one database transaction.
3. If that fails, the edit waits. When the database was locked or the disk full, an ordinary edit is
   tried again 1, 3, 7, 15 and 30 seconds after the first failure. After that, and for a build, an
   import, a receipt, a stocktake or an undo, R tries again. Stock that another program has changed
   is never written over. R then loads the file again, and the edit is dropped.
4. Projects with changes are saved after the stock, never before it (`App::saveUnsavedBomProjects()`).
   Otherwise a received order could be gone from the disk while its parts are only in memory.
5. `InventorySaver::status()` is what the line above the keys shows.

To change how saving works, read `InventorySaver.h`.

### A scan

1. `ScannerLink::handleSync()` stores the scan in the inbox table. Only then does the reply accept
   it, and only then may the scanner forget it.
2. The main loop sees the hint. `App::processDeviceSyncEvents()` applies the oldest scan with
   `runScannerEventStep()`: new count, movement, history and the scanner's answer in one
   transaction.
3. The next contact carries the answer, until the scanner says that it has shown it.

While an edit cannot be saved, scans stay in the inbox. To change what the scanner can ask for,
read `ScannerLink.h`. To change what a scan does to the stock, read `ScannerEventStep.cpp`.

### A label

1. The page's print function checks that a printer is set up, then `App::beginPrinterJob()` makes the
   job and `App::queuePrinterJob()` adds it (`AppPrinting.cpp`).
2. `PrinterJobs` runs one job at a time on a thread of its own, so a printer that hangs never
   blocks the screen.
3. `App::finishPrinterJob()` writes the activity and shows the message. For a label that the
   scanner asked for, it also tells `ScannerLink`.

A folder change drops the jobs that wait. A label that is printing cannot be called back, so its
result is ignored.
