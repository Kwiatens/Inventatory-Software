// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The process dies in the middle of its work, as in a power cut or a crash: SIGKILL at a random moment
// while it saves edits, applies scans, takes a build out of stock or restores a backup. Afterwards
// everything that was reported as saved is there, and nothing is there by half.
//
//   INVENTATORY_KILL_ROUNDS=500 inventatory_tests --filter KilledWhile     many more moments
//
// A test starts this program again with INVENTATORY_KILL_VICTIM set to the folder to work in. That
// second process does the work and is killed. Linux only.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/DatabaseCheck.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/persistence/InventorySaver.h"
#include "app/scanner/ScannerEventStep.h"
#include "app/settings/AppSettings.h"
#include "core/bom/BomProjectProgress.h"
#include "core/bom/BomProjectStore.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/transfer/InventoryTransfer.h"

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <random>
#include <set>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

#ifndef _WIN32

namespace {

constexpr int kStart = 1000;  // pieces of the first part before the work
constexpr int kChanges = 25;  // how many changes the victim makes

struct Work {
  const char* test;                                                 // the name of its test
  void (*prepare)(const filesystem::path& folder);                  // makes the files
  void (*run)(const filesystem::path& folder);                      // calls report() after each saved change
  void (*check)(const filesystem::path& folder, int reported);      // after the kill
};

// ---- The process that is killed ----

// The moment in which the app would show "saved". One byte for the process that waits.
constexpr int kReports = 100;  // a file descriptor that nothing else uses
void report() { assert(write(kReports, "x", 1) == 1); }

// ---- The test ----

struct Outcome {
  int reported = 0;
  bool killed = false;  // false: it was done before the kill
  chrono::microseconds worked{0};
};

Outcome runVictim(const Work& work, const filesystem::path& folder, chrono::microseconds killAfter) {
  int pipeEnds[2];
  assert(pipe(pipeEnds) == 0);
  const auto program = filesystem::read_symlink("/proc/self/exe").string();
  const auto variable = "INVENTATORY_KILL_VICTIM=" + folder.string();
  // It cannot clean up after itself. In here, the end of this program does.
  const auto temporary = "TMPDIR=" + testTempRoot().string();
  const pid_t victim = fork();
  assert(victim >= 0);
  if (victim == 0) {
    dup2(pipeEnds[1], kReports);
    close(pipeEnds[0]);
    close(pipeEnds[1]);
    if (const int nowhere = open("/dev/null", O_WRONLY); nowhere >= 0) dup2(nowhere, STDOUT_FILENO);
    putenv(const_cast<char*>(variable.c_str()));
    putenv(const_cast<char*>(temporary.c_str()));
    execl(program.c_str(), program.c_str(), "--filter", work.test, static_cast<char*>(nullptr));
    _exit(127);
  }
  close(pipeEnds[1]);
  // The program needs a moment to start. Count from its first sign of life, not from the fork.
  char byte = 0;
  assert(read(pipeEnds[0], &byte, 1) == 1);
  const auto begin = chrono::steady_clock::now();
  if (killAfter.count() > 0) {
    this_thread::sleep_for(killAfter);
    kill(victim, SIGKILL);
  }
  Outcome outcome;
  while (read(pipeEnds[0], &byte, 1) == 1) ++outcome.reported;
  outcome.worked = chrono::duration_cast<chrono::microseconds>(chrono::steady_clock::now() - begin);
  close(pipeEnds[0]);
  int status = 0;
  assert(waitpid(victim, &status, 0) == victim);
  outcome.killed = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
  assert(outcome.killed || (WIFEXITED(status) && WEXITSTATUS(status) == 0));
  return outcome;
}

void killWhile(const Work& work) {
  if (const char* folder = getenv("INVENTATORY_KILL_VICTIM")) {
    report();
    work.run(folder);
    _exit(0);
  }
  const char* wanted = getenv("INVENTATORY_KILL_ROUNDS");
  const int rounds = wanted == nullptr ? 15 : atoi(wanted);
  const auto folder = testTempRoot() / (string("kill-") + work.test);
  const auto prepare = [&] {
    filesystem::remove_all(folder);
    filesystem::create_directories(folder / "data");
    work.prepare(folder);
  };
  // Once without a kill, to know how long the work takes.
  prepare();
  const auto whole = runVictim(work, folder, {});
  assert(whole.reported > 0);
  work.check(folder, whole.reported);

  mt19937 random(20261224);
  auto latest = whole.worked;
  int killed = 0;
  for (int round = 0; round < rounds; ++round) {
    prepare();
    const auto after = chrono::microseconds(1 + random() % static_cast<unsigned long>(latest.count()));
    setTestNote("round " + to_string(round) + ", killed after " + to_string(after.count()) + " us");
    const auto outcome = runVictim(work, folder, after);
    work.check(folder, outcome.reported);
    killed += outcome.killed ? 1 : 0;
    // Too late, the work was done. On a busy computer the first run can be much slower than the others.
    if (!outcome.killed) latest = after;
  }
  setTestNote("");
  assert(killed > 0);
}

// ---- What they work on ----

filesystem::path database(const filesystem::path& folder) { return folder / "data" / "inventory.db"; }

InventoryStore writeInventory(const filesystem::path& path, int count) {
  InventoryStore store;
  store.items() = {mergeTestItem("part-a", "Part A", count), mergeTestItem("part-b", "Part B", 5)};
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));
  return store;
}

