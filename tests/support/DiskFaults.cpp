// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/TestSupport.h"
#include "support/DiskFaults.h"

#include <sqlite3.h>

using namespace std;

namespace inventatory_test {

namespace {

struct FaultState {
  mutex guard;
  bool armed = false;
  DiskFaults::Kind kind = DiskFaults::Kind::Broken;
  DiskFaults::Then then = DiskFaults::Then::StaysBroken;
  int countdown = 0;
  bool failed = false;
  string firstFailure;
  function<void()> alsoThen;
};

FaultState& state() {
  static FaultState instance;
  return instance;
}

// Decides about one operation. `writes` tells whether a full disk would refuse it.
bool mustFail(const char* operation, const string& file, bool writes) {
  auto& faults = state();
  const lock_guard<mutex> lock(faults.guard);
  if (!faults.armed || (faults.kind == DiskFaults::Kind::DiskFull && !writes)) return false;
  if (--faults.countdown > 0) return false;
  if (faults.failed && faults.then == DiskFaults::Then::Works) return false;
  if (!faults.failed) {
    faults.firstFailure = string(operation) + " " + filesystem::u8path(file).filename().u8string();
    if (faults.alsoThen) faults.alsoThen();
  }
  faults.failed = true;
  return true;
}

int writeError(int broken) { return state().kind == DiskFaults::Kind::DiskFull ? SQLITE_FULL : broken; }

sqlite3_vfs& realDisk() {
  static sqlite3_vfs* disk = sqlite3_vfs_find(nullptr);
  return *disk;
}

// SQLite allocates szOsFile bytes for an open file: ours first, the file of the real VFS behind it.
struct FaultyFile {
  sqlite3_file base;
  const char* name;
  sqlite3_file* real() { return reinterpret_cast<sqlite3_file*>(this + 1); }
};

FaultyFile* faulty(sqlite3_file* file) { return reinterpret_cast<FaultyFile*>(file); }
sqlite3_file* real(sqlite3_file* file) { return faulty(file)->real(); }
bool fails(const char* operation, sqlite3_file* file, bool writes) {
  return mustFail(operation, faulty(file)->name == nullptr ? "temporary file" : faulty(file)->name, writes);
}

const sqlite3_io_methods& faultyMethods() {
  static const sqlite3_io_methods methods = [] {
    sqlite3_io_methods io{};
    io.iVersion = 1;
    io.xClose = [](sqlite3_file* file) { return real(file)->pMethods->xClose(real(file)); };
    io.xRead = [](sqlite3_file* file, void* into, int size, sqlite3_int64 offset) {
      if (fails("read", file, false)) return SQLITE_IOERR_READ;
      return real(file)->pMethods->xRead(real(file), into, size, offset);
    };
    io.xWrite = [](sqlite3_file* file, const void* from, int size, sqlite3_int64 offset) {
      if (fails("write", file, true)) return writeError(SQLITE_IOERR_WRITE);
      return real(file)->pMethods->xWrite(real(file), from, size, offset);
    };
    io.xTruncate = [](sqlite3_file* file, sqlite3_int64 size) {
      if (fails("truncate", file, false)) return SQLITE_IOERR_TRUNCATE;
      return real(file)->pMethods->xTruncate(real(file), size);
    };
    // Waiting for the disk only helps when the power goes out, and here it takes most of the time.
    io.xSync = [](sqlite3_file* file, int) {
      return fails("flush", file, true) ? writeError(SQLITE_IOERR_FSYNC) : SQLITE_OK;
    };
    io.xFileSize = [](sqlite3_file* file, sqlite3_int64* size) {
      if (fails("size", file, false)) return SQLITE_IOERR_FSTAT;
      return real(file)->pMethods->xFileSize(real(file), size);
    };
    io.xLock = [](sqlite3_file* file, int level) {
      if (fails("lock", file, false)) return SQLITE_IOERR_LOCK;
      return real(file)->pMethods->xLock(real(file), level);
    };
    // Giving up a lock and closing always work: SQLite has no answer to a failure there either.
    io.xUnlock = [](sqlite3_file* file, int level) { return real(file)->pMethods->xUnlock(real(file), level); };
    io.xCheckReservedLock = [](sqlite3_file* file, int* held) {
      return real(file)->pMethods->xCheckReservedLock(real(file), held);
    };
    io.xFileControl = [](sqlite3_file* file, int operation, void* argument) {
      return real(file)->pMethods->xFileControl(real(file), operation, argument);
    };
    io.xSectorSize = [](sqlite3_file* file) { return real(file)->pMethods->xSectorSize(real(file)); };
    io.xDeviceCharacteristics = [](sqlite3_file* file) {
      return real(file)->pMethods->xDeviceCharacteristics(real(file));
    };
    return io;
  }();
  return methods;
}

int openFaultyFile(sqlite3_vfs*, const char* name, sqlite3_file* file, int flags, int* outFlags) {
  auto* opened = faulty(file);
  opened->base.pMethods = nullptr;  // tells SQLite not to close a file that was never opened
  opened->name = name;
  const bool creates = (flags & SQLITE_OPEN_CREATE) != 0;
  if (mustFail("open", name == nullptr ? "temporary file" : name, creates)) return SQLITE_CANTOPEN;
  const int result = realDisk().xOpen(&realDisk(), name, opened->real(), flags, outFlags);
  if (opened->real()->pMethods != nullptr) opened->base.pMethods = &faultyMethods();
  return result;
}

int deleteFaultyFile(sqlite3_vfs*, const char* name, int) {
  if (mustFail("delete", name, false)) return SQLITE_IOERR_DELETE;
  return realDisk().xDelete(&realDisk(), name, 0);
}

}  // namespace

void DiskFaults::install() {
  static const bool installed = [] {
    assert(sqlite3_initialize() == SQLITE_OK);
    static sqlite3_vfs layer = realDisk();
    layer.zName = "inventatory-disk-faults";
    layer.pNext = nullptr;
    layer.szOsFile = static_cast<int>(sizeof(FaultyFile)) + realDisk().szOsFile;
    layer.xOpen = openFaultyFile;
    layer.xDelete = deleteFaultyFile;
    layer.xAccess = [](sqlite3_vfs*, const char* name, int flags, int* result) {
      return realDisk().xAccess(&realDisk(), name, flags, result);
    };
    layer.xFullPathname = [](sqlite3_vfs*, const char* name, int size, char* out) {
      return realDisk().xFullPathname(&realDisk(), name, size, out);
    };
    assert(sqlite3_vfs_register(&layer, 1) == SQLITE_OK);
    return true;
  }();
  assert(installed);
}

DiskFaults::DiskFaults(Kind kind, int operation, Then then) {
  install();
  auto& faults = state();
  const lock_guard<mutex> lock(faults.guard);
  assert(!faults.armed);
  faults.armed = true;
  faults.kind = kind;
  faults.then = then;
  faults.countdown = operation;
  faults.failed = false;
  faults.firstFailure.clear();
  faults.alsoThen = nullptr;
}

DiskFaults::~DiskFaults() {
  auto& faults = state();
  const lock_guard<mutex> lock(faults.guard);
  faults.armed = false;
}

bool DiskFaults::happened() const {
  auto& faults = state();
  const lock_guard<mutex> lock(faults.guard);
  return faults.failed;
}

void DiskFaults::alsoWhenItFails(function<void()> action) const {
  auto& faults = state();
  const lock_guard<mutex> lock(faults.guard);
  faults.alsoThen = move(action);
}

string DiskFaults::firstFailure() const {
  auto& faults = state();
  const lock_guard<mutex> lock(faults.guard);
  return faults.firstFailure;
}

int forEveryDiskFault(const function<void()>& prepare, const function<bool()>& action,
                      const function<void(bool claimed)>& check) {
  const char* requested = getenv("INVENTATORY_DISK_FAULT_STEP");
  const int step = requested == nullptr ? 7 : max(1, atoi(requested));
  int tried = 0;
  for (const auto kind : {DiskFaults::Kind::DiskFull, DiskFaults::Kind::Broken}) {
    for (const auto then : {DiskFaults::Then::Works, DiskFaults::Then::StaysBroken}) {
      const string disk = string(kind == DiskFaults::Kind::DiskFull ? "full disk" : "broken disk") +
                          (then == DiskFaults::Then::Works ? ", one failure" : ", stays that way");
      for (int operation = 1;; operation += step) {
        prepare();
        bool claimed = false;
        bool happened = false;
        {
          const DiskFaults faults(kind, operation, then);
          claimed = action();
          happened = faults.happened();
          setTestNote(disk + ", operation " + to_string(operation) + ": " + faults.firstFailure() +
                      (claimed ? ", the action says it worked" : ", the action says it failed"));
        }
        check(claimed);
        if (!happened) {
          assert(claimed);  // Nothing went wrong, so it must have worked.
          break;
        }
        ++tried;
      }
    }
  }
  setTestNote({});
  cout << tried << " failures tried\n";
  return tried;
}

}  // namespace inventatory_test
