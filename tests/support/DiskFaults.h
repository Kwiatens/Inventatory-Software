// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Makes the file operations of SQLite fail in a test, as a full or broken disk would. A thin layer
// between SQLite and the disk counts every operation and refuses the chosen ones. The app is not
// changed for it: the layer is SQLite's own extension point, a VFS (https://sqlite.org/vfs.html),
// and the idea is from SQLite's own tests.
//
//   {
//     DiskFaults faults(DiskFaults::Kind::DiskFull);   // from here every write fails
//     app.press("+");                                  // ...so this save fails
//   }                                                  // and here the disk works again
//
//   DiskFaults faults(DiskFaults::Kind::Broken, 7, DiskFaults::Then::Works);
//
// fails only the 7th operation. forEveryDiskFault() below fails the 1st, the 2nd, the 3rd... until
// the whole action succeeds.
//
// Other files, such as settings, are not written through SQLite and never fail here.
#pragma once

#include <functional>
#include <string>

namespace inventatory_test {

class DiskFaults {
 public:
  enum class Kind {
    DiskFull,  // Writes and new files fail. Reading works.
    Broken,    // Everything can fail: read, write, flush, open, delete.
  };
  enum class Then { StaysBroken, Works };

  // Fails the operation with this number, counted from 1, and maybe all after it. Only one may exist
  // at a time. It counts for every database that is opened after the first DiskFaults of the program.
  explicit DiskFaults(Kind kind, int operation = 1, Then then = Then::StaysBroken);
  ~DiskFaults();
  DiskFaults(const DiskFaults&) = delete;
  DiskFaults& operator=(const DiskFaults&) = delete;

  // False when the action needed fewer operations than the chosen number, so nothing has failed.
  bool happened() const;
  // The operation that failed first, for example "write inventory.db-journal".
  std::string firstFailure() const;

  // Something else goes wrong at the same moment. It may touch files, but no database.
  void alsoWhenItFails(std::function<void()> action) const;

  // Puts the layer in place without a fault. Call it before a database is opened if a fault must
  // reach that open connection later.
  static void install();
};

// Runs an action once for every operation that can fail in it: with the 1st one failing, then the
// 2nd, until the action no longer gets that far. It does so four times: with a full and with a
// broken disk, and each with one single failure and with everything failing after it.
//
//   prepare   puts the files back as they were before the action
//   action    returns whether it claims to have worked
//   check     looks at what is on the disk, which works again by then
//
// This takes minutes, so it tries only every 7th operation unless INVENTATORY_DISK_FAULT_STEP says
// something else. With 1 it tries them all, as CI does. Returns how many failures were tried.
int forEveryDiskFault(const std::function<void()>& prepare, const std::function<bool()>& action,
                      const std::function<void(bool claimed)>& check);

}  // namespace inventatory_test