int countOf(const filesystem::path& path) {
  InventoryStore store;
  assert(store.load(path));
  return store.findById("part-a")->quantity;
}

// Everything reported is there. One change more can be: it was saved, but the kill came before the report.
void checkChanges(const filesystem::path& folder, int reported, int changed) {
  assert(changed >= reported);
  assert(changed <= reported + 1);
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(database(folder), commits));
  assert(commits.size() == static_cast<size_t>(changed) + 1);
  databaseSummary(database(folder));
}

const Work kEdits = {
    "KilledWhileSaving",
    [](const filesystem::path& folder) { writeInventory(database(folder), kStart); },
    [](const filesystem::path& folder) {
      InventoryStore live;
      assert(live.load(database(folder)));
      InventorySaver saver;
      saver.markSaved(live);
      for (int change = 0; change < kChanges; ++change) {
        ++live.findById("part-a")->quantity;
        assert(saver.save(database(folder), live, {}, chrono::steady_clock::now()).inventorySaved);
        report();
      }
    },
    [](const filesystem::path& folder, int reported) {
      checkChanges(folder, reported, countOf(database(folder)) - kStart);
    },
};

const Work kScans = {
    "KilledWhileApplyingScans",
    [](const filesystem::path& folder) {
      const auto store = writeInventory(database(folder), kStart);
      DeviceSyncRequest request;
      request.protocolVersion = 1;
      request.requestId = "sync";
      request.deviceId = "device-a";
      for (int scan = 0; scan < kChanges; ++scan) {
        request.events = {
            {"scan-" + to_string(scan), "inventory.adjust", store.findById("part-a")->machineCode, 1, ""}};
        DeviceSyncResponse response;
        string error;
        assert(acceptDeviceSyncEvents(database(folder), request, response, error));
      }
    },
    [](const filesystem::path& folder) {
      InventoryStore live;
      assert(live.load(database(folder)));
      ScannerRetryState retry;
      for (int scan = 0; scan < kChanges; ++scan) {
        auto step = runScannerEventStep(database(folder), live, &live, retry, chrono::steady_clock::now(), 1);
        assert(step.outcome == ScannerEventOutcome::Committed);
        report();
        live = move(step.committed);
      }
    },
    [](const filesystem::path& folder, int reported) {
      const int changed = countOf(database(folder)) - kStart;
      checkChanges(folder, reported, changed);
      // A scan that has changed the count is done, and every other one still waits.
      int done = 0;
      const auto scans = loadDeviceSyncEventRecords(database(folder), 1000);
      for (const auto& scan : scans) done += scan.state == "completed" ? 1 : 0;
      assert(done == changed);
      assert(scans.size() == static_cast<size_t>(kChanges));
    },
};

const Work kBuilds = {
    "KilledWhileBuilding",
    [](const filesystem::path& folder) {
      writeInventory(database(folder), kStart);
      BomProject project;
      project.id = project.name = "board";
      assert(saveBomProjects(database(folder), {project}, {project.id}));
    },
    [](const filesystem::path& folder) {
      InventoryStore live;
      assert(live.load(database(folder)));
      InventorySaver saver;
      saver.markSaved(live);
      for (int build = 1; build <= kChanges; ++build) {
        --live.findById("part-a")->quantity;
        InventoryCommitDraft draft;
        draft.source = "bom_build";
        draft.reference = draft.builtProjectId = "board";
        draft.builtAt = build;
        assert(saver.save(database(folder), live, draft, chrono::steady_clock::now()).inventorySaved);
        report();
      }
    },
    [](const filesystem::path& folder, int reported) {
      const int changed = kStart - countOf(database(folder));
      checkChanges(folder, reported, changed);
      // The date of the project belongs to the same build as the stock.
      vector<BomProject> projects;
      assert(loadBomProjects(database(folder), projects));
      assert(projects.front().lastBuilt == changed);
    },
};

const Work kReceipts = {
    "KilledWhileReceiving",
    [](const filesystem::path& folder) {
      writeInventory(database(folder), kStart);
      BomProject project;
      project.id = project.name = "board";
      for (int order = 0; order < kChanges; ++order)
        project.enrichment[bomOrderKey("line-" + to_string(order))] = "ordered";
      assert(saveBomProjects(database(folder), {project}, {project.id}));
    },
    [](const filesystem::path& folder) {
      InventoryStore live;
      vector<BomProject> projects;
      assert(live.load(database(folder)) && loadBomProjects(database(folder), projects));
      InventorySaver saver;
      saver.markSaved(live);
      const set<string> changed{"board"};
      const BomProjectChanges closed{projects, changed};
      for (int order = 0; order < kChanges; ++order) {
        ++live.findById("part-a")->quantity;
        projects.front().enrichment.erase(bomOrderKey("line-" + to_string(order)));
        InventoryCommitDraft draft;
        draft.source = "stock_receipt";
        const auto step = saver.save(database(folder), live, draft, chrono::steady_clock::now(), &closed);
        assert(step.inventorySaved && step.projectsSaved);
        report();
      }
    },
    [](const filesystem::path& folder, int reported) {
      const int changed = countOf(database(folder)) - kStart;
      checkChanges(folder, reported, changed);
      // An order that is still open is not in stock yet, and one that is in stock cannot come again.
      vector<BomProject> projects;
      assert(loadBomProjects(database(folder), projects));
      assert(projects.front().enrichment.size() == static_cast<size_t>(kChanges - changed));
    },
};

const Work kRestore = {
    "KilledWhileRestoring",
    [](const filesystem::path& folder) {
      writeInventory(database(folder), kStart);
      filesystem::create_directories(folder / "other");
      filesystem::create_directories(folder / "home");
      writeInventory(folder / "other" / "inventory.db", 222);
      AppSettings settings;
      settings.completedOnboardingVersion = 1;
      settings.dataDirectory = folder / "other";
      assert(saveAppSettings(folder / "other.conf", settings));
      string error;
      assert(createInventatoryBackup(folder / "other", folder / "other.conf", folder / "backup", "1.0.0", error));
      settings.dataDirectory = folder / "data";
      assert(saveAppSettings(folder / "home" / "settings.conf", settings));
    },
    [](const filesystem::path& folder) {
      string error;
      assert(restoreInventatoryBackup(folder / "backup", folder / "data", folder / "home" / "settings.conf", error));
      report();
    },
    [](const filesystem::path& folder, int reported) {
      // What the app does first when it starts again.
      string error;
      assert(recoverInventatoryRestore(folder / "data", folder / "home" / "settings.conf", error));
      const int count = countOf(database(folder));
      assert(count == 222 || (count == kStart && reported == 0));
      databaseSummary(database(folder));
      AppSettings settings;
      assert(loadAppSettings(folder / "home" / "settings.conf", settings));
      assert(settings.dataDirectory == folder / "data");
    },
};

// The data folder is a link to a folder on another drive. The restore moves that folder aside for a
// moment, and a link to nothing is left when the computer stops just then.
const Work kLinkedRestore = {
    "KilledWhileRestoringThroughALink",
    [](const filesystem::path& folder) {
      kRestore.prepare(folder);
      filesystem::create_directories(folder / "drive");
      filesystem::rename(folder / "data", folder / "drive" / "data");
      filesystem::create_directory_symlink(folder / "drive" / "data", folder / "data");
    },
    kRestore.run,
    kRestore.check,
};

void testKilledWhileSaving() { killWhile(kEdits); }
void testKilledWhileApplyingScans() { killWhile(kScans); }
void testKilledWhileBuilding() { killWhile(kBuilds); }
void testKilledWhileReceiving() { killWhile(kReceipts); }
void testKilledWhileRestoring() { killWhile(kRestore); }
void testKilledWhileRestoringThroughALink() { killWhile(kLinkedRestore); }

}  // namespace

void inventatory_test::registerKillTests(TestList& tests) {
  tests.add("storage", "KilledWhileSaving", testKilledWhileSaving);
  tests.add("storage", "KilledWhileApplyingScans", testKilledWhileApplyingScans);
  tests.add("storage", "KilledWhileBuilding", testKilledWhileBuilding);
  tests.add("storage", "KilledWhileReceiving", testKilledWhileReceiving);
  tests.add("storage", "KilledWhileRestoring", testKilledWhileRestoring);
  tests.add("storage", "KilledWhileRestoringThroughALink", testKilledWhileRestoringThroughALink);
}

#else

void inventatory_test::registerKillTests(TestList&) {}

#endif
