// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// CMake's Release config defines NDEBUG, which would compile every assert() out. Keep the checks
// enabled in all build types, and keep this before the first standard header.
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "core/inventory/Inventory.h"
#include "core/racks/StorageGridLayout.h"
#include "App.h"
#include "app/UpdateWizardPresentation.h"
#include "app/shell/AppBootstrap.h"
#include "app/settings/AppSettings.h"
#include "app/common/AppActionSupport.h"
#include "app/scanner/ScannerEventStep.h"
#include "platform/tme/TmeApi.h"
#include "platform/tme/TmeEncoding.h"
#include "platform/tme/TmeVocabulary.h"
#include "core/vendor/VendorOffer.h"
#include "core/vendor/VendorOfferStore.h"
#include "core/vendor/VendorPurchase.h"
#include "core/vendor/VendorRateLimits.h"
#include "platform/mouser/MouserApi.h"
#include "platform/mouser/MouserDescription.h"
#include "platform/system/ProcessLocale.h"
#include "core/text/AsciiText.h"
#include "platform/system/UpdateService.h"
#include "platform/system/Console.h"
#include "platform/system/StartupRegistration.h"
#include "platform/system/Environment.h"
#ifndef _WIN32
#include "platform/system/ChildProcess.h"
#endif
#include "platform/digikey/DigiKeyApi.h"
#include "core/inventory/InventoryInternals.h"
#include "core/history/InventoryVersionInternal.h"
#include "core/inventory/InventoryMerge.h"
#include "core/inventory/VendorBagCode.h"
#include "core/inventory/VendorProvider.h"
#include "core/storage/AtomicFile.h"
#include "core/storage/InventorySqlite.h"
#include "core/transfer/InventoryTransfer.h"
#include "core/transfer/InventoryTransferPrivate.h"
#include "core/transfer/CsvExport.h"
#include "core/text/AsciiFold.h"
#ifdef near
#undef near
#endif
#include "core/scanner/InventatoryScanFirmware.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "platform/scanner/HttpServer.h"
#include "platform/scanner/ScanFirmwareCourier.h"
#include "platform/security/CredentialStore.h"
#ifdef near
#undef near
#endif
#include "core/parts/PartDescriptor.h"
#include "import/digikey/DigiKeyCsvImport.h"
#include "import/csv/CsvFormat.h"
#include "import/csv/CsvReader.h"
#include "import/kicad/KicadBom.h"
#include "import/bom/BomImport.h"
#include "import/easyeda/EasyEdaBom.h"
#include "import/altium/AltiumBom.h"
#include "core/bom/BomMatch.h"
#include "core/bom/BomPickPlan.h"
#include "core/bom/BomProjectProgress.h"
#include "core/bom/BomMouserSuggestion.h"
#include "platform/digikey/DigiKeyApiPrivate.h"
#include "core/bom/BomProjectStore.h"
#include "core/bom/BomVendorMatch.h"
#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"
#include "label_printer/layout/LabelPrinterZpl.h"
#include "label_printer/platform/CupsStatus.h"
#include "app/shell/AppNavigation.h"
#include "ui/pages/history/HistoryPagePrivate.h"
#include "ui/pages/racks/RackManagementPagePrivate.h"
#include "ui/pages/settings/SettingsPagePrivate.h"
#include "ui/shared/AppUiShared.h"
#include "ui/shared/ActionSheetLayout.h"
#include "ui/shared/ConfirmGuard.h"
#include "ui/shared/NumericPrompt.h"
#include "ui/shared/UiFocus.h"
#include "ui/pages/stock/StockFilterState.h"

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

#include <algorithm>
#include <type_traits>
#include <array>
#include <atomic>
#include <clocale>
#include <regex>
#include <cmath>
#include <cstdlib>
#include <cassert>
#include <cctype>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <cstring>

#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/file.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <stdlib.h>
#else
#include <ws2tcpip.h>
#endif

// Always-on assert. It exits rather than throws: code under test catches exceptions from hooks
// and callbacks and would swallow the failure. Registered cleanups run first.
#undef assert
#define assert(expr)                                                                                                 \
  do {                                                                                                                \
    if (!(expr)) testAssertionFailed(#expr, __FILE__, __LINE__);                                                      \
  } while (false)

using namespace inventatory;
using namespace std;
using inventatory::label_printer_detail::estimateFont0Width;
using inventatory::label_printer_detail::fitFont0Text;
using inventatory::label_printer_detail::labelTileValue;

namespace {

#ifdef _WIN32
constexpr const char* kTestApplicationArchive = "Inventatory-win-x64.zip";
constexpr const char* kTestApplicationChecksums = "SHA256SUMS.txt";
constexpr const char* kTestApplicationInstaller = "Install-Inventatory.ps1";
#else
constexpr const char* kTestApplicationArchive = "Inventatory-linux-x64.tar.gz";
constexpr const char* kTestApplicationChecksums = "SHA256SUMS-linux.txt";
constexpr const char* kTestApplicationInstaller = "Install-Inventatory.sh";
#endif

// Runs an action on scope exit, or before a failing assert exits the process. Use it for
// state outside the temp root (for example credential-store entries) that would otherwise leak.
class TestCleanup final {
 public:
  explicit TestCleanup(function<void()> action) : action_(std::move(action)) {
    lock_guard<mutex> lock(registryMutex());
    registry().push_back(this);
  }
  ~TestCleanup() { run(); }
  TestCleanup(const TestCleanup&) = delete;
  TestCleanup& operator=(const TestCleanup&) = delete;

  static void runAllPending() {
    vector<TestCleanup*> pending;
    {
      lock_guard<mutex> lock(registryMutex());
      pending.assign(registry().rbegin(), registry().rend());
    }
    for (TestCleanup* cleanup : pending) cleanup->run();
  }

 private:
  static mutex& registryMutex() {
    static mutex instance;
    return instance;
  }
  static vector<TestCleanup*>& registry() {
    static vector<TestCleanup*> instance;
    return instance;
  }
  void run() {
    function<void()> action;
    {
      lock_guard<mutex> lock(registryMutex());
      action.swap(action_);
      auto& entries = registry();
      entries.erase(std::remove(entries.begin(), entries.end(), this), entries.end());
    }
    if (action) action();
  }

  function<void()> action_;
};

// Fixtures live in a fresh random directory removed at exit, even after a failed assert.
// Concurrent runs cannot clobber each other, and a predictable name cannot be pre-created.
// Set INVENTATORY_KEEP_TEST_TEMP=1 to keep it when investigating.
class TestTempRoot final {
 public:
  TestTempRoot() {
    random_device entropy;
    for (int attempt = 0; attempt < 100; ++attempt) {
      ostringstream name;
      name << "inventatory-tests-" << hex << setfill('0') << setw(16)
           << ((static_cast<unsigned long long>(entropy()) << 32U) | entropy());
      error_code error;
      const auto candidate = filesystem::temp_directory_path(error) / name.str();
      if (error) break;
      if (filesystem::create_directory(candidate, error) && !error) {
        filesystem::permissions(candidate, filesystem::perms::owner_all, filesystem::perm_options::replace, error);
        path_ = candidate;
        break;
      }
    }
    if (path_.empty()) {
      cerr << "Cannot create a private temporary directory for the tests\n";
      std::exit(1);
    }
  }
  ~TestTempRoot() {
#ifndef _WIN32
    // A forked test child that exits normally must not delete the parent's fixtures.
    if (getpid() != ownerProcess_) return;
#endif
    if (const char* keep = getenv("INVENTATORY_KEEP_TEST_TEMP"); keep != nullptr && string(keep) == "1") {
      cerr << "Keeping test fixtures in " << path_.string() << '\n';
      return;
    }
    error_code error;
    filesystem::remove_all(path_, error);
  }
  TestTempRoot(const TestTempRoot&) = delete;
  TestTempRoot& operator=(const TestTempRoot&) = delete;

  const filesystem::path& path() const { return path_; }

 private:
  filesystem::path path_;
#ifndef _WIN32
  const pid_t ownerProcess_ = getpid();
#endif
};

const filesystem::path& testTempRoot() {
  static const TestTempRoot root;
  return root.path();
}

// Running test's name for failure messages. Atomic because any thread may fail an assert.
atomic<const char*>& currentTestLabel() {
  static atomic<const char*> label{"(startup)"};
  return label;
}

[[noreturn]] void testAssertionFailed(const char* expression, const char* file, int line) {
  cerr << "Assertion failed: " << expression << " at " << file << ":" << line << " (in test "
       << currentTestLabel().load() << ")\n";
  TestCleanup::runAllPending();
  std::exit(1);
}

string currentPlatformReleaseFixture(string fixture) {
#ifndef _WIN32
  const auto replace = [&fixture](const string& before, const string& after) {
    size_t position = 0;
    while ((position = fixture.find(before, position)) != string::npos) {
      fixture.replace(position, before.size(), after);
      position += after.size();
    }
  };
  replace("Inventatory-win-x64.zip", kTestApplicationArchive);
  replace("SHA256SUMS.txt", kTestApplicationChecksums);
  replace("Install-Inventatory.ps1", kTestApplicationInstaller);
#endif
  return fixture;
}

#ifndef _WIN32
class ScopedEnvironment final {
 public:
  ScopedEnvironment(const char* name, const optional<string>& value) : name_(name) {
    const char* previous = getenv(name);
    if (previous != nullptr) previous_ = string(previous);
    if (value.has_value()) setenv(name, value->c_str(), 1);
    else unsetenv(name);
  }
  ~ScopedEnvironment() {
    if (previous_.has_value()) setenv(name_.c_str(), previous_->c_str(), 1);
    else unsetenv(name_.c_str());
  }
  ScopedEnvironment(const ScopedEnvironment&) = delete;
  ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;

 private:
  string name_;
  optional<string> previous_;
};

string readTextFile(const filesystem::path& path) {
  ifstream stream(path, ios::binary);
  return string((istreambuf_iterator<char>(stream)), istreambuf_iterator<char>());
}

void writeTextFile(const filesystem::path& path, const string& text, bool executable = false) {
  filesystem::create_directories(path.parent_path());
  {
    ofstream stream(path, ios::binary | ios::trunc);
    stream << text;
  }
  filesystem::permissions(path,
                          executable ? filesystem::perms::owner_all
                                     : (filesystem::perms::owner_read | filesystem::perms::owner_write),
                          filesystem::perm_options::replace);
}

bool processIsGone(pid_t process) {
  if (kill(process, 0) != 0) return errno == ESRCH;
  // An unreaped orphan shows as a zombie; it is dead all the same.
  ifstream stat("/proc/" + to_string(process) + "/stat");
  string line;
  getline(stat, line);
  const auto paren = line.rfind(')');
  return paren != string::npos && paren + 2U < line.size() && line[paren + 2U] == 'Z';
}
#endif

// DigiKey bag code as the scanner forwards it: an ISO/IEC 15434 Macro 06 envelope. Kept outside
// the POSIX-only block because every platform's tests use it.
string digiKeyBagCode(const string& partNumber, const string& manufacturerPartNumber) {
  const string rs(1, '\x1e');
  const string gs(1, '\x1d');
  const string eot(1, '\x04');
  return "[)>" + rs + "06" + gs + "P" + partNumber + gs + "1P" + manufacturerPartNumber + gs + "Q1" + rs + eot;
}

time_t localTime(int year, int month, int day, int hour = 12, int minute = 0) {
  tm value{};
  value.tm_year = year - 1900;
  value.tm_mon = month - 1;
  value.tm_mday = day;
  value.tm_hour = hour;
  value.tm_min = minute;
  value.tm_isdst = -1;
  return mktime(&value);
}

void testHistoryPagePresentationData() {
  using history_page_detail::HistoryCommitGroup;
  using history_page_detail::HistoryFieldDiff;
  using history_page_detail::HistoryRecord;
  using history_page_detail::HistorySourceFilter;

  InventoryCommit manual;
  manual.id = "manual-id";
  manual.sequence = 24;
  manual.timestamp = localTime(2026, 9, 16, 19, 27);
  manual.source = "manual";
  manual.message = "Updated inventory";
  manual.changedItemCount = 1;

  InventoryCommit corrective;
  corrective.id = "corrective-id";
  corrective.sequence = 23;
  corrective.timestamp = localTime(2026, 9, 16, 19, 20);
  corrective.source = "revert";
  corrective.message = "Restored snapshot";
  corrective.corrective = true;
  corrective.changedItemCount = 1;

  InventoryCommit digiKey;
  digiKey.id = "digikey-id";
  digiKey.sequence = 16;
  digiKey.timestamp = localTime(2026, 9, 4, 23, 47);
  digiKey.source = "digikey";
  digiKey.message = "DigiKey refresh batch";
  digiKey.changedItemCount = 94;

  InventoryCommit checkpoint;
  checkpoint.id = "checkpoint-id";
  checkpoint.sequence = 15;
  checkpoint.timestamp = localTime(2026, 9, 4, 18, 24);
  checkpoint.source = "checkpoint";
  checkpoint.message = "Before reorg";
  checkpoint.checkpoint = true;

  const vector<InventoryCommit> commits = {manual, corrective, digiKey, checkpoint};
  assert(history_page_detail::historyCommitType(manual) == "MANUAL");
  assert(history_page_detail::historyCommitType(corrective) == "CORRECTIVE");
  assert(history_page_detail::historyCommitType(digiKey) == "DIGIKEY");
  assert(history_page_detail::historyCommitType(checkpoint) == "CHECKPOINT");
  assert(history_page_detail::historyCommitImpactSummary(manual) == "1 part changed");
  assert(history_page_detail::historyCommitImpactSummary(digiKey) == "94 parts changed");
  assert(history_page_detail::historyCommitImpactSummary(checkpoint) == "No inventory changes");

  const auto correctiveOnly = history_page_detail::filteredHistoryIndices(commits, {}, HistorySourceFilter::Corrective);
  assert((correctiveOnly == vector<size_t>{1}));
  const auto searchResults = history_page_detail::filteredHistoryIndices(commits, "refresh", HistorySourceFilter::All);
  assert((searchResults == vector<size_t>{2}));
  const auto messageAndTypeResults =
      history_page_detail::filteredHistoryIndices(commits, "DIGI", HistorySourceFilter::All);
  assert((messageAndTypeResults == vector<size_t>{2}));

  const auto groups = history_page_detail::groupedHistoryCommits(commits, {}, HistorySourceFilter::All,
                                                                  localTime(2026, 9, 16, 20));
  assert(groups.size() == 2);
  assert(groups[0].label == "Today");
  assert((groups[0].indices == vector<size_t>{0, 1}));
  assert(groups[1].label == "Sep 04, 2026");
  assert((groups[1].indices == vector<size_t>{2, 3}));

  InventoryCommit legacyMessage;
  legacyMessage.message = "Updated inventory · 1 part, 0 racks";
  assert(history_page_detail::historyCommitDisplayMessage(legacyMessage) == "Updated inventory");

  HistoryRecord record;
  record.entityType = "item";
  record.entityId = "item-id";
  record.label = "RES-10K";
  record.changes = {
      {"item", "item-id", "RES-10K", "record", "", "modified"},
      {"item", "item-id", "RES-10K", "quantity", "8", "12"},
      {"item", "item-id", "RES-10K", "location", "R2-B3", "R2-B4"},
  };
  const auto diffs = history_page_detail::historyFieldDiffs(record);
  assert(diffs.size() == 2);
  assert((diffs[0].field == "Quantity" && diffs[0].previous == "8" && diffs[0].next == "12"));
  assert((diffs[1].field == "Location" && diffs[1].previous == "R2-B3" && diffs[1].next == "R2-B4"));

  HistoryRecord providerRecord;
  providerRecord.entityType = "item";
  providerRecord.entityId = "provider-item";
  providerRecord.label = "Provider item";
  providerRecord.changes.push_back({"item", "provider-item", "Provider item", "parameters",
                                    "Quantity Available=118283;Package=0603",
                                    "Quantity Available=117833;Package=0603"});
  providerRecord.changes.push_back({"item", "provider-item", "Provider item", "vendor parameters",
                                    "Stock=118283", "Stock=117833"});
  providerRecord.changes.push_back({"item", "provider-item", "Provider item", "quantity", "7", "12"});
  const auto providerDiffs = history_page_detail::historyFieldDiffs(providerRecord);
  assert(providerDiffs.size() == 1);
  assert(providerDiffs.front().field == "Quantity");
  assert(providerDiffs.front().previous == "7");
  assert(providerDiffs.front().next == "12");
}

#ifndef _WIN32
void testAtomicFileLinks() {
  const auto root = testTempRoot() / ("inventatory-atomic-file-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  filesystem::create_directories(root / "real");
  filesystem::create_directories(root / "config");
  string error;

  // Plain replacement leaves exactly one file behind.
  assert(writeFileAtomically(root / "config" / "plain.conf", "first", &error));
  assert(writeFileAtomically(root / "config" / "plain.conf", "second", &error));
  assert(readTextFile(root / "config" / "plain.conf") == "second");
  size_t entries = 0;
  for (const auto& entry : filesystem::directory_iterator(root / "config")) {
    (void)entry;
    ++entries;
  }
  assert(entries == 1);
  assert(writeFileAtomically(root / "config" / "nested" / "deeper.conf", "created", &error));

  // A dotfile-managed symlink stays a link; its target gets the content.
  writeTextFile(root / "real" / "settings.conf", "old");
  filesystem::create_symlink("../real/settings.conf", root / "config" / "settings.conf");
  assert(writeFileAtomically(root / "config" / "settings.conf", "new", &error));
  assert(filesystem::is_symlink(root / "config" / "settings.conf"));
  assert(filesystem::read_symlink(root / "config" / "settings.conf") == filesystem::path("../real/settings.conf"));
  assert(readTextFile(root / "real" / "settings.conf") == "new");
  entries = 0;
  for (const auto& entry : filesystem::directory_iterator(root / "real")) {
    (void)entry;
    ++entries;
  }
  assert(entries == 1);

  // A link whose target does not exist yet creates the target.
  filesystem::create_symlink((root / "real" / "later.conf").string(), root / "config" / "later.conf");
  assert(writeFileAtomically(root / "config" / "later.conf", "created through link", &error));
  assert(filesystem::is_symlink(root / "config" / "later.conf"));
  assert(readTextFile(root / "real" / "later.conf") == "created through link");

  // A symlink cycle cannot be followed, so the write replaces the link itself.
  filesystem::create_symlink("loop-b.conf", root / "config" / "loop-a.conf");
  filesystem::create_symlink("loop-a.conf", root / "config" / "loop-b.conf");
  assert(writeFileAtomically(root / "config" / "loop-a.conf", "loop", &error));
  assert(readTextFile(root / "config" / "loop-a.conf") == "loop");

  // Sync helpers succeed on existing paths and report missing ones.
  assert(syncFile(root / "real" / "settings.conf", &error));
  assert(syncDirectory(root / "real", &error));
  assert(!syncFile(root / "real" / "missing.conf", &error) && !error.empty());
  assert(!syncDirectory(root / "real" / "missing-directory", &error) && !error.empty());
  filesystem::remove_all(root, ignored);
}
#endif

void testHistoryPageLayoutData() {
  const auto wide = history_page_detail::historyPaneWidths(179);
  assert(wide[0] == 89);
  assert(wide[1] == 89);
  assert(wide[0] + wide[1] + 1 == 179);

  const auto minimum = history_page_detail::historyPaneWidths(98);
  assert(minimum[0] == 48);
  assert(minimum[1] == 49);
  assert(minimum[0] + minimum[1] + 1 == 98);
}

#ifndef _WIN32
// A workspace with one stocked item and its commit history.
void createTransferTestWorkspace(const filesystem::path& folder) {
  filesystem::create_directories(folder);
  InventoryStore store;
  InventoryItem item;
  item.id = "link-item";
  item.partName = "Link resistor";
  item.category = "Resistors";
  item.quantity = 7;
  item.lastUpdated = 1710000000;
  store.items().push_back(item);
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(folder / "inventory.db"));
  assert(ensureInventoryCommitHistory(folder / "inventory.db", store));
}

void testBackupAndRestoreThroughDataFolderLinks() {
  const auto root = testTempRoot() / ("inventatory-transfer-link-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  const auto source = root / "source";
  createTransferTestWorkspace(source);
  AppSettings sourceSettings;
  sourceSettings.dataDirectory = source;
  sourceSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(root / "source-settings.conf", sourceSettings));

  // A data folder that is a link can be backed up.
  const auto linkedSource = root / "linked-source";
  filesystem::create_directory_symlink(source, linkedSource);
  string error;
  assert(createInventatoryBackup(linkedSource, root / "source-settings.conf", root / "bundle", "1.0.0", error));
  assert(validateInventatoryBackup(root / "bundle", error));
  assert(!createInventatoryBackup(root / "no-such-folder", root / "source-settings.conf", root / "bundle-2", "1.0.0", error));
  filesystem::create_directory_symlink(root / "missing-folder", root / "dangling");
  assert(!createInventatoryBackup(root / "dangling", root / "source-settings.conf", root / "bundle-3", "1.0.0", error));
  assert(error.find("link") != string::npos);

  // Restore through a linked data folder activates the real folder and keeps the link.
  const auto realTarget = root / "real-target";
  filesystem::create_directories(realTarget);
  InventoryStore oldStore;
  InventoryItem oldItem;
  oldItem.id = "old-item";
  oldItem.partName = "Old stock";
  oldStore.items().push_back(oldItem);
  assert(oldStore.save(realTarget / "inventory.db"));
  writeTextFile(realTarget / "notes.txt", "user file");
  const auto linkedTarget = root / "linked-target";
  filesystem::create_directory_symlink(realTarget, linkedTarget);
  AppSettings targetSettings;
  targetSettings.dataDirectory = linkedTarget;
  targetSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(root / "target-settings.conf", targetSettings));
  assert(restoreInventatoryBackup(root / "bundle", linkedTarget, root / "target-settings.conf", error));
  assert(filesystem::is_symlink(linkedTarget));
  InventoryStore restored;
  assert(restored.load(linkedTarget / "inventory.db"));
  assert(restored.items().size() == 1 && restored.items().front().id == "link-item");
  assert(readTextFile(realTarget / "notes.txt") == "user file");
  // Settings keep naming the link, so retargeting it later still works.
  {
    AppSettings afterRestore;
    assert(loadAppSettings(root / "target-settings.conf", afterRestore));
    assert(afterRestore.dataDirectory == linkedTarget);
  }

  // A link that leads nowhere is refused with a message that names the link.
  assert(!restoreInventatoryBackup(root / "bundle", root / "dangling", root / "target-settings.conf", error));
  assert(error.find("link") != string::npos);
  filesystem::remove_all(root, ignored);
}
#endif

void testPrimaryNavigationContract() {
  const auto& entries = inventatory::app_navigation::primaryNavigationEntries();
  assert(entries.size() == 6);
  const std::array<std::string, 6> expectedIds = {"stock", "racks", "import", "projects", "history", "settings"};
  const std::array<std::string, 6> expectedLabels = {"Stock", "Racks", "Import", "Projects", "History", "Settings"};
  for (size_t index = 0; index < entries.size(); ++index) {
    assert(entries[index].shortcut == static_cast<char>('1' + index));
    assert(std::string(entries[index].id) == expectedIds[index]);
    assert(std::string(entries[index].label) == expectedLabels[index]);
    assert(static_cast<unsigned int>(entries[index].page) == index);
  }
  assert(inventatory::app_navigation::primaryNavigationEntryForShortcut('1') == &entries[0]);
  assert(inventatory::app_navigation::primaryNavigationEntryForShortcut('6') == &entries[5]);
  assert(inventatory::app_navigation::primaryNavigationEntryForShortcut('7') == nullptr);
}

void testSplitPartNameSeparatesTypeValueAndSpec() {
  const auto expectSplit = [](const string& name, const string& type, const string& value, const string& spec) {
    const auto parts = splitPartName(name);
    assert(parts.type == type);
    assert(parts.value == value);
    assert(parts.spec == spec);
  };
  expectSplit("CAP CER 0.1UF 16V X7R 0603", "CAP CER", "0.1UF", "16V X7R 0603");
  expectSplit("RES 470 OHM 1% 1/4W 1206", "RES", "470 OHM", "1% 1/4W 1206");
  expectSplit("IC REG BUCK 3.3V 2A TSOT23-6", "IC REG BUCK", "3.3V", "2A TSOT23-6");
  expectSplit("DIODE SCHOTTKY 40V 1A DO41", "DIODE SCHOTTKY", "40V", "1A DO41");
  // A package code is specification when a real value follows it.
  expectSplit("CAP CER 0603 10NF 16V X7R 10%", "CAP CER 0603", "10NF", "16V X7R 10%");
  expectSplit("CAP CER 0603", "CAP CER", "0603", "");
  // No recognizable value: the whole name is the value, so nothing is dropped.
  expectSplit("STM32F103C8T6", "", "STM32F103C8T6", "");
  expectSplit("", "", "", "");
  // Runs of whitespace collapse, and a name that starts with its value has no type.
  expectSplit("  CAP   CER  1UF ", "CAP CER", "1UF", "");
  expectSplit("10K RESISTOR", "", "10K", "RESISTOR");
  // Re-joining the pieces yields the original words.
  const string original = "FIXED IND 1.5UH 6A 25 MOHM SMD";
  const auto parts = splitPartName(original);
  assert(parts.type + " " + parts.value + " " + parts.spec == original);
}

void testQuantityColorSeparatesOutLowAndHealthyStock() {
  applyUiAppearance(AppearanceSettings{});
  InventoryItem item;
  item.reorderThreshold = 5;
  item.quantity = 0;
  assert(uiQuantityColor(item, 5) == uiDangerColor());
  item.quantity = 3;
  assert(uiQuantityColor(item, 5) == uiWarnColor());
  item.quantity = 5;
  assert(uiQuantityColor(item, 5) == uiWarnColor());
  item.quantity = 6;
  assert(uiQuantityColor(item, 5) == uiPrimaryText());
  // Low and out are distinct hues so state never rests on brightness alone.
  assert(!(uiWarnColor() == uiDangerColor()));
  assert(AppearanceSettings{}.theme == AppearanceTheme::Light);
  assert(AppearanceSettings{}.colors == kLightAppearancePalette);
}

// Focus is tracked by target id, so a changing target list cannot send Enter to another control.
// Only Tab creates a focus.
void testUiFocusTracking() {
  using inventatory::ui_focus::Candidate;
  namespace uf = inventatory::ui_focus;
  std::vector<Candidate> targets = {
      {"nav.stock", true, true}, {"row.a", true, true},  {"row.b", true, true},
      {"hidden", false, true},   {"static", true, false}, {"stock.print", true, true}};

  // Tab walks focusable, enabled targets in order and wraps.
  std::string focus;
  focus = uf::next(targets, focus, 1);
  assert(focus == "nav.stock");
  focus = uf::next(targets, focus, 1);
  assert(focus == "row.a");
  focus = uf::next(targets, "row.b", 1);
  assert(focus == "stock.print");  // skips disabled and non-focusable targets
  assert(uf::next(targets, "stock.print", 1) == "nav.stock");
  // Shift+Tab with no focus lands on the last target, not the one before it.
  assert(uf::next(targets, "", -1) == "stock.print");
  assert(uf::next(targets, "nav.stock", -1) == "stock.print");
  assert(uf::next(targets, "stock.print", -1) == "row.b");

  // The focus follows the id when the list changes between frames.
  std::vector<Candidate> filtered = {{"nav.stock", true, true}, {"row.b", true, true}, {"stock.print", true, true}};
  assert(uf::next(filtered, "row.b", 1) == "stock.print");
  assert(uf::indexOf(filtered, "row.a") == -1);
  // A focus that vanished starts over instead of pointing at a stranger.
  assert(!uf::isActivatable(filtered, "row.a"));
  assert(uf::isActivatable(filtered, "row.b"));
  assert(uf::next(filtered, "row.a", 1) == "nav.stock");

  assert(uf::next({}, "", 1).empty());
  assert(uf::next({{"off", false, true}}, "", 1).empty());
  assert(!uf::isActivatable({{"off", false, true}}, "off"));
}

// The header drops the clock before the Actions control runs out of room.
void testHeaderClockYieldsToActionsControl() {
  using inventatory::app_navigation::HeaderClock;
  using inventatory::app_navigation::headerClockFor;
  // Brand (13) + six destinations (63) + " Actions " (9) = 85 fixed columns.
  constexpr int kFixed = 85;
  assert(headerClockFor(91, kFixed) == HeaderClock::Hidden);
  assert(headerClockFor(92, kFixed) == HeaderClock::Compact);
  assert(headerClockFor(100, kFixed) == HeaderClock::Compact);
  assert(headerClockFor(105, kFixed) == HeaderClock::Compact);
  assert(headerClockFor(106, kFixed) == HeaderClock::Full);
  assert(headerClockFor(120, kFixed) == HeaderClock::Full);
  assert(headerClockFor(240, kFixed) == HeaderClock::Full);
  // Whatever clock is chosen, the row must not overflow.
  for (int width = 100; width <= 240; ++width) {
    int used = kFixed;
    switch (headerClockFor(width, kFixed)) {
      case HeaderClock::Full: used += inventatory::app_navigation::kHeaderClockFullColumns; break;
      case HeaderClock::Compact: used += inventatory::app_navigation::kHeaderClockCompactColumns; break;
      case HeaderClock::Hidden: break;
    }
    assert(used <= width);
  }
}

// Each group header appears once, and the cursor row stays visible when scrolling.
void testActionSheetLayout() {
  namespace as = inventatory::action_sheet;
  const std::vector<std::string> stock = {
      "Edit",  "Edit",   "Edit",  "Edit",   "Edit",  "Links", "Links", "Links",  "Print", "Print",  "Go",    "View",
      "View",  "System", "Search", "System", "System", "System", "Data", "Data",  "Data",  "System", "Search"};
  assert(stock.size() == 23);

  // Merging repeated groups keeps the registry order inside each group.
  const auto order = as::groupedOrder(stock);
  assert(order.size() == stock.size());
  std::vector<std::string> ordered;
  for (const auto index : order) ordered.push_back(stock[index]);
  size_t headers = 0;
  for (size_t index = 0; index < ordered.size(); ++index) {
    if (index == 0 || ordered[index] != ordered[index - 1]) ++headers;
  }
  assert(headers == 8);  // Edit Links Print Go View System Search Data
  assert(as::rowCountFor(ordered) == stock.size() + 8);
  for (size_t index = 1; index < order.size(); ++index) {
    if (stock[order[index]] == stock[order[index - 1]]) assert(order[index] > order[index - 1]);
  }
  // The unmerged list needed one header per run of groups.
  assert(as::rowCountFor(stock) > as::rowCountFor(ordered));

  // At 30 rows the sheet uses at most 18 body rows, and the whole sheet must fit the terminal.
  assert(as::maxBodyRows(30) == 18);
  assert(as::maxBodyRows(30) + as::kTitleRows + as::kChromeRows + as::kMinPageRows <= 30);
  assert(as::maxBodyRows(10) == as::kMinBodyRows);
  assert(as::maxBodyRows(60) > as::maxBodyRows(30));

  const auto rows = as::rowsFor(ordered);
  for (int terminalRows : {30, 31, 45, 80}) {
    const size_t maxRows = static_cast<size_t>(as::maxBodyRows(terminalRows));
    for (size_t action = 0; action < ordered.size(); ++action) {
      const auto cursor = as::rowOfAction(rows, action);
      const auto window = as::windowFor(rows.size(), cursor, maxRows);
      assert(window.count <= maxRows);
      assert(window.count == std::min(maxRows, rows.size()));
      assert(window.first <= cursor && cursor < window.first + window.count);  // cursor row is drawn
      assert(window.first + window.count <= rows.size());
    }
  }
  // Small lists are never windowed; windows move one row at a time with the cursor.
  assert(as::windowFor(10, 9, 18).first == 0 && as::windowFor(10, 9, 18).count == 10);
  size_t previous = as::windowFor(rows.size(), 0, 18).first;
  assert(previous == 0);
  for (size_t cursor = 1; cursor < rows.size(); ++cursor) {
    const auto first = as::windowFor(rows.size(), cursor, 18).first;
    assert(first >= previous && first - previous <= 1);
    previous = first;
  }
  assert(as::windowFor(0, 0, 18).count == 0);
  assert(as::windowFor(5, 3, 0).count == 0);
}

// A pre-filled prompt acts like a selected field: the first digit replaces the default.
void testNumericPromptReplacesDefault() {
  namespace np = inventatory::numeric_prompt;
  std::string buffer = "5";
  bool replace = true;
  assert(np::applyDigit(buffer, '1', replace, 9));
  assert(buffer == "1" && !replace);  // "5" then "10" must never become "510"
  assert(np::applyDigit(buffer, '0', replace, 9));
  assert(buffer == "10");
  assert(!np::applyDigit(buffer, 'x', replace, 9) && buffer == "10");  // non-digits are ignored

  // Backspace edits the default as text and ends replacement.
  buffer = "25";
  replace = true;
  assert(np::applyBackspace(buffer, replace));
  assert(buffer == "2" && !replace);
  assert(np::applyDigit(buffer, '7', replace, 9));
  assert(buffer == "27");

  // A non-pre-filled prompt just appends and honours the digit limit.
  buffer.clear();
  replace = false;
  for (char ch : std::string("123456789")) assert(np::applyDigit(buffer, ch, replace, 9));
  assert(!np::applyDigit(buffer, '0', replace, 9) && buffer == "123456789");
  assert(!np::applyBackspace(buffer = "", replace));
}

// Below 100x30 the resize notice replaces the workspace and input is ignored.
void testTerminalSizeGate() {
  namespace nav = inventatory::app_navigation;
  assert(!nav::terminalTooSmall(100, 30));
  assert(!nav::terminalTooSmall(240, 60));
  assert(nav::terminalTooSmall(99, 30));
  assert(nav::terminalTooSmall(100, 29));
  assert(nav::terminalTooSmall(80, 24));
}

// Discarding in-memory work needs a second request inside the window.
void testConfirmGuard() {
  namespace cg = inventatory::confirm_guard;
  std::time_t armed = 0;
  const std::time_t now = 1000;
  assert(cg::confirmed(now, armed, 6, false) && armed == 0);  // nothing to lose: no prompt
  assert(!cg::confirmed(now, armed, 6, true));                 // first request only arms
  assert(armed == now + 6);
  assert(cg::confirmed(now + 3, armed, 6, true) && armed == 0);  // repeat inside the window confirms
  assert(!cg::confirmed(now + 10, armed, 6, true));              // a fresh request re-arms
  assert(!cg::confirmed(now + 20, armed, 6, true));              // an expired window never confirms
  assert(armed == now + 26);
  assert(cg::confirmed(now + 26, armed, 6, true));
  assert(cg::confirmed(now + 30, armed, 6, false) && armed == 0);
}

void testUiDeleteConfirmationLayout() {
  // Without cooldown (secondsLeft == 0): direct Enter confirmation, no timer mention
  {
    auto el = inventatory::uiDeleteConfirmation(ftxui::text("background"), 80, "Delete item", "part", "100nF capacitor", 0);
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(20));
    ftxui::Render(screen, el);
    const auto str = screen.ToString();
    assert(str.find("Are you sure you want to delete this part from the database?") != string::npos);
    assert(str.find("Selected: 100nF capacitor") != string::npos);
    assert(str.find("Press Enter to confirm.") != string::npos);
    assert(str.find("Press Esc to cancel.") != string::npos);
    assert(str.find("timer") == string::npos);
    assert(str.find("remaining") == string::npos);
  }
  // With cooldown (secondsLeft > 0): timer unlock notice and remaining seconds shown
  {
    auto el = inventatory::uiDeleteConfirmation(ftxui::text("background"), 80, "Delete rack", "rack", "R1", 3);
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(20));
    ftxui::Render(screen, el);
    const auto str = screen.ToString();
    assert(str.find("Are you sure you want to delete this rack from the database?") != string::npos);
    assert(str.find("Selected: R1") != string::npos);
    assert(str.find("Press Enter to confirm after the timer unlocks.") != string::npos);
    assert(str.find("Press Esc to cancel.") != string::npos);
    assert(str.find("3 seconds remaining") != string::npos);
  }
}

// UI text helpers measure and cut in cells, never inside a UTF-8 sequence.
namespace {
bool wellFormedUtf8(const std::string& text) {
  size_t index = 0;
  while (index < text.size()) {
    const auto lead = static_cast<unsigned char>(text[index]);
    size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 0;
    if (length == 0 || index + length > text.size()) return false;
    for (size_t offset = 1; offset < length; ++offset) {
      if ((static_cast<unsigned char>(text[index + offset]) & 0xC0U) != 0x80U) return false;
    }
    index += length;
  }
  return true;
}
}  // namespace

void testUtf8AwareTextLayout() {
  using inventatory::displayWidth;
  using inventatory::ellipsize;
  using inventatory::takeCells;
  using inventatory::wrapText;

  const std::string capacitor = "Kondensator 1000\xC2\xB5" "F";  // 18 cells, 19 bytes
  assert(capacitor.size() == 19 && displayWidth(capacitor) == 18);
  assert(ellipsize(capacitor, 18) == capacitor);                    // fits: nothing is dropped early
  assert(ellipsize(capacitor, 17) == "Kondensator 10...");
  assert(displayWidth("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E") == 6);  // wide glyphs count 2 cells

  const std::vector<std::string> samples = {
      capacitor, "\xCE\xA9mega 10k\xCE\xA9 \xC2\xB1" "1% 25\xC2\xB0" "C", "Pojemno\xC5\x9B\xC4\x87 kondensatora ceramicznego",
      "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x83\x86\xE3\x82\xAD\xE3\x82\xB9\xE3\x83\x88", "e\xCC\x81" "e\xCC\x81" "e\xCC\x81" "e\xCC\x81"};
  for (const auto& sample : samples) {
    for (size_t limit = 1; limit <= 24; ++limit) {
      const auto cut = ellipsize(sample, limit);
      assert(wellFormedUtf8(cut));
      assert(displayWidth(cut) <= limit);
      assert(wellFormedUtf8(takeCells(sample, limit)));
      assert(displayWidth(takeCells(sample, limit)) <= limit);
    }
    for (int width = 1; width <= 24; ++width) {
      std::string rejoined;
      for (const auto& line : wrapText(sample, width)) {
        assert(wellFormedUtf8(line));
        // A double-width glyph cannot be split, so a 1-cell line may hold one 2-cell glyph.
        assert(displayWidth(line) <= static_cast<size_t>(std::max(width, 2)));
        rejoined += line;
      }
      std::string expected;
      for (char ch : sample) if (ch != ' ') expected.push_back(ch);
      assert(wellFormedUtf8(rejoined));
      std::string rejoinedNoSpace;
      for (char ch : rejoined) if (ch != ' ') rejoinedNoSpace.push_back(ch);
      assert(rejoinedNoSpace == expected);  // wrapping neither loses nor splits a character
    }
  }
  // A long unbroken word is hard-wrapped instead of overflowing.
  const auto url = wrapText("https://example.com/a-very-long-datasheet-path/part.pdf", 20);
  assert(url.size() == 3);  // 55 characters at width 20: 20 + 20 + 15
  for (const auto& line : url) assert(displayWidth(line) <= 20);
  assert(wrapText("alpha beta gamma", 11) == (std::vector<std::string>{"alpha beta", "gamma"}));
  assert(wrapText("", 10) == std::vector<std::string>{""});
  assert(wrapText("x", 0).empty());
}

#ifndef _WIN32
void testRestoreKeepsMachineSpecificSettings() {
  const auto root = testTempRoot() / ("inventatory-transfer-local-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  const auto source = root / "source";
  createTransferTestWorkspace(source);

  // The bundle comes from a computer with the background service on another port.
  AppSettings bundleSettings;
  bundleSettings.dataDirectory = source;
  bundleSettings.completedOnboardingVersion = 1;
  bundleSettings.backgroundServiceEnabled = true;
  bundleSettings.backgroundConsentAsked = true;
  bundleSettings.deviceServicePort = 7070;
  assert(saveAppSettings(root / "source-settings.conf", bundleSettings));
  string error;
  assert(createInventatoryBackup(source, root / "source-settings.conf", root / "bundle", "1.0.0", error));

  const auto target = root / "target";
  filesystem::create_directories(target);
  AppSettings localSettings;
  localSettings.dataDirectory = target;
  localSettings.completedOnboardingVersion = 1;
  localSettings.backgroundServiceEnabled = false;
  localSettings.backgroundConsentAsked = false;
  localSettings.deviceServicePort = 9191;
  assert(saveAppSettings(root / "local-settings.conf", localSettings));
  assert(restoreInventatoryBackup(root / "bundle", target, root / "local-settings.conf", error));
  AppSettings afterRestore;
  assert(loadAppSettings(root / "local-settings.conf", afterRestore));
  // Machine-specific state is not taken from the bundle; workspace state still is.
  assert(!afterRestore.backgroundServiceEnabled && !afterRestore.backgroundConsentAsked);
  assert(afterRestore.deviceServicePort == 9191);
  assert(afterRestore.completedOnboardingVersion == 1 && afterRestore.dataDirectory == target);

  // Without settings, a computer starts from defaults, not the bundle's machine state.
  const auto freshTarget = root / "fresh-target";
  assert(restoreInventatoryBackup(root / "bundle", freshTarget, root / "fresh-settings.conf", error));
  AppSettings fresh;
  assert(loadAppSettings(root / "fresh-settings.conf", fresh));
  assert(!fresh.backgroundServiceEnabled && !fresh.backgroundConsentAsked);
  assert(fresh.deviceServicePort == AppSettings{}.deviceServicePort);
  filesystem::remove_all(root, ignored);
}
#endif

#ifndef _WIN32
// Non-private addresses are refused before any D-Bus traffic, so the results do not depend on
// whether avahi-daemon runs on the test machine.
void testLinuxMdnsRefusesNonPrivateInterfaces() {
  MdnsService service;
  service.stop();  // stop() without a prior start() is a no-op
  assert(!service.running());
  assert(!service.start(4567, "127.0.0.1"));       // loopback is never advertised
  assert(!service.start(4567, "0.0.0.0"));         // wildcard is not a private LAN address
  assert(!service.start(4567, ""));                // no bound address
  assert(!service.start(4567, "not-an-address"));  // not parseable as an interface address
  assert(!service.start(4567, "203.0.113.77"));    // documentation range: public, never assigned
  assert(!service.running());
  service.stop();
  service.stop();  // stop() is idempotent
  assert(!service.running());
}
#endif

bool setScannerTestAddress(sockaddr_in& address) {
  const auto privateAddresses = privateLocalAddresses();
  const string host = privateAddresses.empty() ? "127.0.0.1" : privateAddresses.front();
#ifdef _WIN32
  return InetPtonA(AF_INET, host.c_str(), &address.sin_addr) == 1;
#else
  return inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1;
#endif
}

string sendLocalHttpRequest(uint16_t port, const string& request, int receiveTimeout = 3000) {
  NativeSocket client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(client != kInvalidSocket);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  assert(setScannerTestAddress(address));
  address.sin_port = htons(port);
  assert(connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  assert(send(client, request.data(), static_cast<int>(request.size()), 0) == static_cast<int>(request.size()));

#ifdef _WIN32
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receiveTimeout), sizeof(receiveTimeout));
#else
  timeval timeout{};
  timeout.tv_sec = receiveTimeout / 1000;
  timeout.tv_usec = (receiveTimeout % 1000) * 1000;
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
  string response;
  array<char, 1024> buffer{};
  int received = 0;
  while ((received = recv(client, buffer.data(), static_cast<int>(buffer.size()), 0)) > 0) {
    response.append(buffer.data(), static_cast<size_t>(received));
  }
  closeSocket(client);
  return response;
}

// A free port, so tests never rely on a fixed one. Another process may claim it before start();
// the server then falls forward, and tests read the real port from port(). Ports within 20 of an
// earlier one handed out in this run are skipped.
uint16_t freeScannerTestPort() {
  static set<uint16_t> handedOut;
#ifdef _WIN32
  WSADATA winsock{};
  assert(WSAStartup(MAKEWORD(2, 2), &winsock) == 0);
#endif
  uint16_t chosen = 0;
  for (int attempt = 0; attempt < 100 && chosen == 0; ++attempt) {
    NativeSocket probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(probe != kInvalidSocket);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    assert(setScannerTestAddress(address));
    address.sin_port = 0;  // Let the OS pick an unused port.
    assert(::bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t addressSize = sizeof(address);
    assert(getsockname(probe, reinterpret_cast<sockaddr*>(&address), &addressSize) == 0);
    closeSocket(probe);
    const uint16_t port = ntohs(address.sin_port);
    bool clear = port <= 65535 - 40;
    for (const uint16_t used : handedOut) {
      if (port + 20 > used && port < used + 20) clear = false;
    }
    if (clear) chosen = port;
  }
#ifdef _WIN32
  WSACleanup();
#endif
  assert(chosen != 0);
  handedOut.insert(chosen);
  return chosen;
}

NativeSocket connectSlowLocalClient(uint16_t port) {
  NativeSocket client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(client != kInvalidSocket);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  assert(setScannerTestAddress(address));
  address.sin_port = htons(port);
  assert(connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  const string partialRequest = "POST /api/v1/device/sync HTTP/1.1\r\nHost: 127.0.0.1\r\n";
  assert(send(client, partialRequest.data(), static_cast<int>(partialRequest.size()), 0) ==
         static_cast<int>(partialRequest.size()));
  return client;
}

string signedSyncRequest(const string& token, const string& deviceId, uint64_t counter, const string& body) {
  ostringstream request;
  request << "POST /api/v1/device/sync HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n";
  request << "Content-Length: " << body.size() << "\r\n";
  request << "X-Inventatory-Protocol: " << kInventatoryScanTransportProtocolVersion << "\r\n";
  request << "X-Inventatory-Device: " << deviceId << "\r\n";
  request << "X-Inventatory-Counter: " << counter << "\r\n";
  request << "X-Inventatory-Mac: "
          << deviceRequestMac(token, "POST", "/api/v1/device/sync", deviceId, counter, body) << "\r\n\r\n";
  request << body;
  return request.str();
}

vector<InventoryItem> makeSampleInventory() {
  vector<InventoryItem> items;

  items.push_back({
      "res-0603-10k",
      "10k Resistor 0603",
      "Yageo",
      "Resistors",
      180,
      50,
      "Shelf A3",
      {"0603", "1%", "rohs"},
      {{"Resistance", "10k Ohm"}, {"Power", "0.1W"}, {"Package", "0603"}},
      "General purpose pull-up and divider resistor.",
      "311-10.0KHRCT-ND",
      "https://www.digikey.com/en/products/detail/yageo/RC0603FR-0710KL/729604",
      "https://www.digikey.com/en/products/detail/yageo/RC0603FR-0710KL/729604",
      "synced",
      "RC0603FR-0710KL",
      1710000000, "", 0, "", "", "", RackAssignmentMode::Automatic, "", {}, {},
  });

  items.push_back({
      "esp32-s3-module",
      "ESP32-S3 Module",
      "Espressif",
      "MCUs",
      4,
      10,
      "ESD Drawer",
      {"wifi", "bluetooth", "module"},
      {{"Core", "Xtensa LX7"}, {"Flash", "16MB"}, {"Package", "Module"}},
      "Used for integration prototypes and test rigs.",
      "1965-ESP32-S3-MODULE-ND",
      "https://www.digikey.com/en/products/detail/espressif-systems/ESP32-S3/15240400",
      "https://www.digikey.com/en/products/detail/espressif-systems/ESP32-S3/15240400",
      "synced",
      "ESP32-S3-WROOM-1",
      1710000100, "", 0, "", "", "", RackAssignmentMode::Automatic, "", {}, {},
  });

  ensureInventoryIdentifiers(items);
  return items;
}

class MockPrinterBackend final : public PrinterBackend {
 public:
  vector<PrinterQueueInfo> enumeratePrinters() const override {
    return printers_;
  }

  PrinterCheckResult probePrinter(const string& printerName) const override {
    if (printerName == configuredName_) {
      return {true, "Ready"};
    }
    return {false, "Queue not found"};
  }

  bool sendRawJob(const string& printerName, const string& jobName, const string& zpl, string* error) const override {
    lastPrinterName_ = printerName;
    lastJobName_ = jobName;
    lastZpl_ = zpl;
    if (printerName != configuredName_) {
      if (error != nullptr) {
        *error = "Wrong printer";
      }
      return false;
    }
    return true;
  }

  vector<PrinterQueueInfo> printers_ = {
      {"ZDesigner LP 2824 Plus (ZPL)", "ZDesigner", "USB001", "Ready", true, true},
      {"Microsoft Print to PDF", "Microsoft", "PORTPROMPT:", "Ready", false, true},
  };
  string configuredName_ = "ZDesigner LP 2824 Plus (ZPL)";
  mutable string lastPrinterName_;
  mutable string lastJobName_;
  mutable string lastZpl_;
};

string labelTile(const InventatoryLabelPlan& plan, const string& caption) {
  for (const auto& tile : plan.parameters) {
    if (tile.caption == caption) return tile.value;
  }
  return {};
}

size_t zplOccurrences(const string& zpl, const string& needle) {
  size_t count = 0;
  for (auto at = zpl.find(needle); at != string::npos; at = zpl.find(needle, at + needle.size())) ++count;
  return count;
}

}  // namespace

// Forward declarations for physical value tests
void testPhysicalValueParsing();
void testPhysicalValueMatching();
void testInductanceTextScanner();
void testLabelTextScannersAreLinear();
void testDigiKeyPackageSearchIsBounded();
void testPhysicalValueSearchIntegration();
void testPhysicalValueCommaDecimalLocale();
void testClosestValueSearchStaysWithinFamilyAndBand();
void testDecimalParsingCommaLocale();
#ifndef _WIN32
void testLabelValuesIdenticalInEveryLocale();
void testProcessLocaleIsMachineFormatForEveryLanguage();
#endif
void testStockFilterState();

void testStockFilterState() {
  // Panel rows and option counts. Clamping keeps focus inside a row.
  assert(stockFilterOptionCount(0) == 3);
  assert(stockFilterOptionCount(1) == 5);
  assert(stockFilterOptionCount(2) == 1);
  assert(clampStockFilterOption(0, 7) == 2);
  assert(clampStockFilterOption(1, -1) == 0);
  assert(clampStockFilterOption(2, 3) == 0);

  // Panel positions round-trip, so the applied option is marked on its own row.
  assert(stockSortOrderAt(0) == StockSortOrder::Az);
  assert(stockSortOrderAt(1) == StockSortOrder::Za);
  assert(stockSortOrderAt(2) == StockSortOrder::Quantity);
  for (int option = 0; option < kStockSortOptionCount; ++option) {
    assert(stockSortOrderIndex(stockSortOrderAt(option)) == option);
  }
  assert(stockDateFilterAt(4) == StockDateFilter::OlderThan30Days);
  for (int option = 0; option < kStockDateFilterOptionCount; ++option) {
    assert(stockDateFilterIndex(stockDateFilterAt(option)) == option);
  }

  // Header summary names the sort and the date filter in use.
  assert(stockFilterSummary(StockSortOrder::Az, StockDateFilter::All) == "A-Z, all dates");
  assert(stockFilterSummary(StockSortOrder::Quantity, StockDateFilter::Last30Days) == "Quantity, last 30 days");
  assert(stockFilterSummary(StockSortOrder::Za, StockDateFilter::OlderThan30Days) == "Z-A, over 30 days");

  // At 100 columns, an A-Z or Z-A summary fits beside the category and the Filter button.
  for (const auto sortOrder : {StockSortOrder::Az, StockSortOrder::Za}) {
    for (int option = 0; option < kStockDateFilterOptionCount; ++option) {
      assert(stockFilterSummary(sortOrder, stockDateFilterAt(option)).size() <= 17);
    }
  }

  // At 100 columns the 57-cell panel cannot fit the full "Stock N matches, ranked by value"
  // header (60 cells) beside the summary and Filter button, so the short form is used.
  assert(stockListOuterWidth(100) == 57);
  assert(stockListOuterWidth(120) == 77);
  assert(displayWidth("Stock  12 matches, ranked by value") + 1 + displayWidth("A-Z, all dates") + 1 +
             kStockFilterButtonCells > 57);
  const auto narrowRanked = stockRankedHeaderFor(12, "A-Z, all dates", stockListOuterWidth(100));
  assert(narrowRanked.label == "Ranked  12 matches");
  assert(narrowRanked.showSummary);
  assert(narrowRanked.cells <= 57);
  // Wider panels keep the full wording when it fits.
  const auto wideRanked = stockRankedHeaderFor(12, stockFilterSummary(StockSortOrder::Quantity,
                                                                      StockDateFilter::Last30Days),
                                               stockListOuterWidth(120));
  assert(wideRanked.label == "Stock  12 matches, ranked by value");
  assert(wideRanked.showSummary);
  assert(wideRanked.cells <= 77);
  // At 100, 120 and 160 columns, every summary and count keeps the Filter button in the panel.
  for (const int screenWidth : {100, 120, 160}) {
    const int listWidth = stockListOuterWidth(screenWidth);
    for (const size_t matchCount : {size_t{0}, size_t{9}, size_t{10}, size_t{99}, size_t{999}, size_t{12345}}) {
      for (const auto sortOrder : {StockSortOrder::Az, StockSortOrder::Quantity, StockSortOrder::Za}) {
        for (int option = 0; option < kStockDateFilterOptionCount; ++option) {
          const auto summary = stockFilterSummary(sortOrder, stockDateFilterAt(option));
          const auto header = stockRankedHeaderFor(matchCount, summary, listWidth);
          assert(header.cells <= static_cast<size_t>(listWidth));
          assert(header.label.rfind("Stock  ", 0) == 0 || header.label.rfind("Ranked  ", 0) == 0);
          if (!header.showSummary) assert(header.label == "Ranked  " + to_string(matchCount) + " matches");
        }
      }
    }
  }

  // Reset clears the date filter and the sort order together.
  auto dateFilter = StockDateFilter::Last30Days;
  auto sortOrder = StockSortOrder::Quantity;
  resetStockFilterState(dateFilter, sortOrder);
  assert(dateFilter == StockDateFilter::All);
  assert(sortOrder == StockSortOrder::Az);
}

// Physical value parsing and matching tests
void testPhysicalValueParsing() {
  auto cap1 = parsePhysicalValue("100nF");
  assert(cap1.has_value());
  assert(cap1->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap1->value - 1e-7) < 1e-15);

  auto cap2 = parsePhysicalValue("0.1uF");
  assert(cap2.has_value());
  assert(cap2->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap2->value - 1e-7) < 1e-15);

  const auto unicodeMicroFarad = string("0.1 ") + "\xC2\xB5" + "F";
  auto capUnicode = parsePhysicalValue(unicodeMicroFarad);
  assert(capUnicode.has_value());
  assert(capUnicode->type == PhysicalValueType::Capacitance);
  assert(std::abs(capUnicode->value - 1e-7) < 1e-15);

  auto cap3 = parsePhysicalValue("1uF");
  assert(cap3.has_value());
  assert(cap3->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap3->value - 1e-6) < 1e-15);

  auto cap4 = parsePhysicalValue("10uF");
  assert(cap4.has_value());
  assert(cap4->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap4->value - 1e-5) < 1e-15);

  auto cap5 = parsePhysicalValue("100pF");
  assert(cap5.has_value());
  assert(cap5->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap5->value - 1e-10) < 1e-15);

  auto res1 = parsePhysicalValue("10k Ohm");
  assert(res1.has_value());
  assert(res1->type == PhysicalValueType::Resistance);
  assert(std::abs(res1->value - 10000.0) < 0.01);

  auto res2 = parsePhysicalValue("4R7");
  assert(res2.has_value());
  assert(res2->type == PhysicalValueType::Resistance);
  assert(std::abs(res2->value - 4.7) < 0.01);

  auto res3 = parsePhysicalValue("100 Ohm");
  assert(res3.has_value());
  assert(res3->type == PhysicalValueType::Resistance);
  assert(std::abs(res3->value - 100.0) < 0.01);

  auto res4 = parsePhysicalValue("1M");
  assert(res4.has_value());
  assert(res4->type == PhysicalValueType::Resistance);
  assert(std::abs(res4->value - 1000000.0) < 1.0);

  auto ind1 = parsePhysicalValue("4.7uH");
  assert(ind1.has_value());
  assert(ind1->type == PhysicalValueType::Inductance);
  assert(std::abs(ind1->value - 4.7e-6) < 1e-10);

  auto ind2 = parsePhysicalValue("10mH");
  assert(ind2.has_value());
  assert(ind2->type == PhysicalValueType::Inductance);
  assert(std::abs(ind2->value - 0.01) < 0.0001);

  auto freq1 = parsePhysicalValue("1MHz");
  assert(freq1.has_value());
  assert(freq1->type == PhysicalValueType::Frequency);
  assert(std::abs(freq1->value - 1e6) < 1.0);

  auto freq2 = parsePhysicalValue("100kHz");
  assert(freq2.has_value());
  assert(freq2->type == PhysicalValueType::Frequency);
  assert(std::abs(freq2->value - 100000.0) < 0.1);

  // Case insensitive
  auto capUpper = parsePhysicalValue("100NF");
  assert(capUpper.has_value());
  assert(capUpper->type == PhysicalValueType::Capacitance);

  // RKM resistor notation keeps working.
  assert(parsePhysicalValue("4R7")->type == PhysicalValueType::Resistance);
  assert(std::abs(parsePhysicalValue("4R7")->value - 4.7) < 1e-12);
  assert(std::abs(parsePhysicalValue("R280")->value - 0.28) < 1e-12);
  assert(std::abs(parsePhysicalValue("280R")->value - 280.0) < 1e-9);
  assert(parsePhysicalValue("4K7")->type == PhysicalValueType::Resistance);
  assert(std::abs(parsePhysicalValue("4K7")->value - 4700.0) < 1e-9);
  assert(std::abs(parsePhysicalValue("4k7")->value - 4700.0) < 1e-9);
  assert(parsePhysicalValue("2M2")->type == PhysicalValueType::Resistance);
  assert(std::abs(parsePhysicalValue("2M2")->value - 2.2e6) < 1e-3);
  assert(std::abs(parsePhysicalValue("1G5")->value - 1.5e9) < 1.0);

  // Ambiguous p/n/u/m markers in RKM position are not resistances (4u7 is uF or uH), and a marker
  // without a leading digit is not a value (M3 is a screw size). Such queries fall back to text.
  for (const char* text : {"4u7", "4U7", "4n7", "4p7", "4m7", "M3", "U1", "K4", "G1", "k7", "n5"}) {
    assert(!parsePhysicalValue(text).has_value());
  }

  assert(!parsePhysicalValue("").has_value());
  assert(!parsePhysicalValue("abc").has_value());
  assert(!parsePhysicalValue("123").has_value());

  // A number that overflows has no value; it must not read as an exact 0.
  assert(!parsePhysicalValue("1e999 k").has_value());
  assert(!parsePhysicalValue("1e999k").has_value());
  assert(!parsePhysicalValue("1e999 Ohm").has_value());
  assert(!parsePhysicalValue("1e308 G").has_value());
  assert(!parsePhysicalValue("99999999999999999999999999999999999999999999999999999999999999999999999999999999999999"
                             "99999999999999999999999999999999999999999999999999999999999999999999999999999999999999"
                             "99999999999999999999999999999999999999999999999999999999999999999999999999999999999999"
                             "99999999999999999999999999999999999999999999999999999999999999999999999999999999999999"
                             "9999999999999999999999999999999999999999999999999999999999999999999999R9")
               .has_value());

  // Both omega code points are accepted, with trailing tolerance text.
  const auto greekOmega = string("\xCE\xA9");
  const auto ohmSign = string("\xE2\x84\xA6");
  for (const auto& text : {"10" + greekOmega, "10" + ohmSign, "10 " + ohmSign, "10 " + greekOmega + " 1%",
                           "10 " + ohmSign + " 1%"}) {
    const auto parsed = parsePhysicalValue(text);
    assert(parsed.has_value());
    assert(parsed->type == PhysicalValueType::Resistance);
    assert(std::abs(parsed->value - 10.0) < 1e-9);
  }
  assert(std::abs(parsePhysicalValue("4.7 k" + ohmSign)->value - 4700.0) < 1e-9);
  assert(std::abs(parsePhysicalValue("2.2 M" + greekOmega)->value - 2.2e6) < 1e-3);

  // The unit must be a whole word, so unrelated words are not values.
  for (const char* text : {"10 hours", "5 ft", "2 rad", "10 hrs", "3 henna", "1 farmers", "4 ohmage"}) {
    assert(!parsePhysicalValue(text).has_value());
  }
  assert(parsePhysicalValue("10 hz")->type == PhysicalValueType::Frequency);
  assert(parsePhysicalValue("10 Ohms")->type == PhysicalValueType::Resistance);
  assert(parsePhysicalValue("10 kOhms 1%")->type == PhysicalValueType::Resistance);
  assert(parsePhysicalValue("2.2 Farads")->type == PhysicalValueType::Capacitance);
  assert(parsePhysicalValue("4.7 uH 20%")->type == PhysicalValueType::Inductance);
  assert(parsePhysicalValue("100 nF")->type == PhysicalValueType::Capacitance);
}

#ifndef _WIN32
void testLinuxExecutablePathHasNoDeletedSuffix() {
  // A binary replaced on disk is reported by /proc as "<path> (deleted)".
  assert(stripDeletedExecutableSuffix("/home/u/.local/bin/inventatory (deleted)") == "/home/u/.local/bin/inventatory");
  assert(stripDeletedExecutableSuffix("/home/u/.local/bin/inventatory") == "/home/u/.local/bin/inventatory");
  assert(stripDeletedExecutableSuffix(" (deleted)") == " (deleted)");
  assert(stripDeletedExecutableSuffix("/opt/app (deleted)/bin") == "/opt/app (deleted)/bin");
  const auto executable = currentExecutablePath();
  assert(!executable.empty() && executable.is_absolute());
  assert(executable.string().find("(deleted)") == string::npos);
  error_code ignored;
  assert(filesystem::is_regular_file(executable, ignored));
}
#endif

void testPhysicalValueMatching() {
  const auto exactCap = comparePhysicalValues("100nF", "0.1uF");
  assert(exactCap.has_value());
  assert(exactCap->band == PhysicalValueMatchBand::Exact);
  const auto unicodeCap = comparePhysicalValues("100nF", string("0.1 ") + "\xC2\xB5" + "F");
  assert(unicodeCap.has_value());
  assert(unicodeCap->band == PhysicalValueMatchBand::Exact);

  assert(comparePhysicalValues("10k Ohm", "10000 Ohm")->band == PhysicalValueMatchBand::Exact);

  assert(comparePhysicalValues("4R7", "4.7 Ohm")->band == PhysicalValueMatchBand::Exact);

  assert(comparePhysicalValues("4.7uH", "4700nH")->band == PhysicalValueMatchBand::Exact);

  assert(comparePhysicalValues("1MHz", "1000kHz")->band == PhysicalValueMatchBand::Exact);

  // Affix helpers shared by the BOM matcher and the label printer
  assert(startsWithInsensitive("ARM Cortex-M4", "arm ") && !startsWithInsensitive("AR", "arm"));
  assert(startsWithInsensitive("abc", "") && endsWith("10 Typ", " Typ") && !endsWith("Typ", " Typ"));
  assert(endsWith("abc", "") && !endsWith("10 typ", " Typ"));

  // Free-text helpers shared by the DigiKey importer and the label printer
  assert(value_text::extractInductance("FIXED IND 4R7 uH 3.7A").value_or("") == "4.7uH");
  assert(value_text::extractInductance("10 MH choke").value_or("") == "10mH");
  assert(!value_text::extractInductance("no value here").has_value());
  assert(value_text::looksLikeInductanceValue("4.7 uH") && !value_text::looksLikeInductanceValue("100 kHz"));
  assert(value_text::looksLikeFrequencyValue("100 kHz") && !value_text::looksLikeFrequencyValue("4.7uH"));

  assert(!comparePhysicalValues("100nF", "100 Ohm").has_value());

  // The built-in bands classify up to 33% as possible and reject values beyond it.
  assert(comparePhysicalValues("120nF", "100nF")->band == PhysicalValueMatchBand::Possible);
  assert(comparePhysicalValues("133nF", "100nF")->band == PhysicalValueMatchBand::Possible);
  assert(comparePhysicalValues("67nF", "100nF")->band == PhysicalValueMatchBand::Possible);
  assert(comparePhysicalValues("134nF", "100nF")->band == PhysicalValueMatchBand::None);
  assert(comparePhysicalValues("66nF", "100nF")->band == PhysicalValueMatchBand::None);

  assert(comparePhysicalValues("101nF", "100nF")->band == PhysicalValueMatchBand::Workable);
}

void testInductanceTextScanner() {
  using value_text::extractInductance;

  // Ordinary text yields canonical values and units.
  assert(extractInductance("FIXED IND 4R7 uH 3.7A").value_or("") == "4.7uH");
  assert(extractInductance("4r7 UH").value_or("") == "4.7uH");
  assert(extractInductance("10 MH choke").value_or("") == "10mH");
  assert(extractInductance("3.3uH").value_or("") == "3.3uH");
  assert(extractInductance("22 nh").value_or("") == "22nH");
  assert(extractInductance("100 ph").value_or("") == "100pH");
  assert(extractInductance("1 h").value_or("") == "1H");
  assert(extractInductance("choke, 47 mH, 2A").value_or("") == "47mH");
  assert(extractInductance("(10mH)").value_or("") == "10mH");
  assert(extractInductance("10\tmH").value_or("") == "10mH");
  assert(extractInductance("10\nmH").value_or("") == "10mH");

  // The first value wins, and a non-matching earlier candidate does not hide a later one.
  assert(extractInductance("5 uH 10 mH").value_or("") == "5uH");
  assert(extractInductance("100 MHz then 2.2 uH").value_or("") == "2.2uH");

  // A number glued to a word character, or a unit followed by one, is not a value.
  assert(!extractInductance("A10mH").has_value());
  assert(!extractInductance("10mHz").has_value());
  assert(!extractInductance("10mH_x").has_value());
  assert(!extractInductance("1R2R3 uH").has_value());
  assert(!extractInductance("4R7").has_value());
  assert(!extractInductance("4R uH").has_value());
  assert(!extractInductance("10 \xC2\xB5" "H").has_value());

  assert(!extractInductance("").has_value());
  assert(!extractInductance("no value here").has_value());
  assert(!extractInductance("12 Ohm").has_value());

  // A 1 MiB digit run must neither overflow the stack nor take quadratic time.
  const string digits(1000000, '7');
  const auto withUnit = extractInductance(digits + " mH");
  assert(withUnit.has_value() && withUnit->size() == digits.size() + 2);
  assert(withUnit->compare(digits.size(), 2, "mH") == 0);
  assert(!extractInductance(digits).has_value());

  // Many candidates must still finish quickly and find the last value.
  string spaced;
  for (int index = 0; index < 200000; ++index) spaced += "1 ";
  assert(!extractInductance(spaced).has_value());
  assert(extractInductance(spaced + "2 uH").value_or("") == "2uH");
}

#ifndef _WIN32
void testBackgroundRuntimeDirectory() {
  error_code ignored;
  const auto root = testTempRoot() / ("inventatory-runtime-dir-test-" + to_string(getpid()));
  filesystem::remove_all(root, ignored);
  const auto xdg = root / "xdg";
  const auto userRun = root / "run-user";
  const auto fallbackRoot = root / "tmp";
  const auto privateDirectory = [](const filesystem::path& path) {
    filesystem::create_directories(path);
    filesystem::permissions(path, filesystem::perms::owner_all, filesystem::perm_options::replace);
  };
  privateDirectory(xdg);
  privateDirectory(userRun / to_string(geteuid()));
  privateDirectory(fallbackRoot);

  // The variable wins when it names a private absolute directory.
  assert(backgroundRuntimeDirectory(xdg.string(), userRun, fallbackRoot) == xdg / "inventatory");
  // Without the variable, the per-user run directory is shared, so cron, su or ssh launches
  // find the same locks as the systemd unit.
  const auto expectedUserRun = userRun / to_string(geteuid()) / "inventatory";
  assert(backgroundRuntimeDirectory(nullopt, userRun, fallbackRoot) == expectedUserRun);
  assert(backgroundRuntimeDirectory(string(), userRun, fallbackRoot) == expectedUserRun);
  assert(backgroundRuntimeDirectory(string("relative/path"), userRun, fallbackRoot) == expectedUserRun);
  // A run directory that other users can enter is not trusted.
  filesystem::permissions(userRun / to_string(geteuid()), filesystem::perms::owner_all | filesystem::perms::group_read |
                                                              filesystem::perms::group_exec,
                          filesystem::perm_options::replace);
  const auto fallback = backgroundRuntimeDirectory(nullopt, userRun, fallbackRoot);
  assert(fallback == fallbackRoot / ("inventatory-" + to_string(geteuid())));
  assert(filesystem::is_directory(fallback));
  filesystem::remove_all(root, ignored);
}
#endif

// Locale tests skipped without a comma-decimal locale; main() reports them as CTest status 77.
// Set INVENTATORY_REQUIRE_LOCALE_TESTS=1 (CI) to make a missing locale fail the run.
int skippedLocaleTests = 0;

void skipOrFailMissingLocale(const char* testName) {
  const char* require = getenv("INVENTATORY_REQUIRE_LOCALE_TESTS");
  if (require != nullptr && string(require) == "1") {
    cerr << "No comma-decimal locale installed but INVENTATORY_REQUIRE_LOCALE_TESTS=1: " << testName << '\n';
    std::exit(1);
  }
  ++skippedLocaleTests;
}

// Credential tests need an unlocked Secret Service: a desktop session, or dbus-run-session with
// an unlocked gnome-keyring. Without one they are skipped, not aborted, so later tests still run.
// Set INVENTATORY_REQUIRE_KEYRING_TESTS=1 (CI) to make that a failure.
int skippedCredentialTests = 0;

bool credentialStoreAvailable() {
  static const bool available = [] {
    const string key = "inventatory-test-probe-" +
                       to_string(static_cast<unsigned long long>(chrono::steady_clock::now().time_since_epoch().count()));
    const bool wrote = CredentialStore::write(key, "probe");
    const auto stored = CredentialStore::read(key);
    CredentialStore::erase(key);
    return wrote && stored.has_value() && *stored == "probe";
  }();
  return available;
}

void skipMissingCredentialStore(const char* testName) {
  const char* require = getenv("INVENTATORY_REQUIRE_KEYRING_TESTS");
  cerr << "SKIPPED (no usable credential store): " << testName << '\n';
  if (require != nullptr && string(require) == "1") {
    cerr << "INVENTATORY_REQUIRE_KEYRING_TESTS=1 but no unlocked Secret Service is available\n";
    std::exit(1);
  }
  ++skippedCredentialTests;
}

// Parsing and search must not depend on the locale: users run every language.
void testClosestValueSearchStaysWithinFamilyAndBand() {
  const auto make = [](const char* id, const char* name, const char* category, vector<Parameter> parameters) {
    InventoryItem item;
    item.id = id;
    item.partName = name;
    item.category = category;
    item.quantity = 5;
    item.parameters = std::move(parameters);
    return item;
  };
  const vector<InventoryItem> items = {
      make("exact", "CAP CER 0.1UF 16V X7R 0603", "Capacitors", {{"Capacitance", "0.1 \xC2\xB5" "F"}}),
      make("edge-high", "CAP CER 130NF 16V", "Capacitors", {{"Capacitance", "130nF"}}),
      make("edge-low", "CAP CER 68NF 16V", "Capacitors", {{"Capacitance", "68nF"}}),
      make("too-high", "CAP CER 140NF 16V", "Capacitors", {{"Capacitance", "140nF"}}),
      make("too-low", "CAP CER 10NF 16V", "Capacitors", {{"Capacitance", "10nF"}}),
      make("far-uf", "CAP CER 1UF 16V", "Capacitors", {{"Capacitance", "1uF"}}),
      make("switch", "SWITCH TACTILE SPST-NO 0.05A 12V", "Switches", {{"Contact Capacitance", "100nF"}}),
      make("mosfet", "MOSFET N-CH 30V 5A", "", {{"Input Capacitance (Ciss)", "100nF"}}),
      make("resistor", "RES 100NF", "Resistors", {{"Resistance", "100 Ohm"}}),
      make("name-only", "100nF", "", {}),
  };

  const auto closest = findClosestPhysicalValues(items, "100nF");
  vector<string> ids;
  for (const auto& match : closest) {
    assert(match.band != PhysicalValueMatchBand::None);
    assert(std::abs(match.relativeDifference) <= 0.33 + 1e-9);
    ids.push_back(items[match.itemIndex].id);
  }
  const auto listed = [&](const char* id) { return find(ids.begin(), ids.end(), id) != ids.end(); };
  assert(listed("exact") && listed("edge-high") && listed("edge-low") && listed("name-only"));
  assert(!listed("too-high") && !listed("too-low") && !listed("far-uf"));
  assert(!listed("switch") && !listed("mosfet") && !listed("resistor"));
  assert(closest.size() == 4);
  assert(closest.front().band == PhysicalValueMatchBand::Exact);

  // Ordinary search applies the same band limits.
  const auto ordinary = filterItems(items, "100nF");
  for (const size_t index : ordinary) {
    const auto& id = items[index].id;
    assert(id != "too-high" && id != "too-low" && id != "far-uf");
  }
}

void testPhysicalValueCommaDecimalLocale() {
  const char* candidates[] = {"pl_PL.UTF-8", "pl_PL.utf8", "de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8"};
  const string previous = setlocale(LC_ALL, nullptr);
  bool commaLocale = false;
  for (const char* name : candidates) {
    if (setlocale(LC_ALL, name) != nullptr && localeconv()->decimal_point[0] == ',') {
      commaLocale = true;
      break;
    }
  }
  if (!commaLocale) {
    setlocale(LC_ALL, previous.c_str());
    skipOrFailMissingLocale("testPhysicalValueCommaDecimalLocale");
    cout << "No comma-decimal locale installed; skipping locale regression test\n";
    return;
  }

  const auto tenth = parsePhysicalValue("0.1uF");
  assert(tenth.has_value());
  assert(std::abs(tenth->value - 1e-7) < 1e-15);
  assert(std::abs(parsePhysicalValue("4.7k Ohm")->value - 4700.0) < 1e-9);
  assert(std::abs(parsePhysicalValue("4R7")->value - 4.7) < 1e-12);
  assert(std::abs(parsePhysicalValue("1e-3F")->value - 1e-3) < 1e-15);
  assert(std::abs(parsePhysicalValue(".5uH")->value - 5e-7) < 1e-15);
  assert(comparePhysicalValues(string("0.1 ") + "\xC2\xB5" + "F", "100nf")->band == PhysicalValueMatchBand::Exact);
  assert(comparePhysicalValues("0.1UF", "100nf")->band == PhysicalValueMatchBand::Exact);
  assert(!parsePhysicalValue("0.1.2uF").has_value());

  InventoryItem parameterOnly;
  parameterOnly.id = "locale-parameter";
  parameterOnly.partName = "Ceramic capacitor";
  parameterOnly.quantity = 1;
  parameterOnly.parameters = {{"Capacitance", string("0.1 ") + "\xC2\xB5" + "F"}, {"Tolerance", "\xC2\xB1" "10%"}};
  InventoryItem nameOnly;
  nameOnly.id = "locale-name";
  nameOnly.partName = "CAP CER 0.1UF 16V X7R 0603";
  nameOnly.quantity = 1;
  InventoryItem unrelated;
  unrelated.id = "locale-other";
  unrelated.partName = "CAP CER 1UF 16V X7R 0603";
  unrelated.quantity = 1;
  const vector<InventoryItem> items = {parameterOnly, nameOnly, unrelated};
  for (const char* query : {"100nf", "100nF", "0.1uf", "100000pf"}) {
    const auto matches = filterItems(items, query);
    assert(matches.size() == 2);
    assert(items[matches[0]].id != "locale-other" && items[matches[1]].id != "locale-other");
  }
  // Only items within the match band are listed; the 1 uF item is outside +/-33%.
  const auto closest = findClosestPhysicalValues(items, "100nF");
  assert(closest.size() == 2);
  for (size_t rank = 0; rank < 2; ++rank) {
    assert(items[closest[rank].itemIndex].id == "locale-parameter" || items[closest[rank].itemIndex].id == "locale-name");
    assert(closest[rank].band == PhysicalValueMatchBand::Exact);
  }
  assert(items[closest[0].itemIndex].id != items[closest[1].itemIndex].id);

  setlocale(LC_ALL, previous.c_str());
}

#ifndef _WIN32
void testLinuxControllerLockProbesNeverBlockAcquisition() {
  const auto root = testTempRoot() / ("inventatory-lock-probe-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  filesystem::create_directories(root);
  filesystem::permissions(root, filesystem::perms::owner_all, filesystem::perm_options::replace);
  ScopedEnvironment runtime("XDG_RUNTIME_DIR", root.string());

  // Probing the lock must never make a starting instance believe another one owns the workspace.
  atomic<bool> stopProbing{false};
  atomic<int> probes{0};
  thread prober([&] {
    BackgroundController observer;
    while (!stopProbing.load()) {
      observer.backgroundServiceRunning();
      observer.interactiveInstanceRunning();
      probes.fetch_add(1);
    }
  });
  // Wait until the prober runs, so the acquisitions overlap with it even on a busy machine.
  while (probes.load() == 0) this_thread::yield();
  int failures = 0;
  for (int attempt = 0; attempt < 300; ++attempt) {
    BackgroundController service;
    if (!service.acquireSingleInstance(true)) ++failures;
    service.stop();
  }
  stopProbing.store(true);
  prober.join();
  assert(probes.load() > 0);  // the count depends on scheduling
  assert(failures == 0);

  // A genuinely held lock is still refused, and is reported by every probe.
  BackgroundController owner;
  assert(owner.acquireSingleInstance(true));
  BackgroundController second;
  assert(!second.acquireSingleInstance(true));
  assert(second.backgroundServiceRunning());
  assert(!second.interactiveInstanceRunning());
  owner.stop();
  assert(!second.backgroundServiceRunning());
  filesystem::remove_all(root, ignored);
}
#endif

// BOM and DigiKey number parsing reads dot-decimal text and must not depend on the locale.
void testDecimalParsingCommaLocale() {
  const char* candidates[] = {"pl_PL.UTF-8", "pl_PL.utf8", "de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8"};
  const string previous = setlocale(LC_ALL, nullptr);
  const auto checkAll = [] {
    ValueKind kind = ValueKind::Resistance;
    const auto tenth = parseElectricalValue("0.1uF", kind);
    assert(tenth.has_value() && kind == ValueKind::Capacitance && std::abs(*tenth - 1e-7) < 1e-15);
    const auto resistor = parseElectricalValue("4.7k", kind);
    assert(resistor.has_value() && std::abs(*resistor - 4700.0) < 1e-9);
    const auto fourK7 = parseElectricalValue("4k7", kind);
    assert(fourK7.has_value() && std::abs(*fourK7 - 4700.0) < 1e-9);  // RKM notation: 4k7 is 4.7 kOhm
    assert(!parseElectricalValue("1.2.3k", kind).has_value());

    assert(digikey_detail::isFiniteDecimal("0.1", 1000.0));
    assert(digikey_detail::isFiniteDecimal("12.50", 1000.0));
    assert(digikey_detail::isFiniteDecimal("1e2", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("1000.5", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("0,1", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("0.1x", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("-1", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("nan", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("", 1000.0));
  };

  checkAll();  // Baseline in the current locale.
  for (const char* name : candidates) {
    if (setlocale(LC_ALL, name) != nullptr && localeconv()->decimal_point[0] == ',') {
      checkAll();
      setlocale(LC_ALL, previous.c_str());
      return;
    }
  }
  setlocale(LC_ALL, previous.c_str());
  skipOrFailMissingLocale("testDecimalParsingCommaLocale");
  cout << "No comma-decimal locale installed; skipping decimal locale regression test\n";
}

#ifndef _WIN32
// Every UTF-8 locale this machine has installed, from `locale -a`.
vector<string> installedUtf8Locales() {
  vector<string> names;
  FILE* pipe = popen("locale -a 2>/dev/null", "r");
  if (pipe == nullptr) return names;
  char line[256];
  while (fgets(line, sizeof line, pipe) != nullptr) {
    const string name = trim(line);
    const auto lowered = asciiLower(name);
    if (lowered.find("utf8") != string::npos || lowered.find("utf-8") != string::npos) names.push_back(name);
  }
  pclose(pipe);
  return names;
}

// Locales that break naive code, one per failure kind. CI installs all of them
// (INVENTATORY_REQUIRE_LOCALE_TESTS=1): comma decimal (pl, de, fr, ru), Arabic decimal
// separator U+066B (fa, ps), dotless i (tr, az), and other scripts (ar, hi, ja, zh).
const vector<const char*>& requiredTestLocales() {
  static const vector<const char*> names = {"pl_PL.UTF-8", "de_DE.UTF-8", "fr_FR.UTF-8", "ru_RU.UTF-8",
                                            "fa_IR.UTF-8", "ps_AF.UTF-8", "tr_TR.UTF-8", "az_AZ.UTF-8",
                                            "ar_SA.UTF-8", "hi_IN.UTF-8", "ja_JP.UTF-8", "zh_CN.UTF-8"};
  return names;
}

// The labelled part from the website video (TME record): it printed VOUT 3V, VIN 1 to 5V and
// IOUT 0A under Polish.
InventoryItem buckBoostLabelFixture() {
  InventoryItem item;
  item.id = "tps63031";
  item.partName = "PMIC DC/DC CONVERTER UIN 1.8\xC3\xB7" "5.5VDC UOUT 3.3VDC 0.5A WSON10";
  item.manufacturer = "TEXAS INSTRUMENTS";
  item.category = "Integrated Circuits (ICs)";
  item.quantity = 1;
  item.parameters = {{"Function", "PMIC"},
                     {"Type", "DC/DC converter"},
                     {"Voltage - Input", "1.8 to 5.5V"},
                     {"Output Voltage", "3.3V"},
                     {"Output Current", "0.5A"},
                     {"Mounting Type", "SMD"},
                     {"Frequency", "2.2 to 2.6MHz"},
                     {"Topology", "buck-boost"},
                     {"Number of channels", "1"},
                     {"Operating Temperature", "-40 to 125\xC2\xB0" "C"},
                     {"Package / Case", "WSON10"}};
  return item;
}

// Everything that turns vendor text into label, search or matcher text, as one string per check.
vector<string> localeSensitiveOutputs() {
  vector<string> out;
  for (const auto& tile : label_printer_detail::parameterTilesForItem(buckBoostLabelFixture())) {
    out.push_back(tile.caption + "=" + tile.value);
  }
  for (const char* value : {"0.5A", "3.3V", "1.8 to 5.5V", "0.6V", "600 mV", "4.7 kOhms", "0.1 \xC2\xB5" "F",
                            "2.2 to 2.6MHz", "1.25W", "0.033 Ohms", "\xC2\xB1" "0.5%", "12.5pF", "0.0001F",
                            "-40 to 125\xC2\xB0" "C"}) {
    out.push_back(labelTileValue(value));
  }
  const auto passive = [](const char* category, const char* name, const char* value) {
    InventoryItem item;
    item.partName = name;
    item.category = category;
    item.quantity = 1;
    item.parameters = {{category == string("Resistors") ? "Resistance" : "Capacitance", value}};
    return label_printer_detail::mainLabelValue(item);
  };
  out.push_back(passive("Resistors", "RES 4.7K OHM 1% 0603", "4.7 kOhms"));
  out.push_back(passive("Capacitors", "CAP CER 0.1UF 16V X7R 0603", "0.1 \xC2\xB5" "F"));
  const string resistors = "Thick Film Resistors - SMD";
  for (const char* description : {"Resistor 4R7 5% 0805", "Resistor 4K7 5% 0805", "Current Sense Resistors 5 mOhm 1% 2512",
                                  "Thin Film Resistors - SMD MCT 0603-25 0.1% PW 10K"}) {
    for (const auto& parameter : mouserDescriptionParameters(resistors, description)) {
      out.push_back(parameter.name + "=" + parameter.value);
    }
  }
  for (const char* name : {"Output Current", "Voltage - Input (Max)", "IOUT", "Vin", "INDUCTANCE"}) {
    out.push_back(normalizeKey(name) + "|" + toLower(name) + "|" + toUpper(name));
  }
  out.push_back(containsInsensitive("INPUT VOLTAGE", "input") ? "contains" : "missing");
  // The bytes the printer receives.
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  out.push_back(service.buildZpl(buckBoostLabelFixture(), "R5-A4"));
  return out;
}

// Labels and vendor text must come out byte for byte the same in every language. This runs
// with the raw locale switched under the code, without the app's own locale setup, so the code
// itself is proven locale-independent.
void testLabelValuesIdenticalInEveryLocale() {
  const string previous = setlocale(LC_ALL, nullptr);
  setlocale(LC_ALL, "C");
  const auto baseline = localeSensitiveOutputs();

  // The baseline itself is right: the label from the video.
  const auto tiles = label_printer_detail::parameterTilesForItem(buckBoostLabelFixture());
  assert(tiles.size() >= 3);
  assert(tiles[0].caption == "OUTPUT VOLTAGE" && tiles[0].value == "3.3V");
  assert(tiles[1].caption == "INPUT VOLTAGE" && tiles[1].value == "1.8 to 5.5V");
  assert(tiles[2].caption == "OUTPUT CURRENT" && tiles[2].value == "500mA");
  assert(labelTileValue("0.6V") == "600mV" && labelTileValue("600 mV") == "600mV");
  const auto& zpl = baseline.back();
  assert(zpl.find("3.3V") != string::npos && zpl.find("1.8 to 5.5V") != string::npos && zpl.find("500mA") != string::npos);
  assert(normalizeKey("IOUT") == "iout");

  size_t tested = 0;
  for (const auto& name : installedUtf8Locales()) {
    if (setlocale(LC_ALL, name.c_str()) == nullptr) continue;
    ++tested;
    const auto outputs = localeSensitiveOutputs();
    for (size_t index = 0; index < max(outputs.size(), baseline.size()); ++index) {
      const auto got = index < outputs.size() ? outputs[index] : string("<missing>");
      const auto want = index < baseline.size() ? baseline[index] : string("<missing>");
      if (got != want) {
        cerr << "Locale " << name << " changed output " << index << ": got \"" << got << "\", want \"" << want << "\"\n";
        assert(false);
      }
    }
  }
  setlocale(LC_ALL, previous.c_str());

  const char* require = getenv("INVENTATORY_REQUIRE_LOCALE_TESTS");
  const bool required = require != nullptr && string(require) == "1";
  for (const char* name : requiredTestLocales()) {
    const bool present = setlocale(LC_ALL, name) != nullptr;
    setlocale(LC_ALL, previous.c_str());
    if (!present && required) {
      cerr << "INVENTATORY_REQUIRE_LOCALE_TESTS=1 but locale " << name << " is not installed\n";
      std::exit(1);
    }
  }
  if (tested == 0) {
    skipOrFailMissingLocale("testLabelValuesIdenticalInEveryLocale");
    cout << "No UTF-8 locale installed; skipping label locale test\n";
  }
}

// Whatever language the user runs, the app's own setup leaves numbers, case rules and dates in
// machine format, and keeps the terminal in UTF-8.
void testProcessLocaleIsMachineFormatForEveryLanguage() {
  const string previous = setlocale(LC_ALL, nullptr);
  const bool cUtf8 = setlocale(LC_CTYPE, "C.UTF-8") != nullptr;
  setlocale(LC_ALL, previous.c_str());
  const auto baseline = [&] {
    setlocale(LC_ALL, "C");
    auto outputs = localeSensitiveOutputs();
    setlocale(LC_ALL, previous.c_str());
    return outputs;
  }();

  size_t tested = 0;
  for (const auto& name : installedUtf8Locales()) {
    ScopedEnvironment all("LC_ALL", name);
    ScopedEnvironment lang("LANG", name);
    assert(applyProcessLocale());
    ++tested;
    const auto* conventions = localeconv();
    if (string(conventions->decimal_point) != "." || string(conventions->thousands_sep) != "" || !characterSetIsUtf8() ||
        (cUtf8 && std::tolower('I') != 'i') || localeSensitiveOutputs() != baseline) {
      cerr << "Process locale for " << name << " is not machine format: decimal \"" << conventions->decimal_point
           << "\", UTF-8 " << characterSetIsUtf8() << '\n';
      assert(false);
    }
    // Dates are numeric everywhere.
    tm when{};
    when.tm_year = 126;
    when.tm_mon = 11;
    when.tm_mday = 19;
    when.tm_hour = 13;
    when.tm_min = 44;
    char buffer[32];
    strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M", &when);
    assert(string(buffer) == "2026-12-19 13:44");
  }
  setlocale(LC_ALL, previous.c_str());
  if (tested == 0) {
    skipOrFailMissingLocale("testProcessLocaleIsMachineFormatForEveryLanguage");
    cout << "No UTF-8 locale installed; skipping process locale test\n";
  }
}
#endif

#ifndef _WIN32
void testLinuxChildProcessIsBounded() {
  using namespace std::chrono;
  {
    const auto result = runChildProcess({"sh", "-c", "printf out; printf err >&2; exit 0"});
    assert(result.succeeded() && result.output == "out");  // stderr never reaches the output
  }
  {
    ChildProcessOptions options;
    options.mergeStderr = true;
    const auto result = runChildProcess({"sh", "-c", "printf out; printf err >&2; exit 3"}, options);
    assert(result.started && !result.succeeded() && result.exitCode == 3);
    assert(result.output.find("out") != string::npos && result.output.find("err") != string::npos);
  }
  {
    const auto result = runChildProcess({"inventatory-no-such-helper"});
    assert(!result.succeeded() && result.exitCode == 127);
  }
  {
    ChildProcessOptions options;
    options.hasInput = true;
    options.input = "label data";
    const auto result = runChildProcess({"cat"}, options);
    assert(result.succeeded() && result.output == "label data");
  }
  {
    // Input larger than the pipe is streamed while output is read, so no deadlock.
    ChildProcessOptions options;
    options.hasInput = true;
    options.input.assign(1U << 20U, 'x');
    options.maxOutputBytes = 2U << 20U;
    options.timeout = seconds(20);
    const auto result = runChildProcess({"cat"}, options);
    assert(result.succeeded() && result.output.size() == options.input.size());
  }
  {
    // A helper that quits without reading its input is reported, not killed by SIGPIPE.
    ChildProcessOptions options;
    options.hasInput = true;
    options.input.assign(1U << 20U, 'x');
    const auto result = runChildProcess({"true"}, options);
    assert(result.started && result.inputFailed && !result.succeeded());
  }
  {
    ChildProcessOptions options;
    options.maxOutputBytes = 1000;
    options.timeout = seconds(20);
    const auto begin = steady_clock::now();
    const auto result = runChildProcess({"yes"}, options);
    assert(result.outputTooLarge && !result.succeeded() && result.output.size() == 1000U);
    assert(steady_clock::now() - begin < seconds(10));
  }
  {
    // A silent helper is stopped at the deadline, with the processes it started.
    const auto root = testTempRoot() / ("inventatory-child-test-" + to_string(getpid()));
    error_code ignored;
    filesystem::remove_all(root, ignored);
    filesystem::create_directories(root);
    const auto pidFile = root / "grandchild.pid";
    ChildProcessOptions options;
    options.timeout = milliseconds(400);
    const auto begin = steady_clock::now();
    const auto result = runChildProcess({"sh", "-c", "sleep 30 & echo $! > \"$1\"; wait", "sh", pidFile.string()}, options);
    assert(result.timedOut && !result.succeeded());
    assert(steady_clock::now() - begin < seconds(10));
    pid_t grandchild = 0;
    {
      ifstream stream(pidFile);
      long long value = 0;
      stream >> value;
      grandchild = static_cast<pid_t>(value);
    }
    assert(grandchild > 1);
    bool gone = false;
    for (int attempt = 0; attempt < 100 && !gone; ++attempt) {
      gone = processIsGone(grandchild);
      if (!gone) this_thread::sleep_for(milliseconds(20));
    }
    assert(gone);
    filesystem::remove_all(root, ignored);
  }
  {
    // A helper that closes its output but keeps running is bounded too.
    ChildProcessOptions options;
    options.timeout = milliseconds(300);
    const auto begin = steady_clock::now();
    const auto result = runChildProcess({"sh", "-c", "exec >&- 2>&-; sleep 30"}, options);
    assert(result.timedOut && steady_clock::now() - begin < seconds(10));
  }
}

// Private XDG folders and a fake systemctl that logs calls and writes a warning to stderr.
struct StartupTestEnvironment {
  explicit StartupTestEnvironment(const string& name)
      : root(testTempRoot() / ("inventatory-" + name + "-test-" + to_string(getpid()))),
        failEnable(root / "fail-enable"),
        path("PATH", (root / "bin").string() + ":" + (getenv("PATH") != nullptr ? getenv("PATH") : "")),
        config("XDG_CONFIG_HOME", (root / "config").string()),
        data("XDG_DATA_HOME", (root / "data").string()),
        desktop("XDG_DESKTOP_DIR", (root / "desktop").string()) {
    error_code ignored;
    filesystem::remove_all(root, ignored);
    filesystem::create_directories(root / "desktop");
    writeTextFile(root / "bin" / "systemctl",
                  "#!/bin/sh\necho \"$*\" >> '" + (root / "systemctl.log").string() + "'\n"
                  "echo 'systemctl: noisy warning' >&2\n"
                  "if [ -e '" + failEnable.string() + "' ]; then\n"
                  "  case \"$*\" in *\" enable \"*) echo 'Failed to enable unit: bus unavailable' >&2; exit 1;; esac\n"
                  "fi\nexit 0\n",
                  true);
  }
  ~StartupTestEnvironment() {
    error_code ignored;
    filesystem::remove_all(root, ignored);
  }
  StartupTestEnvironment(const StartupTestEnvironment&) = delete;
  StartupTestEnvironment& operator=(const StartupTestEnvironment&) = delete;

  filesystem::path unit() const { return root / "config" / "systemd" / "user" / "inventatory-background.service"; }
  filesystem::path launcher() const { return root / "data" / "applications" / "inventatory.desktop"; }
  filesystem::path desktopCopy() const { return root / "desktop" / "inventatory.desktop"; }

  filesystem::path root;
  filesystem::path failEnable;
  ScopedEnvironment path;
  ScopedEnvironment config;
  ScopedEnvironment data;
  ScopedEnvironment desktop;
};

void testSystemctlOutputStaysOffTheTerminal() {
  StartupTestEnvironment environment("systemctl-stderr");
  // The helper's stderr must not reach the terminal; fd 2 goes to a file that must stay empty.
  const auto stderrFile = environment.root / "stderr.txt";
  fflush(stderr);
  const int savedError = dup(STDERR_FILENO);
  const int capture = open(stderrFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  assert(savedError >= 0 && capture >= 0);
  dup2(capture, STDERR_FILENO);
  close(capture);
  string unitError;
  const bool enabled = setBackgroundStartupEnabled(true, unitError);
  fflush(stderr);
  dup2(savedError, STDERR_FILENO);
  close(savedError);
  assert(enabled);
  assert(readTextFile(stderrFile).empty());
  assert(filesystem::is_regular_file(environment.unit()));
}
#endif

void testPhysicalValueSearchIntegration() {
  vector<InventoryItem> items;

  InventoryItem cap1;
  cap1.id = "cap-01uf";
  cap1.partName = "0.1uF Capacitor";
  cap1.category = "Capacitors";
  cap1.quantity = 50;
  cap1.parameters = {{"Capacitance", string("0.1 ") + "\xC2\xB5" + "F"}, {"Voltage", "50V"}};
  items.push_back(cap1);

  InventoryItem cap2;
  cap2.id = "cap-100nf";
  cap2.partName = "100nF Capacitor";
  cap2.category = "Capacitors";
  cap2.quantity = 100;
  cap2.parameters = {{"Capacitance", "100nF"}, {"Voltage", "50V"}};
  items.push_back(cap2);

  InventoryItem cap3;
  cap3.id = "cap-1uf";
  cap3.partName = "1uF Capacitor";
  cap3.category = "Capacitors";
  cap3.quantity = 25;
  cap3.parameters = {{"Capacitance", "1uF"}, {"Voltage", "16V"}};
  items.push_back(cap3);

  InventoryItem res1;
  res1.id = "res-10k";
  res1.partName = "10k Resistor";
  res1.category = "Resistors";
  res1.quantity = 200;
  res1.parameters = {{"Resistance", "10k Ohm"}, {"Tolerance", "1%"}};
  items.push_back(res1);

  InventoryItem res2;
  res2.id = "res-10000";
  res2.partName = "10000 Ohm Resistor";
  res2.category = "Resistors";
  res2.quantity = 150;
  res2.parameters = {{"Resistance", "10000 Ohm"}, {"Tolerance", "1%"}};
  items.push_back(res2);

  auto capFiltered = filterItems(items, "100nF");
  assert(capFiltered.size() == 2);  // exactly the two equivalent capacitors, nothing else
  bool foundCap1 = false, foundCap2 = false;
  for (size_t idx : capFiltered) {
    if (items[idx].id == "cap-01uf") foundCap1 = true;
    if (items[idx].id == "cap-100nf") foundCap2 = true;
  }
  assert(foundCap1);
  assert(foundCap2);

  capFiltered = filterItems(items, "0.1uF");
  assert(capFiltered.size() == 2);  // exactly the two equivalent capacitors, nothing else
  foundCap1 = false;
  foundCap2 = false;
  for (size_t idx : capFiltered) {
    if (items[idx].id == "cap-01uf") foundCap1 = true;
    if (items[idx].id == "cap-100nf") foundCap2 = true;
  }
  assert(foundCap1);
  assert(foundCap2);

  auto resFiltered = filterItems(items, "10k");
  assert(resFiltered.size() == 2);  // 10k and 10000 Ohm, nothing else
  bool foundRes1 = false, foundRes2 = false;
  for (size_t idx : resFiltered) {
    if (items[idx].id == "res-10k") foundRes1 = true;
    if (items[idx].id == "res-10000") foundRes2 = true;
  }
  assert(foundRes1);
  assert(foundRes2);

  // Values that only appear in the part name must match equivalent spellings.
  {
    vector<InventoryItem> named;
    InventoryItem nameOnly;
    nameOnly.id = "name-only-01uf";
    nameOnly.partName = "0.1uF";
    nameOnly.quantity = 10;
    named.push_back(nameOnly);
    InventoryItem spaced;
    spaced.id = "name-only-spaced";
    spaced.partName = "Ceramic 0.1 uF X7R";
    spaced.quantity = 10;
    named.push_back(spaced);
    InventoryItem other;
    other.id = "name-only-1uf";
    other.partName = "1uF";
    other.quantity = 10;
    named.push_back(other);
    InventoryItem resistor;
    resistor.id = "name-only-100ohm";
    resistor.partName = "100 Ohm";
    resistor.quantity = 10;
    named.push_back(resistor);

    const auto byName = filterItems(named, "100nf");
    assert(byName.size() == 2);
    assert(named[byName[0]].id != "name-only-1uf" && named[byName[1]].id != "name-only-1uf");
    assert(filterItems(named, "100nF").size() == 2);
    assert(!findClosestPhysicalValues(named, "100nF").empty());
  }

  // Capacitor RKM notation and screw sizes are not resistances, so they only match as text.
  {
    vector<InventoryItem> notation;
    InventoryItem screw;
    screw.id = "notation-screw";
    screw.partName = "M3x8 screw";
    screw.quantity = 10;
    notation.push_back(screw);
    InventoryItem standoff;
    standoff.id = "notation-standoff";
    standoff.partName = "M3 Standoff";
    standoff.quantity = 10;
    notation.push_back(standoff);
    InventoryItem resistor300k;
    resistor300k.id = "notation-300k";
    resistor300k.partName = "Resistor";
    resistor300k.quantity = 10;
    resistor300k.parameters = {{"Resistance", "300 kOhm"}};
    notation.push_back(resistor300k);
    InventoryItem capacitor;
    capacitor.id = "notation-4u7";
    capacitor.partName = "Capacitor 4u7 16V";
    capacitor.quantity = 10;
    notation.push_back(capacitor);

    const auto screws = filterItems(notation, "M3");
    assert(screws.size() == 2);
    for (const size_t index : screws) {
      assert(notation[index].id == "notation-screw" || notation[index].id == "notation-standoff");
    }
    for (const auto& match : rankedFilterItems(notation, "M3", {}, 5)) {
      assert(!match.hasPhysicalComparison);
    }

    const auto caps = filterItems(notation, "4u7");
    assert(caps.size() == 1);
    assert(notation[caps[0]].id == "notation-4u7");
  }

  // param: prefix should also work with physical values
  auto paramFiltered = filterItems(items, "param:Capacitance=0.1uF");
  assert(paramFiltered.size() == 2);
  foundCap1 = false;
  foundCap2 = false;
  for (size_t idx : paramFiltered) {
    if (items[idx].id == "cap-01uf") foundCap1 = true;
    if (items[idx].id == "cap-100nf") foundCap2 = true;
  }
  assert(foundCap1);
  assert(foundCap2);

  const auto ranked = rankedFilterItems(items, "101nF", {}, 5);
  assert(ranked.size() == 2);
  assert(ranked[0].band == PhysicalValueMatchBand::Workable);
  assert(ranked[1].band == PhysicalValueMatchBand::Workable);
  assert(ranked[0].relativeDifference <= ranked[1].relativeDifference + 1e-12);

  const auto closest = findClosestPhysicalValues(items, "9.9k");
  assert(closest.size() >= 1);
  assert(items[closest[0].itemIndex].id == "res-10k");
  assert(closest[0].band == PhysicalValueMatchBand::Workable);
}

#ifndef _WIN32
void testFailedUnitRegistrationRestoresPreviousUnit() {
  StartupTestEnvironment environment("unit-rollback");
  const auto unit = environment.unit();
  // A failed enable on an existing registration leaves the previous unit in place.
  const string oldUnit = "[Service]\nExecStart=\"/nonexistent/inventatory-old\" --background\n";
  writeTextFile(unit, oldUnit);
  { ofstream touch(environment.failEnable); }
  string unitError;
  assert(!setBackgroundStartupEnabled(true, unitError));
  assert(unitError.find("bus unavailable") != string::npos);  // the helper's message, not a hang
  assert(readTextFile(unit) == oldUnit);
  // A first-time registration that fails is removed again.
  filesystem::remove(unit);
  assert(!setBackgroundStartupEnabled(true, unitError));
  assert(!filesystem::exists(unit));
}
#endif

void testInventoryCommitHistory() {
  const auto path = testTempRoot() / "inventatory-inventory-commit-history-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore baseline;
  InventoryItem item;
  item.id = "vc-item";
  item.partName = "Versioned resistor";
  item.manufacturer = "Acme";
  item.category = "Resistors";
  item.quantity = 10;
  item.lastUpdated = 1710000000;
  item.tags = {"smd", "production"};
  item.parameters = {{"Resistance", "10k"}};
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.categoryPath = {"Resistors", "Chip Resistor"};
  baseline.items().push_back(item);

  InventoryItem removed;
  removed.id = "vc-removed";
  removed.partName = "Removed part";
  removed.quantity = 2;
  removed.lastUpdated = 1710000000;
  baseline.items().push_back(removed);

  InventatoryRack rack;
  rack.id = "vc-rack";
  rack.code = "R1";
  rack.componentType = "Resistors";
  rack.rows = 4;
  rack.columns = 6;
  baseline.racks().push_back(rack);

  ensureInventoryIdentifiers(baseline.items());
  reconcileRackAssignments(baseline);
  assert(baseline.save(path));
  assert(ensureInventoryCommitHistory(path, baseline));
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 1);
  assert(commits.front().sequence == 1);
  assert(commits.front().parentId.empty());
  assert(commits.front().message == "Initial inventory");

  // Snapshots must reject trailing records rather than silently drop metadata.
  {
    const auto serialized = serializeItem(item);
    InventoryItem restored;
    assert(deserializeItemStrict(serialized, restored));
    assert(restored.parameters.size() == item.parameters.size());
    assert(restored.parameters[0].name == item.parameters[0].name);
    assert(restored.parameters[0].value == item.parameters[0].value);
    assert(restored.vendorMetadata.categoryPath == item.vendorMetadata.categoryPath);
    assert(!deserializeItemStrict(serialized + " trailing", restored));
    auto legacySerialized = serialized;
    size_t prefix = 0;
    while ((prefix = legacySerialized.find("v1:", prefix)) != string::npos) {
      legacySerialized.replace(prefix, 3, "v2:");
      prefix += 3;
    }
    assert(deserializeItemStrict(legacySerialized, restored));
    assert(restored.parameters.size() == item.parameters.size());
    assert(restored.parameters[0].name == item.parameters[0].name);
    assert(restored.parameters[0].value == item.parameters[0].value);
  }

  InventoryCommitDraft noOpDraft;
  noOpDraft.source = "manual";
  noOpDraft.message = "Should not be written";
  InventoryCommit noOpCommit;
  assert(baseline.saveWithCommit(path, baseline, noOpDraft, {}, nullptr, &noOpCommit));
  assert(noOpCommit.id.empty());
  assert(loadInventoryCommits(path, commits) && commits.size() == 1);

  InventoryStore changed = baseline;
  changed.items().front().quantity = 14;
  changed.items().front().notes = "Placed on the production line";
  changed.items().front().tags.push_back("priority");
  changed.items().front().parameters.push_back({"Tolerance", "1%"});
  changed.items().front().vendorMetadata.categoryPath.push_back("Precision");
  changed.items().front().rackId = rack.id;
  changed.items().front().rackSlot = "A1";
  changed.items().front().rackAssignment = RackAssignmentMode::Manual;
  changed.items().erase(changed.items().begin() + 1);
  InventoryItem added;
  added.id = "vc-added";
  added.partName = "Added capacitor";
  added.quantity = 6;
  added.lastUpdated = 1710000000;
  changed.items().push_back(added);
  ensureInventoryIdentifiers(changed.items());
  reconcileRackAssignments(changed);
  changed.racks().front().componentType = "Precision resistors";
  changed.racks().front().rows = 5;

  const auto changes = inventoryCommitDiff(baseline, changed);
  assert(!changes.empty());
  assert(any_of(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.entityType == "item" && change.entityId == "vc-item" && change.field == "quantity" &&
           change.before == "10" && change.after == "14";
  }));
  assert(any_of(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.entityType == "item" && change.entityId == "vc-item" && change.field == "tags";
  }));
  assert(any_of(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.entityType == "item" && change.entityId == "vc-removed" && change.field == "record";
  }));
  assert(any_of(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.entityType == "rack" && change.entityId == "vc-rack" && change.field == "rows";
  }));

  InventoryCommitDraft changeDraft;
  changeDraft.source = "import";
  changeDraft.reference = "order-42";
  InventoryCommit changedCommit;
  assert(changed.saveWithCommit(path, baseline, changeDraft, {}, nullptr, &changedCommit));
  assert(changedCommit.sequence == 2);
  assert(changedCommit.parentId == commits.front().id);
  assert(changedCommit.changedItemCount == 3);
  assert(changedCommit.changedRackCount == 1);
  assert(changedCommit.message.find("Imported inventory [order-42]") != string::npos);
  assert(changedCommit.message.find("3 parts, 1 rack") != string::npos);

  InventoryCommitDetail detail;
  assert(loadInventoryCommit(path, changedCommit.id, detail));
  assert(detail.hasParent);
  assert(inventoryCommitDiff(detail.snapshot, changed).empty());
  assert(inventoryCommitDiff(detail.parentSnapshot, baseline).empty());

  InventoryStore reversed;
  string conflict;
  assert(prepareInventoryCommitReverse(detail, changed, reversed, conflict));
  assert(inventoryCommitDiff(reversed, baseline).empty());

  InventoryStore conflicting = changed;
  conflicting.items().front().notes = "Changed later";
  InventoryStore untouched;
  assert(!prepareInventoryCommitReverse(detail, conflicting, untouched, conflict));
  assert(conflict == "Part Versioned resistor changed after the selected commit");
  assert(inventoryCommitDiff(conflicting, changed).size() == 1);

  InventoryCommitDraft correctiveDraft;
  correctiveDraft.source = "revert";
  correctiveDraft.corrective = true;
  correctiveDraft.revertedCommitId = changedCommit.id;
  correctiveDraft.message = "Reversed changes from commit #2";
  InventoryCommit reverseCommit;
  assert(reversed.saveWithCommit(path, changed, correctiveDraft, {}, nullptr, &reverseCommit));
  assert(reverseCommit.corrective);
  assert(reverseCommit.revertedCommitId == changedCommit.id);
  assert(reverseCommit.sequence == 3);

  InventoryStore later = baseline;
  later.items().front().location = "Production shelf";
  InventoryCommitDraft laterDraft;
  laterDraft.source = "manual";
  laterDraft.message = "Updated location";
  assert(later.saveWithCommit(path, baseline, laterDraft));
  InventoryCommitDetail selectedDetail;
  assert(loadInventoryCommit(path, changedCommit.id, selectedDetail));
  InventoryCommitDraft restoreDraft;
  restoreDraft.source = "revert";
  restoreDraft.corrective = true;
  restoreDraft.revertedCommitId = changedCommit.id;
  restoreDraft.message = "Restored snapshot from commit #2";
  InventoryCommit restoreCommit;
  assert(selectedDetail.snapshot.saveWithCommit(path, later, restoreDraft, {}, nullptr, &restoreCommit));
  InventoryStore restored;
  assert(restored.load(path));
  assert(inventoryCommitDiff(restored, selectedDetail.snapshot).empty());

  InventoryCommitDraft checkpointDraft;
  checkpointDraft.source = "checkpoint";
  checkpointDraft.checkpoint = true;
  checkpointDraft.message = "Before assembly";
  InventoryCommit checkpoint;
  assert(restored.saveWithCommit(path, restored, checkpointDraft, {}, nullptr, &checkpoint));
  assert(checkpoint.checkpoint);
  assert(checkpoint.changedItemCount == 0 && checkpoint.changedRackCount == 0);
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 6);
  assert(commits.front().sequence == 6);
  assert(commits.front().checkpoint);
  assert(commits.back().sequence == 1);

  filesystem::remove(path, cleanupError);
  assert(!cleanupError);
}

#ifndef _WIN32
void testDesktopLauncherKeepsRegisteredExecutable() {
  StartupTestEnvironment environment("launcher");
  const auto applications = environment.launcher();
  const auto desktopCopy = environment.desktopCopy();
  string shortcutError;
  assert(createDesktopShortcut(shortcutError));
  assert(filesystem::is_regular_file(applications) && filesystem::is_regular_file(desktopCopy));
  const auto currentExec = "Exec=\"" + currentExecutablePath().string() + "\"\n";
  assert(readTextFile(applications).find(currentExec) != string::npos);

  // A launcher created for another build keeps that executable while it exists.
  const auto other = environment.root / "other install" / "inventatory";
  writeTextFile(other, "#!/bin/sh\n", true);
  const auto otherExec = "Exec=\"" + other.string() + "\"\n";
  string text = readTextFile(applications);
  const auto execAt = text.find("Exec=");
  text.replace(execAt, text.find('\n', execAt) - execAt + 1U, otherExec);
  writeTextFile(applications, text);
  writeTextFile(desktopCopy, text);
  assert(createDesktopShortcut(shortcutError));
  assert(readTextFile(applications) == text);
  assert(readTextFile(desktopCopy) == text);

  // The desktop copy is offered once: a user who deleted it does not get it back.
  filesystem::remove(desktopCopy);
  assert(createDesktopShortcut(shortcutError));
  assert(!filesystem::exists(desktopCopy));

  // When the registered executable is gone the launcher follows the running one again.
  filesystem::remove(other);
  assert(createDesktopShortcut(shortcutError));
  assert(readTextFile(applications).find(currentExec) != string::npos);
}

// Exec quoting round-trips paths with characters that are special in a desktop entry.
void testDesktopLauncherExecQuoting() {
  StartupTestEnvironment environment("launcher-quoting");
  string shortcutError;
  assert(createDesktopShortcut(shortcutError));
  const auto applications = environment.launcher();
  const auto special = environment.root / "sp $dollar `tick` \\slash \"quote\" 100%" / "inventatory";
  writeTextFile(special, "#!/bin/sh\n", true);
  // Key-file text of a spec-conformant Exec value: \" ` $ are backslash-escaped, and
  // every backslash is doubled, and % is written as %%.
  const string quoted = "Exec=\"" +
                        (environment.root / "sp \\\\$dollar \\\\`tick\\\\` \\\\\\\\slash \\\\\"quote\\\\\" 100%%").string() +
                        "/inventatory\"\n";
  string text = readTextFile(applications);
  const auto execAt = text.find("Exec=");
  text.replace(execAt, text.find('\n', execAt) - execAt + 1U, quoted);
  writeTextFile(applications, text);
  struct stat before{}, after{};
  assert(stat(applications.c_str(), &before) == 0);
  assert(createDesktopShortcut(shortcutError));
  assert(stat(applications.c_str(), &after) == 0);
  // Parsed back to the real path, the launcher is already correct and is not rewritten.
  assert(before.st_ino == after.st_ino);
  assert(readTextFile(applications) == text);
}
#endif
// Commits are checked as the history streams. Everything a full pass rejects must still fail,
// and an untouched history must still load.
void testInventoryHistoryValidation() {
  const auto path = testTempRoot() / "inventatory-history-validation-test.db";
  const auto pristine = testTempRoot() / "inventatory-history-validation-pristine.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  filesystem::remove(pristine, cleanupError);

  InventoryStore store;
  for (int index = 0; index < 3; ++index) {
    InventoryItem item;
    item.id = "hv-item-" + to_string(index);
    item.partName = "History part " + to_string(index);
    item.category = "Resistors";
    item.quantity = 10 + index;
    item.lastUpdated = 1710000000;
    store.items().push_back(item);
  }
  ensureInventoryIdentifiers(store.items());
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));

  vector<string> commitIds;
  const auto commitChange = [&](int itemIndex, int quantity, bool corrective) {
    InventoryStore next = store;
    next.items()[static_cast<size_t>(itemIndex)].quantity = quantity;
    InventoryCommitDraft draft;
    draft.source = corrective ? "revert" : "manual";
    draft.message = "Change " + to_string(quantity);
    if (corrective) {
      draft.corrective = true;
      draft.revertedCommitId = commitIds.front();
    }
    InventoryCommit committed;
    assert(next.saveWithCommit(path, store, draft, {}, nullptr, &committed));
    assert(!committed.id.empty());
    commitIds.push_back(committed.id);
    store = next;
  };
  {
    vector<InventoryCommit> initial;
    assert(loadInventoryCommits(path, initial) && initial.size() == 1);
    commitIds.push_back(initial.front().id);
  }
  commitChange(0, 20, false);
  commitChange(1, 30, false);
  commitChange(2, 40, true);
  commitChange(0, 50, false);
  assert(commitIds.size() == 5);

  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits) && commits.size() == 5);
  vector<InventoryCommit> unchecked;
  assert(loadInventoryCommits(path, unchecked, false) && unchecked.size() == 5);
  assert(unchecked.front().id == commits.front().id && unchecked.back().id == commits.back().id);
  InventoryStore reloaded;
  assert(reloaded.load(path));
  filesystem::copy_file(path, pristine, filesystem::copy_options::overwrite_existing);

  const auto tampered = [&](const string& sql, bool expectedValid) {
    filesystem::copy_file(pristine, path, filesystem::copy_options::overwrite_existing);
    {
      SqliteConnection connection;
      assert(openDatabase(path, connection));
      if (!sql.empty()) assert(execSql(connection, sql));
    }
    vector<InventoryCommit> loaded;
    const bool valid = loadInventoryCommits(path, loaded);
    InventoryStore workspace;
    assert(valid == expectedValid);
    assert(workspace.load(path) == expectedValid);
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(validateInventoryDatabase(connection, nullptr) == expectedValid);
    return loaded;
  };
  const auto commitIdAt = [&](size_t index) { return "'" + commitIds[index] + "'"; };

  tampered("", true);
  // Change counts that do not match the snapshots.
  tampered("UPDATE inventatory_inventory_commits SET changed_item_count = changed_item_count + 1 WHERE commit_id=" +
               commitIdAt(2),
           false);
  // A gap in the sequence, and a parent that is not the previous commit.
  tampered("UPDATE inventatory_inventory_commits SET sequence = 9 WHERE commit_id=" + commitIdAt(4), false);
  tampered("UPDATE inventatory_inventory_commits SET parent_id=" + commitIdAt(0) + " WHERE commit_id=" + commitIdAt(3),
           false);
  // The first commit must not claim a parent or changes.
  tampered("UPDATE inventatory_inventory_commits SET changed_item_count = 1 WHERE commit_id=" + commitIdAt(0), false);
  // A snapshot that lost a row no longer matches its recorded counts.
  tampered("DELETE FROM inventatory_inventory_commit_items WHERE commit_id=" + commitIdAt(2) +
               " AND item_id='hv-item-2'",
           false);
  // An orphaned snapshot row.
  tampered("INSERT INTO inventatory_inventory_commit_items (commit_id, item_id, item_data) "
           "SELECT 'orphan-commit', item_id, item_data FROM inventatory_inventory_commit_items "
           "WHERE commit_id=" + commitIdAt(0),
           false);
  // Corrective flags must agree with the reverted commit, which must exist.
  tampered("UPDATE inventatory_inventory_commits SET reverted_commit_id='missing-commit' WHERE commit_id=" +
               commitIdAt(3),
           false);
  tampered("UPDATE inventatory_inventory_commits SET corrective=0 WHERE commit_id=" + commitIdAt(3), false);
  tampered("UPDATE inventatory_inventory_commits SET reverted_commit_id=" + commitIdAt(0) + " WHERE commit_id=" +
               commitIdAt(2),
           false);
  // Counts that claim a commit changed nothing although its snapshot differs from its parent.
  tampered("UPDATE inventatory_inventory_commits SET changed_item_count = 0 WHERE commit_id=" + commitIdAt(1), false);

  // A planted trigger or view would run hidden SQL on later changes, so the file is refused.
  for (const string planted : {"CREATE TRIGGER planted AFTER UPDATE ON inventatory_items BEGIN "
                               "DELETE FROM inventatory_racks; END",
                               "CREATE VIEW planted AS SELECT id FROM inventatory_items"}) {
    filesystem::copy_file(pristine, path, filesystem::copy_options::overwrite_existing);
    {
      SqliteConnection connection;
      assert(openDatabase(path, connection));
      assert(execSql(connection, planted));
    }
    InventoryStore workspace;
    assert(!workspace.load(path));
    SqliteConnection connection;
    assert(openDatabaseReadOnly(path, connection));
    string error;
    assert(!validateInventoryDatabase(connection, &error));
    assert(error.find("triggers or views") != string::npos);
  }

  // Skipping the full pass trusts older commits but still reads the commit list.
  {
    filesystem::copy_file(pristine, path, filesystem::copy_options::overwrite_existing);
    {
      SqliteConnection connection;
      assert(openDatabase(path, connection));
      assert(execSql(connection, "UPDATE inventatory_inventory_commits SET changed_item_count = 7 WHERE commit_id=" +
                                     commitIdAt(1)));
    }
    vector<InventoryCommit> loaded;
    assert(!loadInventoryCommits(path, loaded));
    assert(loadInventoryCommits(path, loaded, false));
    assert(loaded.size() == 5);
    // The newest commit is still checked on its own.
    InventoryCommitDetail newest;
    assert(loadInventoryCommit(path, loaded.front().id, newest));
  }

  filesystem::remove(path, cleanupError);
  filesystem::remove(pristine, cleanupError);
}

// Neither a reversal nor the commit writer may store a snapshot that validation would reject;
// that would make the whole database unloadable.
void testLatestUndoableInventoryCommit() {
  // Newest first, as the history lists them. Commit 1 is the initial inventory with no parent.
  const auto commit = [](const string& id, const string& parent, uint64_t sequence, const string& reverted = {},
                         size_t changed = 1) {
    InventoryCommit result;
    result.id = id;
    result.parentId = parent;
    result.sequence = sequence;
    result.revertedCommitId = reverted;
    result.corrective = !reverted.empty();
    result.changedItemCount = changed;
    return result;
  };
  const auto initial = commit("c1", "", 1, {}, 0);

  // A build (c2), a move (c3), and an undo of the move (c4). The next undo must reverse the build,
  // not c4, which would put the move back.
  const vector<InventoryCommit> afterFirstUndo = {commit("c4", "c3", 4, "c3"), commit("c3", "c2", 3),
                                                  commit("c2", "c1", 2, {}, 4), initial};
  const auto* target = latestUndoableInventoryCommit(afterFirstUndo);
  assert(target != nullptr && target->id == "c2");

  // Undoing the build too leaves nothing: the initial inventory has no parent to restore.
  const vector<InventoryCommit> afterSecondUndo = {commit("c5", "c4", 5, "c2"), commit("c4", "c3", 4, "c3"),
                                                   commit("c3", "c2", 3), commit("c2", "c1", 2, {}, 4), initial};
  assert(latestUndoableInventoryCommit(afterSecondUndo) == nullptr);

  // A change made after an undo is undone next; the undone history stays skipped.
  const vector<InventoryCommit> newChange = {commit("c6", "c5", 6), commit("c5", "c4", 5, "c2"),
                                             commit("c4", "c3", 4, "c3"), commit("c3", "c2", 3),
                                             commit("c2", "c1", 2, {}, 4), initial};
  target = latestUndoableInventoryCommit(newChange);
  assert(target != nullptr && target->id == "c6");

  // A commit that changed nothing is not an undo target, and an empty history has nothing to undo.
  const vector<InventoryCommit> noChanges = {commit("c2", "c1", 2, {}, 0), initial};
  assert(latestUndoableInventoryCommit(noChanges) == nullptr);
  assert(latestUndoableInventoryCommit({}) == nullptr);
}

void testInventoryCommitSnapshotsStayValid() {
  const auto path = testTempRoot() / "inventatory-commit-snapshot-validity-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore store;
  InventatoryRack rack;
  rack.id = "sv-rack";
  rack.code = "R5";
  rack.componentType = "Resistors";
  rack.rows = 2;
  rack.columns = 2;
  store.racks().push_back(rack);
  InventoryItem part;
  part.id = "sv-item-a";
  part.partName = "Racked resistor";
  part.category = "Resistors";
  part.quantity = 3;
  part.lastUpdated = 1710000000;
  part.rackId = rack.id;
  part.rackSlot = "A1";
  part.rackAssignment = RackAssignmentMode::Manual;
  store.items().push_back(part);
  ensureInventoryIdentifiers(store.items());
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));

  const auto commit = [&](const InventoryStore& next, const string& message) {
    InventoryCommitDraft draft;
    draft.source = "manual";
    draft.message = message;
    InventoryCommit committed;
    assert(next.saveWithCommit(path, store, draft, {}, nullptr, &committed));
    assert(!committed.id.empty());
    store = next;
    return committed;
  };

  // C1 deletes the part, C2 deletes the now empty rack.
  InventoryStore withoutPart = store;
  withoutPart.items().clear();
  const auto deletePart = commit(withoutPart, "Delete part");
  InventoryStore withoutRack = store;
  withoutRack.racks().clear();
  commit(withoutRack, "Delete rack");

  InventoryCommitDetail detail;
  assert(loadInventoryCommit(path, deletePart.id, detail));
  InventoryStore reversed;
  string conflict;
  // Restoring the part would point it at a rack that no longer exists.
  assert(!prepareInventoryCommitReverse(detail, store, reversed, conflict));
  assert(conflict == "Later changes conflict with this commit; Inventory commit snapshot has an invalid rack assignment");

  // Re-adding the rack leaves the slot free again, so the reversal is valid.
  InventoryStore withRack = store;
  withRack.racks().push_back(rack);
  commit(withRack, "Re-add rack");
  assert(prepareInventoryCommitReverse(detail, store, reversed, conflict));
  assert(validateSnapshotSemantics(reversed, nullptr));

  // A different part taking the slot in the meantime blocks the reversal.
  InventoryStore occupied = store;
  InventoryItem other = part;
  other.id = "sv-item-b";
  other.partName = "Other resistor";
  other.inventatoryId.clear();
  other.machineCode.clear();
  occupied.items().push_back(other);
  ensureInventoryIdentifiers(occupied.items());
  commit(occupied, "Other part takes the slot");
  conflict.clear();
  assert(!prepareInventoryCommitReverse(detail, store, reversed, conflict));
  assert(conflict == "Later changes conflict with this commit; Inventory commit snapshot has duplicate or invalid identifiers");

  // The commit writer refuses an invalid snapshot and leaves the database usable.
  vector<InventoryCommit> before;
  assert(loadInventoryCommits(path, before));
  InventoryStore dangling = store;
  dangling.items().front().rackId = "missing-rack";
  InventoryCommitDraft draft;
  draft.source = "manual";
  draft.message = "Dangling rack";
  InventoryCommit refused;
  assert(!dangling.saveWithCommit(path, store, draft, {}, nullptr, &refused));
  assert(refused.id.empty());
  vector<InventoryCommit> after;
  assert(loadInventoryCommits(path, after));
  assert(after.size() == before.size());
  InventoryStore reloaded;
  assert(reloaded.load(path));
  assert(inventoryCommitDiff(reloaded, store).empty());

  filesystem::remove(path, cleanupError);
}

// Values that render alike once joined for display must still count as different edits.
void testInventoryCommitDiffSeparatesAmbiguousValues() {
  InventoryStore before;
  InventoryItem item;
  item.id = "ambiguous-item";
  item.partName = "Ambiguous";
  item.tags = {"a,b"};
  item.parameters = {{"a", "b=c"}};
  item.vendorMetadata.categoryPath = {"x;y"};
  before.items().push_back(item);

  InventoryStore after = before;
  after.items().front().tags = {"a", "b"};
  auto changes = inventoryCommitDiff(before, after);
  assert(changes.size() == 1 && changes.front().field == "tags");

  after = before;
  after.items().front().parameters = {{"a=b", "c"}};
  changes = inventoryCommitDiff(before, after);
  assert(changes.size() == 1 && changes.front().field == "parameters");

  after = before;
  after.items().front().vendorMetadata.categoryPath = {"x", "y"};
  changes = inventoryCommitDiff(before, after);
  assert(changes.size() == 1 && changes.front().field == "vendor category path");

  // Identical values, and ordinary values, are unchanged and render as before.
  const auto identical = before;
  assert(inventoryCommitDiff(before, identical).empty());
  after = before;
  after.items().front().tags = {"smd", "production"};
  after.items().front().parameters = {{"Resistance", "10k"}};
  changes = inventoryCommitDiff(before, after);
  const auto tagChange = find_if(changes.begin(), changes.end(),
                                 [](const InventoryFieldChange& change) { return change.field == "tags"; });
  assert(tagChange != changes.end() && tagChange->after == "smd,production");
  const auto parameterChange = find_if(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.field == "parameters";
  });
  assert(parameterChange != changes.end() && parameterChange->after == "Resistance=10k");
}

// Shaped like a live v4 product details answer from the DE site in EUR: one offer per packaging.
// Product numbers are synthetic.
void testDigiKeyOfferParsing() {
  using namespace digikey_detail;
  const auto document = [](const string& locale, const string& extra) {
    return locale +
           R"j("Product":{"Description":{"ProductDescription":"CAP CER 0.1UF 16V X7R 0402"},)j"
           R"j("Manufacturer":{"Id":1,"Name":"Synthetic Parts Co"},"ManufacturerProductNumber":"SYN-CAP-0100",)j"
           R"j("ProductUrl":"https://www.digikey.de/en/products/detail/synthetic/SYN-CAP-0100/1",)j"
           R"j("ProductStatus":{"Id":0,"Status":"Active"},"Discontinued":false,"EndOfLife":false,"ProductVariations":[)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-2-ND","PackageType":{"Id":1,"Name":"Tape & Reel (TR)"},)j"
           R"j("StandardPricing":[{"BreakQuantity":10000,"UnitPrice":0.0046,"TotalPrice":46.0}],)j"
           R"j("MarketPlace":false,"QuantityAvailableforPackageType":0,"MinimumOrderQuantity":10000,"StandardPackage":10000,"DigiReelFee":0.0},)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-1-ND","PackageType":{"Id":2,"Name":"Cut Tape (CT)"},)j"
           R"j("StandardPricing":[{"BreakQuantity":10,"UnitPrice":0.022},{"BreakQuantity":1,"UnitPrice":0.09}],)j"
           R"j("MarketPlace":false,"QuantityAvailableforPackageType":1200,"MinimumOrderQuantity":1,"StandardPackage":1,"DigiReelFee":0.0},)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-6-ND","PackageType":{"Id":243,"Name":"Digi-Reel®"},)j"
           R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.09}],)j"
           R"j("MarketPlace":false,"QuantityAvailableforPackageType":1200,"MinimumOrderQuantity":1,"StandardPackage":1,"DigiReelFee":5.5},)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-MKT","PackageType":{"Name":"Bulk"},)j"
           R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.05}],"MarketPlace":true},)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-BAD","PackageType":{"Name":"Bulk"},)j"
           R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":"call"}],"MarketPlace":false})j" +
           extra + "]}}";
  };
  string error;
  auto root = parseJson(document(R"j({"SearchLocaleUsed":{"Site":"DE","Language":"en","Currency":"EUR"},)j", ""), &error);
  assert(root.has_value());
  const auto details = parseProductDetails("SYN-0100-1-ND", *root);
  // Marketplace and unreadable variations are left out.
  assert(details.offers.size() == 3);
  const auto& reel = details.offers[0];
  assert(reel.provider == "digikey" && reel.sku == "SYN-0100-2-ND" && reel.currency == "EUR");
  assert(reel.packaging == "Tape & Reel (TR)");
  assert(reel.minimumOrder == 10000 && reel.multiple == 10000 && reel.stock == 0ULL);
  assert(reel.breaks.size() == 1 && reel.breaks[0].unitMicros == 4600);
  assert(!reel.reelingFeeMicros.has_value());
  const auto& cut = details.offers[1];
  assert(cut.sku == "SYN-0100-1-ND" && cut.multiple == 1 && cut.stock == 1200ULL);
  assert(cut.breaks.size() == 2 && cut.breaks[0].quantity == 1 && cut.breaks[0].unitMicros == 90000);
  assert(cut.manufacturer == "Synthetic Parts Co" && cut.manufacturerPartNumber == "SYN-CAP-0100");
  assert(cut.productUrl == details.productUrl && cut.lifecycle == "Active" && cut.orderable);
  const auto& digiReel = details.offers[2];
  assert(digiReel.reelingFeeMicros == 5500000);
  assert(offerCost(digiReel, 90).totalMicros == 90 * 90000 + 5500000);

  // Without the locale DigiKey used, the currency is unknown: no offers.
  root = parseJson(document("{", ""), &error);
  assert(root.has_value() && parseProductDetails("SYN-0100-1-ND", *root).offers.empty());

  // The currency is the one DigiKey used, not the one asked for: the US site answers in USD.
  root = parseJson(document(R"j({"SearchLocaleUsed":{"Site":"US","Language":"en","Currency":"USD"},)j", ""), &error);
  assert(root.has_value() && parseProductDetails("SYN-0100-1-ND", *root).offers.front().currency == "USD");

  // An obsolete part still in stock is sold: its cut tape stays orderable, marked obsolete. Only a discontinued
  // part is refused, whatever its end-of-life flag says.
  const auto obsoleteText = [](const string& status, const string& discontinued) {
    return string(R"j({"SearchLocaleUsed":{"Currency":"EUR"},"Product":{"ManufacturerProductNumber":"SYN-OBS-0001",)j"
                  R"j("ProductStatus":{"Id":0,"Status":")j") + status + R"j("},"Discontinued":)j" + discontinued +
           R"j(,"EndOfLife":true,"ProductVariations":[{"DigiKeyProductNumber":"SYN-OBS-1-ND",)j"
           R"j("PackageType":{"Id":2,"Name":"Cut Tape (CT)"},"StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.83}],)j"
           R"j("MarketPlace":false,"QuantityAvailableforPackageType":29860,"MinimumOrderQuantity":1,"StandardPackage":1}]}})j";
  };
  root = parseJson(obsoleteText("Obsolete", "false"), &error);
  assert(root.has_value());
  const auto obsolete = parseProductDetails("SYN-OBS-1-ND", *root);
  assert(obsolete.offers.size() == 1 && obsolete.offers[0].orderable && obsolete.offers[0].lifecycle == "Obsolete");
  assert(orderableOffer(obsolete.offers[0], 1).has_value());
  root = parseJson(obsoleteText("Discontinued at Digi-Key", "false"), &error);
  assert(root.has_value() && !parseProductDetails("SYN-OBS-1-ND", *root).offers.front().orderable);
  root = parseJson(obsoleteText("Obsolete", "true"), &error);
  assert(root.has_value() && !parseProductDetails("SYN-OBS-1-ND", *root).offers.front().orderable);
}

// An oversized string must not fail the whole DigiKey document. It is validated but never stored,
// so readers see it as absent.
void testDigiKeyOversizedJsonStrings() {
  using namespace digikey_detail;
  const string oversized(5000, 'm');

  {
    // An unused marketing string does not stop the normal fields from being read.
    string error;
    const string payload = R"({"ManufacturerProductNumber":"ABC-100","Marketing":")" + oversized +
                           R"(","Description":{"ProductDescription":"Resistor 10k"},"Count":3})";
    assert(validateDigiKeyJsonPayload(payload, &error));
    assert(error.empty());
    const auto root = parseJson(payload, &error);
    assert(root.has_value());
    assert(readStringPath(*root, {"ManufacturerProductNumber"}).value_or("") == "ABC-100");
    assert(readStringPath(*root, {"Description", "ProductDescription"}).value_or("") == "Resistor 10k");
    assert(readPath(*root, {"Count"}).value_or("") == "3");
    assert(!readStringPath(*root, {"Marketing"}).has_value());
    assert(!readPath(*root, {"Marketing"}).has_value());
  }

  {
    // An oversized description reads as no value, never as a cut-off prefix.
    string error;
    const auto root = parseJson(R"({"Product":{"Description":{"ProductDescription":")" + oversized + R"("}}})", &error);
    assert(root.has_value());
    assert(!readPath(*root, {"Product", "Description", "ProductDescription"}).has_value());
    assert(!readStringPath(*root, {"Product", "Description", "ProductDescription"}).has_value());
    const auto* product = findMember(*root, "Product");
    assert(product != nullptr);
    assert(!readFirstMember(*product, {"ProductDescription"}).has_value());
    const auto details = parseProductDetails("ABC-100-ND", *root);
    assert(details.productDescription.empty());
  }

  {
    // Oversized entries inside an array are absent values; their neighbours are unaffected.
    string error;
    const auto root = parseJson(R"({"items":[")" + oversized + R"(","kept"]})", &error);
    assert(root.has_value());
    const auto* items = findMember(*root, "items");
    assert(items != nullptr);
    const auto* array = asArray(*items);
    assert(array != nullptr && array->size() == 2);
    assert(valueText((*array)[0]).empty());
    assert(valueText((*array)[1]) == "kept");
  }

  {
    // Escapes inside an oversized string are still decoded and validated; valid ones pass.
    string error;
    assert(validateDigiKeyJsonPayload(R"({"d":")" + oversized + R"(\né😀"})", &error));
    assert(error.empty());

    // Malformed content inside an oversized string is refused exactly as it is in a short one.
    const vector<string> malformed = {
        R"({"d":")" + oversized + R"(\q"})",       // invalid escape
        R"({"d":")" + oversized + R"(\u12g4"})",   // bad hex digit
        R"({"d":")" + oversized + R"(\uD800"})",   // lone high surrogate
        R"({"d":")" + oversized + R"(\uDC00"})",   // lone low surrogate
        R"({"d":")" + oversized + R"(\u0000"})",   // NUL escape
        R"({"d":")" + oversized + "\x01" + R"("})",  // raw control character
        R"({"d":")" + oversized,                   // unterminated
    };
    for (const auto& payload : malformed) {
      error.clear();
      assert(!validateDigiKeyJsonPayload(payload, &error));
      assert(!error.empty());
    }
  }

  {
    // Duplicate keys are still refused when the earlier value is oversized.
    string error;
    assert(!validateDigiKeyJsonPayload(R"({"a":")" + oversized + R"(","a":"x"})", &error));
    assert(error.find("duplicate") != string::npos);

    // Numbers keep their own limit, and an oversized string next to them does not change it.
    error.clear();
    assert(!validateDigiKeyJsonPayload("{\"number\":" + string(4097, '1') + ",\"text\":\"" + oversized + "\"}", &error));
    assert(error.find("number") != string::npos);
  }

  {
    // Object keys keep the field limit: only values are allowed to exceed it.
    string error;
    assert(!validateDigiKeyJsonPayload("{\"" + oversized + "\":1}", &error));
    assert(error.find("4 KiB field limit") != string::npos);
  }

  {
    // Many oversized values fit the payload limit, which still applies to the whole body.
    string error;
    string many = "[";
    for (int index = 0; index < 200; ++index) {
      if (index > 0) many += ",";
      many += "\"" + oversized + "\"";
    }
    many += "]";
    assert(validateDigiKeyJsonPayload(many, &error));
    assert(error.empty());

    string tooLarge = "{\"d\":\"";
    tooLarge.append(4U * 1024U * 1024U, 'q');
    tooLarge += "\"}";
    assert(!validateDigiKeyJsonPayload(tooLarge, &error));
    assert(error.find("4 MiB") != string::npos);
  }
}

// Parsing must skip odd display-only values, find the real package among look-alikes, and size
// the token lifetime from the server's answer.
void testDigiKeyParsingRobustness() {
  using namespace digikey_detail;
  const auto parse = [](const string& json) {
    string error;
    const auto root = parseJson(json, &error);
    assert(root.has_value());
    return *root;
  };

  {
    // "Package" (the packaging) comes before "Package / Case" in the parameter list.
    const auto product = parse(R"json({"Product":{"Description":{"ProductDescription":"CAP CER 100NF 50V X7R 0603"},
      "Parameters":[
        {"ParameterText":"Package","ValueText":"Tape & Reel (TR)"},
        {"ParameterText":"Package / Case","ValueText":"0603 (1608 Metric)"},
        {"ParameterText":"Capacitance","ValueText":"0.1 uF"}]}})json");
    const auto details = parseProductDetails("311-1000-ND", product);
    assert(details.packageName == "0603 (1608 Metric)");

    // A label that normalises to nothing must not match every needle.
    const auto dashed = parse(R"json({"Product":{"Parameters":[
        {"ParameterText":"-","ValueText":"misleading"},
        {"ParameterText":"Supplier Device Package","ValueText":"SOT-23-3"}]}})json");
    const auto package = readParameterValue(*findMember(dashed, "Product"), {"Package / Case", "Supplier Device Package"});
    assert(package.has_value() && *package == "SOT-23-3");

    // An exact label beats a loose one that appears first.
    const auto ordering = parse(R"json({"Product":{"Parameters":[
        {"ParameterText":"Package / Case Notes","ValueText":"loose"},
        {"ParameterText":"Package / Case","ValueText":"exact"}]}})json");
    const auto exact = readParameterValue(*findMember(ordering, "Product"), {"Package / Case"});
    assert(exact.has_value() && *exact == "exact");

    // The predicate skips a rejected value and keeps looking.
    const auto skipped = readParameterValue(
        *findMember(product, "Product"), {"Package"}, [](const string& value) { return value.find("Reel") == string::npos; });
    assert(skipped.has_value() && *skipped == "0603 (1608 Metric)");
  }

  {
    DigiKeyProductDetails details;
    details.productDescription = "CAP CER 100NF";
    details.quantityAvailable = "1,200";
    details.manufacturerLeadWeeks = "12 Weeks";
    details.unitPrice = "0.0123";
    assert(clearInvalidOptionalFields(details));
    assert(details.quantityAvailable.empty() && details.manufacturerLeadWeeks.empty());
    assert(details.unitPrice == "0.0123");
    assert(details.productDescription == "CAP CER 100NF");
    details.quantityAvailable = "5000";
    details.manufacturerLeadWeeks = "8";
    assert(!clearInvalidOptionalFields(details));
    assert(details.quantityAvailable == "5000" && details.manufacturerLeadWeeks == "8");
    details.unitPrice = "1e999999";
    assert(clearInvalidOptionalFields(details) && details.unitPrice.empty());
  }

  {
    // expires_in minus a margin, bounded, with a default when it is missing or unusable.
    assert(tokenLifetimeSeconds("599") == 539);
    assert(tokenLifetimeSeconds("3600") == 3540);
    assert(tokenLifetimeSeconds("86400") == 3600);
    assert(tokenLifetimeSeconds("90") == 30);
    assert(tokenLifetimeSeconds("10") == 30);
    assert(tokenLifetimeSeconds("0") == 30);
    for (const char* unusable : {"", "abc", "-5", "1.5", "99999999999999999999", "86401"}) {
      assert(tokenLifetimeSeconds(unusable) == 540);
    }
  }
}

void testInventoryItemVendorSourcesRoundTrip() {
  // Sources must survive the snapshot record, including characters the field encoding escapes.
  // A record written before sources existed still reads, with none.
  InventoryItem item;
  item.id = "source-item";
  item.partName = "Source part";
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.providerProductNumber = "P1-ND";

  VendorProductMetadata other;
  other.provider = "tme";
  other.providerProductNumber = "TME-SYM-1";
  other.manufacturerPartNumber = "MPN \"quoted\"\tTAB";
  other.categoryId = "cat;1";
  other.categoryPath = {"Connectors", "Header|pins"};
  other.title = "Header; 2.54mm";
  other.detailedDescription = "Line one\nLine two";
  other.parameters = {{"Number of Positions", "8"}, {"Pitch = 2.54", "a;b"}};
  other.productUrl = "https://example.invalid/p/1";
  other.locale = "pl";
  item.vendorSources = {other};

  const auto line = serializeItem(item);
  InventoryItem parsed;
  assert(deserializeItemStrict(line, parsed));
  assert(parsed.vendorSources.size() == 1);
  const auto& source = parsed.vendorSources.front();
  assert(source.provider == other.provider);
  assert(source.providerProductNumber == other.providerProductNumber);
  assert(source.manufacturerPartNumber == other.manufacturerPartNumber);
  assert(source.categoryId == other.categoryId);
  assert(source.categoryPath == other.categoryPath);
  assert(source.title == other.title);
  assert(source.detailedDescription == other.detailedDescription);
  assert(source.parameters.size() == 2);
  assert(source.parameters[1].name == "Pitch = 2.54" && source.parameters[1].value == "a;b");
  assert(source.productUrl == other.productUrl);
  assert(source.locale == other.locale);
  assert(serializeItem(parsed) == line);

  // Without sources the record ends in an empty quoted field. Dropping it gives the old layout,
  // which the strict reader must still accept.
  item.vendorSources.clear();
  const string emptyField = "\t\"\"";
  const auto current = serializeItem(item);
  assert(current.size() > emptyField.size());
  assert(current.compare(current.size() - emptyField.size(), emptyField.size(), emptyField) == 0);
  const auto legacy = current.substr(0, current.size() - emptyField.size());
  InventoryItem legacyParsed;
  assert(deserializeItemStrict(legacy, legacyParsed));
  assert(legacyParsed.vendorSources.empty());
  assert(legacyParsed.vendorMetadata.provider == "digikey");

  // Unknown trailing data fails the strict reader; the lenient reader ignores a damaged record.
  InventoryItem rejected;
  assert(!deserializeItemStrict(legacy + "\t\"junk\"", rejected));
  assert(deserializeVendorSourcesFromStorage("\"not a record\" ").empty());
}

void testSqliteUpgradesLegacyDatabase() {
  // A version 1 database gains only the vendor_sources column and keeps its data. Read-only
  // validation leaves it at version 1; the first read-write open upgrades it.
  const auto path = testTempRoot() / "inventatory-legacy-upgrade-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  {
    InventoryStore store;
    InventoryItem resistor;
    resistor.id = "legacy-resistor";
    resistor.partName = "Legacy resistor";
    resistor.quantity = 12;
    resistor.vendorMetadata.provider = "digikey";
    resistor.vendorMetadata.providerProductNumber = "R1-ND";
    resistor.vendorMetadata.parameters = {{"Resistance", "10k"}};
    InventoryItem capacitor;
    capacitor.id = "legacy-capacitor";
    capacitor.partName = "Legacy capacitor";
    capacitor.quantity = 3;
    store.items().push_back(resistor);
    store.items().push_back(capacitor);
    // Commit so the file has a history snapshot to carry through the upgrade.
    InventoryStore empty;
    InventoryCommitDraft draft;
    draft.message = "Legacy fixture";
    InventoryCommit committed;
    assert(store.saveWithCommit(path, empty, draft, {}, nullptr, &committed));
    assert(!committed.id.empty());
  }
  const auto readUserVersion = [](SqliteConnection& connection) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db, "PRAGMA user_version", -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  const auto scalarInt = [](SqliteConnection& connection, const char* sql) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  {
    // Rebuild the file in the version 1 layout: no vendor_sources column, no snapshot field.
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(scalarInt(connection, "SELECT COUNT(*) FROM inventatory_inventory_commit_items") > 0);
    assert(execSql(connection,
                   "UPDATE inventatory_inventory_commit_items SET item_data = substr(item_data, 1, length(item_data) - 3)"));
    assert(execSql(connection, "ALTER TABLE inventatory_items DROP COLUMN vendor_sources"));
    assert(execSql(connection, "PRAGMA user_version = 1"));
  }
  {
    // Read-only validation accepts the legacy layout and cannot change it.
    SqliteConnection connection;
    assert(openDatabaseReadOnly(path, connection));
    string error;
    assert(validateInventoryDatabase(connection, &error));
    assert(readUserVersion(connection) == 1);
    assert(!tableColumnExists(connection, "inventatory_items", "vendor_sources"));
  }
  {
    // The first read-write open upgrades the file. A second open changes nothing.
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    string error;
    assert(ensureInventoryDatabaseSchema(connection, &error));
    assert(readUserVersion(connection) == 2);
    assert(tableColumnExists(connection, "inventatory_items", "vendor_sources"));
    assert(scalarInt(connection, "SELECT COUNT(*) FROM inventatory_items WHERE vendor_sources = ''") == 2);
    assert(ensureInventoryDatabaseSchema(connection, &error));
    assert(readUserVersion(connection) == 2);
    assert(validateInventoryDatabase(connection, &error));
  }
  {
    InventoryStore reloaded;
    assert(reloaded.load(path));
    assert(reloaded.items().size() == 2);
    const InventoryItem* loaded = nullptr;
    for (const auto& item : reloaded.items()) {
      if (item.id == "legacy-resistor") loaded = &item;
    }
    assert(loaded != nullptr);
    assert(loaded->partName == "Legacy resistor" && loaded->quantity == 12);
    assert(loaded->vendorMetadata.provider == "digikey");
    assert(loaded->vendorMetadata.providerProductNumber == "R1-ND");
    assert(loaded->vendorMetadata.parameters.size() == 1);
    assert(loaded->vendorSources.empty());

    // A source attached after the upgrade is written to the new column and read back.
    for (auto& item : reloaded.items()) {
      if (item.id != "legacy-resistor") continue;
      VendorProductMetadata other;
      other.provider = "tme";
      other.providerProductNumber = "TME-SYM-1";
      item.vendorSources = {other};
    }
    assert(reloaded.save(path));
  }
  {
    InventoryStore again;
    assert(again.load(path));
    const InventoryItem* loaded = nullptr;
    for (const auto& item : again.items()) {
      if (item.id == "legacy-resistor") loaded = &item;
    }
    assert(loaded != nullptr);
    assert(loaded->vendorSources.size() == 1);
    assert(loaded->vendorSources.front().provider == "tme");
    assert(loaded->vendorSources.front().providerProductNumber == "TME-SYM-1");
    assert(loaded->vendorMetadata.provider == "digikey");
  }
  filesystem::remove(path, cleanupError);
}

void testSqliteRejectsIncompleteLegacyDatabase() {
  // An incomplete legacy database is refused without changes, and so is an unknown version.
  const auto path = testTempRoot() / "inventatory-legacy-incomplete-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  {
    InventoryStore store;
    InventoryItem item;
    item.id = "incomplete-item";
    item.partName = "Incomplete part";
    store.items().push_back(item);
    assert(store.save(path));
  }
  const auto readUserVersion = [](SqliteConnection& connection) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db, "PRAGMA user_version", -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "ALTER TABLE inventatory_items DROP COLUMN vendor_sources"));
    assert(execSql(connection, "ALTER TABLE inventatory_items DROP COLUMN rack_assignment"));
    assert(execSql(connection, "PRAGMA user_version = 1"));
  }
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    string error;
    assert(!ensureInventoryDatabaseSchema(connection, &error));
    assert(readUserVersion(connection) == 1);
    assert(!tableColumnExists(connection, "inventatory_items", "vendor_sources"));
    assert(!validateInventoryDatabase(connection, &error));
    assert(readUserVersion(connection) == 1);
  }
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "PRAGMA user_version = 3"));
    string error;
    assert(!ensureInventoryDatabaseSchema(connection, &error));
    assert(!validateInventoryDatabase(connection, &error));
    assert(readUserVersion(connection) == 3);
  }
  filesystem::remove(path, cleanupError);
}

void testSqliteSchemaValidation() {
  const auto unsupportedPath = testTempRoot() / "inventatory-unsupported-schema-test.db";
  const auto invalidPath = testTempRoot() / "inventatory-invalid-schema-test.db";
  error_code cleanupError;
  filesystem::remove(unsupportedPath, cleanupError);
  filesystem::remove(invalidPath, cleanupError);
  const auto readBytes = [](const filesystem::path& path) {
    ifstream input(path, ios::binary);
    return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  };
  const auto readUserVersion = [](SqliteConnection& connection) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db, "PRAGMA user_version", -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_type(statement.stmt, 0) == SQLITE_INTEGER);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  const auto readSchema = [](SqliteConnection& connection) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(
               connection.db,
               "SELECT name, sql FROM sqlite_master WHERE type IN ('table', 'index') ORDER BY name",
               -1, &statement.stmt, nullptr) == SQLITE_OK);
    string schema;
    int stepResult = SQLITE_OK;
    while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
      if (!schema.empty()) schema += '|';
      schema += sqliteText(statement.stmt, 0) + ':' + sqliteText(statement.stmt, 1);
    }
    assert(stepResult == SQLITE_DONE);
    return schema;
  };

  {
    SqliteConnection connection;
    assert(openDatabase(unsupportedPath, connection));
    assert(execSql(connection, R"SQL(
      CREATE TABLE inventatory_items (
        id TEXT PRIMARY KEY, part_name TEXT NOT NULL, manufacturer TEXT NOT NULL, category TEXT NOT NULL,
        quantity INTEGER NOT NULL, reorder_threshold INTEGER NOT NULL, location TEXT NOT NULL,
        tags TEXT NOT NULL, parameters TEXT NOT NULL, notes TEXT NOT NULL,
        manufacturer_part_number TEXT NOT NULL, datasheet_url TEXT NOT NULL, enrichment_status TEXT NOT NULL,
        last_updated INTEGER NOT NULL
      );
    )SQL"));
  }
  {
    const auto beforeBytes = readBytes(unsupportedPath);
    SqliteConnection connection;
    assert(openDatabase(unsupportedPath, connection));
    const auto beforeVersion = readUserVersion(connection);
    const auto beforeSchema = readSchema(connection);
    string error;
    assert(!ensureInventoryDatabaseSchema(connection, &error));
    assert(readUserVersion(connection) == beforeVersion);
    assert(readSchema(connection) == beforeSchema);
    assert(!validateInventoryDatabase(connection, &error));
    assert(readBytes(unsupportedPath) == beforeBytes);
  }

  {
    // Entry points check only the schema; load, restore and backup must still reject a bad row.
    const auto valuesPath = testTempRoot() / "inventatory-data-values-test.db";
    filesystem::remove(valuesPath, cleanupError);
    {
      InventoryStore store;
      InventoryItem item;
      item.id = "values-item";
      item.partName = "Values part";
      item.quantity = 3;
      store.items().push_back(item);
      assert(store.save(valuesPath));
    }
    {
      SqliteConnection connection;
      assert(openDatabase(valuesPath, connection));
      assert(ensureInventoryDatabaseSchema(connection));
      assert(validateInventoryDataValues(connection));
      assert(execSql(connection, "UPDATE inventatory_items SET quantity='not-a-number'"));
      string error;
      assert(ensureInventoryDatabaseSchema(connection, &error));  // structure only, no table scans
      assert(!validateInventoryDataValues(connection, &error));
      assert(!validateInventoryDatabase(connection, &error));
    }
    InventoryStore reloaded;
    assert(!reloaded.load(valuesPath));
    filesystem::remove(valuesPath, cleanupError);
  }

  {
    // load() reports whether it had to repair stored rows, so the startup rewrite can be skipped
    // for a database that already matches memory.
    const auto normalizedPath = testTempRoot() / "inventatory-load-normalized-test.db";
    filesystem::remove(normalizedPath, cleanupError);
    {
      InventoryStore store;
      InventoryItem item;
      item.id = "normalized-item";
      item.partName = "Normalized part";
      item.category = "Resistors";
      item.quantity = 3;
      store.items().push_back(item);
      reconcileRackAssignments(store);  // the application stores reconciled rows
      assert(store.save(normalizedPath));
    }
    {
      InventoryStore store;
      bool normalized = true;
      assert(store.load(normalizedPath, &normalized));
      assert(!normalized);
    }
    {
      SqliteConnection connection;
      assert(openDatabase(normalizedPath, connection));
      assert(execSql(connection, "UPDATE inventatory_items SET inventatory_id='', machine_code=''"));
    }
    {
      InventoryStore store;
      bool normalized = false;
      assert(store.load(normalizedPath, &normalized));
      assert(normalized);
      assert(!store.items().front().inventatoryId.empty());
    }
    filesystem::remove(normalizedPath, cleanupError);
  }

  const auto duplicatePath = testTempRoot() / "inventatory-duplicate-identifiers-test.db";
  filesystem::remove(duplicatePath, cleanupError);
  {
    InventoryStore duplicate;
    duplicate.items().push_back({"same-id", "First", "Acme", "Resistors", 1, 0, "", {}, {}, "", "", "", "", "synced", "", 0, "", 0, "", "", "", RackAssignmentMode::Automatic, "", {}, {}});
    duplicate.items().push_back({"same-id", "Second", "Acme", "Resistors", 1, 0, "", {}, {}, "", "", "", "", "synced", "", 0, "", 0, "", "", "", RackAssignmentMode::Automatic, "", {}, {}});
    assert(!duplicate.save(duplicatePath));
  }
  filesystem::remove(duplicatePath, cleanupError);

  {
    const auto beforeBytes = readBytes(invalidPath);
    string invalidBytes;
    {
      SqliteConnection connection;
      assert(openDatabase(invalidPath, connection));
      assert(execSql(connection, "CREATE TABLE inventatory_items (id TEXT PRIMARY KEY)"));
      assert(execSql(connection, "INSERT INTO inventatory_items (id) VALUES ('preserved-row')"));
      invalidBytes = readBytes(invalidPath);
      const auto beforeVersion = readUserVersion(connection);
      const auto beforeSchema = readSchema(connection);
      string error;
      assert(!ensureInventoryDatabaseSchema(connection, &error));
      assert(readUserVersion(connection) == beforeVersion);
      assert(readSchema(connection) == beforeSchema);
    }
    assert(readBytes(invalidPath) == invalidBytes);
    assert(invalidBytes != beforeBytes);
    {
      SqliteConnection connection;
      assert(openDatabaseReadOnly(invalidPath, connection));
      SqliteStatement statement;
      assert(sqliteApi().prepare_v2(connection.db, "SELECT id FROM inventatory_items", -1, &statement.stmt, nullptr) ==
             SQLITE_OK);
      assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
      assert(sqliteText(statement.stmt, 0) == "preserved-row");
    }
  }
  {
    SqliteConnection connection;
    assert(openDatabaseReadOnly(invalidPath, connection));
    assert(readUserVersion(connection) == 0);
    string error;
    assert(!validateInventoryDatabase(connection, &error));
  }

  {
    const auto completionPath = testTempRoot() / "inventatory-device-event-completion-test.db";
    filesystem::remove(completionPath, cleanupError);
    InventoryStore original;
    InventoryItem item;
    item.id = "completion-item";
    item.partName = "Completion part";
    item.quantity = 1;
    original.items().push_back(item);
    assert(original.save(completionPath));

    DeviceSyncRequest request;
    request.protocolVersion = 1;
    request.requestId = "completion-sync";
    request.deviceId = "device-a";
    request.events = {{"completion-event", "inventory.adjust", "completion-item", 1, ""}};
    DeviceSyncResponse response;
    string error;
    assert(acceptDeviceSyncEvents(completionPath, request, response, error));
    const auto pendingCompletion = loadPendingDeviceSyncEvents(completionPath);
    assert(pendingCompletion.size() == 1);
    assert(pendingCompletion.front().deviceId == "device-a");

    vector<InventoryCommit> commits;
    assert(loadInventoryCommits(completionPath, commits));
    const auto initialCommitCount = commits.size();

    DeviceSyncResult mismatched;
    mismatched.resultId = "completion-result-wrong-device";
    mismatched.eventId = "completion-event";
    mismatched.deviceId = "device-b";
    mismatched.status = "completed";
    mismatched.requestedDelta = 1;
    mismatched.appliedDelta = 1;
    mismatched.quantity = 2;
    InventoryStore candidate = original;
    candidate.items().front().quantity = 2;
    assert(!completeDeviceSyncEvent(candidate, completionPath, mismatched, &original));
    assert(loadInventoryCommits(completionPath, commits));
    assert(commits.size() == initialCommitCount);
    assert(loadPendingDeviceSyncEvents(completionPath).size() == 1);

    DeviceSyncResult valid = mismatched;
    valid.resultId = "completion-result";
    valid.deviceId = "device-a";
    assert(completeDeviceSyncEvent(candidate, completionPath, valid, &original));
    assert(loadInventoryCommits(completionPath, commits));
    // The first versioned write records the original snapshot and the scanner change together.
    assert(commits.size() == initialCommitCount + 2);

    // A completed event cannot be applied twice, even with the correct device identity. The failed
    // update must roll back the snapshot and append no commit.
    assert(!completeDeviceSyncEvent(candidate, completionPath, valid, &original));
    assert(loadInventoryCommits(completionPath, commits));
    assert(commits.size() == initialCommitCount + 2);

    DeviceSyncResult nonexistent = valid;
    nonexistent.eventId = "no-such-event";
    nonexistent.resultId = "no-such-result";
    assert(!completeDeviceSyncEvent(candidate, completionPath, nonexistent, &original));
    assert(loadInventoryCommits(completionPath, commits));
    assert(commits.size() == initialCommitCount + 2);
    filesystem::remove(completionPath, cleanupError);
  }

  filesystem::remove(unsupportedPath, cleanupError);
  filesystem::remove(invalidPath, cleanupError);
}

#ifndef _WIN32
void testUpdateDownloadFolderAndInstallDirectory() {
  const auto root = testTempRoot() / ("inventatory-update-helper-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  filesystem::create_directories(root);

  // The download folder is new and private each time, never a predictable name.
  const auto first = createUpdateDownloadDirectory(root);
  const auto second = createUpdateDownloadDirectory(root);
  assert(!first.empty() && !second.empty() && first != second);
  assert(first.parent_path() == root && first.filename().string().rfind("Inventatory-update-", 0) == 0);
  struct stat status{};
  assert(stat(first.c_str(), &status) == 0 && S_ISDIR(status.st_mode));
  assert((status.st_mode & 0777) == 0700 && status.st_uid == geteuid());
  assert(filesystem::is_empty(first, ignored));
  assert(createUpdateDownloadDirectory(root / "missing-parent").empty());

  // An update needs to replace the executable in place: the folder must exist and be writable.
  assert(isInstallDirectoryWritable(root / "inventatory"));
  assert(!isInstallDirectoryWritable(root / "missing-parent" / "inventatory"));
  assert(isInstallDirectoryWritable(filesystem::path()));
  if (geteuid() != 0) {  // root can write to a read-only folder
    const auto readOnly = root / "read-only";
    filesystem::create_directories(readOnly);
    filesystem::permissions(readOnly, filesystem::perms::owner_read | filesystem::perms::owner_exec,
                            filesystem::perm_options::replace);
    assert(!isInstallDirectoryWritable(readOnly / "inventatory"));
    filesystem::permissions(readOnly, filesystem::perms::owner_all, filesystem::perm_options::replace);
  }

  // Abandoned update folders older than a day are swept. Fresh ones, other names, plain files
  // and symbolic links are never touched.
  {
    const auto sweepRoot = root / "sweep";
    filesystem::create_directories(sweepRoot);
    const auto makeFolder = [&](const string& name, chrono::hours age) {
      const auto folder = sweepRoot / name;
      filesystem::create_directories(folder / "nested");
      writeTextFile(folder / "nested" / "Inventatory-linux-x64.tar.gz", "archive");
      filesystem::last_write_time(folder, filesystem::file_time_type::clock::now() - age);
      return folder;
    };
    const auto stale = makeFolder("Inventatory-update-stale1", chrono::hours(48));
    const auto fresh = makeFolder("Inventatory-update-fresh1", chrono::hours(1));
    const auto otherName = makeFolder("Other-update-stale1", chrono::hours(48));
    const auto bareName = makeFolder("Inventatory-update-", chrono::hours(48));
    const auto staleFile = sweepRoot / "Inventatory-update-file";
    writeTextFile(staleFile, "not a folder");
    filesystem::last_write_time(staleFile, filesystem::file_time_type::clock::now() - chrono::hours(48));
    const auto outside = root / "sweep-outside";
    filesystem::create_directories(outside);
    writeTextFile(outside / "keep.txt", "keep");
    const auto linked = sweepRoot / "Inventatory-update-link";
    filesystem::create_directory_symlink(outside, linked);

    assert(removeStaleUpdateDownloadDirectories(sweepRoot) == 1);
    assert(!filesystem::exists(stale));
    assert(filesystem::is_directory(fresh) && filesystem::is_directory(otherName) && filesystem::is_directory(bareName));
    assert(filesystem::is_regular_file(staleFile));
    assert(filesystem::is_symlink(linked) && filesystem::is_regular_file(outside / "keep.txt"));
    // The caller sets the age threshold; a short one sweeps the fresh folder too.
    assert(removeStaleUpdateDownloadDirectories(sweepRoot, chrono::seconds(60)) == 1);
    assert(!filesystem::exists(fresh));
    assert(removeStaleUpdateDownloadDirectories(sweepRoot) == 0);
    assert(removeStaleUpdateDownloadDirectories(root / "missing-parent") == 0);
  }
  filesystem::remove_all(root, ignored);
}
#endif

#ifndef _WIN32
void testCupsBackendRunsBoundedHelpers() {
  const auto root = testTempRoot() / ("inventatory-cups-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  filesystem::create_directories(root / "bin");
  writeTextFile(root / "bin" / "lpstat",
                "#!/bin/sh\n"
                "echo \"printer Zebra is idle.  enabled since Tue 05 Oct 2026 10:00:00\"\n"
                "echo \"system default destination: Zebra\"\n"
                "echo 'cups warning' >&2\n",
                true);
  const auto lpScript = [&](const string& body) {
    writeTextFile(root / "bin" / "lp",
                  "#!/bin/sh\necho \"$*\" > '" + (root / "lp.args").string() + "'\n" + body, true);
  };
  ScopedEnvironment path("PATH", (root / "bin").string() + ":" + (getenv("PATH") != nullptr ? getenv("PATH") : ""));
  const auto backend = createPlatformPrinterBackend();

  const auto printers = backend->enumeratePrinters();
  assert(printers.size() == 1 && printers.front().name == "Zebra");
  assert(printers.front().isDefault && printers.front().isReady);

  // A failing query reports one trimmed line, not the raw multi-line stderr.
  assert(firstOutputLine("\n  lpstat: Invalid destination name  \r\nsecond line\n") == "lpstat: Invalid destination name");
  assert(firstOutputLine("\n \n").empty());
  writeTextFile(root / "bin" / "lpstat",
                "#!/bin/sh\n"
                "echo 'lpstat: Invalid destination name in list \"Gone\".' >&2\n"
                "echo 'scheduler is not running' >&2\n"
                "exit 1\n",
                true);
  const auto probe = backend->probePrinter("Gone");
  assert(!probe.ok && probe.message == "lpstat: Invalid destination name in list \"Gone\".");

  // The job is streamed to lp's standard input, also when it is larger than a pipe buffer.
  string zpl = "^XA^FDtest^FS^XZ";
  zpl.append(1U << 20U, 'x');
  lpScript("cat > '" + (root / "lp.input").string() + "'\nexit 0\n");
  string error;
  assert(backend->sendRawJob("Zebra", "Label 1", zpl, &error));
  assert(readTextFile(root / "lp.input") == zpl);
  assert(readTextFile(root / "lp.args").find("-d Zebra -o raw -t Label 1") != string::npos);

  // A queue that rejects the job, or stops reading it, is reported instead of waiting forever.
  lpScript("cat > /dev/null\nexit 1\n");
  assert(!backend->sendRawJob("Zebra", "Label 2", "^XA^XZ", &error) && !error.empty());
  lpScript("exit 0\n");
  error.clear();
  assert(!backend->sendRawJob("Zebra", "Label 3", zpl, &error) && !error.empty());
  filesystem::remove_all(root, ignored);
}
#endif

void testPackageGHardening() {
  {
    DigiKeyConfig baseline;
    baseline.clientId = "client-id";
    baseline.clientSecret = "client-secret";
    baseline.accountId = "account-id";
    baseline.site = "US";
    baseline.language = "en";
    baseline.currency = "USD";
    assert(baseline.valid());

    const vector<string DigiKeyConfig::*> headerFields = {
        &DigiKeyConfig::clientId, &DigiKeyConfig::accountId, &DigiKeyConfig::site,
        &DigiKeyConfig::language, &DigiKeyConfig::currency,
    };
    const vector<string> invalidValues = {"value\r\nnext", string("value") + '\t' + "next",
                                          string("value") + '\x01' + "next", string("value") + '\x7f' + "next"};
    for (const auto field : headerFields) {
      for (const auto& value : invalidValues) {
        auto invalid = baseline;
        invalid.*field = value;
        assert(!invalid.valid());
      }
    }
    auto oversized = baseline;
    oversized.clientId.assign(4097, 'x');
    assert(!oversized.valid());
    oversized = baseline;
    oversized.clientSecret.assign(4097, 'x');
    assert(!oversized.valid());
  }

  {
    string error;
    assert(validateDigiKeyJsonPayload(R"({"ok":true,"value":-0.25e+2,"text":"\\u20ac"})", &error));
    assert(error.empty());

    const vector<string> malformed = {
        R"({"bad":"\q"})",
        R"({"bad":"\u12g4"})",
        R"({"bad":"\uD800"})",
        R"({"bad":"\uDC00"})",
        R"({"a":1,"a":2})",
        R"({"number":01})",
        R"({"number":1.})",
        R"({"number":1e})",
        R"({"number":-})",
    };
    for (const auto& payload : malformed) {
      error.clear();
      assert(!validateDigiKeyJsonPayload(payload, &error));
      assert(!error.empty());
    }

    // A NUL escape is refused; other escaped control characters are not kept as such.
    error.clear();
    assert(!digikey_detail::parseJson(R"({"d":"a\u0000b"})", &error).has_value());
    assert(error.find("NUL") != string::npos);
    {
      string controlError;
      const auto controls = digikey_detail::parseJson(R"({"d":"a\u001bb\n\u009bc\t"})", &controlError);
      assert(controls.has_value());
      assert(digikey_detail::readStringPath(*controls, {"d"}).value_or("") == "a b  c");
    }

    string deeplyNested = "0";
    for (size_t index = 0; index < 66; ++index) deeplyNested = "{\"nested\":" + deeplyNested + "}";
    assert(!validateDigiKeyJsonPayload(deeplyNested, &error));
    assert(error.find("nesting") != string::npos);

    const string oversizedNumber = "{\"number\":" + string(4097, '1') + "}";
    assert(!validateDigiKeyJsonPayload(oversizedNumber, &error));
    assert(error.find("number") != string::npos);

    const string oversizedPayload(4U * 1024U * 1024U + 1U, ' ');
    assert(!validateDigiKeyJsonPayload(oversizedPayload, &error));
    assert(error.find("4 MiB") != string::npos);
  }

  {
    // The keyword fallback only accepts the part that was asked for, never a merely similar one.
    string parseError;
    const auto root = digikey_detail::parseJson(
        R"({"ExactMatches":[],"Products":[{"ManufacturerProductNumber":"ABC-100",)"
        R"("Description":{"ProductDescription":"Resistor nd 10k"},)"
        R"("ProductVariations":[{"DigiKeyProductNumber":"ABC-100-ND"},{"DigiKeyProductNumber":"ABC-100-1-ND"}]}]})",
        &parseError);
    assert(root.has_value());
    const auto byVariation = digikey_detail::resolveSearchResult(*root, "abc-100-1-nd");
    assert(byVariation.has_value() && byVariation->productNumber == "ABC-100-1-ND");
    const auto byMpn = digikey_detail::resolveSearchResult(*root, "ABC100");
    assert(byMpn.has_value() && byMpn->productNumber == "ABC-100-ND");
    assert(!digikey_detail::resolveSearchResult(*root, "XYZ-999-ND").has_value());
    assert(!digikey_detail::resolveSearchResult(*root, "nd").has_value());
    assert(!digikey_detail::resolveSearchResult(*root, "resistor").has_value());
  }

#ifdef _WIN32
  {
    string error;
    const string oversizedField = "\"" + string(1024U * 1024U + 1U, 'x') + "\"\n";
    assert(parseCsv(oversizedField, ',', error).empty());
    assert(error.find("1 MiB") != string::npos);

    string oversizedRow = "field";
    for (size_t index = 0; index < 512; ++index) oversizedRow += ",x";
    oversizedRow.push_back('\n');
    assert(parseCsv(oversizedRow, ',', error).empty());
    assert(error.find("too many fields") != string::npos);

    string oversizedRows = "field\n";
    oversizedRows.reserve(210000);
    for (size_t index = 0; index < 100000; ++index) oversizedRows += "x\n";
    assert(parseCsv(oversizedRows, ',', error).empty());
    assert(error.find("too many rows") != string::npos);

    const string oversizedText(25U * 1024U * 1024U + 1U, 'x');
    assert(parseCsv(oversizedText, ',', error).empty());
    assert(error.find("25 MiB") != string::npos);

    const string duplicateQuantityCsv =
        "Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
        "123-ABC-ND,ABC-123,Acme,Overflow receipt,2147483647\n"
        "123-ABC-ND,ABC-123,Acme,Overflow receipt,1\n";
    const auto duplicateQuantity = parseDigiKeyCsvText(duplicateQuantityCsv, {});
    assert(duplicateQuantity.ok);
    assert(duplicateQuantity.candidates.size() == 1);
    assert(duplicateQuantity.candidates.front().item.quantity == numeric_limits<int>::max());
    assert(duplicateQuantity.candidates.front().warnings.size() == 1);

    const auto oversizedDigiKey = parseDigiKeyCsvText(oversizedText, {});
    assert(!oversizedDigiKey.ok);
    assert(oversizedDigiKey.error.find("25 MiB") != string::npos);

    const auto oversizedCsvPath = testTempRoot() / "inventatory-package-g-oversized.csv";
    error_code fileError;
    filesystem::remove(oversizedCsvPath, fileError);
    {
      ofstream output(oversizedCsvPath, ios::binary | ios::trunc);
      output << 'x';
    }
    filesystem::resize_file(oversizedCsvPath, 25U * 1024U * 1024U + 1U, fileError);
    assert(!fileError);
    const auto oversizedCsvFile = loadDigiKeyCsvFile(oversizedCsvPath, {});
    assert(!oversizedCsvFile.ok);
    assert(oversizedCsvFile.error.find("25 MiB") != string::npos);
    filesystem::remove(oversizedCsvPath, fileError);
    assert(!fileError);
  }

  {
    const string tooManyDesignators = [&] {
      string value = "Designator,Designation\n\"";
      for (size_t index = 0; index < 10001; ++index) {
        if (index != 0) value.push_back(',');
        value += "R" + to_string(index + 1);
      }
      value += "\",10k\n";
      return value;
    }();
    const auto designatorResult = parseKicadBomText(tooManyDesignators, "bounded");
    assert(!designatorResult.ok);
    assert(any_of(designatorResult.warnings.begin(), designatorResult.warnings.end(),
                  [](const string& warning) { return warning.find("too many designators") != string::npos; }));

    const auto oversizedQuantity = parseKicadBomText(
        "Designator,Designation,Quantity\nR1,10k,2147483648\n", "overflow");
    assert(!oversizedQuantity.ok);
    assert(!oversizedQuantity.warnings.empty());

    const string oversizedText(25U * 1024U * 1024U + 1U, 'x');
    const auto oversizedTextResult = parseKicadBomText(oversizedText, "oversized");
    assert(!oversizedTextResult.ok);
    assert(oversizedTextResult.error.find("25 MiB") != string::npos);

    const auto oversizedBomPath = testTempRoot() / "inventatory-package-g-oversized-bom.csv";
    error_code fileError;
    filesystem::remove(oversizedBomPath, fileError);
    {
      ofstream output(oversizedBomPath, ios::binary | ios::trunc);
      output << 'x';
    }
    filesystem::resize_file(oversizedBomPath, 25U * 1024U * 1024U + 1U, fileError);
    assert(!fileError);
    const auto oversizedBomFile = loadKicadBomFile(oversizedBomPath);
    assert(!oversizedBomFile.ok);
    assert(oversizedBomFile.error.find("25 MiB") != string::npos);
    filesystem::remove(oversizedBomPath, fileError);
    assert(!fileError);

    const auto oversizedNumber = packageFromFootprint("JST_PH_999999999999999999999x999999999999999999999");
    assert(oversizedNumber == "JST PH");
    assert(packageFromFootprint("JST_PH_B8B-PH-K_1x08_P2.00mm") == "JST PH 8");

    InventoryItem resistor;
    resistor.id = "bom-overflow-resistor";
    resistor.partName = "10k resistor 0603";
    resistor.category = "Resistors";
    resistor.quantity = numeric_limits<int>::max();
    resistor.parameters = {{"Resistance", "10k"}, {"Package", "0603"}};
    const vector<InventoryItem> items = {resistor};
    BomLine line;
    line.designators = {"R1"};
    line.footprint = "R_0603_1608Metric";
    line.designation = "10k";
    line.quantityPerBoard = numeric_limits<int>::max();
    KicadBomFile bom;
    bom.ok = true;
    bom.lines = {line, line};
    const auto analysis = analyzeBom(bom, items, 2, {});
    assert(analysis.matches.size() == 2);
    assert(analysis.matches[0].needed == numeric_limits<int>::max());
    assert(analysis.matches[1].needed == numeric_limits<int>::max());
    assert(analysis.totalPieces == numeric_limits<int>::max());
  }

  {
    assert(rackNumberFromCode("R") == 0);
    assert(rackNumberFromCode("X12") == 0);
    assert(rackNumberFromCode("R12x") == 0);
    assert(rackNumberFromCode("R2147483648") == 0);
    assert(rackNumberFromCode("R2147483647") == numeric_limits<int>::max());
    assert(rackNumberFromCode("r0012") == 12);

    InventoryStore normalized;
    InventatoryRack rack;
    rack.id = "rack-dimension-normalization";
    rack.code = "R9";
    rack.componentType = "Resistors";
    rack.rows = numeric_limits<int>::max();
    rack.columns = numeric_limits<int>::max();
    normalized.racks().push_back(rack);

    InventoryItem occupied;
    occupied.id = "normalized-occupied";
    occupied.rackId = rack.id;
    occupied.rackSlot = " a1 ";
    normalized.items().push_back(occupied);
    InventoryItem invalidSlot = occupied;
    invalidSlot.id = "normalized-invalid";
    invalidSlot.rackSlot = "F1";
    normalized.items().push_back(invalidSlot);
    InventoryItem invalidColumn = occupied;
    invalidColumn.id = "normalized-invalid-column";
    invalidColumn.rackSlot = "A6";
    normalized.items().push_back(invalidColumn);
    assert(rackOccupiedSlotCount(normalized, normalized.racks().front()) == 1);
    assert(itemAtRackSlot(normalized, rack.id, " A1 ") == &normalized.items().front());

    InventoryItem automatic;
    automatic.id = "normalized-automatic";
    automatic.partName = "10k resistor";
    automatic.category = "Resistors";
    automatic.parameters = {{"Package", "0603"}};
    automatic.rackId = rack.id;
    automatic.rackSlot = " b2 ";
    normalized.items().push_back(automatic);
    assert(reconcileRackAssignment(normalized, normalized.items().back()));
    assert(normalized.items().back().rackSlot == "B2");

    string error;
    assert(setManualRackLocation(normalized, normalized.items().back(), "r9-c3", error));
    assert(normalized.items().back().rackSlot == "C3");
    assert(!setManualRackLocation(normalized, normalized.items().back(), "r9-f1", error));
    assert(!moveItemToRackSlot(normalized, normalized.items().back(), normalized.racks().front(), "A6", error));

    InventoryStore noWrap;
    InventatoryRack maxRack;
    maxRack.id = "rack-max-code";
    maxRack.code = "R2147483647";
    maxRack.componentType = "Resistors";
    maxRack.rows = 0;
    maxRack.columns = 0;
    noWrap.racks().push_back(maxRack);
    InventoryItem pending;
    pending.id = "rack-no-wrap";
    pending.partName = "10k resistor";
    pending.category = "Resistors";
    pending.parameters = {{"Package", "0603"}};
    noWrap.items().push_back(pending);
    assert(!reconcileRackAssignment(noWrap, noWrap.items().back()));
    assert(noWrap.racks().size() == 1);
    assert(noWrap.items().back().rackAssignment == RackAssignmentMode::Automatic);
    assert(noWrap.items().back().rackId.empty());
  }

  {
    const auto path = testTempRoot() / "inventatory-package-g-quick-labels.conf";
    error_code cleanupError;
    filesystem::remove(path, cleanupError);
    assert(!saveQuickLabels(path, {"label"}, 0));
    assert(saveQuickLabels(path, {"label"}, numeric_limits<uint32_t>::max()));
    vector<string> loaded;
    uint32_t revision = 0;
    assert(loadQuickLabels(path, loaded, revision));
    assert(loaded == vector<string>({"label"}));
    assert(revision == numeric_limits<uint32_t>::max());

    const auto writeMalformed = [&](const string& contents) {
      ofstream output(path, ios::binary | ios::trunc);
      output << contents;
      output.close();
      loaded = {"preserved"};
      revision = 7;
      assert(!loadQuickLabels(path, loaded, revision));
      assert(loaded == vector<string>({"preserved"}));
      assert(revision == 7);
    };
    writeMalformed("quick_label_revision=0\n");
    writeMalformed("quick_label_revision=4294967296\n");
    writeMalformed("quick_label_revision=1 trailing-token\n");
    writeMalformed("quick_label_revision=1\nquick_label_revision=2\n");
    writeMalformed("quick_label_revision=1\nunknown=ignored\n");
    writeMalformed("quick_label_revision=1\nmalformed record\n");
    writeMalformed("quick_label_revision=1\nquick_label=\"unterminated\n");
    filesystem::remove(path, cleanupError);
  }
#endif
}

void testDeviceSyncRetryBackoff() {
  using app_actions::deviceSyncRetryDelay;
  assert(deviceSyncRetryDelay(1) == chrono::seconds(2));
  assert(deviceSyncRetryDelay(2) == chrono::seconds(4));
  assert(deviceSyncRetryDelay(3) == chrono::seconds(8));
  assert(deviceSyncRetryDelay(5) == chrono::seconds(32));
  assert(deviceSyncRetryDelay(6) == chrono::seconds(60));
  assert(deviceSyncRetryDelay(1000) == chrono::seconds(60));
  assert(deviceSyncRetryDelay(0) == chrono::seconds(2));
}

void testSettingsBridgeNotice() {
  using settings_page_detail::settingsBridgeNotice;
  const auto restarted = settingsBridgeNotice(DeviceServiceRestart::Restarted);
  assert(string(restarted.text) == "Settings saved; device bridge restarted");
  assert(restarted.severity == UiMessageSeverity::Success);
  // A workspace without a usable pairing is not a failed restart.
  const auto unpaired = settingsBridgeNotice(DeviceServiceRestart::DisabledUntilPaired);
  assert(string(unpaired.text).find("could not restart") == string::npos);
  assert(string(unpaired.text).find("until this workspace is paired") != string::npos);
  assert(unpaired.severity == UiMessageSeverity::Info);
  const auto failed = settingsBridgeNotice(DeviceServiceRestart::Failed);
  assert(string(failed.text).find("could not restart") != string::npos);
  assert(failed.severity == UiMessageSeverity::Warning);
}

// Rejected requests must not reach the sync callback or use up the replay counter.
// A stale lower counter is refused like an exact replay.
void testScannerHttpNegativeCases() {
  const auto stateDirectory = testTempRoot() / "inventatory-http-negative-test";
  error_code cleanupError;
  filesystem::remove_all(stateDirectory, cleanupError);
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const string deviceId = "r1-secure";
  const string body =
      R"({"protocolVersion":1,"requestId":"negative-sync","deviceId":"r1-secure","firmwareVersion":"0.1.0","mode":"ready","rssi":-40,"queueDepth":0,"events":[],"resultAcks":[]})";
  atomic<int> syncCalls{0};
  auto onSync = [&syncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++syncCalls;
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer server;
  server.setDeviceCredentials(deviceId, token, stateDirectory / "replay.state");
  assert(server.start(freeScannerTestPort(), onSync));
  const auto port = server.port();

  const auto expectRejected = [&](const string& request, const char* statusLine) {
    const auto response = sendLocalHttpRequest(port, request);
    assert(response.rfind(statusLine, 0) == 0);
    assert(syncCalls == 0);
  };
  // Replaces one header value in a request from signedSyncRequest.
  const auto withHeader = [](string request, const string& name, const string& value) {
    const auto begin = request.find(name + ": ");
    assert(begin != string::npos);
    const auto valueBegin = begin + name.size() + 2U;
    const auto end = request.find("\r\n", valueBegin);
    assert(end != string::npos);
    request.replace(valueBegin, end - valueBegin, value);
    return request;
  };
  const auto withoutHeader = [](string request, const string& name) {
    const auto begin = request.find(name + ": ");
    assert(begin != string::npos);
    const auto end = request.find("\r\n", begin);
    assert(end != string::npos);
    request.erase(begin, end + 2U - begin);
    return request;
  };
  const string syncPath = "/api/v1/device/sync";

  // Routing: only POST on the sync path is served; everything else is a 404.
  expectRejected("GET " + syncPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n", "HTTP/1.1 404 Not Found");
  expectRejected("PUT " + syncPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n", "HTTP/1.1 404 Not Found");
  expectRejected("POST /api/v1/device/unknown HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n",
                 "HTTP/1.1 404 Not Found");
  expectRejected("GET /index.html HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n", "HTTP/1.1 404 Not Found");

  // Framing: chunked bodies and oversized declared bodies are refused before any authentication.
  expectRejected("POST " + syncPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n",
                 "HTTP/1.1 400 Bad Request");
  expectRejected("POST " + syncPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 1073741824\r\n\r\n",
                 "HTTP/1.1 413 Payload Too Large");

  // Authentication: each mutated request must be a 401 and must not reach the callback.
  const auto base = signedSyncRequest(token, deviceId, 70, body);
  const string protocolValue = to_string(kInventatoryScanTransportProtocolVersion);
  expectRejected(withHeader(base, "X-Inventatory-Protocol", protocolValue + "9"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withoutHeader(base, "X-Inventatory-Protocol"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withoutHeader(base, "X-Inventatory-Device"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Counter", "abc"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Counter", "99999999999999999999999"), "HTTP/1.1 401 Unauthorized");
  expectRejected(signedSyncRequest(token, deviceId, 0, body), "HTTP/1.1 401 Unauthorized");  // counter 0 is invalid

  const auto mac = deviceRequestMac(token, "POST", syncPath, deviceId, 70, body);
  assert(mac.size() == 64U);
  expectRejected(withHeader(base, "X-Inventatory-Mac", mac.substr(0, mac.size() - 2U)), "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", mac + "00"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", string(mac.size(), 'z')), "HTTP/1.1 401 Unauthorized");
  string upperMac = mac;
  for (auto& character : upperMac) {
    if (character >= 'a' && character <= 'f') character = static_cast<char>(character - 'a' + 'A');
  }
  if (upperMac != mac) expectRejected(withHeader(base, "X-Inventatory-Mac", upperMac), "HTTP/1.1 401 Unauthorized");

  // A MAC computed for a different path, method or body is not valid for this request.
  expectRejected(withHeader(base, "X-Inventatory-Mac",
                            deviceRequestMac(token, "POST", "/api/v1/device/other", deviceId, 70, body)),
                 "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", deviceRequestMac(token, "GET", syncPath, deviceId, 70, body)),
                 "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", deviceRequestMac(token, "POST", syncPath, deviceId, 70, body + " ")),
                 "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", deviceRequestMac(token, "POST", syncPath, deviceId, 71, body)),
                 "HTTP/1.1 401 Unauthorized");

  // Wrong identity, in the header or the body, is rejected before the counter is reserved.
  expectRejected(signedSyncRequest(token, "r1-other", 72, body), "HTTP/1.1 400 Bad Request");
  string otherDeviceBody = body;
  const auto deviceInBody = otherDeviceBody.find("r1-secure");
  assert(deviceInBody != string::npos);
  otherDeviceBody.replace(deviceInBody, 9U, "r1-other");
  expectRejected(signedSyncRequest(token, deviceId, 73, otherDeviceBody), "HTTP/1.1 400 Bad Request");

  // An invalid or empty token never yields a MAC, so nothing can authenticate against it.
  assert(deviceRequestMac("", "POST", syncPath, deviceId, 1, body).empty());
  assert(deviceRequestMac("zz", "POST", syncPath, deviceId, 1, body).empty());

  // Rejections used no counter: 100 is accepted, a lower or repeated one gets 409,
  // and 101 is accepted.
  const auto accepted = sendLocalHttpRequest(port, signedSyncRequest(token, deviceId, 100, body));
  assert(accepted.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 1);
  const auto stale = sendLocalHttpRequest(port, signedSyncRequest(token, deviceId, 99, body));
  assert(stale.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  const auto replay = sendLocalHttpRequest(port, signedSyncRequest(token, deviceId, 100, body));
  assert(replay.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 1);
  const auto next = sendLocalHttpRequest(port, signedSyncRequest(token, deviceId, 101, body));
  assert(next.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 2);

  server.stop();
  filesystem::remove_all(stateDirectory, cleanupError);
}

#ifndef _WIN32
void ignoreTestSignal(int) {}

vector<long> currentTaskIds() {
  vector<long> ids;
  error_code ec;
  for (const auto& entry : filesystem::directory_iterator("/proc/self/task", ec)) {
    ids.push_back(strtol(entry.path().filename().string().c_str(), nullptr, 10));
  }
  return ids;
}

// A signal (terminal resize, a second launch) can interrupt select()/recv()/send() with EINTR.
// That must not drop the pending device request or lose the response.
void testScannerServerSurvivesSignals() {
  const auto stateDirectory = testTempRoot() / "inventatory-http-signal-test";
  error_code cleanupError;
  filesystem::remove_all(stateDirectory, cleanupError);
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const string deviceId = "r1-secure";
  const string body =
      R"({"protocolVersion":1,"requestId":"signal-sync","deviceId":"r1-secure","firmwareVersion":"0.1.0","mode":"ready","rssi":-40,"queueDepth":0,"events":[],"resultAcks":[]})";
  atomic<int> syncCalls{0};
  auto onSync = [&syncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++syncCalls;
    response.requestId = request.requestId;
    return true;
  };

  struct sigaction handler{};
  handler.sa_handler = ignoreTestSignal;
  sigemptyset(&handler.sa_mask);
  handler.sa_flags = 0;  // deliberately no SA_RESTART
  struct sigaction previous{};
  assert(sigaction(SIGUSR1, &handler, &previous) == 0);

  const auto tasksBefore = currentTaskIds();
  LocalHttpServer server;
  server.setDeviceCredentials(deviceId, token, stateDirectory / "replay.state");
  assert(server.start(freeScannerTestPort(), onSync));
  vector<long> serverTasks;
  for (const long id : currentTaskIds()) {
    if (find(tasksBefore.begin(), tasksBefore.end(), id) == tasksBefore.end()) serverTasks.push_back(id);
  }
  assert(!serverTasks.empty());

  atomic<bool> signalling{true};
  thread signaller([&] {
    while (signalling.load()) {
      for (const long id : serverTasks) syscall(SYS_tgkill, getpid(), id, SIGUSR1);
      this_thread::sleep_for(chrono::milliseconds(2));
    }
  });

  const string request = signedSyncRequest(token, deviceId, 1, body);
  NativeSocket client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(client != kInvalidSocket);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  assert(setScannerTestAddress(address));
  address.sin_port = htons(server.port());
  assert(connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  const size_t half = request.size() / 2;
  assert(send(client, request.data(), half, 0) == static_cast<ssize_t>(half));
  this_thread::sleep_for(chrono::milliseconds(300));  // many signals hit the reader meanwhile
  assert(send(client, request.data() + half, request.size() - half, 0) ==
         static_cast<ssize_t>(request.size() - half));
  timeval timeout{};
  timeout.tv_sec = 3;
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  string response;
  array<char, 1024> buffer{};
  ssize_t received = 0;
  while ((received = recv(client, buffer.data(), buffer.size(), 0)) > 0) {
    response.append(buffer.data(), static_cast<size_t>(received));
  }
  closeSocket(client);
  signalling.store(false);
  signaller.join();
  assert(response.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 1);

  server.stop();
  assert(sigaction(SIGUSR1, &previous, nullptr) == 0);
  filesystem::remove_all(stateDirectory, cleanupError);
}
#endif

void testScannerCredentialResolution() {
  using namespace app_actions;

  const string validLower(64, 'a');
  const string validUpper(64, 'F');
  assert(validScannerToken(validLower));
  assert(validScannerToken(validUpper));
  assert(!validScannerToken(""));
  assert(!validScannerToken(string(63, '0')));
  assert(!validScannerToken(string(65, '0')));
  assert(!validScannerToken(string(63, '0') + 'g'));
  assert(!validScannerToken(string(63, '0') + ' '));

  // Every branch of the pure resolution, including an unavailable credential store.
  {
    struct Row {
      CredentialReadStatus lookup;
      optional<string> secret;
      bool setupComplete;
      string deviceId;
      WorkspaceScannerCredentialStatus expected;
      bool expectUnavailable;
    };
    const vector<Row> table = {
        {CredentialReadStatus::Found, validLower, false, "", WorkspaceScannerCredentialStatus::Loaded, false},
        {CredentialReadStatus::Found, validLower, true, "r1", WorkspaceScannerCredentialStatus::Loaded, false},
        {CredentialReadStatus::Found, "short", false, "", WorkspaceScannerCredentialStatus::RequiresPairing, false},
        {CredentialReadStatus::Found, nullopt, false, "", WorkspaceScannerCredentialStatus::RequiresPairing, false},
        {CredentialReadStatus::NotFound, nullopt, false, "", WorkspaceScannerCredentialStatus::FreshCredential, false},
        {CredentialReadStatus::NotFound, nullopt, false, "  ", WorkspaceScannerCredentialStatus::FreshCredential, false},
        {CredentialReadStatus::NotFound, nullopt, true, "", WorkspaceScannerCredentialStatus::RequiresPairing, false},
        {CredentialReadStatus::NotFound, nullopt, false, "r1", WorkspaceScannerCredentialStatus::RequiresPairing, false},
        // An unreadable store never yields a fresh credential, which would replace the real token.
        // It is reported as unavailable, with or without a pairing.
        {CredentialReadStatus::Unavailable, nullopt, false, "", WorkspaceScannerCredentialStatus::RequiresPairing, true},
        {CredentialReadStatus::Unavailable, nullopt, true, "r1", WorkspaceScannerCredentialStatus::RequiresPairing, true},
        {CredentialReadStatus::Unavailable, validLower, false, "", WorkspaceScannerCredentialStatus::RequiresPairing, true},
    };
    for (const auto& row : table) {
      InventatoryScanConfig rowConfig;
      rowConfig.setupComplete = row.setupComplete;
      rowConfig.deviceId = row.deviceId;
      const auto outcome = resolveScannerCredential(CredentialLookup{row.lookup, row.secret}, rowConfig);
      assert(outcome.status == row.expected);
      assert(outcome.credentialStoreUnavailable == row.expectUnavailable);
      assert(outcome.token.has_value() == (row.expected == WorkspaceScannerCredentialStatus::Loaded));
    }
  }

  const auto testBase = testTempRoot() / "inventatory-credential-resolution-test";
  const auto workspace = testBase / ("workspace-" + to_string(static_cast<unsigned long long>(
                                                        chrono::steady_clock::now().time_since_epoch().count())));
  error_code cleanupError;
  filesystem::remove_all(testBase, cleanupError);
  assert(filesystem::create_directories(workspace));

  // Also runs when an assert fails, so the keyring never keeps this workspace's token.
  const TestCleanup cleanupGuard([workspace, testBase] {
    CredentialStore::eraseForWorkspace(workspace, kInventatoryScanTokenCredential);
    error_code ec;
    filesystem::remove_all(testBase, ec);
  });
  CredentialStore::eraseForWorkspace(workspace, kInventatoryScanTokenCredential);

  InventatoryScanConfig config;
  auto res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::FreshCredential && !res.token.has_value());

  config = {};
  config.setupComplete = true;
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::RequiresPairing && !res.token.has_value());

  config = {};
  config.deviceId = "r1-secure";
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::RequiresPairing && !res.token.has_value());

  config = {};
  config.deviceId = "   ";
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::FreshCredential && !res.token.has_value());

  assert(CredentialStore::writeForWorkspace(workspace, kInventatoryScanTokenCredential, validLower));
  config = {};
  config.setupComplete = false;
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::Loaded && res.token.has_value() && *res.token == validLower);

  config = {};
  config.setupComplete = true;
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::Loaded && res.token.has_value() && *res.token == validLower);
  assert(CredentialStore::eraseForWorkspace(workspace, kInventatoryScanTokenCredential));

  assert(CredentialStore::writeForWorkspace(workspace, kInventatoryScanTokenCredential, "not-a-valid-token"));
  config = {};
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::RequiresPairing && !res.token.has_value());
  assert(CredentialStore::eraseForWorkspace(workspace, kInventatoryScanTokenCredential));

  filesystem::remove_all(testBase, cleanupError);
  assert(!cleanupError);
}

// Scanner events commit while the UI may hold unsaved edits, an open form or a staged import.
namespace {

InventoryItem mergeTestItem(const string& id, const string& name, int quantity) {
  InventoryItem item;
  item.id = id;
  item.partName = name;
  item.manufacturer = "Acme";
  item.category = "Resistors";
  item.quantity = quantity;
  item.lastUpdated = 1710000000;
  item.createdAt = 1700000000;
  return item;
}

// Gives every field a value derived from `tag`, so a field that mergeEditedItem drops shows up.
void fillMergeTestItem(InventoryItem& item, const string& tag, int number) {
  item.partName = tag + " name";
  item.manufacturer = tag + " maker";
  item.category = tag + " category";
  item.quantity = 100 + number;
  item.reorderThreshold = 200 + number;
  item.location = tag + " location";
  item.tags = {tag + "-tag-a", tag + "-tag-b"};
  item.parameters = {{tag + "-param", tag + "-value"}};
  item.notes = tag + " notes";
  item.digikeyPartNumber = tag + "-dk";
  item.datasheetUrl = "https://example.test/" + tag + "/datasheet";
  item.productUrl = "https://example.test/" + tag + "/product";
  item.syncStatus = tag + "-sync";
  item.sku = tag + "-sku";
  item.lastUpdated = 1710000000 + number;
  item.inventatoryId = "Inventatory:RES-0" + to_string(1000 + number);
  item.createdAt = 1700000000 + number;
  item.machineCode = to_string(7000 + number);
  item.rackId = tag + "-rack";
  item.rackSlot = number % 2 == 0 ? "A1" : "B2";
  item.rackAssignment = number % 2 == 0 ? RackAssignmentMode::Manual : RackAssignmentMode::Unassigned;
  item.labelOverride = tag + " label";
  item.vendorMetadata.provider = tag + "-provider";
  item.vendorMetadata.providerProductNumber = tag + "-product-number";
  item.vendorMetadata.manufacturerPartNumber = tag + "-mpn";
  item.vendorMetadata.categoryId = tag + "-category-id";
  item.vendorMetadata.categoryPath = {tag + "-path-a", tag + "-path-b"};
  item.vendorMetadata.title = tag + " title";
  item.vendorMetadata.detailedDescription = tag + " description";
  item.vendorMetadata.parameters = {{tag + "-vparam", tag + "-vvalue"}};
  item.vendorMetadata.productUrl = "https://example.test/" + tag + "/vendor";
  item.vendorMetadata.locale = tag + "-locale";
}

bool anyNoticeContains(const vector<string>& notices, const string& needle) {
  return any_of(notices.begin(), notices.end(),
                [&needle](const string& notice) { return notice.find(needle) != string::npos; });
}

}  // namespace

void testScannerCommitCountsChangesFromStoredParent() {
  // Calls completeDeviceSyncEvent() directly with an unsaved edit in the baseline, which the app
  // never does: runScannerEventStep() waits for the save first (ScannerEventWaitsForFailedSave).
  // This checks the storage layer on its own: a commit's change counts come from the stored
  // parent snapshot, not from the caller's in-memory baseline, so history keeps validating.
  const auto path = testTempRoot() / "inventatory-scanner-unsaved-edit-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore persisted;
  persisted.items().push_back(mergeTestItem("unsaved-a", "Edited part", 5));
  persisted.items().push_back(mergeTestItem("unsaved-b", "Scanned part", 5));
  ensureInventoryIdentifiers(persisted.items());
  assert(persisted.save(path));
  assert(ensureInventoryCommitHistory(path, persisted));

  InventoryStore live = persisted;
  assert(!inventoryHasChanges(persisted, live));
  live.items()[0].partName = "Edited but not saved";
  live.items()[0].quantity = 9;
  assert(inventoryHasChanges(persisted, live));

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "unsaved-sync";
  request.deviceId = "device-a";
  request.events = {{"unsaved-event", "inventory.adjust", persisted.items()[1].machineCode, 1, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));

  auto candidate = live;
  DeviceQuantityRequest quantityRequest{"device-a", "unsaved-event", persisted.items()[1].machineCode, 1};
  const auto applied = applyDeviceQuantity(candidate, quantityRequest);
  assert(applied.ok);
  DeviceSyncResult result;
  result.resultId = "unsaved-event-result";
  result.eventId = "unsaved-event";
  result.deviceId = "device-a";
  result.status = "completed";
  result.existing = true;
  result.itemName = applied.item;
  result.requestedDelta = 1;
  result.appliedDelta = applied.appliedDelta;
  result.quantity = applied.quantity;
  result.message = "Quantity updated";
  assert(completeDeviceSyncEvent(candidate, path, result, &live));

  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));  // validates every commit's counts against its snapshots
  assert(commits.size() == 2);
  InventoryCommitDetail detail;
  assert(loadInventoryCommit(path, commits.front().id, detail));
  assert(detail.hasParent);
  assert(inventoryCommitDiff(detail.snapshot, candidate).empty());
  // The stored count is the items that differ from the parent: the scanned part and the edited one.
  unordered_set<string> changedItems;
  for (const auto& change : detail.changes) {
    if (change.entityType == "item") changedItems.insert(change.entityId);
  }
  assert(changedItems.size() == 2);
  assert(detail.commit.changedItemCount == changedItems.size());
  {
    SqliteConnection connection;
    assert(openDatabaseReadOnly(path, connection));
    string validationError;
    assert(validateInventoryDatabase(connection, &validationError));
  }

  // The inventory remains saveable afterwards and keeps validating.
  auto next = candidate;
  next.items()[1].quantity += 2;
  InventoryCommitDraft draft;
  draft.source = "manual";
  assert(next.saveWithCommit(path, candidate, draft));
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 3);

  // A save with no change must not leave an empty, non-checkpoint commit behind.
  InventoryCommit noOp;
  assert(next.saveWithCommit(path, persisted, draft, {}, nullptr, &noOp));
  assert(noOp.id.empty());
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 3);

  filesystem::remove(path, cleanupError);
}

// The SQLite wrappers close their handle in the destructor, so a copy would close it twice.
static_assert(!std::is_copy_constructible_v<SqliteConnection> && !std::is_copy_assignable_v<SqliteConnection>);
static_assert(!std::is_copy_constructible_v<SqliteStatement> && !std::is_copy_assignable_v<SqliteStatement>);
static_assert(std::is_default_constructible_v<SqliteConnection> && std::is_default_constructible_v<SqliteStatement>);

namespace {

// Makes every SQLite COMMIT fail while it is alive, so a write transaction rolls back as it would
// on a full disk or a lost lock. Works for root too, unlike a read-only file.
// It swaps the process-wide sqliteApi() table and a global flag, so it assumes the tests run one
// at a time in one process, as the runner does today. If the suite ever runs tests on parallel
// threads, every COMMIT in the process would fail while one of these is alive: the injection then
// needs to be per connection or per thread, or these tests must keep running alone.
bool failSqliteCommits = false;

int execWithFailingCommit(sqlite3* db, const char* sql, int (*callback)(void*, int, char**, char**), void* argument,
                          char** error) {
  if (failSqliteCommits && sql != nullptr && string(sql) == "COMMIT") return SQLITE_BUSY;
  return ::sqlite3_exec(db, sql, callback, argument, error);
}

class FailingSqliteCommits final {
 public:
  FailingSqliteCommits() : previous_(sqliteApi().exec) {
    sqliteApi().exec = &execWithFailingCommit;
    failSqliteCommits = true;
  }
  ~FailingSqliteCommits() {
    failSqliteCommits = false;
    sqliteApi().exec = previous_;
  }
  FailingSqliteCommits(const FailingSqliteCommits&) = delete;
  FailingSqliteCommits& operator=(const FailingSqliteCommits&) = delete;

 private:
  decltype(&::sqlite3_exec) previous_;
};

// Two parts at 5 each, saved with history, and a scanner event "+1 for B" in the inbox.
struct FailedSaveScanFixture {
  filesystem::path path;
  InventoryStore saved;  // what App::persistedStore_ holds
  InventoryStore live;   // what App::store_ holds
  DeviceSyncRequest request;
};

FailedSaveScanFixture makeFailedSaveScanFixture(const string& name) {
  FailedSaveScanFixture fixture;
  fixture.path = testTempRoot() / (name + ".db");
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);
  fixture.saved.items().push_back(mergeTestItem("part-a", "Part A", 5));
  fixture.saved.items().push_back(mergeTestItem("part-b", "Part B", 5));
  ensureInventoryIdentifiers(fixture.saved.items());
  assert(fixture.saved.save(fixture.path));
  assert(ensureInventoryCommitHistory(fixture.path, fixture.saved));
  fixture.live = fixture.saved;

  // The user sets A to 9 and the save fails; App::saveInventoryState() then keeps the edit in
  // store_ and leaves persistedStore_ alone. The same storage call fails here.
  fixture.live.findById("part-a")->quantity = 9;
  {
    FailingSqliteCommits failing;
    InventoryCommitDraft draft;
    draft.source = "manual";
    const auto movements = inventoryMovementDiff(fixture.saved, fixture.live, draft.source, draft.reference);
    assert(!fixture.live.saveWithCommit(fixture.path, fixture.saved, draft, movements));
  }

  // The scanner then sends +1 for B; the background service puts it in the inbox.
  fixture.request.protocolVersion = 1;
  fixture.request.requestId = name + "-sync";
  fixture.request.deviceId = "device-a";
  fixture.request.events = {{name + "-event", "inventory.adjust", fixture.saved.findById("part-b")->machineCode, 1, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(fixture.path, fixture.request, response, error));
  assert(response.acceptedEventIds.size() == 1);
  return fixture;
}

int diskQuantity(const filesystem::path& path, const string& itemId) {
  InventoryStore reopened;
  assert(reopened.load(path));
  const auto* item = reopened.findById(itemId);
  assert(item != nullptr);
  return item->quantity;
}

size_t commitCount(const filesystem::path& path) {
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));  // also validates every stored count
  return commits.size();
}

const DeviceSyncEventRecord* findEventRecord(const vector<DeviceSyncEventRecord>& records, const string& eventId) {
  for (const auto& record : records) {
    if (record.event.eventId == eventId) return &record;
  }
  return nullptr;
}

}  // namespace

void testScannerEventWaitsForFailedSave() {
  auto fixture = makeFailedSaveScanFixture("inventatory-scan-after-failed-save");
  const auto& path = fixture.path;
  const string eventId = fixture.request.events.front().eventId;
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;

  // 1. The edit is unsaved, so the step waits: nothing applied, nothing written, no follow-up.
  auto step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1);
  assert(step.outcome == ScannerEventOutcome::WaitingForSave);
  assert(step.committed.items().empty());
  assert(step.followUp.itemId.empty() && !step.followUp.created && step.followUp.digiKeyProductNumber.empty() &&
         step.followUp.tmeSymbol.empty() && step.followUp.mouserPartNumber.empty());
  assert(retry.consecutiveFailures == 0 && !scannerRetryWaiting(retry, t0));
  assert(diskQuantity(path, "part-a") == 5 && diskQuantity(path, "part-b") == 5);
  assert(fixture.live.findById("part-a")->quantity == 9 && fixture.live.findById("part-b")->quantity == 5);
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 1);
  assert(loadInventoryMovements(path).empty());
  assert(commitCount(path) == 1);
  // Unknown saved state (a failed load) waits the same way.
  assert(runScannerEventStep(path, fixture.live, nullptr, retry, t0, 1).outcome == ScannerEventOutcome::WaitingForSave);

  // 2. The retried save succeeds (App::saveInventoryState(): persistedStore_ = store_).
  {
    InventoryCommitDraft draft;
    draft.source = "manual";
    const auto movements = inventoryMovementDiff(fixture.saved, fixture.live, draft.source, draft.reference);
    assert(fixture.live.saveWithCommit(path, fixture.saved, draft, movements));
    fixture.saved = fixture.live;
  }
  assert(diskQuantity(path, "part-a") == 9 && diskQuantity(path, "part-b") == 5);
  assert(commitCount(path) == 2);

  // 3. The scanner commit fails once: all of it rolls back, the event stays pending and the
  //    step backs off for 2 s.
  {
    FailingSqliteCommits failing;
    step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1);
  }
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  assert(step.committed.items().empty() && step.followUp.itemId.empty());
  assert(retry.consecutiveFailures == 1 && retry.workspaceGeneration == 1);
  assert(scannerRetryWaiting(retry, t0 + chrono::milliseconds(1999)));
  assert(!scannerRetryWaiting(retry, t0 + chrono::seconds(2)));
  assert(diskQuantity(path, "part-a") == 9 && diskQuantity(path, "part-b") == 5);
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 1);
  assert(commitCount(path) == 2);
  {
    const auto movements = loadInventoryMovements(path);
    assert(movements.size() == 1 && movements.front().source == "manual");
  }

  // 4. The retry after the back-off commits: 9/6 on disk, in memory and in every record.
  step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0 + chrono::seconds(2), 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(retry.consecutiveFailures == 0 && !scannerRetryWaiting(retry, t0 + chrono::seconds(2)));
  assert(step.result.status == "completed" && step.result.eventId == eventId);
  assert(step.result.requestedDelta == 1 && step.result.appliedDelta == 1 && step.result.quantity == 6);
  assert(step.followUp.itemId == "part-b" && !step.followUp.created);
  assert(step.followUp.digiKeyProductNumber.empty() && step.followUp.tmeSymbol.empty() &&
         step.followUp.mouserPartNumber.empty());
  fixture.live = step.committed;
  fixture.saved = fixture.live;
  assert(fixture.live.findById("part-a")->quantity == 9 && fixture.live.findById("part-b")->quantity == 6);
  assert(diskQuantity(path, "part-a") == 9 && diskQuantity(path, "part-b") == 6);
  assert(loadPendingDeviceSyncEvents(path, 8).empty());
  {
    const auto records = loadDeviceSyncEventRecords(path);
    const auto* record = findEventRecord(records, eventId);
    assert(record != nullptr && record->state == "completed" && record->resultStatus == "completed");
  }
  {
    const auto movements = loadInventoryMovements(path);  // newest first
    assert(movements.size() == 2);
    assert(movements[0].itemId == "part-b" && movements[0].source == "scanner" &&
           movements[0].reference == eventId && movements[0].quantityBefore == 5 && movements[0].delta == 1 &&
           movements[0].quantityAfter == 6);
    assert(movements[1].itemId == "part-a" && movements[1].source == "manual" && movements[1].quantityBefore == 5 &&
           movements[1].delta == 4 && movements[1].quantityAfter == 9);
  }
  {
    vector<InventoryCommit> commits;  // newest first
    assert(loadInventoryCommits(path, commits));
    assert(commits.size() == 3);
    assert(commits[0].source == "scanner" && commits[0].reference == eventId);
    assert(commits[0].changedItemCount == 1 && commits[0].changedRackCount == 0);  // only B
    assert(commits[1].source == "manual" && commits[1].changedItemCount == 1);    // only A
    InventoryCommitDetail detail;
    assert(loadInventoryCommit(path, commits[0].id, detail));
    assert(inventoryCommitDiff(detail.snapshot, fixture.live).empty());
    SqliteConnection connection;
    assert(openDatabaseReadOnly(path, connection));
    string validationError;
    assert(validateInventoryDatabase(connection, &validationError));
  }

  // 5. The scanner sends the same event again (its acknowledgement was lost): B stays at 6.
  {
    DeviceSyncResponse response;
    string error;
    assert(acceptDeviceSyncEvents(path, fixture.request, response, error));
    step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0 + chrono::seconds(3), 1);
    assert(step.outcome == ScannerEventOutcome::NothingPending);
    assert(diskQuantity(path, "part-a") == 9 && diskQuantity(path, "part-b") == 6);
    assert(loadInventoryMovements(path).size() == 2);
    assert(commitCount(path) == 3);
  }
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
}

void testScannerEventDiscardedEditKeepsScan() {
  auto fixture = makeFailedSaveScanFixture("inventatory-scan-after-discarded-edit");
  const auto& path = fixture.path;
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;
  assert(runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1).outcome ==
         ScannerEventOutcome::WaitingForSave);

  // The user exits with D (discard). The next start loads the inventory from disk.
  InventoryStore reopened;
  assert(reopened.load(path));
  fixture.live = reopened;
  fixture.saved = reopened;
  const auto step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(diskQuantity(path, "part-a") == 5 && diskQuantity(path, "part-b") == 6);
  assert(step.committed.findById("part-a")->quantity == 5 && step.committed.findById("part-b")->quantity == 6);
  const auto movements = loadInventoryMovements(path);
  assert(movements.size() == 1 && movements.front().itemId == "part-b" && movements.front().source == "scanner");
  assert(commitCount(path) == 2);
  assert(loadPendingDeviceSyncEvents(path, 8).empty());
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
}

// The foreground's timing around a failed commit: the retry runs when the 2 s back-off ends, not
// at the next 5 s poll, and the 5 s poll still catches events nobody announced.
void testScannerRetryRunsWhenBackOffEnds() {
  auto fixture = makeFailedSaveScanFixture("inventatory-scan-retry-timing");
  const auto& path = fixture.path;
  fixture.live = fixture.saved;  // no unsaved edit, so the event may be applied
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;
  atomic<bool> hint{true};  // App starts with the hint set
  chrono::steady_clock::time_point lastPoll{};

  assert(scannerStepDue(retry, true, hint, lastPoll, t0));
  assert(!hint.load() && lastPoll == t0);
  ScannerEventStep step;
  {
    FailingSqliteCommits failing;
    step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1);
  }
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  scannerStepFinished(step.outcome, hint);
  assert(hint.load());

  // During the back-off nothing runs and the hint is kept for the retry.
  assert(!scannerStepDue(retry, true, hint, lastPoll, t0 + chrono::milliseconds(1999)));
  assert(hint.load() && lastPoll == t0);
  // A back-off left over from another workspace does not hold this one.
  {
    atomic<bool> otherHint{true};
    auto otherPoll = t0;
    assert(scannerStepDue(retry, false, otherHint, otherPoll, t0 + chrono::milliseconds(1)));
  }
  // At 2 s the retry runs, 3 s before the safety poll would, and commits.
  assert(scannerStepDue(retry, true, hint, lastPoll, t0 + chrono::seconds(2)));
  step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0 + chrono::seconds(2), 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(diskQuantity(path, "part-b") == 6);
  fixture.live = step.committed;
  fixture.saved = fixture.live;
  scannerStepFinished(step.outcome, hint);
  assert(hint.load());  // keep draining until the inbox is empty

  const auto t1 = t0 + chrono::seconds(2);
  assert(scannerStepDue(retry, true, hint, lastPoll, t1));
  step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t1, 1);
  assert(step.outcome == ScannerEventOutcome::NothingPending);
  scannerStepFinished(step.outcome, hint);
  assert(!hint.load());
  // With no hint, the next look is the 5 s safety poll.
  assert(!scannerStepDue(retry, true, hint, lastPoll, t1 + chrono::milliseconds(4999)));
  assert(scannerStepDue(retry, true, hint, lastPoll, t1 + chrono::seconds(5)));
  // The outcomes that leave nothing to retry soon do not set the hint.
  scannerStepFinished(ScannerEventOutcome::WaitingForSave, hint);
  scannerStepFinished(ScannerEventOutcome::MissingDevice, hint);
  assert(!hint.load());
}

// Failures in one workspace must not lengthen the first retry in the next one.
void testScannerRetryDelayRestartsInNewWorkspace() {
  auto fixture = makeFailedSaveScanFixture("inventatory-scan-retry-workspace");
  fixture.live = fixture.saved;
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;
  FailingSqliteCommits failing;

  auto step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, t0, 1);
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  assert(retry.consecutiveFailures == 1 && retry.retryAfter == t0 + chrono::seconds(2));
  step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, t0 + chrono::seconds(2), 1);
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  assert(retry.consecutiveFailures == 2 && retry.retryAfter == t0 + chrono::seconds(6));

  // The user switches workspace; the first failure there waits 2 s, not 8 s.
  const auto t1 = t0 + chrono::seconds(3);
  step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, t1, 2);
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  assert(retry.workspaceGeneration == 2 && retry.consecutiveFailures == 1);
  assert(retry.retryAfter == t1 + chrono::seconds(2));
  // Further failures in the new workspace still grow.
  step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, t1 + chrono::seconds(2), 2);
  assert(retry.consecutiveFailures == 2 && retry.retryAfter == t1 + chrono::seconds(6));
}

void testScannerReceiveResultsAndLookups() {
  const auto path = testTempRoot() / "inventatory-scan-receive-results.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore saved;
  saved.items().push_back(mergeTestItem("known-part", "Known part", 3));
  ensureInventoryIdentifiers(saved.items());
  assert(saved.save(path));
  assert(ensureInventoryCommitHistory(path, saved));
  auto live = saved;

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "receive-sync";
  request.deviceId = "device-a";
  request.events = {{"receive-new", "inventory.receive", digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000"), 2, ""},
                    {"receive-known", "inventory.receive", saved.items()[0].machineCode, 4, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;

  // A new part from a DigiKey bag: created, complete, and the DigiKey lookup is named for after
  // the commit (the App queues it and prints the label once it settles).
  auto step = runScannerEventStep(path, live, &saved, retry, t0, 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(step.result.status == "completed" && step.result.code.empty());
  assert(step.result.message == "New item received" && !step.result.existing);
  assert(step.result.quantity == 2 && step.result.appliedDelta == 2);
  assert(step.followUp.created && !step.followUp.itemId.empty());
  assert(step.followUp.digiKeyProductNumber == "445-15749-1-ND");
  assert(step.followUp.tmeSymbol.empty() && step.followUp.mouserPartNumber.empty());
  live = step.committed;
  saved = live;
  assert(live.findById(step.followUp.itemId) != nullptr);

  // A known part: updated, no lookup.
  step = runScannerEventStep(path, live, &saved, retry, t0, 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(step.result.status == "completed" && step.result.code.empty());
  assert(step.result.message == "Existing item updated" && step.result.existing);
  assert(step.result.quantity == 7 && step.followUp.itemId == "known-part" && !step.followUp.created);
  assert(step.followUp.digiKeyProductNumber.empty());
  assert(diskQuantity(path, "known-part") == 7);
  filesystem::remove(path, cleanupError);
}

void testDefaultInventoryCommitMessage() {
  const string dot = " \xC2\xB7 ";  // the middle dot the history list shows
  const pair<const char*, const char*> sources[] = {
      {"import", "Imported inventory"},         {"stocktake", "Completed stocktake"},
      {"bom_build", "Built project inventory"}, {"scanner", "Recorded scanner event"},
      {"digikey", "Applied DigiKey enrichment"}, {"tme", "Applied TME enrichment"},
      {"mouser", "Applied Mouser enrichment"},   {"undo", "Undid inventory commit"},
      {"revert", "Corrected inventory history"}, {"checkpoint", "Inventory checkpoint"},
      {"manual", "Updated inventory"},           {"", "Updated inventory"},
      {"something-new", "Updated inventory"}};
  for (const auto& [source, operation] : sources) {
    assert(defaultInventoryCommitMessage(source, "", 2, 3) == string(operation) + dot + "2 parts, 3 racks");
  }
  assert(defaultInventoryCommitMessage("scanner", "r1-7", 1, 0) == "Recorded scanner event [r1-7]" + dot + "1 part, 0 racks");
  assert(defaultInventoryCommitMessage("import", "bom.csv", 0, 1) == "Imported inventory [bom.csv]" + dot + "0 parts, 1 rack");
  assert(defaultInventoryCommitMessage("checkpoint", "", 0, 0) == "Inventory checkpoint" + dot + "0 parts, 0 racks");

  // A save without a message gets this text, with counts against the caller's baseline. The stored
  // counts come from the stored parent (InventoryVersion.cpp) and win if the two differ.
  const auto path = testTempRoot() / "inventatory-default-commit-message.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore first;
  first.items().push_back(mergeTestItem("message-a", "Part A", 1));
  ensureInventoryIdentifiers(first.items());
  assert(first.save(path));
  assert(ensureInventoryCommitHistory(path, first));
  auto second = first;
  second.items()[0].quantity = 2;
  InventoryCommitDraft draft;
  draft.source = "stocktake";
  draft.reference = "count-1";
  InventoryCommit committed;
  assert(second.saveWithCommit(path, first, draft, {}, nullptr, &committed));
  assert(committed.message == "Completed stocktake [count-1]" + dot + "1 part, 0 racks");
  assert(committed.changedItemCount == 1 && committed.changedRackCount == 0);
  filesystem::remove(path, cleanupError);
}

void testPendingDeviceEventsKeepArrivalOrder() {
  const auto path = testTempRoot() / "inventatory-pending-event-order-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore store;
  store.items().push_back(mergeTestItem("order-a", "Ordered part", 5));
  ensureInventoryIdentifiers(store.items());
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));

  // Events sharing a second keep arrival order, even when their ids sort differently.
  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "order-sync";
  request.deviceId = "device-order";
  const auto code = store.items().front().machineCode;
  request.events = {{"ev-9", "inventory.adjust", code, 5, ""},
                    {"ev-10", "inventory.adjust", code, -8, ""},
                    {"ev-1", "inventory.adjust", code, 1, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));
  const auto pending = loadPendingDeviceSyncEvents(path, 10);
  assert(pending.size() == 3);
  assert(pending[0].eventId == "ev-9");
  assert(pending[1].eventId == "ev-10");
  assert(pending[2].eventId == "ev-1");
  filesystem::remove(path, cleanupError);
}

void testInventoryMerge() {
  // Edit form: the scanner changed quantity while the form was open.
  {
    const auto base = mergeTestItem("merge-a", "Resistor", 10);
    auto edited = base;
    edited.partName = "Resistor 10k";
    edited.notes = "checked";
    edited.lastUpdated = base.lastUpdated + 50;
    auto current = base;
    current.quantity = 14;
    current.lastUpdated = base.lastUpdated + 100;
    vector<string> notices;
    const auto merged = mergeEditedItem(base, edited, current, QuantityMerge::PreferEdited, &notices);
    assert(merged.id == "merge-a");
    assert(merged.partName == "Resistor 10k");
    assert(merged.notes == "checked");
    assert(merged.quantity == 14);  // the scanner's change survives a stale copy
    assert(merged.lastUpdated == base.lastUpdated + 100);
    assert(notices.empty());
  }
  // A manual rack slot chosen in the form that another part took meanwhile is released, not shared.
  {
    InventoryStore store;
    InventatoryRack rack;
    rack.id = "merge-rack";
    rack.code = "R1";
    rack.componentType = "Resistors";
    rack.rows = 2;
    rack.columns = 3;
    store.racks().push_back(rack);
    const auto base = mergeTestItem("merge-slot-a", "Resistor", 10);
    auto edited = base;
    edited.rackId = rack.id;
    edited.rackSlot = "A3";
    edited.rackAssignment = RackAssignmentMode::Manual;
    auto taker = mergeTestItem("merge-slot-b", "Scanned part", 1);
    taker.rackId = rack.id;
    taker.rackSlot = "a3";
    taker.rackAssignment = RackAssignmentMode::Manual;
    store.items().push_back(base);
    store.items().push_back(taker);
    vector<string> notices;
    auto merged = mergeEditedItem(base, edited, base, QuantityMerge::PreferEdited, &notices);
    assert(merged.rackSlot == "A3");  // the merge alone cannot see the other parts
    assert(releaseConflictingRackPlacement(store, merged, &notices));
    assert(merged.rackId.empty() && merged.rackSlot.empty());
    assert(merged.rackAssignment == RackAssignmentMode::Automatic);
    assert(anyNoticeContains(notices, "A3"));

    // A free slot, and a rack that no longer exists.
    notices.clear();
    auto free = edited;
    free.rackSlot = "B1";
    assert(!releaseConflictingRackPlacement(store, free, &notices));
    assert(free.rackSlot == "B1" && notices.empty());
    auto orphan = edited;
    orphan.rackId = "gone";
    assert(releaseConflictingRackPlacement(store, orphan, &notices));
    assert(orphan.rackId.empty());
    // An item never conflicts with its own slot.
    auto holder = taker;
    assert(!releaseConflictingRackPlacement(store, holder, nullptr));
  }
  // A typed quantity wins, and the replaced scanner value is reported.
  {
    const auto base = mergeTestItem("merge-b", "Capacitor", 10);
    auto edited = base;
    edited.quantity = 3;
    auto current = base;
    current.quantity = 14;
    vector<string> notices;
    const auto merged = mergeEditedItem(base, edited, current, QuantityMerge::PreferEdited, &notices);
    assert(merged.quantity == 3);
    assert(notices.size() == 1);
    assert(anyNoticeContains(notices, "Capacitor"));
    assert(anyNoticeContains(notices, "quantity"));
    assert(anyNoticeContains(notices, "14"));
  }
  // Both sides reached the same value: nothing to report.
  {
    const auto base = mergeTestItem("merge-c", "Inductor", 10);
    auto edited = base;
    edited.quantity = 12;
    auto current = base;
    current.quantity = 12;
    vector<string> notices;
    assert(mergeEditedItem(base, edited, current, QuantityMerge::PreferEdited, &notices).quantity == 12);
    assert(notices.empty());
  }
  // Every field is carried: an edit reproduces on an untouched item, and an untouched edit keeps
  // every live change.
  {
    auto base = mergeTestItem("merge-d", "unused", 0);
    fillMergeTestItem(base, "base", 1);
    auto edited = base;
    fillMergeTestItem(edited, "user", 2);
    auto current = base;
    fillMergeTestItem(current, "scan", 3);

    vector<string> notices;
    auto onUntouched = mergeEditedItem(base, edited, base, QuantityMerge::PreferEdited, &notices);
    assert(notices.empty());
    assert(serializeItem(onUntouched) == serializeItem(edited));

    auto untouchedEdit = mergeEditedItem(base, base, current, QuantityMerge::PreferEdited, &notices);
    assert(notices.empty());
    assert(serializeItem(untouchedEdit) == serializeItem(current));

    auto conflicting = mergeEditedItem(base, edited, current, QuantityMerge::PreferEdited, &notices);
    assert(!notices.empty());
    // lastUpdated is the newer of the two and never a conflict.
    auto expected = edited;
    expected.lastUpdated = max(edited.lastUpdated, current.lastUpdated);
    assert(serializeItem(conflicting) == serializeItem(expected));
  }
  // Import: the staged quantity is a delta that composes with the scanner's changes.
  {
    const auto base = mergeTestItem("merge-e", "Diode", 5);
    auto staged = base;
    staged.quantity = 5 + 3;
    auto current = base;
    current.quantity = 5 + 4;
    vector<string> notices;
    assert(mergeEditedItem(base, staged, current, QuantityMerge::ApplyDelta, &notices).quantity == 12);
    assert(notices.empty());
    staged.quantity = numeric_limits<int>::max();
    current.quantity = numeric_limits<int>::max() - 1;
    assert(mergeEditedItem(base, staged, current, QuantityMerge::ApplyDelta, &notices).quantity ==
           numeric_limits<int>::max());
    staged.quantity = 0;
    current.quantity = 2;
    assert(mergeEditedItem(base, staged, current, QuantityMerge::ApplyDelta, &notices).quantity == 0);
  }

  // A staged change the live stock cannot absorb is clamped and reported.
  {
    const auto base = mergeTestItem("merge-clamp", "Clamped part", 10);
    auto staged = base;
    staged.quantity = 5;  // staged delta -5
    auto current = base;
    current.quantity = 2;  // stock changed elsewhere: 2 - 5 is below zero
    vector<string> notices;
    assert(mergeEditedItem(base, staged, current, QuantityMerge::ApplyDelta, &notices).quantity == 0);
    assert(notices.size() == 1);
    assert(anyNoticeContains(notices, "Clamped part"));
    assert(anyNoticeContains(notices, "quantity change of -5"));
    assert(anyNoticeContains(notices, "below zero"));
    assert(anyNoticeContains(notices, "set to 0"));

    // The clamp at the top of the range is reported as well.
    auto grown = base;
    grown.quantity = 13;  // staged delta +3
    auto full = base;
    full.quantity = numeric_limits<int>::max();
    vector<string> overflow;
    assert(mergeEditedItem(base, grown, full, QuantityMerge::ApplyDelta, &overflow).quantity ==
           numeric_limits<int>::max());
    assert(overflow.size() == 1);
    assert(anyNoticeContains(overflow, "quantity change of +3"));
    assert(anyNoticeContains(overflow, "above the maximum"));

    // Normal deltas, up and down, stay in range and report nothing.
    vector<string> quiet;
    auto liveTwelve = base;
    liveTwelve.quantity = 12;
    assert(mergeEditedItem(base, grown, liveTwelve, QuantityMerge::ApplyDelta, &quiet).quantity == 15);
    auto stagedSeven = base;
    stagedSeven.quantity = 7;  // staged delta -3
    assert(mergeEditedItem(base, stagedSeven, liveTwelve, QuantityMerge::ApplyDelta, &quiet).quantity == 9);
    assert(mergeEditedItem(base, stagedSeven, base, QuantityMerge::ApplyDelta, &quiet).quantity == 7);
    assert(quiet.empty());
  }

  // Scanner changes survive the staged import commit.
  {
    InventoryStore base;
    base.items().push_back(mergeTestItem("store-x", "Stocked X", 5));
    base.items().push_back(mergeTestItem("store-z", "Stocked Z", 8));
    InventatoryRack rack;
    rack.id = "store-rack";
    rack.code = "R1";
    rack.componentType = "Resistors";
    base.racks().push_back(rack);

    auto staged = base;
    staged.items()[0].quantity += 3;  // import merged 3 into X
    staged.items()[1].notes = "enriched by import";
    staged.items().push_back(mergeTestItem("store-y", "Imported Y", 20));

    auto current = base;
    current.items()[0].quantity += 4;  // scanner received 4 of X
    current.items().push_back(mergeTestItem("store-s", "Scanner created S", 1));

    vector<string> notices;
    const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta, &notices);
    assert(notices.empty());
    assert(merged.items().size() == 4);
    assert(merged.findById("store-x") != nullptr && merged.findById("store-x")->quantity == 12);
    assert(merged.findById("store-z")->notes == "enriched by import");
    assert(merged.findById("store-y") != nullptr && merged.findById("store-y")->quantity == 20);
    assert(merged.findById("store-s") != nullptr && merged.findById("store-s")->quantity == 1);
    // Live items keep their order; staged additions are appended.
    assert(merged.items()[0].id == "store-x" && merged.items()[1].id == "store-z" &&
           merged.items()[2].id == "store-s" && merged.items()[3].id == "store-y");
    assert(merged.racks().size() == 1);

    // Nothing staged: the live store is returned untouched.
    vector<string> none;
    const auto unchanged = mergeInventoryChanges(base, base, current, QuantityMerge::ApplyDelta, &none);
    assert(none.empty());
    assert(inventoryCommitDiff(current, unchanged).empty());
    assert(unchanged.items().size() == current.items().size());
  }

  // Items that disappeared or collide are reported instead of being resurrected or duplicated.
  {
    InventoryStore base;
    base.items().push_back(mergeTestItem("gone", "Removed meanwhile", 5));
    base.items().push_back(mergeTestItem("kept", "Kept part", 5));
    base.items().push_back(mergeTestItem("drop", "Dropped by import", 5));
    auto staged = base;
    staged.items()[0].notes = "edited while it was removed";
    staged.items()[2].quantity = 99;
    staged.items().erase(staged.items().begin() + 2);  // staged removal of a part the scanner changed
    staged.items().push_back(mergeTestItem("twin", "Same id staged", 1));
    auto current = base;
    current.items().erase(current.items().begin());
    current.items()[1].quantity = 6;  // "drop" changed after the snapshot
    current.items().push_back(mergeTestItem("twin", "Same id live", 7));
    vector<string> notices;
    const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta, &notices);
    assert(merged.findById("gone") == nullptr);
    assert(anyNoticeContains(notices, "Removed meanwhile"));
    assert(merged.findById("drop") != nullptr && merged.findById("drop")->quantity == 6);
    assert(anyNoticeContains(notices, "Dropped by import"));
    size_t twins = 0;
    for (const auto& item : merged.items()) twins += item.id == "twin" ? 1 : 0;
    assert(twins == 1 && merged.findById("twin")->quantity == 7);
    assert(anyNoticeContains(notices, "Same id staged: a part with the same id already exists"));
    // A staged removal of an unchanged live part applies.
    InventoryStore plainBase;
    plainBase.items().push_back(mergeTestItem("rm", "Plain removal", 5));
    InventoryStore plainStaged;
    vector<string> plainNotices;
    assert(mergeInventoryChanges(plainBase, plainStaged, plainBase, QuantityMerge::ApplyDelta, &plainNotices)
               .items()
               .empty());
    assert(plainNotices.empty());
  }

  // Racks created on both sides: a code collision keeps the live rack and re-places staged parts.
  {
    InventoryStore base;
    base.items().push_back(mergeTestItem("rack-item", "Placed by import", 1));
    InventatoryRack existing;
    existing.id = "rack-1";
    existing.code = "R1";
    existing.componentType = "Resistors";
    base.racks().push_back(existing);

    auto staged = base;
    InventatoryRack stagedRack;
    stagedRack.id = "rack-staged";
    stagedRack.code = "R2";
    stagedRack.componentType = "Resistors";
    staged.racks().push_back(stagedRack);
    InventatoryRack stagedOther;
    stagedOther.id = "rack-staged-other";
    stagedOther.code = "R3";
    stagedOther.componentType = "Capacitors";
    staged.racks().push_back(stagedOther);
    InventoryItem placed = mergeTestItem("import-new", "Imported on R2", 4);
    placed.rackId = "rack-staged";
    placed.rackSlot = "A1";
    placed.rackAssignment = RackAssignmentMode::Manual;
    staged.items().push_back(placed);
    InventoryItem placedOther = mergeTestItem("import-other", "Imported on R3", 4);
    placedOther.rackId = "rack-staged-other";
    placedOther.rackSlot = "A1";
    placedOther.rackAssignment = RackAssignmentMode::Manual;
    staged.items().push_back(placedOther);

    auto current = base;
    InventatoryRack scannerRack;
    scannerRack.id = "rack-scanner";
    scannerRack.code = "r2";  // same code as the staged rack, different id
    scannerRack.componentType = "Resistors";
    current.racks().push_back(scannerRack);

    vector<string> notices;
    const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta, &notices);
    size_t rackCount = 0;
    for (const auto& rack : merged.racks()) rackCount += toLower(rack.code) == "r2" ? 1 : 0;
    assert(rackCount == 1);
    assert(merged.racks().size() == 3);  // R1, scanner R2, staged R3
    assert(anyNoticeContains(notices, "R2"));
    assert(merged.findById("import-new")->rackId.empty());
    assert(merged.findById("import-new")->rackAssignment == RackAssignmentMode::Automatic);
    assert(merged.findById("import-other")->rackId == "rack-staged-other");
    assert(merged.findById("import-other")->rackSlot == "A1");
  }

  // A staged part placed in a slot the scanner filled meanwhile is placed again, not stacked on it.
  {
    InventoryStore base;
    InventatoryRack rack;
    rack.id = "slot-rack";
    rack.code = "R1";
    rack.componentType = "Resistors";
    base.racks().push_back(rack);
    auto staged = base;
    InventoryItem imported = mergeTestItem("slot-import", "Imported in A1", 2);
    imported.rackId = "slot-rack";
    imported.rackSlot = "A1";
    imported.rackAssignment = RackAssignmentMode::Manual;
    staged.items().push_back(imported);
    auto current = base;
    InventoryItem scanned = mergeTestItem("slot-scanned", "Scanned into A1", 1);
    scanned.rackId = "slot-rack";
    scanned.rackSlot = "a1";
    scanned.rackAssignment = RackAssignmentMode::Manual;
    current.items().push_back(scanned);
    const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta);
    assert(merged.findById("slot-scanned")->rackSlot == "a1");
    assert(merged.findById("slot-import")->rackId.empty());
    assert(merged.findById("slot-import")->rackAssignment == RackAssignmentMode::Automatic);
    // Without a collision the staged placement is kept.
    const auto uncontested = mergeInventoryChanges(base, staged, base, QuantityMerge::ApplyDelta);
    assert(uncontested.findById("slot-import")->rackId == "slot-rack" &&
           uncontested.findById("slot-import")->rackSlot == "A1");
  }

  // End to end: a scanner commit during the import review, then the import is saved.
  {
    const auto path = testTempRoot() / "inventatory-merge-scanner-import-test.db";
    error_code cleanupError;
    filesystem::remove(path, cleanupError);

    InventoryStore persisted;
    persisted.items().push_back(mergeTestItem("e2e-x", "Scanned X", 5));
    persisted.items().push_back(mergeTestItem("e2e-z", "Plain Z", 8));
    ensureInventoryIdentifiers(persisted.items());
    assert(persisted.save(path));
    assert(ensureInventoryCommitHistory(path, persisted));

    const auto base = persisted;  // snapshot taken when the import review starts
    auto staged = base;
    staged.items()[0].quantity += 3;
    staged.items().push_back(mergeTestItem("e2e-y", "Imported Y", 20));

    // The scanner receives 4 of X and creates a new part while the review is open.
    DeviceSyncRequest request;
    request.protocolVersion = 1;
    request.requestId = "e2e-sync";
    request.deviceId = "device-a";
    request.events = {{"e2e-event-1", "inventory.receive", persisted.items()[0].machineCode, 4, ""},
                      {"e2e-event-2", "inventory.receive", digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000"), 2, ""}};
    DeviceSyncResponse response;
    string error;
    assert(acceptDeviceSyncEvents(path, request, response, error));
    auto live = persisted;
    for (const auto& event : loadPendingDeviceSyncEvents(path, 8)) {
      auto candidate = live;
      const auto resolution = resolveScanCode(candidate, event.code);
      assert(resolution.matched);
      auto* item = candidate.findById(resolution.itemId);
      assert(item != nullptr);
      item->quantity += event.value;
      DeviceSyncResult result;
      result.resultId = event.eventId + "-result";
      result.eventId = event.eventId;
      result.deviceId = event.deviceId;
      result.status = "completed";
      result.itemName = item->partName;
      result.requestedDelta = event.value;
      result.appliedDelta = event.value;
      result.quantity = item->quantity;
      assert(completeDeviceSyncEvent(candidate, path, result, &live));
      live = std::move(candidate);
    }
    assert(live.items().size() == 3);

    // Replay the staged delta over the live store, then save.
    vector<string> notices;
    auto merged = mergeInventoryChanges(base, staged, live, QuantityMerge::ApplyDelta, &notices);
    assert(notices.empty());
    assert(merged.findById("e2e-x")->quantity == 5 + 4 + 3);
    assert(merged.findById("e2e-y") != nullptr);
    assert(merged.items().size() == 4);
    ensureInventoryIdentifiers(merged.items());
    InventoryCommitDraft draft;
    draft.source = "import";
    draft.reference = "e2e.csv";
    assert(merged.saveWithCommit(path, live, draft));

    vector<InventoryCommit> commits;
    assert(loadInventoryCommits(path, commits));  // validates the whole history
    assert(commits.size() == 4);                  // initial, two scanner events, import
    assert(commits.front().source == "import" && commits.front().changedItemCount == 2);
    InventoryStore reloaded;
    assert(reloaded.load(path));
    assert(reloaded.findById("e2e-x")->quantity == 12);
    assert(reloaded.findById("e2e-y") != nullptr);
    assert(reloaded.items().size() == 4);
    filesystem::remove(path, cleanupError);
  }
}

namespace {

void testUiMessagePresentation() {
  const auto info = uiMessagePresentation(UiMessageSeverity::Info);
  const auto success = uiMessagePresentation(UiMessageSeverity::Success);
  const auto warning = uiMessagePresentation(UiMessageSeverity::Warning);
  const auto error = uiMessagePresentation(UiMessageSeverity::Error);
  const auto legacy = uiMessagePresentation(kLegacyMessageSeverity);
  assert(string(info.prefix).empty());
  assert(info.color == UiMessageColorRole::Info);
  assert(string(success.prefix).empty());
  assert(success.color == UiMessageColorRole::Success);
  assert(string(warning.prefix) == "Warning: ");
  assert(warning.color == UiMessageColorRole::Warning);
  assert(string(error.prefix) == "Error: ");
  assert(error.color == UiMessageColorRole::Error);
  assert(string(legacy.prefix).empty());
  assert(legacy.color == UiMessageColorRole::Info);
  assert(uiMessageAcknowledgementPulseActive(100, 100));
  assert(uiMessageAcknowledgementPulseActive(100, 299));
  assert(!uiMessageAcknowledgementPulseActive(100, 300));
  assert(!uiMessageAcknowledgementPulseActive(-1, 100));
  assert(uiMessageRowHeight() == 1);
}

void testRackPageSlotGeometry() {
  assert(rack_page_detail::equalRackSlotHeight(39, 5) == 7);
  assert(rack_page_detail::equalRackSlotHeight(40, 5) == 8);
  assert(rack_page_detail::equalRackSlotHeight(15, 5) == 3);
  assert(rack_page_detail::equalRackSlotHeight(16, 5) == 3);
  assert(rack_page_detail::equalRackSlotWidth(35, 5) == 7);
  assert(rack_page_detail::equalRackSlotWidth(39, 5) == 7);
  assert(rack_page_detail::equalRackSlotWidth(40, 5) == 8);
  assert(rack_page_detail::equalRackSlotWidth(100, 5) == 20);

  // Floor division keeps slots within the available rows at every terminal height.
  for (int availableRows = 15; availableRows <= 100; ++availableRows) {
    const int height = rack_page_detail::equalRackSlotHeight(availableRows, 5);
    assert(height >= 3);
    assert(height * 5 <= availableRows);
    // Slots plus the remainder (under one row per slot) fill the available rows exactly.
    const int remainder = rack_page_detail::rackSlotRemainderRows(availableRows, 5, height);
    assert(height * 5 + remainder == availableRows);
    assert(remainder < 5);
  }
  assert(rack_page_detail::rackSlotRemainderRows(46, 5, 9) == 1);
  assert(rack_page_detail::rackSlotRemainderRows(45, 5, 9) == 0);
  assert(rack_page_detail::rackSlotRemainderRows(10, 5, 3) == 0);
  // Floor division keeps slot widths within the available columns at every width.
  for (int availableCols = 35; availableCols <= 250; ++availableCols) {
    const int width = rack_page_detail::equalRackSlotWidth(availableCols, 5);
    assert(width >= 7);
    assert(width * 5 <= availableCols);
  }

  assert(rack_page_detail::shortComponentType("Integrated Circuits") == "ICs");
  assert(rack_page_detail::shortComponentType("integrated circuits") == "ICs");
  assert(rack_page_detail::shortComponentType("Integrated circuits") == "ICs");
  assert(rack_page_detail::shortComponentType("Integrated Circuits (ICs)") == "ICs");
  assert(rack_page_detail::shortComponentType("Resistors") == "Resistors");
  assert(rack_page_detail::shortComponentType("Transistors") == "Transistors");
}

void testSettingsCategoryEntries() {
  const auto categories = settings_page_detail::settingsCategoryEntries();
  assert(categories.size() == 7);
  assert(categories[0].categoryIndex == 0);
  assert(categories[1].categoryIndex == 1);
  assert(categories[2].categoryIndex == 2);
  assert(categories[3].categoryIndex == 3);
  assert(categories[4].categoryIndex == 4);
  assert(categories[5].categoryIndex == 5);
  assert(categories[6].categoryIndex == 6);
  assert(categories[3].indent == 0);
  assert(categories[4].indent == 1);
  assert(categories[5].indent == 0);
  assert(categories[6].indent == 0);

  using settings_page_detail::VendorSection;
  using settings_page_detail::vendorFieldRef;
  assert(vendorFieldRef(0).section == VendorSection::DigiKey);
  assert(vendorFieldRef(1).section == VendorSection::DigiKey);
  assert(vendorFieldRef(2).section == VendorSection::Tme);
  assert(vendorFieldRef(3).section == VendorSection::Tme);
  assert(vendorFieldRef(4).section == VendorSection::Mouser);
  assert(vendorFieldRef(5).section == VendorSection::Mouser);
  assert(vendorFieldRef(6).section == VendorSection::Currency);
  assert(vendorFieldRef(7).section == VendorSection::Region);
  assert(vendorFieldRef(8).section == VendorSection::Refresh);
  assert(vendorFieldRef(9).section == VendorSection::None);
}

void testWorkspaceGenerationAndQuickLabelCache() {
  const auto first = advanceWorkspaceGeneration(0);
  const auto second = advanceWorkspaceGeneration(first);
  assert(first != 0);
  assert(second != first);
  const auto firstAgain = advanceWorkspaceGeneration(0);
  assert(firstAgain == first);
  assert(workspaceGenerationMatches(first, firstAgain));
  assert(!workspaceGenerationMatches(second, first));
  assert(!workspaceGenerationMatches(0, first));
  assert(advanceWorkspaceGeneration(numeric_limits<WorkspaceGeneration>::max()) == 1);
  const DeviceQuickLabelPrintResult pending{"request-1", "pending", "queued", "poll again"};
  const DeviceQuickLabelPrintResult completed{"request-1", "completed", "", "Label sent"};
  const DeviceQuickLabelPrintResult failed{"request-1", "failed", "printer_failed", "Printer failed"};
  assert(!quickLabelResultIsTerminal(pending));
  assert(quickLabelResultIsTerminal(completed));
  assert(quickLabelResultIsTerminal(failed));
  assert(quickLabelResultMatchesRequest(pending, "request-1"));
  assert(!quickLabelResultMatchesRequest(pending, "request-2"));
  QuickLabelPrintCacheIdentity labelIdentity;
  labelIdentity.request = {"request-1", 2, 3};
  labelIdentity.deviceId = "r1-a";
  labelIdentity.labelText = "GND";
  labelIdentity.workspaceGeneration = first;
  const auto sameLabelIdentity = labelIdentity;
  assert(quickLabelPrintCacheIdentityMatches(labelIdentity, sameLabelIdentity));
  auto changedLabelDevice = labelIdentity;
  changedLabelDevice.deviceId = "r1-b";
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelDevice));
  auto changedLabelRevision = labelIdentity;
  changedLabelRevision.request.revision = 4;
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelRevision));
  auto changedLabelPayload = labelIdentity;
  changedLabelPayload.request.presetIndex = 3;
  changedLabelPayload.labelText = "VCC";
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelPayload));
  auto changedLabelWorkspace = labelIdentity;
  changedLabelWorkspace.workspaceGeneration = second;
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelWorkspace));
}

void testCredentialPresenceWhenStoreUnavailable() {
  // A credential store that cannot answer must not turn a stored secret into "not configured".
  const CredentialLookup found{CredentialReadStatus::Found, string("secret")};
  const CredentialLookup missing{CredentialReadStatus::NotFound, nullopt};
  const CredentialLookup unavailable{CredentialReadStatus::Unavailable, nullopt};
  for (const bool previous : {false, true}) {
    assert(credentialPresence(found, previous));
    assert(!credentialPresence(missing, previous));
    assert(credentialPresence(unavailable, previous) == previous);
  }
}

void testOnboardingRequired() {
assert(onboardingRequired(false, false, 0));
assert(onboardingRequired(false, true, 0));
assert(!onboardingRequired(false, true, 1));
assert(!onboardingRequired(true, false, 0));
}

void testCredentialStoreRoundTrip() {
if (!credentialStoreAvailable()) {
  skipMissingCredentialStore("credential store round trip");
} else {
  const string key = "release-readiness-credential-test-" +
                     to_string(static_cast<unsigned long long>(chrono::steady_clock::now().time_since_epoch().count()));
  const bool initiallyErased = CredentialStore::erase(key);
  const bool wrote = CredentialStore::write(key, "temporary-secret-value");
  const auto stored = CredentialStore::read(key);
  const bool erased = CredentialStore::write(key, "");
  const bool missing = !CredentialStore::read(key).has_value();
  // Clean up before asserting, so a failed test cannot leave a credential behind.
  CredentialStore::erase(key);
  assert(initiallyErased);
  assert(wrote);
  assert(stored.has_value() && *stored == "temporary-secret-value");
  assert(erased);
  assert(missing);
}
}

void testWorkspaceScopedScannerCredentials() {
if (!credentialStoreAvailable()) {
  skipMissingCredentialStore("workspace-scoped scanner credentials");
} else {
  const string key = "release-readiness-scanner-scope-test-" +
                     to_string(static_cast<unsigned long long>(chrono::steady_clock::now().time_since_epoch().count()));
  const auto scopeRoot = testTempRoot() / ("inventatory-scanner-scope-" + key);
  const auto workspaceA = scopeRoot / "workspace-a";
  const auto workspaceB = scopeRoot / "workspace-b";
  error_code cleanupError;
  filesystem::remove_all(scopeRoot, cleanupError);
  assert(filesystem::create_directories(workspaceA));
  assert(filesystem::create_directories(workspaceB));

  // A global target must not be visible through a workspace scope; pairing is workspace-local.
  const auto legacyKey = key + "-legacy";
  // Erase every credential this block creates, even if an assert fails.
  const TestCleanup credentialCleanup([workspaceA, workspaceB, key, legacyKey] {
    CredentialStore::erase(legacyKey);
    CredentialStore::eraseForWorkspace(workspaceA, key);
    CredentialStore::eraseForWorkspace(workspaceB, key);
  });
  CredentialStore::erase(legacyKey);
  CredentialStore::eraseForWorkspace(workspaceA, key);
  CredentialStore::eraseForWorkspace(workspaceB, key);
  assert(CredentialStore::write(legacyKey, "legacy-token"));
  assert(!CredentialStore::readForWorkspace(workspaceA, key).has_value());
  assert(!CredentialStore::readForWorkspace(workspaceB, key).has_value());

  assert(CredentialStore::workspaceScopedKey(workspaceA, key) !=
         CredentialStore::workspaceScopedKey(workspaceB, key));
  assert(CredentialStore::writeForWorkspace(workspaceA, key, "workspace-a-token"));
  assert(CredentialStore::writeForWorkspace(workspaceB, key, "workspace-b-token"));
  const auto scopedA = CredentialStore::readForWorkspace(workspaceA, key);
  const auto scopedB = CredentialStore::readForWorkspace(workspaceB, key);
  assert(scopedA.has_value() && *scopedA == "workspace-a-token");
  assert(scopedB.has_value() && *scopedB == "workspace-b-token");
  // The workspace path is normalised, so an equivalent spelling reaches the same entry.
  const auto equivalentSpelling = CredentialStore::readForWorkspace(workspaceA / "child" / "..", key);
  assert(equivalentSpelling.has_value() && *equivalentSpelling == "workspace-a-token");

  const auto replayA = inventatoryScanReplayStatePath(workspaceA);
  const auto replayB = inventatoryScanReplayStatePath(workspaceB);
  assert(replayA != replayB);
  assert(replayA.parent_path() == workspaceA);
  assert(replayB.parent_path() == workspaceB);
  assert(inventatoryScanReplayStatePath(workspaceA / "." / "nested" / "..") == replayA);
  assert(inventatoryScanReplayStatePath({}).empty());

  assert(CredentialStore::eraseForWorkspace(workspaceA, key));
  assert(CredentialStore::eraseForWorkspace(workspaceB, key));
  assert(CredentialStore::erase(legacyKey));
  filesystem::remove_all(scopeRoot, cleanupError);
  assert(!cleanupError);
}
}

// Must test the pinned, statically linked SQLite, not an ambient sqlite3.dll.
void testPinnedSqliteLibrary() {
assert(sqliteApi().load());
assert(sqlite3_libversion_number() == 3053004);
}

void testEnvironmentValueLookup() {
#ifdef _WIN32
  assert(_putenv_s("INVENTATORY_TEST_ENVIRONMENT", "test-value") == 0);
#else
  assert(setenv("INVENTATORY_TEST_ENVIRONMENT", "test-value", 1) == 0);
#endif
  const auto value = environmentValue("INVENTATORY_TEST_ENVIRONMENT");
  assert(value.has_value());
  assert(*value == "test-value");
#ifdef _WIN32
  assert(_putenv_s("INVENTATORY_TEST_ENVIRONMENT", "") == 0);
#else
  assert(unsetenv("INVENTATORY_TEST_ENVIRONMENT") == 0);
#endif
  assert(!environmentValue("INVENTATORY_TEST_ENVIRONMENT").has_value());
}

void testPathComparisonHelpers() {
  namespace transferDetail = inventatory::inventory_transfer_detail;
  const auto compareBase = testTempRoot() / "inventatory-path-compare-test";
  assert(transferDetail::equivalentPath(compareBase / "same", compareBase / "." / "same"));
  assert(!transferDetail::equivalentPath(compareBase / "one", compareBase / "two"));
  bool pathsOverlapResult = false;
  string pathsOverlapError;
  assert(transferDetail::pathsOverlap(compareBase / "parent", compareBase / "parent" / "child", pathsOverlapResult, pathsOverlapError));
  assert(pathsOverlapResult);
  assert(transferDetail::pathsOverlap(compareBase / "left", compareBase / "right", pathsOverlapResult, pathsOverlapError));
  assert(!pathsOverlapResult);
#ifdef _WIN32
  // Windows folds non-ASCII letters as well: U+0141 U+00D3 U+0179 equals its lower-case form.
  const auto upperName = filesystem::path(L"\u0141\u00d3D\u0179-compare");
  const auto lowerName = filesystem::path(L"\u0142\u00f3d\u017a-compare");
  assert(transferDetail::equivalentPath(compareBase / upperName, compareBase / lowerName));
  assert(transferDetail::pathsOverlap(compareBase / upperName, compareBase / lowerName / "child", pathsOverlapResult, pathsOverlapError));
  assert(pathsOverlapResult);
#endif
}

#ifdef _WIN32
void testWindowsMoveRetriesSharingViolation() {
  // A transient sharing violation on the destination (antivirus, indexer, cloud sync) is retried.
  const auto retryDirectory = testTempRoot() / "inventatory-move-retry-test";
  error_code retryCleanup;
  filesystem::remove_all(retryDirectory, retryCleanup);
  filesystem::create_directories(retryDirectory);
  const auto retrySource = retryDirectory / "source.txt";
  const auto retryDestination = retryDirectory / "destination.txt";
  {
    ofstream(retrySource, ios::binary) << "new";
    ofstream(retryDestination, ios::binary) << "old";
  }
  unsigned long moveError = 0;
  assert(!moveFileReplacing(retryDirectory / "missing.txt", retryDestination, moveError));
  assert(moveError == 2UL);  // ERROR_FILE_NOT_FOUND is not transient and is reported at once

  HANDLE held = CreateFileW(retryDestination.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  assert(held != INVALID_HANDLE_VALUE);
  thread releaser([held] {
    this_thread::sleep_for(chrono::milliseconds(120));
    CloseHandle(held);
  });
  assert(moveFileReplacing(retrySource, retryDestination, moveError));
  releaser.join();
  ifstream moved(retryDestination, ios::binary);
  const string movedText((istreambuf_iterator<char>(moved)), istreambuf_iterator<char>());
  assert(movedText == "new");
  moved.close();
  filesystem::remove_all(retryDirectory, retryCleanup);
}

// A destination locked for the whole retry budget (about half a second) is reported, and neither
// file is touched. The lock is released only after the call, so there is no timing dependence.
void testWindowsMoveGivesUpWhenDestinationStaysLocked() {
  const auto lockedDirectory = testTempRoot() / "inventatory-move-locked-test";
  error_code lockedCleanup;
  filesystem::remove_all(lockedDirectory, lockedCleanup);
  filesystem::create_directories(lockedDirectory);
  const auto lockedSource = lockedDirectory / "source.txt";
  const auto lockedDestination = lockedDirectory / "destination.txt";
  {
    ofstream(lockedSource, ios::binary) << "new";
    ofstream(lockedDestination, ios::binary) << "old";
  }
  HANDLE held = CreateFileW(lockedDestination.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  assert(held != INVALID_HANDLE_VALUE);
  unsigned long moveError = 0;
  const bool moved = moveFileReplacing(lockedSource, lockedDestination, moveError);
  CloseHandle(held);
  assert(!moved);
  assert(moveError == 32UL || moveError == 5UL);  // ERROR_SHARING_VIOLATION or ERROR_ACCESS_DENIED
  assert(filesystem::exists(lockedSource));
  ifstream unchanged(lockedDestination, ios::binary);
  const string unchangedText((istreambuf_iterator<char>(unchanged)), istreambuf_iterator<char>());
  assert(unchangedText == "old");
  unchanged.close();
  filesystem::remove_all(lockedDirectory, lockedCleanup);
}

void testWindowsEnvironmentValueIsUtf8() {
  // Characters outside the ANSI code page must survive the environment lookup (UTF-8 out).
  assert(_wputenv_s(L"INVENTATORY_TEST_ENVIRONMENT_WIDE", L"\u0141\u00f3d\u017a") == 0);
  const auto wide = environmentValue("INVENTATORY_TEST_ENVIRONMENT_WIDE");
  assert(wide.has_value());
  assert(*wide == "\xC5\x81" "\xC3\xB3" "d" "\xC5\xBA");
  assert(_wputenv_s(L"INVENTATORY_TEST_ENVIRONMENT_WIDE", L"") == 0);
  assert(!environmentValue("INVENTATORY_TEST_ENVIRONMENT_WIDE").has_value());

  // A value longer than the initial lookup buffer is returned whole.
  const std::wstring longValue(700U, L'x');
  assert(_wputenv_s(L"INVENTATORY_TEST_ENVIRONMENT_LONG", longValue.c_str()) == 0);
  const auto longResult = environmentValue("INVENTATORY_TEST_ENVIRONMENT_LONG");
  assert(longResult.has_value() && *longResult == std::string(700U, 'x'));
  assert(_wputenv_s(L"INVENTATORY_TEST_ENVIRONMENT_LONG", L"") == 0);

  wchar_t* previous = nullptr;
  size_t previousLength = 0;
  assert(_wdupenv_s(&previous, &previousLength, L"LOCALAPPDATA") == 0);
  assert(_wputenv_s(L"LOCALAPPDATA", L"C:\\Users\\\u0141\u00f3d\u017a") == 0);
  const auto settingsDirectory = appSettingsDirectory();
  assert(_wputenv_s(L"LOCALAPPDATA", previous != nullptr ? previous : L"") == 0);
  std::free(previous);
  assert(settingsDirectory.wstring() == L"C:\\Users\\\u0141\u00f3d\u017a\\Inventatory");
}

#endif
void testItemFilterQueries() {
  auto items = makeSampleInventory();
  assert(!items.empty());

  const auto filtered = filterItems(items, "cat:resistors qty>100");
  assert(filtered.size() == 1);
  assert(items[filtered[0]].id == "res-0603-10k");

  // Malformed quantity filters must not match, and must not throw from std::stoi.
  assert(filterItems(items, "qty>not-a-number").empty());
  assert(filterItems(items, "qty>=999999999999999999999").empty());
  // Trailing text or exponent notation is not silently truncated to a number.
  assert(filterItems(items, "qty>5abc").empty());
  assert(filterItems(items, "qty<5abc").empty());
  assert(filterItems(items, "qty=1e3").empty());
  assert(filterItems(items, "qty>").empty());
  // Out-of-range operands saturate, so the comparison direction stays right.
  assert(filterItems(items, "qty<999999999999999999999").size() == items.size());
  assert(filterItems(items, "qty>-999999999999999999999").size() == items.size());
  assert(filterItems(items, "qty>=0").size() == items.size());
  {
    InventoryStore before;
    InventoryStore after;
    InventoryItem negative;
    negative.id = "legacy-negative";
    negative.partName = "Legacy";
    negative.quantity = -5;
    before.items().push_back(negative);
    negative.quantity = numeric_limits<int>::max();
    after.items().push_back(negative);
    const auto movements = inventoryMovementDiff(before, after, "manual", "", 1);
    assert(movements.size() == 1);
    assert(movements.front().quantityBefore == -5);
    assert(movements.front().quantityAfter == numeric_limits<int>::max());
    assert(movements.front().delta == numeric_limits<int>::max());  // saturated, no signed overflow
  }

  const auto tagFiltered = filterItems(items, "tag:module param:Flash=16MB");
  assert(tagFiltered.size() == 1);
  assert(items[tagFiltered[0]].id == "esp32-s3-module");
}

// rack: names a whole rack code: r1 must not find the R10 locations, and the value ignores case.
void testRackQueryMatchesWholeRackCode() {
  vector<InventatoryRack> racks;
  for (const char* code : {"R1", "R2", "R10"}) {
    InventatoryRack rack;
    rack.id = string("rack-") + code;
    rack.code = code;
    rack.componentType = "Resistors";
    rack.rows = 4;
    rack.columns = 6;
    racks.push_back(rack);
  }
  const auto placed = [](const char* id, const char* rackId, const char* slot) {
    InventoryItem item;
    item.id = id;
    item.partName = "Resistor";
    item.quantity = 1;
    item.rackId = rackId;
    item.rackSlot = slot;
    return item;
  };
  const vector<InventoryItem> items = {placed("r1-a1", "rack-R1", "A1"), placed("r1-a2", "rack-R1", "A2"),
                                       placed("r2-a1", "rack-R2", "A1"), placed("r10-a1", "rack-R10", "A1")};
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, racks, 5)) ids.push_back(items[index].id);
    return ids;
  };

  assert((idsFor("rack:r1") == vector<string>{"r1-a1", "r1-a2"}));
  assert((idsFor("rack:R1") == vector<string>{"r1-a1", "r1-a2"}));
  assert((idsFor("rack:r10") == vector<string>{"r10-a1"}));
  assert((idsFor("rack:r2") == vector<string>{"r2-a1"}));
  assert((idsFor("rack:r1-a1") == vector<string>{"r1-a1"}));
  assert((idsFor("rack:r1-a") == vector<string>{"r1-a1", "r1-a2"}));
  assert((idsFor("rack:R1-A2") == vector<string>{"r1-a2"}));
  assert(idsFor("rack:r3").empty());
}

// A bare free-text token that names a rack follows the same rule as rack:. "r1" finds R1-A1 but not
// R10-A1, a dashed token still finds its location, and a part name such as "10k" still matches.
void testBareFreeTextRackTokenMatchesWholeRackCode() {
  vector<InventatoryRack> racks;
  for (const char* code : {"R1", "R2", "R10"}) {
    InventatoryRack rack;
    rack.id = string("rack-") + code;
    rack.code = code;
    rack.componentType = "Resistors";
    rack.rows = 4;
    rack.columns = 6;
    racks.push_back(rack);
  }
  const auto placed = [](const char* id, const char* partName, const char* rackId, const char* slot) {
    InventoryItem item;
    item.id = id;
    item.partName = partName;
    item.quantity = 1;
    item.rackId = rackId;
    item.rackSlot = slot;
    return item;
  };
  const vector<InventoryItem> items = {placed("r1-a1", "Resistor", "rack-R1", "A1"),
                                       placed("r10-a1", "Resistor", "rack-R10", "A1"),
                                       placed("r2-a1", "Resistor 10k", "rack-R2", "A1")};
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, racks, 5)) ids.push_back(items[index].id);
    return ids;
  };

  assert((idsFor("r1") == vector<string>{"r1-a1"}));
  assert((idsFor("r10") == vector<string>{"r10-a1"}));
  assert((idsFor("R1-A1") == vector<string>{"r1-a1"}));
  assert((idsFor("r1-a") == vector<string>{"r1-a1"}));
  assert((idsFor("10k") == vector<string>{"r2-a1"}));
}

// param: values on a physical parameter compare by value. "1uF" must not find "11uF", and a bare
// number must not find a longer number, while non-numeric needles keep the substring match.
void testParameterQueryMatchesValuesNotSubstrings() {
  const auto withParameter = [](const char* id, const char* name, const char* value) {
    InventoryItem item;
    item.id = id;
    item.partName = "Part";
    item.quantity = 1;
    item.parameters = {{name, value}};
    return item;
  };
  const auto idsFor = [](const vector<InventoryItem>& items, const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query)) ids.push_back(items[index].id);
    return ids;
  };

  const vector<InventoryItem> capacitors = {
      withParameter("cap-11uf", "Capacitance", "11uF"),
      withParameter("cap-11-spaced", "Capacitance", "11 uF"),
      withParameter("cap-1uf", "Capacitance", "1 uF"),
      withParameter("cap-1000nf", "Capacitance", "1000 nF"),
  };
  assert((idsFor(capacitors, "param:Capacitance=1uF") == vector<string>{"cap-1uf", "cap-1000nf"}));

  const vector<InventoryItem> resistors = {
      withParameter("res-100ohm", "Resistance", "100 Ohm"),
      withParameter("res-10ohm", "Resistance", "10 Ohm"),
      withParameter("res-10k", "Resistance", "10k"),
      withParameter("res-plain", "Resistance", "10"),
  };
  assert((idsFor(resistors, "param:Resistance=10") == vector<string>{"res-10ohm", "res-plain"}));

  const vector<InventoryItem> packages = {
      withParameter("pkg-0603", "Package", "0603 (1608 Metric)"),
      withParameter("pkg-0402", "Package", "0402 (1005 Metric)"),
  };
  assert((idsFor(packages, "param:Package=0603") == vector<string>{"pkg-0603"}));
}

void testLowStockClassification() {
  InventoryItem outOfStock;
  outOfStock.id = "out";
  outOfStock.quantity = 0;
  InventoryItem atThreshold;
  atThreshold.id = "at";
  atThreshold.quantity = 3;
  InventoryItem aboveThreshold;
  aboveThreshold.id = "above";
  aboveThreshold.quantity = 4;
  const vector<InventoryItem> items = {outOfStock, atThreshold, aboveThreshold};

  assert(!isLowStock(outOfStock, 3));
  assert(isLowStock(atThreshold, 3));
  assert(!isLowStock(aboveThreshold, 3));
  assert(matchesQuery(atThreshold, "status:low", 3));
  assert(!matchesQuery(outOfStock, "status:low", 3));
  assert(filterItems(items, "status:low", 3).size() == 1);

  const auto summary = summarize(items, 3);
  assert(summary.lowStockCount == 1);
  const auto history = makeInventoryHistoryPoint(items, 3, 1710000000);
  assert(history.lowStockCount == 1);
  assert(history.outOfStockCount == 1);

  InventoryItem customThreshold;
  customThreshold.id = "custom-threshold";
  customThreshold.quantity = 6;
  customThreshold.reorderThreshold = 10;
  assert(effectiveReorderThreshold(customThreshold, 3) == 10);
  assert(isLowStock(customThreshold, 3));
  customThreshold.quantity = 11;
  assert(!isLowStock(customThreshold, 3));
  customThreshold.reorderThreshold = 0;
  customThreshold.quantity = 3;
  assert(effectiveReorderThreshold(customThreshold, 3) == 3);
  assert(isLowStock(customThreshold, 3));
}

void testScanCodeResolution() {
  auto items = makeSampleInventory();
  items[0].machineCode = "0002";
  items[1].machineCode = "0003";
  InventoryStore store;
  store.items() = items;

  // Only a vendor bag's main code adds or finds parts; a plain part number is refused.
  const char* refusedMessage = "This code is not from a supported vendor bag. Add the part manually";
  const auto plainNumber = resolveScanCode(store, "311-10.0KHRCT-ND");
  assert(!plainNumber.matched && !plainNumber.created);
  assert(plainNumber.message == refusedMessage);

  // A Mouser bag's large Data Matrix, copied from a real bag, names a customer part number (here the
  // manufacturer's) and the manufacturer, but no Mouser number. Its linear code is a bare Mouser number, which
  // is still refused like any plain part number.
  const string gs(1, '\x1d');
  const string rs(1, '\x1e');
  const string eot(1, '\x04');
  const string mouserBag = "[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P74279226101" + gs + "Q3" + gs +
                           "11K088863023" + gs + "4LTW" + gs + "1VWurth" + rs + eot;
  const auto mouserLinear = resolveScanCode(store, "710-74279226101");
  assert(!mouserLinear.matched && !mouserLinear.created);
  assert(mouserLinear.message == refusedMessage);

  const auto itemsBeforeMouser = store.items().size();
  const auto mouserCreated = resolveScanCode(store, mouserBag);
  assert(mouserCreated.matched && mouserCreated.created);
  assert(store.items().size() == itemsBeforeMouser + 1);
  const auto* mouserItem = store.findById(mouserCreated.itemId);
  assert(mouserItem != nullptr);
  assert(mouserItem->partName == "Scanned Mouser Item");
  assert(mouserItem->manufacturer == "Wurth");
  assert(mouserItem->sku == "74279226101");
  assert(mouserItem->vendorMetadata.provider == "mouser");
  assert(mouserItem->vendorMetadata.manufacturerPartNumber == "74279226101");
  assert(mouserItem->vendorMetadata.providerProductNumber.empty());
  assert(mouserItem->syncStatus == "needs_metadata");
  // The same bag again finds that part, however the number is punctuated.
  const auto mouserAgain = resolveScanCode(store, mouserBag);
  assert(mouserAgain.matched && !mouserAgain.created && mouserAgain.itemId == mouserCreated.itemId);
  assert(store.items().size() == itemsBeforeMouser + 1);

  const auto machineResolution = resolveScanCode(store, "0002");
  assert(machineResolution.matched);
  assert(!machineResolution.created);
  assert(machineResolution.itemId == "res-0603-10k");

  const auto rejected = resolveScanCode(store, "Inventatory:R-0002");
  assert(!rejected.matched);
  assert(rejected.message == "Unknown Inventatory ID");

  const auto unknownMachine = resolveScanCode(store, "9999");
  assert(!unknownMachine.matched);
  assert(unknownMachine.message == "Unknown machine code");

  // A bag of a part the store holds matches that part, by its DigiKey number.
  const auto matchedBag = resolveScanCode(store, digiKeyBagCode("311-10.0KHRCT-ND", "RC0603FR-0710KL"));
  assert(matchedBag.matched && !matchedBag.created);
  assert(matchedBag.itemId == "res-0603-10k");

  // A bag of a part not in the store creates one part.
  const auto created = resolveScanCode(store, digiKeyBagCode("311-22KHRCT-ND", "RC0603FR-0722KL"));
  assert(created.matched && created.created);
  assert(store.findById(created.itemId) != nullptr);
  const auto sizeAfterCreate = store.items().size();

  // Codes from no supported vendor never create a part, however they look.
  for (const char* generic : {"new-digikey-code", "te", "SMD", "datasheet", "products",
                              "HTTPS://www.digikey.com/en/products/detail/te-connectivity/12345/"}) {
    const auto refused = resolveScanCode(store, generic);
    assert(!refused.matched && !refused.created);
    assert(refused.message == refusedMessage);
  }
  assert(store.items().size() == sizeAfterCreate);
}

void testInventoryIdentifierAssignment() {
  vector<InventoryItem> items;
  InventoryItem resistor;
  resistor.id = "resistor-1";
  resistor.partName = "1k resistor";
  resistor.category = "Resistors";
  resistor.quantity = 10;
  resistor.lastUpdated = 1710000000;
  items.push_back(resistor);

  InventoryItem capacitor;
  capacitor.id = "capacitor-1";
  capacitor.partName = "10uF capacitor";
  capacitor.category = "Capacitors";
  capacitor.inventatoryId = "Inventatory:C-00127";
  capacitor.machineCode = "0002";
  capacitor.lastUpdated = 1710001000;
  items.push_back(capacitor);

  InventoryItem diode;
  diode.id = "diode-1";
  diode.partName = "Schottky diode";
  diode.category = "Diodes";
  diode.lastUpdated = 1710002000;
  items.push_back(diode);

  ensureInventoryIdentifiers(items);
  assert(isInventatoryId(items[0].inventatoryId));
  assert(items[0].inventatoryId.find("Inventatory:R-") == 0);
  assert(items[0].createdAt != 0);
  assert(items[1].inventatoryId == "Inventatory:C-00127");
  assert(items[0].machineCode == "0001");
  assert(items[1].machineCode == "0002");
  assert(items[2].machineCode == "0003");
  assert(buildVisibleInventatoryId(items[1]) == "C-0002");
}

void testDuplicateMachineCodesAreReassigned() {
  vector<InventoryItem> items;
  InventoryItem first;
  first.id = "dup-1";
  first.category = "Diodes";
  first.machineCode = "0002";
  first.lastUpdated = 1710003000;
  items.push_back(first);

  InventoryItem second;
  second.id = "dup-2";
  second.category = "Diodes";
  second.machineCode = "0002";
  second.lastUpdated = 1710004000;
  items.push_back(second);

  ensureInventoryIdentifiers(items);
  // The first holder keeps its code, so its printed label stays valid; only the duplicate changes.
  assert(items[0].machineCode == "0002");
  assert(items[1].machineCode != "0002" && !items[1].machineCode.empty());
  const auto settled = items;
  ensureInventoryIdentifiers(items);
  assert(items[0].machineCode == settled[0].machineCode);
  assert(items[1].machineCode == settled[1].machineCode);
}

void testDuplicateInventatoryIdsGetFreshIds() {
  // A duplicate Inventatory ID must not block saving; the later part gets a fresh ID.
  vector<InventoryItem> items;
  for (const char* id : {"dup-id-1", "dup-id-2", "dup-id-3"}) {
    InventoryItem item;
    item.id = id;
    item.category = "Resistors";
    item.inventatoryId = "Inventatory:R-00005";
    item.lastUpdated = 1710005000;
    items.push_back(item);
  }
  items[2].inventatoryId = "inventatory:r-00005";  // same ID, different case
  ensureInventoryIdentifiers(items);
  assert(items[0].inventatoryId == "Inventatory:R-00005");
  assert(items[1].inventatoryId != items[0].inventatoryId);
  assert(items[2].inventatoryId != items[0].inventatoryId);
  assert(items[1].inventatoryId != items[2].inventatoryId);
  assert(isInventatoryId(items[1].inventatoryId) && isInventatoryId(items[2].inventatoryId));
  assert(validateInventoryIdentifiers(items, {}));
}

// One Storage field: rack slots, organizer slots, named places, AUTO and blank.
void testStorageGridFillsThenScrolls() {
  const auto request = [](int letters, int numbers, int width, int height, vector<pair<int, int>> focus, int scroll = 0) {
    StorageGridRequest value;
    value.letters = letters;
    value.numbers = numbers;
    value.width = width;
    value.height = height;
    value.focus = move(focus);
    value.scroll = scroll;
    return value;
  };
  // A 5x5 rack on a 100x30 terminal keeps its three-line, seven-column cells.
  auto fit = fitStorageGrid(request(5, 5, 39, 21, {{0, 0}}));
  assert(fit.cellHeight == 3 && fit.cellWidth == 7 && !fit.windowed());
  // 5 rows x 7 columns on a tall screen: the rows share the whole height, so no more than a divider's worth
  // of lines is left under the grid.
  fit = fitStorageGrid(request(7, 5, 120, 41, {{0, 0}}));
  assert(!fit.windowed() && fit.numberCount == 5 && fit.cellHeight == 7 && 41 - fit.usedHeight() < fit.numberCount);
  // 7 rows on a 100x30 terminal do not fit at three lines each: they scroll between two bars around the cursor.
  fit = fitStorageGrid(request(5, 7, 39, 21, {{2, 6}}));
  assert(fit.scrollBars && fit.numberCount == 5 && fit.rowsAbove() == 2 && fit.rowsBelow() == 0);
  assert(fit.usedHeight() <= 21 && fit.cellHeight == 3);
  // 10 letters do not fit at 100 columns: readable columns around the cursor, letters marked as hidden.
  fit = fitStorageGrid(request(10, 4, 39, 21, {{9, 0}}));
  assert(fit.letterCount == 4 && fit.letterStart == 6 && fit.hiddenLeft() && !fit.hiddenRight());
  // Every pick of a stop stays on the map when the rows fit.
  fit = fitStorageGrid(request(5, 7, 39, 31, {{0, 0}, {2, 3}, {4, 6}}));
  assert(fit.hiddenFocus.empty() && !fit.scrollBars);
  // Picks too far apart: the first stays in view and the others are reported, never silently dropped.
  fit = fitStorageGrid(request(10, 10, 39, 21, {{0, 0}, {0, 9}}));
  assert(fit.numberStart == 0 && fit.hiddenFocus.size() == 1 && fit.hiddenFocus.front().second == 9);
  // Scrolling by hand moves the window and stops at the last row.
  fit = fitStorageGrid(request(10, 10, 39, 21, {{0, 0}, {0, 9}}, 99));
  assert(fit.rowsBelow() == 0 && fit.hiddenFocus.size() == 1 && fit.hiddenFocus.front().second == 0);
  // An empty grid has nothing to draw.
  fit = fitStorageGrid(request(0, 5, 39, 21, {}));
  assert(fit.letterCount == 0 && fit.numberCount == 0);
}

void testStorageFieldResolvesSlotsPlacesAndOrganizers() {
  InventoryStore store;
  InventatoryRack rack;
  rack.id = "storage-rack";
  rack.code = "R1";
  rack.componentType = "Resistors";
  store.racks().push_back(rack);

  string error;
  assert(!createOrganizer(store, "R7", 3, 4, error));
  assert(error.find("racks") != string::npos);
  assert(!createOrganizer(store, "Red case", 0, 4, error));
  assert(!createOrganizer(store, "Red case", 3, 11, error));
  assert(!createOrganizer(store, "Red case", 11, 3, error));
  assert(createOrganizer(store, "Red case", 3, 8, error));
  assert(!createOrganizer(store, "red CASE", 2, 2, error));
  assert(error.find("already exists") != string::npos);
  const auto& organizer = store.racks().back();
  assert(isOrganizer(organizer));
  assert(!isOrganizer(store.racks().front()));
  assert(storageGridRows(organizer) == 3 && storageGridColumns(organizer) == 8);
  assert(storageHasSlot(organizer, "C8"));
  assert(!storageHasSlot(organizer, "D1"));
  assert(!storageHasSlot(store.racks().front(), "A6"));

  InventoryItem strings;
  strings.id = "storage-strings";
  strings.partName = "Guitar strings 10-46";
  strings.location = "Guitar shelf";
  store.items().push_back(strings);
  InventoryItem inbox;
  inbox.id = "storage-inbox";
  inbox.partName = "Scanned part";
  inbox.location = "Scan Inbox";
  store.items().push_back(inbox);

  InventoryItem part;
  part.id = "storage-part";
  part.partName = "M3 washers";
  StorageChoice choice;

  // A storage name alone takes the first free slot; a slot after a dash is checked.
  assert(resolveStorageInput(store, part, "red case", choice, error));
  assert(choice.kind == StorageChoice::Kind::Slot && choice.display == "Red case-A1" && choice.pickedFreeSlot);
  applyStorageChoice(part, choice);
  store.items().push_back(part);
  assert(storageLocation(store.items().back(), store.racks()) == "Red case-A1");
  assert(part.rackAssignment == RackAssignmentMode::Manual);

  InventoryItem nuts;
  nuts.id = "storage-nuts";
  assert(resolveStorageInput(store, nuts, "Red case", choice, error));
  assert(choice.display == "Red case-A2");
  assert(!resolveStorageInput(store, nuts, "Red case-a1", choice, error));
  assert(error.find("already holds") != string::npos);
  assert(!resolveStorageInput(store, nuts, "Red case-D1", choice, error));
  assert(error.find("no slot D1") != string::npos);
  assert(resolveStorageInput(store, nuts, "Red case-c8", choice, error));
  assert(choice.display == "Red case-C8" && !choice.pickedFreeSlot);
  // The part being edited never blocks its own slot.
  assert(resolveStorageInput(store, store.items().back(), "Red case", choice, error));
  assert(choice.display == "Red case-A1" && !choice.pickedFreeSlot);
  assert(resolveStorageInput(store, nuts, "R1-B2", choice, error));
  assert(choice.display == "R1-B2");
  assert(!resolveStorageInput(store, nuts, "R9-A1", choice, error));
  assert(error.find("does not exist") != string::npos);
  // A space works like the dash, and a rack slot may be written together with its rack.
  assert(resolveStorageInput(store, nuts, "R1 B3", choice, error) && choice.display == "R1-B3");
  assert(resolveStorageInput(store, nuts, "r1b4", choice, error) && choice.display == "R1-B4");
  assert(resolveStorageInput(store, nuts, "Red case c7", choice, error) && choice.display == "Red case-C7");
  assert(!resolveStorageInput(store, nuts, "R10 A2", choice, error));
  assert(error == "Rack R10 does not exist");
  assert(!resolveStorageInput(store, nuts, "r10a2", choice, error));
  assert(error == "Rack R10 does not exist");
  string name;
  string slot;
  assert(splitTrailingSlot("Tray2 a2", name, slot) && name == "Tray2" && slot == "A2");
  assert(splitTrailingSlot("Blue box-C10", name, slot) && name == "Blue box" && slot == "C10");
  assert(!splitTrailingSlot("Drawer 2", name, slot));
  assert(!splitTrailingSlot("A2", name, slot));
  // A place whose last word is not a slot of an existing storage stays a place.
  assert(resolveStorageInput(store, nuts, "Drawer 2", choice, error) && choice.kind == StorageChoice::Kind::Place);

  // Any other text is a place; an existing one keeps its spelling.
  assert(resolveStorageInput(store, nuts, "guitar SHELF", choice, error));
  assert(choice.kind == StorageChoice::Kind::Place && choice.place == "Guitar shelf" && !choice.newPlace);
  assert(resolveStorageInput(store, nuts, "  Drawer 2 ", choice, error));
  assert(choice.place == "Drawer 2" && choice.newPlace);
  applyStorageChoice(nuts, choice);
  assert(nuts.location == "Drawer 2" && nuts.rackId.empty() && nuts.rackAssignment == RackAssignmentMode::Unassigned);
  assert(storageLocation(nuts, store.racks()) == "Drawer 2");

  assert(resolveStorageInput(store, nuts, "auto", choice, error));
  applyStorageChoice(nuts, choice);
  assert(nuts.rackAssignment == RackAssignmentMode::Automatic && nuts.location.empty());
  assert(resolveStorageInput(store, nuts, "", choice, error));
  applyStorageChoice(nuts, choice);
  assert(nuts.rackAssignment == RackAssignmentMode::Unassigned && storageLocation(nuts, store.racks()).empty());

  // Inboxes are not places to offer; organizers come first.
  assert(storageLocation(store.items()[1], store.racks()).empty());
  const auto all = storageSuggestions(store, "", 10);
  assert((all == vector<string>{"Red case", "Guitar shelf", "R1"}));
  assert((storageSuggestions(store, "shelf", 10) == vector<string>{"Guitar shelf"}));
  const auto free = freeStorageSlots(store, "red case", nullptr, 3);
  assert((free == vector<string>{"A2", "A3", "A4"}));

  // An organizer given a part type is filled before the numbered racks; one without stays manual.
  store.racks().back().componentType = "Resistors";
  InventoryItem resistor;
  resistor.id = "storage-resistor";
  resistor.partName = "10k";
  resistor.category = "Resistors";
  resistor.parameters = {{"Package", "0603"}};
  store.items().push_back(resistor);
  reconcileRackAssignment(store, store.items().back());
  assert(storageLocation(store.items().back(), store.racks()) == "Red case-A2");

  // Sizes are typed as on screen: rows (numbers) x columns (letters).
  int letters = 0;
  int numbers = 0;
  assert(parseOrganizerSize("4x6", letters, numbers) && letters == 6 && numbers == 4);
  assert(parseOrganizerSize(" 10 X 10 ", letters, numbers) && letters == 10 && numbers == 10);
  assert(!parseOrganizerSize("4x11", letters, numbers));
  assert(!parseOrganizerSize("11x4", letters, numbers));
  assert(!parseOrganizerSize("0x6", letters, numbers));
  assert(!parseOrganizerSize("4by6", letters, numbers));
  assert(!parseOrganizerSize("x6", letters, numbers));

  // Hand-added parts with no vendor are complete once named, and never "unsynced".
  InventoryItem manual;
  manual.partName = "Guitar strings";
  manual.syncStatus = "needs_metadata";
  assert(!manual.hasMissingMetadata());
  assert(!needsVendorSync(manual));
  manual.partName.clear();
  assert(manual.hasMissingMetadata());
}

void testRackAssignmentAndSlots() {
  InventoryStore rackStore;
  for (int index = 0; index < 26; ++index) {
    InventoryItem resistor;
    resistor.id = "rack-resistor-" + to_string(index);
    resistor.partName = to_string(index) + "k resistor";
    resistor.category = "Resistors";
    resistor.parameters = {{"Package", "0603"}};
    rackStore.items().push_back(resistor);
  }
  assert(reconcileRackAssignments(rackStore));
  assert(rackStore.racks().size() == 2);
  assert(rackStore.racks()[0].code == "R1");
  assert(rackLocation(rackStore.items()[0], rackStore.racks()) == "R1-A1");
  assert(rackLocation(rackStore.items()[24], rackStore.racks()) == "R1-E5");
  assert(rackLocation(rackStore.items()[25], rackStore.racks()) == "R2-A1");

  InventoryItem capacitor;
  capacitor.id = "rack-capacitor";
  capacitor.partName = "1uF capacitor";
  capacitor.category = "Capacitors";
  capacitor.parameters = {{"Package", "0805"}};
  rackStore.items().push_back(capacitor);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackStore.racks().size() == 3);
  assert(rackLocation(rackStore.items().back(), rackStore.racks()) == "R3-A1");
  assert(rackOccupiedSlotCount(rackStore, rackStore.racks()[0]) == 25);
  assert(rackOccupiedSlotCount(rackStore, rackStore.racks()[1]) == 1);
  assert(itemAtRackSlot(rackStore, rackStore.racks()[0].id, "A1") == &rackStore.items()[0]);
  assert(itemAtRackSlot(rackStore, rackStore.racks()[0].id, "E5") == &rackStore.items()[24]);
  assert(itemAtRackSlot(rackStore, rackStore.racks()[0].id, "B5") == &rackStore.items()[9]);
  assert(itemAtRackSlot(rackStore, rackStore.racks()[1].id, "E5") == nullptr);
  assert(rackSlotLabel(0, 0) == "A1");
  assert(rackSlotLabel(4, 4) == "E5");
  assert(rackSlotLabel(5, 0) == "F1");  // organizers go past E5
  assert(rackSlotLabel(9, 9) == "J10");
  assert(rackSlotLabel(10, 0).empty());
  assert(rackSlotLabel(0, 10).empty());

  string moveError;
  assert(!moveItemToRackSlot(rackStore, rackStore.items()[0], rackStore.racks()[0], "A2", moveError));
  assert(moveError.find("occupied") != string::npos);
  assert(moveItemToRackSlot(rackStore, rackStore.items()[0], rackStore.racks()[1], "E5", moveError));
  assert(rackStore.items()[0].rackAssignment == RackAssignmentMode::Manual);
  assert(rackLocation(rackStore.items()[0], rackStore.racks()) == "R2-E5");
  assert(itemAtRackSlot(rackStore, rackStore.racks()[1].id, "E5") == &rackStore.items()[0]);
  assert(rackOccupiedSlotCount(rackStore, rackStore.racks()[0]) == 24);
  assert(rackOccupiedSlotCount(rackStore, rackStore.racks()[1]) == 2);
  assert(unassignItemFromRack(rackStore.items()[0]));
  reconcileRackAssignment(rackStore, rackStore.items()[0]);
  assert(rackStore.items()[0].rackAssignment == RackAssignmentMode::Unassigned);
  assert(rackLocation(rackStore.items()[0], rackStore.racks()).empty());
  restoreAutomaticRackAssignment(rackStore, rackStore.items()[0]);
  assert(rackStore.items()[0].rackAssignment == RackAssignmentMode::Manual);
  assert(rackLocation(rackStore.items()[0], rackStore.racks()) == "R1-A1");
  rackStore.items()[0].category = "Capacitors";
  reconcileRackAssignment(rackStore, rackStore.items()[0]);
  assert(rackLocation(rackStore.items()[0], rackStore.racks()) == "R1-A1");

  InventoryItem module;
  module.id = "rack-module";
  module.partName = "ESP32-S3 Module";
  module.category = "MCUs";
  module.parameters = {{"Package", "Module"}};
  rackStore.items().push_back(module);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackStore.items().back().rackAssignment == RackAssignmentMode::Unassigned);
  assert(rackLocation(rackStore.items().back(), rackStore.racks()).empty());

  InventoryItem radialCapacitor;
  radialCapacitor.id = "rack-radial-capacitor";
  radialCapacitor.partName = "Aluminum electrolytic capacitor";
  radialCapacitor.category = "Capacitors";
  radialCapacitor.parameters = {{"Package / Case", "Radial, Can"}, {"Mounting Type", "Through Hole"}};
  rackStore.items().push_back(radialCapacitor);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackStore.items().back().rackAssignment == RackAssignmentMode::Unassigned);
  assert(rackLocation(rackStore.items().back(), rackStore.racks()).empty());

  InventoryItem powerMosfet;
  powerMosfet.id = "rack-power-mosfet";
  powerMosfet.partName = "Power MOSFET";
  powerMosfet.category = "MOSFETs";
  powerMosfet.parameters = {{"Package / Case", "TO-263-3, D2PAK"}};
  rackStore.items().push_back(powerMosfet);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackStore.items().back().rackAssignment == RackAssignmentMode::Manual);
  assert(rackStore.racks().size() == 4);
  assert(rackStore.racks()[3].componentType == "Transistors");
  assert(rackLocation(rackStore.items().back(), rackStore.racks()) == "R4-A1");

  InventoryItem compactMosfet;
  compactMosfet.id = "rack-compact-mosfet";
  compactMosfet.partName = "Small MOSFET";
  compactMosfet.category = "MOSFETs";
  compactMosfet.parameters = {{"Package / Case", "SOT-23"}};
  rackStore.items().push_back(compactMosfet);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackLocation(rackStore.items().back(), rackStore.racks()) == "R4-A2");

  {
    InventoryStore autoStore;
    InventoryItem buckIc;
    buckIc.id = "rack-buck-ic";
    buckIc.partName = "Buck converter";
    buckIc.category = "Integrated Circuits";
    buckIc.notes = "Integrated circuit with diode clamp.";
    buckIc.parameters = {{"Package / Case", "QFN-16"}, {"Function", "DC-DC converter"}};
    autoStore.items().push_back(buckIc);
    reconcileRackAssignment(autoStore, autoStore.items().back());
    assert(autoStore.racks().size() == 1);
    assert(autoStore.racks()[0].componentType == "Integrated Circuits");
    assert(rackLocation(autoStore.items().back(), autoStore.racks()) == "R1-A1");
  }

  {
    InventoryStore autoStore;
    InventoryItem fuse;
    fuse.id = "rack-fuse";
    fuse.partName = "Resettable fuse";
    fuse.category = "Fuses";
    fuse.parameters = {{"Package / Case", "1206"}};
    autoStore.items().push_back(fuse);
    reconcileRackAssignment(autoStore, autoStore.items().back());
    assert(autoStore.racks().size() == 1);
    assert(autoStore.racks()[0].componentType == "Fuses");
    assert(rackLocation(autoStore.items().back(), autoStore.racks()) == "R1-A1");
  }

  {
    InventoryStore autoStore;
    InventoryItem connector;
    connector.id = "rack-connector";
    connector.partName = "Board connector";
    connector.category = "Connectors";
    connector.parameters = {{"Package / Case", "Through Hole"}};
    autoStore.items().push_back(connector);
    reconcileRackAssignment(autoStore, autoStore.items().back());
    assert(autoStore.racks().size() == 1);
    assert(autoStore.racks()[0].componentType == "Connectors");
    assert(rackLocation(autoStore.items().back(), autoStore.racks()) == "R1-A1");
  }

  {
    InventoryStore normalizedStore;
    InventatoryRack normalizedRack;
    normalizedRack.id = "normalized-rack";
    normalizedRack.code = "R9";
    normalizedRack.componentType = "integrated-circuits";
    normalizedStore.racks().push_back(normalizedRack);
    InventoryItem normalizedIc;
    normalizedIc.id = "normalized-ic";
    normalizedIc.partName = "Buck regulator";
    normalizedIc.category = "Integrated Circuits";
    normalizedIc.parameters = {{"Package / Case", "QFN-16"}};
    normalizedStore.items().push_back(normalizedIc);
    reconcileRackAssignment(normalizedStore, normalizedStore.items().back());
    assert(normalizedStore.racks().size() == 1);
    assert(rackLocation(normalizedStore.items().back(), normalizedStore.racks()) == "R9-A1");
  }

  string error;
  auto& manuallyPlaced = rackStore.items()[26];
  assert(setManualRackLocation(rackStore, manuallyPlaced, "R2-E5", error));
  assert(manuallyPlaced.rackAssignment == RackAssignmentMode::Manual);
  assert(rackLocation(manuallyPlaced, rackStore.racks()) == "R2-E5");
  manuallyPlaced.category = "Integrated Circuits";
  manuallyPlaced.parameters = {{"Package", "QFN-16"}};
  reconcileRackAssignment(rackStore, manuallyPlaced);
  assert(rackLocation(manuallyPlaced, rackStore.racks()) == "R2-E5");

  assert(!setManualRackLocation(rackStore, manuallyPlaced, "R2-A1", error));
  assert(error.find("occupied") != string::npos);
  assert(!setManualRackLocation(rackStore, manuallyPlaced, "R99-A1", error));
  assert(error.find("does not exist") != string::npos);
  assert(!setManualRackLocation(rackStore, manuallyPlaced, "R2-Z9", error));
  assert(error.find("does not contain slot Z9") != string::npos);
  assert(!setManualRackLocation(rackStore, manuallyPlaced, "R2-9Z", error));
  assert(error.find("letter and a number") != string::npos);

  assert(setManualRackLocation(rackStore, manuallyPlaced, "", error));
  reconcileRackAssignment(rackStore, manuallyPlaced);
  assert(manuallyPlaced.rackAssignment == RackAssignmentMode::Unassigned);
  assert(rackLocation(manuallyPlaced, rackStore.racks()).empty());
  assert(setManualRackLocation(rackStore, manuallyPlaced, "AUTO", error));
  reconcileRackAssignment(rackStore, manuallyPlaced);
  assert(manuallyPlaced.rackAssignment == RackAssignmentMode::Manual);
  assert(!rackLocation(manuallyPlaced, rackStore.racks()).empty());
  const auto automaticLocation = rackLocation(manuallyPlaced, rackStore.racks());
  assert(matchesQuery(manuallyPlaced, "rack:" + automaticLocation, rackStore.racks()));
  assert(matchesQuery(manuallyPlaced, automaticLocation, rackStore.racks()));
  const auto stockFields = stockPreviewFields(manuallyPlaced, automaticLocation);
  assert(!stockFields.empty());
  assert(stockFields.front().label == "Inventatory rack: ");
  assert(stockFields.front().value == automaticLocation);
  bool foundAtAGlance = false;
  for (const auto& field : stockFields) {
    if (field.label == "At a glance: ") {
      foundAtAGlance = true;
      assert(!field.value.empty());
    }
  }
  assert(foundAtAGlance);
  const auto coreFields = detailCoreFields(manuallyPlaced, automaticLocation);
  assert(!coreFields.empty());
  assert(coreFields.front().value == automaticLocation);

  const auto tempPath = testTempRoot() / "inventatory-rack-roundtrip.db";
  assert(rackStore.save(tempPath));
  InventoryStore loadedRackStore;
  assert(loadedRackStore.load(tempPath));
  assert(loadedRackStore.racks().size() == rackStore.racks().size());
  const auto* loadedCapacitor = loadedRackStore.findById("rack-capacitor");
  assert(loadedCapacitor != nullptr);
  assert(!rackLocation(*loadedCapacitor, loadedRackStore.racks()).empty());
  filesystem::remove(tempPath);
}

void testBulkRackAllocationStaysFast() {
  // A large batch must allocate quickly and still fill racks in order, one slot per part.
  InventoryStore bulkStore;
  constexpr int kBulkParts = 2000;
  for (int index = 0; index < kBulkParts; ++index) {
    InventoryItem resistor;
    resistor.id = "bulk-resistor-" + to_string(index);
    resistor.partName = to_string(index) + "k resistor";
    resistor.category = "Resistors";
    resistor.parameters = {{"Package", "0603"}};
    bulkStore.items().push_back(resistor);
  }
  const auto bulkStarted = chrono::steady_clock::now();
  assert(reconcileRackAssignments(bulkStore));
  const auto bulkElapsed = chrono::steady_clock::now() - bulkStarted;
  assert(bulkElapsed < chrono::seconds(10));
  assert(bulkStore.racks().size() == static_cast<size_t>(kBulkParts / 25));
  set<string> bulkSlots;
  for (int index = 0; index < kBulkParts; ++index) {
    const auto& placed = bulkStore.items()[static_cast<size_t>(index)];
    assert(placed.rackAssignment == RackAssignmentMode::Manual);
    assert(placed.rackId == bulkStore.racks()[static_cast<size_t>(index / 25)].id);
    assert(placed.rackSlot == rackSlotLabel((index % 25) / 5, index % 5));
    assert(bulkSlots.insert(placed.rackId + "/" + placed.rackSlot).second);
  }
  // A second pass changes nothing, and freeing a slot makes the next part reuse it.
  assert(!reconcileRackAssignments(bulkStore));
  const auto freedRack = bulkStore.items()[7].rackId;
  const auto freedSlot = bulkStore.items()[7].rackSlot;
  assert(unassignItemFromRack(bulkStore.items()[7]));
  InventoryItem late;
  late.id = "bulk-late";
  late.partName = "late resistor";
  late.category = "Resistors";
  late.parameters = {{"Package", "0603"}};
  bulkStore.items().push_back(late);
  assert(reconcileRackAssignments(bulkStore));
  assert(bulkStore.items().back().rackId == freedRack);
  assert(bulkStore.items().back().rackSlot == freedSlot);
}

void testScanPlaceholderStaysPendingForRacking() {
  // A placeholder with no category stays Automatic, so enrichment can rack it.
  // A deliberate Unassigned is left untouched.
  InventoryStore scanStore;
  InventatoryRack resistorRack;
  resistorRack.id = "rack-scan-resistors";
  resistorRack.code = "R1";
  resistorRack.componentType = "Resistors";
  scanStore.racks().push_back(resistorRack);

  const auto created = resolveScanCode(scanStore, digiKeyBagCode("311-10KHRCT-ND", "RC0603FR-0710KL"));
  assert(created.created);
  auto* placeholder = scanStore.findById(created.itemId);
  assert(placeholder != nullptr);
  reconcileRackAssignment(scanStore, *placeholder);
  assert(placeholder->rackAssignment == RackAssignmentMode::Automatic);
  assert(placeholder->rackId.empty());

  placeholder->category = "Resistors";
  placeholder->partName = "RES 10K OHM 1% 1/10W 0603";
  placeholder->parameters = {{"Package / Case", "0603 (1608 Metric)"}, {"Mounting Type", "Surface Mount"}};
  assert(reconcileRackAssignments(scanStore));
  assert(placeholder->rackAssignment == RackAssignmentMode::Manual);
  assert(rackLocation(*placeholder, scanStore.racks()) == "R1-A1");

  // The user opted out of racking for another placeholder: enrichment must not override it.
  const auto second = resolveScanCode(scanStore, digiKeyBagCode("311-22KHRCT-ND", "RC0603FR-0722KL"));
  auto* optedOut = scanStore.findById(second.itemId);
  assert(optedOut != nullptr);
  string unassignError;
  assert(setManualRackLocation(scanStore, *optedOut, "", unassignError));
  optedOut->category = "Resistors";
  optedOut->partName = "RES 22K OHM 1% 1/10W 0603";
  optedOut->parameters = {{"Package / Case", "0603 (1608 Metric)"}, {"Mounting Type", "Surface Mount"}};
  reconcileRackAssignments(scanStore);
  assert(optedOut->rackAssignment == RackAssignmentMode::Unassigned);
  assert(optedOut->rackId.empty());
}

void testItemSerializationRoundTrip() {
  InventoryItem item;
  item.id = "abc";
  item.partName = "Test Part";
  item.manufacturer = "Acme";
  item.category = "Test";
  item.quantity = 2;
  item.reorderThreshold = 1;
  item.location = "Bin 1";
  item.tags = {"alpha|beta", R"(path\\value)"};
  item.parameters = {{"Voltage=nominal", "5V; tolerance=1%"}, {"Package", R"(0805\\metric)"}};
  item.notes = "Roundtrip test";
  item.labelOverride = "Bench part";
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.providerProductNumber = "123-ND";
  item.vendorMetadata.manufacturerPartNumber = "SKU-1";
  item.vendorMetadata.categoryId = "capacitors";
  item.vendorMetadata.categoryPath = {"Passive Components", "Capacitors"};
  item.vendorMetadata.title = "CAP CER 1UF";
  item.vendorMetadata.detailedDescription = "Ceramic capacitor";
  item.vendorMetadata.parameters = {{"Capacitance", "1uF"}};
  item.vendorMetadata.productUrl = "https://example.com/vendor-product";
  item.vendorMetadata.locale = "en";
  item.digikeyPartNumber = "123";
  item.datasheetUrl = "https://example.com/datasheet";
  item.productUrl = "https://example.com/product";
  item.syncStatus = "synced";
  item.sku = "SKU-1";
  item.lastUpdated = 1710000000;
  item.machineCode = "0002";

  const auto line = serializeItem(item);
  InventoryItem restored;
  assert(deserializeItem(line, restored));
  assert(restored.partName == item.partName);
  assert(restored.parameters.size() == 2);
  assert(restored.tags.size() == 2);
  assert(restored.tags == item.tags);
  assert(restored.parameters[0].name == item.parameters[0].name);
  assert(restored.parameters[0].value == item.parameters[0].value);
  assert(restored.inventatoryId == item.inventatoryId);
  assert(restored.machineCode == item.machineCode);
  assert(restored.labelOverride == item.labelOverride);
  assert(restored.vendorMetadata.provider == item.vendorMetadata.provider);
  assert(restored.vendorMetadata.categoryPath == item.vendorMetadata.categoryPath);
  assert(restored.vendorMetadata.parameters.size() == 1);
  assert(restored.vendorMetadata.parameters.front().name == "Capacitance");
  assert(restored.vendorMetadata.parameters.front().value == "1uF");
}

void testIncompleteRackLoadIsNotWrittenBack() {
  // A failed rack read must keep the in-memory store and never write back the partial items.
  const auto databasePath = testTempRoot() / "inventatory-incomplete-load-test.db";
  error_code removeError;
  filesystem::remove(databasePath, removeError);

  InventoryStore persisted;
  persisted.items().push_back({"persisted-item", "Persisted item", "Acme", "Resistors", 7, 0, "", {}, {}, "", "", "", "", "synced", "", 0, "", 0, "", "", "", RackAssignmentMode::Automatic, "", {}, {}});
  assert(persisted.save(databasePath));

  {
    SqliteConnection connection;
    assert(openDatabase(databasePath, connection));
    assert(execSql(connection, "DROP TABLE inventatory_racks; CREATE TABLE inventatory_racks (id TEXT PRIMARY KEY)"));
  }

  InventoryStore retained;
  retained.items().push_back({"live-item", "Live item", "Acme", "Capacitors", 3, 0, "", {}, {}, "", "", "", "", "synced", "", 0, "", 0, "", "", "", RackAssignmentMode::Automatic, "", {}, {}});
  assert(!retained.load(databasePath));
  assert(retained.items().size() == 1);
  assert(retained.items().front().id == "live-item");

  {
    SqliteConnection verification;
    assert(openDatabase(databasePath, verification));
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(verification.db, "SELECT COUNT(*) FROM inventatory_items", -1, &statement.stmt,
                                  nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_int(statement.stmt, 0) == 1);
  }
  filesystem::remove(databasePath, removeError);
  assert(!removeError);
}

void testMachineCodeSqliteRoundTrip() {
  const auto tempPath = testTempRoot() / "inventatory-machine-code-roundtrip.db";
  InventoryStore store;
  InventoryItem item;
  item.id = "roundtrip-1";
  item.partName = "Roundtrip part";
  item.manufacturer = "Acme";
  item.category = "Diodes";
  item.quantity = 1;
  item.lastUpdated = 1710000000;
  item.machineCode = "0002";
  item.tags = {"lab|bench", R"(path\fixture)"};
  item.parameters = {{"Test=Point", "A;B=C"}};
  item.labelOverride = "Bench diode";
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.categoryPath = {"Diodes"};
  item.vendorMetadata.title = "General purpose diode";
  item.vendorMetadata.parameters = {{"Reverse Voltage", "40V"}};
  store.items().push_back(item);

  assert(store.save(tempPath));
  InventoryStore loaded;
  assert(loaded.load(tempPath));
  assert(!loaded.items().empty());
  assert(loaded.items().front().machineCode == "0002");
  assert(loaded.items().front().tags == item.tags);
  assert(loaded.items().front().parameters.size() == 1);
  assert(loaded.items().front().parameters.front().name == "Test=Point");
  assert(loaded.items().front().parameters.front().value == "A;B=C");
  assert(loaded.items().front().labelOverride == "Bench diode");
  assert(loaded.items().front().vendorMetadata.provider == "digikey");
  assert(loaded.items().front().vendorMetadata.categoryPath == vector<string>({"Diodes"}));
  assert(loaded.items().front().vendorMetadata.parameters.size() == 1);
  filesystem::remove(tempPath);
}

void testEmbeddedNulItemNameIsStoredIntact() {
  const auto tempPath = testTempRoot() / "inventatory-embedded-nul-name.db";
  filesystem::remove(tempPath);
  InventoryStore store;
  InventoryItem item;
  item.id = "nul-name-1";
  item.partName = string("abc\0def", 7);
  item.quantity = 1;
  item.lastUpdated = 1710000000;
  store.items().push_back(item);
  assert(store.save(tempPath));

  // The item reader stops at a NUL, so check the stored bytes directly with length() and hex().
  {
    // Close the connection before removing the file; Windows cannot delete an open file.
    SqliteConnection connection;
    assert(openDatabaseReadOnly(tempPath, connection));
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db,
                                  "SELECT length(CAST(part_name AS BLOB)), hex(part_name) "
                                  "FROM inventatory_items WHERE id = ?",
                                  -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().bind_text(statement.stmt, 1, "nul-name-1", -1, SQLITE_TRANSIENT) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_int64(statement.stmt, 0) == 7);
    assert(sqliteText(statement.stmt, 1) == "61626300646566");
  }
  filesystem::remove(tempPath);
}

void testMovementDiffBetweenStores() {
  InventoryStore before;
  InventoryItem existing;
  existing.id = "movement-existing";
  existing.partName = "Existing movement item";
  existing.quantity = 5;
  before.items().push_back(existing);
  InventoryItem removed;
  removed.id = "movement-removed";
  removed.partName = "Removed movement item";
  removed.quantity = 4;
  before.items().push_back(removed);

  InventoryStore after = before;
  after.items().front().partName = "Renamed movement item";
  after.items().front().quantity = 8;
  after.items().erase(after.items().begin() + 1);
  InventoryItem added;
  added.id = "movement-added";
  added.partName = "Added movement item";
  added.quantity = 2;
  after.items().push_back(added);

  const auto movements = inventoryMovementDiff(before, after, "import", "order-42", 1710000200);
  assert(movements.size() == 3);
  const auto findMovement = [&](const string& id) -> const InventoryMovement* {
    for (const auto& movement : movements) {
      if (movement.itemId == id) return &movement;
    }
    return nullptr;
  };
  const auto* changed = findMovement("movement-existing");
  assert(changed != nullptr);
  assert(changed->itemName == "Renamed movement item");
  assert(changed->quantityBefore == 5);
  assert(changed->delta == 3);
  assert(changed->quantityAfter == 8);
  assert(changed->source == "import");
  assert(changed->reference == "order-42");
  const auto* addedMovement = findMovement("movement-added");
  assert(addedMovement != nullptr);
  assert(addedMovement->quantityBefore == 0);
  assert(addedMovement->delta == 2);
  assert(addedMovement->quantityAfter == 2);
  const auto* removedMovement = findMovement("movement-removed");
  assert(removedMovement != nullptr);
  assert(removedMovement->quantityBefore == 4);
  assert(removedMovement->delta == -4);
  assert(removedMovement->quantityAfter == 0);

  InventoryStore metadataOnly = after;
  metadataOnly.items().front().notes = "metadata changed";
  assert(inventoryMovementDiff(after, metadataOnly, "manual").empty());

  const auto databasePath = testTempRoot() / "inventatory-stock-movements-test.db";
  error_code cleanupError;
  filesystem::remove(databasePath, cleanupError);
  assert(before.save(databasePath));
  assert(after.saveWithMovements(databasePath, movements));
  const auto loadedMovements = loadInventoryMovements(databasePath, 10);
  assert(loadedMovements.size() == 3);
  assert(loadedMovements.front().occurredAt == 1710000200);
  assert(loadInventoryMovements(databasePath, 2).size() == 2);
  filesystem::remove(databasePath, cleanupError);
}

void testDigiKeyCsvConflictLookup() {
  const string csv =
      "Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
      "111-AAA-ND,ABC-111,Acme,Part one,5\n"
      "222-BBB-ND,ABC-222,Acme,Part two,5\n"
      "333-CCC-ND,ABC-333,Acme,Part three,5\n";
  InventoryItem first;
  first.id = "first";
  first.digikeyPartNumber = "  111-aaa-nd ";
  InventoryItem duplicate;
  duplicate.id = "duplicate";
  duplicate.digikeyPartNumber = "111-AAA-ND";
  InventoryItem bySku;
  bySku.id = "by-sku";
  bySku.sku = " abc-222";
  InventoryItem blank;
  blank.id = "blank";

  const auto result = parseDigiKeyCsvText(csv, {blank, first, duplicate, bySku});
  assert(result.ok && result.candidates.size() == 3);
  // The first matching item in inventory order wins, ignoring case and surrounding spaces.
  assert(result.candidates[0].hasConflict && result.candidates[0].existingItemId == "first");
  assert(result.candidates[0].matchedField == "DigiKey part");
  assert(result.candidates[1].hasConflict && result.candidates[1].existingItemId == "by-sku");
  assert(result.candidates[1].matchedField == "Manufacturer part");
  // An item with empty codes never conflicts.
  assert(!result.candidates[2].hasConflict);
}

void testDigiKeyMetadataMergeKeepsKnownFields() {
  InventoryItem item;
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.providerProductNumber = "P1-ND";
  item.vendorMetadata.categoryPath = {"Passive", "Resistors"};
  item.vendorMetadata.title = "Old title";
  item.vendorMetadata.parameters = {{"Tolerance", "1%"}};

  DigiKeyProductDetails sparse;
  sparse.vendorMetadata.provider = "digikey";
  sparse.vendorMetadata.providerProductNumber = "P1-ND";
  sparse.vendorMetadata.categoryPath = {"Passive", "Resistors"};
  sparse.vendorMetadata.title = "Old title";
  sparse.vendorMetadata.parameters = {{"Tolerance", "1%"}};
  // Nothing differs, so nothing counts as changed.
  assert(!app_actions::mergeDigiKeyMetadata(item, sparse));

  // A later response that omits fields must not blank the stored ones.
  DigiKeyProductDetails omitting;
  omitting.vendorMetadata.title = "New title";
  assert(app_actions::mergeDigiKeyMetadata(item, omitting));
  assert(item.vendorMetadata.title == "New title");
  assert(item.vendorMetadata.providerProductNumber == "P1-ND");
  assert(item.vendorMetadata.categoryPath.size() == 2);
  assert(item.vendorMetadata.parameters.size() == 1);
}

void testDigiKeyMergeKeepsAnotherProviderIdentity() {
  // An item bound to another provider keeps its identity; a DigiKey response must not replace it.
  InventoryItem item;
  item.vendorMetadata.provider = "tme";
  item.vendorMetadata.providerProductNumber = "TME-SYMBOL-1";
  item.vendorMetadata.manufacturerPartNumber = "MPN-1";
  item.vendorMetadata.title = "TME title";
  item.vendorMetadata.categoryPath = {"Connectors"};

  DigiKeyProductDetails details;
  details.vendorMetadata.provider = "digikey";
  details.vendorMetadata.providerProductNumber = "P1-ND";
  details.vendorMetadata.manufacturerPartNumber = "MPN-2";
  details.vendorMetadata.title = "DigiKey title";
  details.vendorMetadata.categoryPath = {"Passive", "Resistors"};
  details.vendorMetadata.parameters = {{"Tolerance", "1%"}};
  // The DigiKey record is kept beside the TME identity, which is not changed.
  assert(app_actions::mergeDigiKeyMetadata(item, details));
  assert(item.vendorMetadata.provider == "tme");
  assert(item.vendorMetadata.providerProductNumber == "TME-SYMBOL-1");
  assert(item.vendorMetadata.manufacturerPartNumber == "MPN-1");
  assert(item.vendorMetadata.title == "TME title");
  assert(item.vendorMetadata.categoryPath.size() == 1);
  assert(item.vendorMetadata.parameters.empty());
  assert(item.vendorSources.size() == 1);
  assert(item.vendorSources.front().provider == "digikey");
  assert(item.vendorSources.front().providerProductNumber == "P1-ND");
  assert(item.vendorSources.front().title == "DigiKey title");
  assert(item.vendorSources.front().categoryPath.size() == 2);
  // The same response again changes nothing.
  assert(!app_actions::mergeDigiKeyMetadata(item, details));
  assert(item.vendorSources.size() == 1);

  // A provider comparison ignores case and surrounding spaces.
  InventoryItem spelledDifferently;
  spelledDifferently.vendorMetadata.provider = " DigiKey ";
  spelledDifferently.vendorMetadata.providerProductNumber = "P1-ND";
  DigiKeyProductDetails sameProvider;
  sameProvider.vendorMetadata.provider = "digikey";
  sameProvider.vendorMetadata.title = "DigiKey title";
  assert(app_actions::mergeDigiKeyMetadata(spelledDifferently, sameProvider));
  assert(spelledDifferently.vendorMetadata.title == "DigiKey title");

  // An unbound item takes the DigiKey identity.
  InventoryItem unbound;
  assert(app_actions::mergeDigiKeyMetadata(unbound, details));
  assert(unbound.vendorMetadata.provider == "digikey");
  assert(unbound.vendorMetadata.providerProductNumber == "P1-ND");
  assert(unbound.vendorMetadata.manufacturerPartNumber == "MPN-2");
  assert(unbound.vendorMetadata.parameters.size() == 1);
}

void testTmeEncodingPrimitives() {
  // The token request sends "token:secret" as HTTP Basic credentials.
  assert(tme_encoding::base64Encode("tok:sec") == "dG9rOnNlYw==");
  assert(tme_encoding::base64Encode(string("\x00\xff", 2)) == "AP8=");
  assert(tme_encoding::base64Encode("Ma") == "TWE=");
  // Percent-encoding: spaces become %20, and the brackets of symbols[] are escaped.
  assert(tme_encoding::percentEncode("a b/c~_.-") == "a%20b%2Fc~_.-");
  assert(tme_encoding::percentEncode("symbols[]") == "symbols%5B%5D");
}

void testTmeHttpErrorIsNotAnAnswer() {
  string error;
  assert(tmeHttpResponseUsable(200, "{}", &error));
  // A server error without a TME envelope is a failure, not an empty answer.
  assert(!tmeHttpResponseUsable(503, R"({"detail":"down"})", &error));
  assert(error == "TME returned an error (HTTP 503)");
  assert(!tmeHttpResponseUsable(502, "<html>Bad gateway</html>", &error));
  // TME names some request errors in its envelope; the envelope check reports those.
  assert(tmeHttpResponseUsable(400, R"({"status":"E_INPUT_PARAMS_VALIDATION_ERROR"})", &error));
}

void testTmeResponseParsing() {
  // The v2 envelope is { status, message, error_data, data }, with products in data.elements.
  // The field names follow the v2 sample; a live response confirms them.
  vector<TmeProductDetails> products;
  string error;
  const string found =
      R"({"status":"OK","message":"","error_data":[],"data":{"elements":[{"symbol":"1N4148-TP",)"
      R"("manufacturer":{"id":271,"name":"Vishay"},"manufacturer_symbols":["1N4148","1N4148-TP"],)"
      R"("description":"Diode switching","category":{"id":42,"name":"Diodes"}}]}})";
  assert(parseTmeProductResponse(found, products, &error));
  assert(products.size() == 1);
  assert(products.front().vendorMetadata.provider == "tme");
  assert(products.front().vendorMetadata.providerProductNumber == "1N4148-TP");
  assert(products.front().vendorMetadata.manufacturerPartNumber == "1N4148");
  assert(products.front().manufacturerPartNumbers.size() == 2);
  assert(products.front().manufacturerName == "Vishay");
  assert(products.front().productDescription == "Diode switching");
  // Classified under the DigiKey family; TME's own category stays in the vendor category path.
  assert(products.front().categoryName == "Discrete Semiconductor Products");
  assert(products.front().vendorMetadata.categoryPath == vector<string>{"Discrete Semiconductor Products"});
  assert(products.front().vendorMetadata.categoryId == "42");

  // The status is optional, and a list without one is read the same way.
  assert(parseTmeProductResponse(R"({"data":{"elements":[{"symbol":"1N4148-TP"}]}})", products, &error));
  assert(products.size() == 1);
  // A successful answer with no products is not an error.
  assert(parseTmeProductResponse(R"({"status":"OK","data":{"elements":[]}})", products, &error));
  assert(products.empty());
  // A status other than OK fails with its message. Authorization statuses are recognised.
  assert(!parseTmeProductResponse(R"({"status":"E_AUTHORIZATION_FAILED","message":"Access denied.","data":[]})",
                                  products, &error));
  assert(error.find("E_AUTHORIZATION_FAILED") != string::npos);
  assert(isTmeAuthorizationStatus("E_AUTHORIZATION_FAILED"));
  assert(isTmeAuthorizationStatus("FORBIDDEN"));
  assert(!isTmeAuthorizationStatus("E_SYMBOL_NOT_FOUND"));
  // Data without a product list, and a body that is not JSON, both fail.
  assert(!parseTmeProductResponse(R"({"status":"OK","data":{}})", products, &error));
  assert(!parseTmeProductResponse(R"({"status":"OK"})", products, &error));
  assert(!parseTmeProductResponse(R"([1,2])", products, &error));
  assert(!parseTmeProductResponse("<html>403</html>", products, &error));
  // Records without a symbol fail and name their fields, so a layout change shows at once.
  assert(!parseTmeProductResponse(R"({"status":"OK","data":{"elements":[{"Producer":"X"}]}})", products, &error));
  assert(error.find("Producer") != string::npos);
  // A product search nests its records one level down, under data.products.
  assert(parseTmeProductResponse(R"({"status":"OK","data":{"products":{"elements":[{"symbol":"S1","manufacturer_symbols":["MPN1"]}]}}})",
                                 products, &error));
  assert(products.size() == 1 && products.front().vendorMetadata.providerProductNumber == "S1");
  assert(products.front().vendorMetadata.manufacturerPartNumber == "MPN1");
  // The availability flags read as words, and a part that cannot be ordered is marked so.
  assert(parseTmeProductResponse(
      R"({"status":"OK","data":{"elements":[{"symbol":"X1","product_status":["NOT_IN_OFFER","HARDLY_AVAILABLE"]}]}})",
      products, &error));
  assert(products.size() == 1 && !products.front().orderable);
  assert(products.front().productStatus == "Not in offer; Hardly available");
  assert(parseTmeProductResponse(R"({"status":"OK","data":{"elements":[{"symbol":"X2","product_status":[]}]}})",
                                 products, &error));
  assert(products.front().orderable && products.front().productStatus.empty());
}

void testTmeLookupIdentityRules() {
  TmeProductDetails product;
  product.vendorMetadata.manufacturerPartNumber = " 1N4148 ";
  assert(tmePartNumberMatches("1n4148", product));
  assert(tmePartNumberMatches(" 1N4148", product));
  // Containment is not a match: a short part number must not select a longer product.
  assert(!tmePartNumberMatches("1N414", product));
  assert(!tmePartNumberMatches("1N4148X", product));
  assert(!tmePartNumberMatches("", product));
  // A product that lists several manufacturer part numbers matches on any of them.
  TmeProductDetails listed;
  listed.vendorMetadata.manufacturerPartNumber = "LM358N";
  listed.manufacturerPartNumbers = {"LM358N", "LM358"};
  assert(tmePartNumberMatches("lm358", listed));
  assert(!tmePartNumberMatches("LM35", listed));
}

void testTmeMergeKeepsSelectedIdentity() {
  TmeProductDetails tme;
  tme.vendorMetadata.provider = "tme";
  tme.vendorMetadata.providerProductNumber = "1N4148-TP";
  tme.vendorMetadata.manufacturerPartNumber = "1N4148";
  tme.vendorMetadata.title = "Diode switching";
  tme.vendorMetadata.categoryPath = {"Diodes"};
  tme.vendorMetadata.parameters = {{"Package", "DO-35"}};
  tme.manufacturerName = "Vishay";
  tme.productDescription = "Diode switching";

  // An unbound item takes TME as its selected source and fills the empty name and manufacturer.
  InventoryItem item;
  item.sku = "1N4148";
  assert(app_actions::mergeTmeMetadata(item, tme));
  assert(item.vendorMetadata.provider == "tme");
  assert(item.vendorMetadata.providerProductNumber == "1N4148-TP");
  assert(item.partName == "DIODE SWITCHING");
  assert(item.manufacturer == "Vishay");
  assert(item.vendorSources.empty());
  // The same product again changes nothing.
  assert(!app_actions::mergeTmeMetadata(item, tme));

  // An item bound to DigiKey keeps DigiKey as its selected source and keeps TME beside it.
  InventoryItem digiKeyItem;
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "1N4148-ND";
  assert(app_actions::mergeTmeMetadata(digiKeyItem, tme));
  assert(digiKeyItem.vendorMetadata.provider == "digikey");
  assert(digiKeyItem.vendorMetadata.providerProductNumber == "1N4148-ND");
  assert(digiKeyItem.vendorSources.size() == 1);
  assert(digiKeyItem.vendorSources.front().provider == "tme");
  assert(digiKeyItem.vendorSources.front().providerProductNumber == "1N4148-TP");

  // A record without a symbol is neither applied nor stored.
  TmeProductDetails unnamed;
  unnamed.vendorMetadata.provider = "tme";
  assert(!app_actions::mergeTmeMetadata(item, unnamed));
  assert(!app_actions::mergeTmeMetadata(digiKeyItem, unnamed));
  assert(digiKeyItem.vendorSources.size() == 1);

  // Only a part that came from TME is looked up at TME: by its symbol.
  assert(app_actions::tmeRefreshIdentifier(item).isSymbol);
  assert(app_actions::tmeRefreshIdentifier(item).value == "1N4148-TP");
  // A DigiKey part is never looked up at TME, even with a TME record beside it.
  assert(app_actions::tmeRefreshIdentifier(digiKeyItem).value.empty());
  InventoryItem byPartNumber;
  byPartNumber.sku = "1N4148-ND";
  byPartNumber.vendorMetadata.provider = "digikey";
  byPartNumber.vendorMetadata.providerProductNumber = "1N4148-ND";
  byPartNumber.vendorMetadata.manufacturerPartNumber = " 1N4148 ";
  assert(app_actions::tmeRefreshIdentifier(byPartNumber).value.empty());
  // A TME part without a symbol searches by its manufacturer part number, trimmed.
  InventoryItem tmeByPartNumber;
  tmeByPartNumber.vendorMetadata.provider = "tme";
  tmeByPartNumber.vendorMetadata.manufacturerPartNumber = " 1N4148 ";
  const auto searchedByPartNumber = app_actions::tmeRefreshIdentifier(tmeByPartNumber);
  assert(!searchedByPartNumber.isSymbol && searchedByPartNumber.value == "1N4148");
  // A part with no recorded origin is not looked up at TME at all, even when it has a SKU.
  InventoryItem bySku;
  bySku.sku = " LM358 ";
  assert(app_actions::tmeRefreshIdentifier(bySku).value.empty());
  InventoryItem nothing;
  assert(app_actions::tmeRefreshIdentifier(nothing).value.empty());
}

void testTmeSourceChangeIsRecorded() {
  // A TME record beside a DigiKey part is a recorded change that validates and survives a reload.
  const auto path = testTempRoot() / "inventatory-tme-source-history-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore store;
  InventoryItem item;
  item.id = "tme-source-item";
  item.partName = "CAP CER 0.47UF 10V X5R 0603";
  item.manufacturer = "Walsin";
  item.category = "Capacitors";
  item.quantity = 3;
  item.sku = "1292-1646-1-ND";
  item.digikeyPartNumber = "1292-1646-1-ND";
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.providerProductNumber = "1292-1646-1-ND";
  item.lastUpdated = 1710000000;
  item.createdAt = 1710000000;
  store.items().push_back(item);
  assert(ensureInventoryCommitHistory(path, store));
  assert(store.save(path));

  // The TME refresh of this part adds the TME record beside the DigiKey one.
  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "0603X474K100CT";
  details.vendorMetadata.manufacturerPartNumber = "0603X474K100CT";
  details.productDescription = "MLCC SMD capacitor 0.47uF";
  details.categoryName = "MLCC SMD capacitors";
  InventoryStore refreshed = store;
  assert(app_actions::mergeTmeMetadata(refreshed.items().front(), details));
  assert(refreshed.items().front().vendorSources.size() == 1);

  InventoryCommitDraft refreshDraft;
  refreshDraft.source = "tme";
  refreshDraft.message = "TME refresh batch";
  InventoryCommit refreshCommit;
  assert(refreshed.saveWithCommit(path, store, refreshDraft, {}, nullptr, &refreshCommit));
  assert(!refreshCommit.id.empty());
  assert(refreshCommit.changedItemCount == 1);

  InventoryStore reloaded;
  assert(reloaded.load(path));
  assert(reloaded.items().size() == 1);
  assert(reloaded.items().front().vendorSources.size() == 1);
  assert(reloaded.items().front().vendorSources.front().provider == "tme");
  assert(reloaded.items().front().vendorSources.front().providerProductNumber == "0603X474K100CT");
  assert(reloaded.items().front().vendorMetadata.provider == "digikey");
  filesystem::remove(path, cleanupError);
}

void testTmeLabelScan() {
  // QR text of a TME bag label, as the scanner forwards it.
  const string payload =
      "QTY:5 PN:0ZCM0010FF2G PO:00000000/1 MFR:BELFUSE MPN:0ZCM0010FF2G CoO:TW RoHS "
      "https://www.tme.eu/details/0ZCM0010FF2G";
  const auto label = parseTmeLabelPayload(payload);
  assert(label.has_value());
  assert(label->symbol == "0ZCM0010FF2G");
  assert(label->manufacturerPartNumber == "0ZCM0010FF2G");
  assert(label->manufacturer == "BELFUSE");
  assert(label->orderNumber == "00000000/1");
  assert(label->productUrl == "https://www.tme.eu/details/0ZCM0010FF2G");
  assert(label->quantity == 5);

  // DigiKey codes and other text are not TME labels.
  assert(!parseTmeLabelPayload("10-ECA-1CM101ICT-ND").has_value());
  assert(!parseTmeLabelPayload("1P100539846390003").has_value());
  assert(!parseTmeLabelPayload("PN:0ZCM0010FF2G").has_value());
  assert(!parseTmeLabelPayload("QTY:x PN:0ZCM0010FF2G MPN:0ZCM0010FF2G").has_value());
  assert(!parseTmeLabelPayload("PN:0ZCM;DROP MPN:0ZCM").has_value());

  // A manufacturer part number may carry a '*' (CONNFLY DS1023-1*40S21). A TME symbol may not.
  const auto asterisk = parseTmeLabelPayload("QTY:2 PN:ZL262-40SG MFR:CONNFLY MPN:DS1023-1*40S21 RoHS");
  assert(asterisk.has_value());
  assert(asterisk->symbol == "ZL262-40SG");
  assert(asterisk->manufacturerPartNumber == "DS1023-1*40S21");
  assert(!parseTmeLabelPayload("PN:ZL262*40SG MPN:DS1023").has_value());
  assert(!parseTmeLabelPayload("PN:ZL262-40SG MPN:DS*1023;DROP").has_value());

  // The first scan creates one placeholder that carries the TME symbol; a second scan matches it.
  InventoryStore store;
  const auto created = resolveScanCode(store, payload);
  assert(created.matched && created.created);
  assert(store.items().size() == 1);
  auto* placeholder = store.findById(created.itemId);
  assert(placeholder != nullptr);
  assert(placeholder->vendorMetadata.provider == "tme");
  assert(placeholder->vendorMetadata.providerProductNumber == "0ZCM0010FF2G");
  assert(placeholder->partName == "Scanned TME Item");
  assert(tmeProductSymbol(*placeholder) == "0ZCM0010FF2G");
  const auto again = resolveScanCode(store, payload);
  assert(again.matched && !again.created && again.itemId == created.itemId);
  assert(store.items().size() == 1);

  // The TME record replaces the placeholder name, and the item stays bound to TME.
  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "0ZCM0010FF2G";
  details.vendorMetadata.manufacturerPartNumber = "0ZCM0010FF2G";
  details.productDescription = "Fuse: polymer PTC; 100mA; SMD 0603";
  details.manufacturerName = "BEL FUSE";
  assert(app_actions::mergeTmeMetadata(*placeholder, details));
  assert(placeholder->partName == "FUSE POLYMER PTC 100MA SMD 0603");
  assert(placeholder->manufacturer == "BEL FUSE");
  assert(placeholder->vendorMetadata.provider == "tme");
  assert(placeholder->syncStatus == "synced");
}

void testTmeDescriptionBecomesAReadableName() {
  assert(tmeListName("Connector: pin strips; socket; female; data; PIN: 40; THT; straight") ==
         "CONNECTOR PIN STRIPS SOCKET FEMALE DATA PIN 40 THT STRAIGHT");
  assert(tmeListName("Capacitor: ceramic; MLCC; 100nF; 16V; X7R; \xC2\xB1""10%; SMD; 0603") ==
         "CAPACITOR CERAMIC MLCC 100NF 16V X7R \xC2\xB1""10% SMD 0603");
  // A ratio keeps its colon, and an empty description stays empty.
  assert(tmeListName("  Ratio 1:1;; ;Pitch: 2.54mm ") == "RATIO 1:1 PITCH 2.54MM");
  assert(tmeListName(" ; : ").empty());

  // A connector with a pin count reads as a phrase; without one, or for other parts, the list form stays.
  const vector<Parameter> pitch = {{"Pins", "40"}, {"Pitch", "2.54 mm"}};
  assert(tmeReadableName("Connector: pin strips; socket; female; data; PIN: 40; THT; straight", pitch) ==
         "Female 40 Pin Connector 2.54mm");
  assert(tmeReadableName("Connector: pin header; male; PIN: 6; THT", {}) == "Male 6 Pin Connector");
  assert(tmeReadableName("Connector: wire-board; PIN: 2x20", pitch) == "CONNECTOR WIRE-BOARD PIN 2X20");
  assert(tmeReadableName("Diode: switching; SMD", pitch) == "DIODE SWITCHING SMD");

  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "ZL262-40SG";
  details.productDescription = "Connector: pin strips; socket; female; data; PIN: 40; THT; straight";
  details.vendorMetadata.title = details.productDescription;
  details.parameters = pitch;

  // A new part from a TME record is named in list form.
  InventoryItem fresh;
  fresh.partName = "Scanned TME Item";
  assert(app_actions::mergeTmeMetadata(fresh, details));
  assert(fresh.partName == "Female 40 Pin Connector 2.54mm");

  // A part an earlier version named with the raw description is repaired by the next merge.
  InventoryItem stored;
  stored.partName = details.productDescription;
  stored.vendorMetadata = details.vendorMetadata;
  assert(app_actions::mergeTmeMetadata(stored, details));
  assert(stored.partName == "Female 40 Pin Connector 2.54mm");
  assert(!app_actions::mergeTmeMetadata(stored, details) || stored.partName == fresh.partName);

  // Loading repairs a stored raw name from the parameters it already has, with no TME request. The
  // parameters are in DigiKey's form there, so the pitch is "Pitch - Mating".
  InventoryItem loaded;
  loaded.partName = details.productDescription;
  loaded.vendorMetadata = details.vendorMetadata;
  loaded.parameters = {{"Number of Positions", "40"}, {"Pitch - Mating", "2.54mm"}};
  assert(app_actions::repairTmeName(loaded));
  assert(loaded.partName == "Female 40 Pin Connector 2.54mm");
  assert(!app_actions::repairTmeName(loaded));
  InventoryItem typed = loaded;
  typed.partName = "40 pin female header";
  assert(!app_actions::repairTmeName(typed));

  // A name the user chose is left alone, and so is a part bound to another supplier.
  InventoryItem named;
  named.partName = "40 pin female header";
  named.vendorMetadata = details.vendorMetadata;
  app_actions::mergeTmeMetadata(named, details);
  assert(named.partName == "40 pin female header");
  InventoryItem digikey;
  digikey.partName = details.productDescription;
  digikey.vendorMetadata.provider = "digikey";
  digikey.vendorMetadata.providerProductNumber = "X";
  app_actions::mergeTmeMetadata(digikey, details);
  assert(digikey.partName == details.productDescription);
}

void testDeviceItemNameFitsTheScanR1Screen() {
  // A TME title is too long for the Scan R1 screen, so the device gets the short label.
  InventoryItem tme;
  tme.id = "device-name-tme";
  tme.partName = "Connector: pin strips; socket; female; data; PIN: 40; THT; straight";
  tme.category = "Connectors, Interconnects";
  tme.manufacturer = "CONNFLY";
  tme.sku = "ZL262-40SG";
  tme.machineCode = "0095";
  tme.vendorMetadata.provider = "tme";
  tme.vendorMetadata.providerProductNumber = "ZL262-40SG";
  tme.vendorMetadata.manufacturerPartNumber = "DS1023-1*40S21";
  tme.vendorMetadata.categoryPath = {"Connectors, Interconnects"};
  tme.vendorMetadata.title = tme.partName;
  assert(deviceItemName(tme) == partShortDescription(tme));
  assert(deviceItemName(tme) == "Connector");

  // A name that fits the screen is sent unchanged.
  InventoryItem resistor;
  resistor.partName = "10k resistor";
  assert(deviceItemName(resistor) == "10k resistor");

  // The lookup for a stored long title sends the same short label.
  const auto path = testTempRoot() / "inventatory-device-item-name-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore store;
  store.items().push_back(tme);
  assert(store.save(path));
  const auto found = lookupDeviceItem(path, {"device-name-lookup-1", "ZL262-40SG"});
  assert(found.status == "found");
  assert(found.itemName == "Connector");
}

void testTmeScanEventCommitsAndLooksUp() {
  // The event a TME label scan sends, built from the symbol and manufacturer part number.
  const string code = "PN:ZL262-40SG MPN:DS1023-1*40S21";
  const auto path = testTempRoot() / "inventatory-tme-scan-event-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore persisted;
  ensureInventoryIdentifiers(persisted.items());
  assert(persisted.save(path));
  assert(ensureInventoryCommitHistory(path, persisted));

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "tme-scan-sync";
  request.deviceId = "device-a";
  request.events = {{"tme-scan-event-1", "inventory.receive", code, 5, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));

  const auto pending = loadPendingDeviceSyncEvents(path, 1);
  assert(pending.size() == 1);
  auto candidate = persisted;
  const auto resolution = resolveScanCode(candidate, pending.front().code);
  assert(resolution.matched && resolution.created);
  auto* item = candidate.findById(resolution.itemId);
  assert(item != nullptr);
  item->quantity += pending.front().value;
  DeviceSyncResult result;
  result.resultId = pending.front().eventId + "-result";
  result.eventId = pending.front().eventId;
  result.deviceId = pending.front().deviceId;
  result.status = "completed";
  result.itemName = item->partName;
  result.requestedDelta = pending.front().value;
  result.appliedDelta = pending.front().value;
  result.quantity = item->quantity;
  assert(completeDeviceSyncEvent(candidate, path, result, &persisted));

  InventoryStore reloaded;
  assert(reloaded.load(path));
  assert(reloaded.items().size() == 1);
  assert(reloaded.items()[0].sku == "ZL262-40SG");
  assert(reloaded.items()[0].quantity == 5);

  // The TME symbol finds the part once it exists; the manufacturer part number never did.
  const auto found = lookupDeviceItem(path, {"tme-lookup-1", "ZL262-40SG"});
  assert(found.status == "found");
  assert(!found.itemName.empty());

  // The lookup after the scan must save, because the device waits on it.
  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "ZL262-40SG";
  details.vendorMetadata.manufacturerPartNumber = "DS1023-1*40S21";
  details.manufacturerPartNumbers = {"DS1023-1*40S21"};
  details.manufacturerName = "CONNFLY";
  details.productDescription = "Connector: wire-board; pin header; 2.54mm";
  details.categoryName = "Connectors";
  details.productUrl = "https://www.tme.eu/details/ZL262-40SG";
  InventoryStore refreshed = reloaded;
  auto* placeholder = refreshed.findById(resolution.itemId);
  assert(placeholder != nullptr);
  assert(app_actions::mergeTmeMetadata(*placeholder, details));
  InventoryCommitDraft refreshDraft;
  refreshDraft.source = "tme";
  refreshDraft.reference = "TME refresh batch";
  refreshDraft.message = "TME refresh batch";
  assert(refreshed.saveWithCommit(path, reloaded, refreshDraft));
  InventoryStore afterRefresh;
  assert(afterRefresh.load(path));
  assert(afterRefresh.findById(resolution.itemId)->vendorMetadata.manufacturerPartNumber == "DS1023-1*40S21");
}

void testTmeDetailParsing() {
  // Real v2 responses for one capacitor, pinning how its records are read.
  const string parameters = R"JSON({"status":"OK","data":{"elements":[{"symbol":"0603X474K100CT","parameters":{"elements":[{"id":2,"name":"Manufacturer","values":[{"id":851,"value":"WALSIN"}]},{"id":115,"name":"Type of capacitor","values":[{"id":1437230,"value":"ceramic"}]},{"id":2650,"name":"Kind of capacitor","values":[{"id":1437413,"value":"MLCC"}]},{"id":118,"name":"Capacitance","values":[{"id":1437945,"value":"0.47\u00b5F"}]},{"id":120,"name":"Operating voltage","values":[{"id":1437419,"value":"10V"}]},{"id":116,"name":"Dielectric","values":[{"id":1437420,"value":"X5R"}]},{"id":39,"name":"Tolerance","values":[{"id":1819340,"value":"\u00b110%"}]},{"id":10,"name":"Mounting","values":[{"id":1436750,"value":"SMD"}]},{"id":2932,"name":"Case - inch","values":[{"id":1620227,"value":"0603"}]},{"id":2931,"name":"Case - mm","values":[{"id":1620228,"value":"1608"}]},{"id":32,"name":"Operating temperature","values":[{"id":1819360,"value":"-55...85\u00b0C"}]}]}}]}})JSON";
  const string files = R"JSON({"status":"OK","data":{"elements":[{"symbol":"0603X474K100CT","assets":{"primary_photo":{"prime":"\/\/ce8dc832c.cloudimg.io\/v7\/_cdn_\/AA\/F2\/B0\/00\/1\/733098_1.jpg?width=640&height=480&wat=1&wat_url=_tme-wrk_%2Ftme_new_render3d.png&wat_scale=100p&ci_sign=b581469a721118f8ca2768a949685b3548c66ba5","thumbnail":"\/\/ce8dc832c.cloudimg.io\/v7\/_cdn_\/AA\/F2\/B0\/00\/1\/733098_1.jpg?width=100&height=75&q=75&ci_sign=96eb51ef4a890459099c72c0e3754a4dadab8db2","high_resolution":"\/\/ce8dc832c.cloudimg.io\/v7\/_cdn_\/AA\/F2\/B0\/00\/1\/733098_1.jpg?width=1440&height=1080&wat=1&wat_url=_tme-wrk_%2Ftme_new_render3d.png&wat_scale=100p&ci_sign=6b8918ce4ccc9b6896f24b9aae305914453ee8eb"},"additional":{"elements":[]},"presentation":{"elements":[]}},"documents":{"elements":[{"url":"\/\/www.tme.eu\/Document\/e45476bf270793f696988c4e93ce1237\/ASC_General_Purpose.pdf","type":"DTE","size":1198234,"file_name":"ASC_General_Purpose.pdf","language":"EN"}]},"parameter_images":{"elements":[]}}]}})JSON";
  const string data = R"JSON({"status":"OK","data":{"elements":[{"stock_quantity":0,"symbol":"0603X474K100CT","unit":{"id":"ST","short_name":"pcs","singular_translation":"Piece","plural_translation":null},"prices":{"elements":[{"amount":4000,"price":0.00638,"special":false}],"tax":{"type":"VAT","rate":23.0},"currency":"EUR","type":"GROSS"},"deliveries":null}]}})JSON";

  TmeProductDetails product;
  product.vendorMetadata.provider = "tme";
  product.vendorMetadata.providerProductNumber = "0603X474K100CT";
  string error;
  assert(parseTmeParameterResponse(parameters, "0603X474K100CT", product, &error));
  const auto parameterValue = [&](const string& name) {
    for (const auto& parameter : product.parameters) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(parameterValue("Mounting Type") == "SMD");
  const auto tolerance = parameterValue("Tolerance");
  assert(tolerance.size() >= 3 && tolerance.compare(tolerance.size() - 3, 3, "10%") == 0);
  assert(parameterValue("Dielectric") == "X5R");
  assert(parameterValue("Operating Voltage") == "10V");
  assert(parameterValue("Package / Case") == "0603 (1608 Metric)");
  assert(product.packageName == "0603 (1608 Metric)");
  // The manufacturer comes from the product record; case sizes fold into the package.
  assert(parameterValue("Manufacturer").empty());
  assert(parameterValue("Case - inch").empty());
  assert(parameterValue("Case - mm").empty());
  assert(product.vendorMetadata.parameters.size() == product.parameters.size());

  // The datasheet is the DTE-type PDF, as a full URL.
  assert(parseTmeDocumentResponse(files, "0603X474K100CT", product, &error));
  assert(product.datasheetUrl ==
         "https://www.tme.eu/Document/e45476bf270793f696988c4e93ce1237/ASC_General_Purpose.pdf");

  // Stock is the quantity on hand, and the price is the lowest quantity break.
  assert(parseTmeStockAndPriceResponse(data, "0603X474K100CT", product, &error));
  assert(product.quantityAvailable == "0");
  assert(product.unitPrice == "0.00638 EUR from 4000 pcs");

  // A detail record for another symbol is never used for this product.
  TmeProductDetails other;
  assert(parseTmeParameterResponse(parameters, "NOT-THIS-ONE", other, &error));
  assert(other.parameters.empty());
  assert(parseTmeDocumentResponse(files, "NOT-THIS-ONE", other, &error));
  assert(other.datasheetUrl.empty());
  assert(parseTmeStockAndPriceResponse(data, "NOT-THIS-ONE", other, &error));
  assert(other.unitPrice.empty());

  // A rejected request is an error, and a body that is not JSON is an error.
  TmeProductDetails rejected;
  assert(!parseTmeParameterResponse(R"({"status":"E_AUTHORIZATION_FAILED","message":"Access denied.","data":[]})",
                                    "0603X474K100CT", rejected, &error));
  assert(error.find("E_AUTHORIZATION_FAILED") != string::npos);
  assert(!parseTmeDocumentResponse("<html>403</html>", "0603X474K100CT", rejected, &error));
}

// Shaped like live TME v2 answers: the minimum and multiple come with the product, gross prices
// with the VAT rate come with stock. Symbols and amounts are synthetic.
void testTmeOfferParsing() {
  const string found =
      R"({"status":"OK","data":{"elements":[{"symbol":"SYN-OPA-0200","manufacturer_symbols":["SYN-OPA-0200"],)"
      R"("manufacturer":{"id":77,"name":"SYNTHETIC PARTS"},"description":"IC: operational amplifier; SO8",)"
      R"("multiples":5,"minimal_amount":10,"packing":{"elements":[{"id":"RL1","amount":2500}]}}]}})";
  vector<TmeProductDetails> products;
  string error;
  assert(parseTmeProductResponse(found, products, &error));
  assert(products.size() == 1);
  auto product = products.front();
  assert(product.minimumOrder == 10 && product.multiple == 5);

  const auto data = [](const string& prices) {
    return R"({"status":"OK","data":{"elements":[{"stock_quantity":3783,"symbol":"SYN-OPA-0200",)"
           R"("unit":{"id":"ST","short_name":"pcs"},"prices":)" +
           prices + R"(,"deliveries":null}]}})";
  };
  // Gross prices become net with the rate TME sent: 0.2202 at 23 percent is 0.179024.
  const auto gross = data(R"({"elements":[{"amount":5,"price":0.1808,"special":false},)"
                          R"({"amount":1,"price":0.2202,"special":false},{"amount":2500,"price":0.1058,"special":false}],)"
                          R"("tax":{"type":"VAT","rate":23.0},"currency":"EUR","type":"GROSS"})");
  assert(parseTmeStockAndPriceResponse(gross, "SYN-OPA-0200", product, &error));
  assert(product.offer.has_value());
  const auto& offer = *product.offer;
  assert(offer.provider == "tme" && offer.sku == "SYN-OPA-0200" && offer.currency == "EUR");
  assert(offer.manufacturer == "SYNTHETIC PARTS" && offer.manufacturerPartNumber == "SYN-OPA-0200");
  assert(offer.breaks.size() == 3);
  assert(offer.breaks[0].quantity == 1 && offer.breaks[0].unitMicros == 179024);
  assert(offer.breaks[1].quantity == 5 && offer.breaks[1].unitMicros == 146992);
  assert(offer.breaks[2].quantity == 2500 && offer.breaks[2].unitMicros == 86016);
  assert(offer.stock == 3783ULL && offer.minimumOrder == 10 && offer.multiple == 5);
  // The label price stays as TME printed it.
  assert(product.unitPrice == "0.2202 EUR");

  // Net prices are kept as they are.
  auto net = product;
  assert(parseTmeStockAndPriceResponse(
      data(R"({"elements":[{"amount":1,"price":0.17}],"currency":"PLN","type":"NET"})"), "SYN-OPA-0200", net, &error));
  assert(net.offer.has_value() && net.offer->currency == "PLN" && net.offer->breaks.front().unitMicros == 170000);

  // Gross without a rate, an unknown type, an unreadable price or a bad currency: no offer.
  for (const char* prices :
       {R"({"elements":[{"amount":1,"price":0.2}],"currency":"EUR","type":"GROSS"})",
        R"({"elements":[{"amount":1,"price":0.2}],"tax":{"rate":23},"currency":"EUR","type":"OTHER"})",
        R"({"elements":[{"amount":1,"price":0.2},{"amount":5,"price":"n/a"}],"currency":"EUR","type":"NET"})",
        R"({"elements":[{"amount":1,"price":0.2}],"currency":"euro","type":"NET"})"}) {
    auto rejected = product;
    assert(parseTmeStockAndPriceResponse(data(prices), "SYN-OPA-0200", rejected, &error));
    assert(!rejected.offer.has_value());
  }
}

void testTmeMergeFillsEnrichment() {
  // The record the TME product lookup assembles for a capacitor.
  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "0603X474K100CT";
  details.vendorMetadata.manufacturerPartNumber = "0603X474K100CT";
  details.vendorMetadata.categoryId = "42";
  details.vendorMetadata.categoryPath = {"MLCC SMD capacitors"};
  details.vendorMetadata.productUrl = "https://www.tme.eu/details/0603X474K100CT";
  details.productDescription = "MLCC SMD capacitor 0.47uF";
  details.manufacturerName = "WALSIN";
  details.categoryName = "MLCC SMD capacitors";
  details.parameters = {{"Mounting Type", "SMD"}, {"Capacitance", "0.47uF"}, {"Package / Case", "0603 (1608 Metric)"}};
  details.vendorMetadata.parameters = details.parameters;
  details.packageName = "0603 (1608 Metric)";
  details.productUrl = "https://www.tme.eu/details/0603X474K100CT";
  details.datasheetUrl = "https://www.tme.eu/Document/e45/ASC.pdf";
  details.quantityAvailable = "0";
  details.unitPrice = "0.00638 EUR from 4000 pcs";
  details.productStatus = "Hardly available";

  // A part scanned from a TME label starts as a placeholder that carries only its symbol.
  InventoryItem item;
  item.partName = "Scanned TME Item";
  item.manufacturer = "Unknown";
  item.category = "Unsorted";
  item.vendorMetadata.provider = "tme";
  item.vendorMetadata.providerProductNumber = "0603X474K100CT";
  assert(app_actions::mergeTmeMetadata(item, details));
  assert(item.partName == "MLCC SMD CAPACITOR 0.47UF");
  assert(item.manufacturer == "WALSIN");
  assert(item.category == "MLCC SMD capacitors");
  assert(item.sku == "0603X474K100CT");
  assert(item.productUrl == "https://www.tme.eu/details/0603X474K100CT");
  assert(item.datasheetUrl == "https://www.tme.eu/Document/e45/ASC.pdf");
  assert(item.vendorMetadata.categoryId == "42");
  assert(item.vendorMetadata.productUrl == "https://www.tme.eu/details/0603X474K100CT");
  assert(item.vendorMetadata.categoryPath == details.vendorMetadata.categoryPath);
  assert(item.vendorMetadata.parameters.size() == 3);
  const auto valueOf = [](const InventoryItem& part, const string& name) {
    for (const auto& parameter : part.parameters) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(valueOf(item, "Mounting Type") == "SMD");
  // "Package" updates the matching "Package / Case" entry, so the package is stored once.
  assert(valueOf(item, "Package / Case") == "0603 (1608 Metric)");
  assert(item.parameters.size() == 6);
  assert(valueOf(item, "Quantity Available") == "0");
  assert(valueOf(item, "Unit Price") == "0.00638 EUR from 4000 pcs");
  assert(valueOf(item, "Product Status") == "Hardly available");
  assert(item.syncStatus == "synced");
  // The same record again changes nothing.
  assert(!app_actions::mergeTmeMetadata(item, details));
  // The item is complete with a vendor number, a category, a datasheet and a product page.
  assert(!item.hasMissingMetadata());

  // A DigiKey-bound part keeps its data; the TME record is kept beside it.
  InventoryItem digiKeyItem;
  digiKeyItem.partName = "CAP CER 0.47UF 10V X5R 0603";
  digiKeyItem.category = "Multilayer Ceramic Capacitors (MLCC) - SMD/SMT";
  digiKeyItem.sku = "1276-1337-1-ND";
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "1276-1337-1-ND";
  digiKeyItem.parameters = {{"Capacitance", "0.47uF"}};
  assert(app_actions::mergeTmeMetadata(digiKeyItem, details));
  assert(digiKeyItem.category == "Multilayer Ceramic Capacitors (MLCC) - SMD/SMT");
  assert(digiKeyItem.sku == "1276-1337-1-ND");
  assert(digiKeyItem.productUrl.empty());
  assert(digiKeyItem.parameters.size() == 1);
  assert(digiKeyItem.vendorSources.size() == 1);
  assert(digiKeyItem.vendorSources.front().provider == "tme");
  assert(digiKeyItem.vendorSources.front().providerProductNumber == "0603X474K100CT");
  assert(tmeProductSymbol(digiKeyItem) == "0603X474K100CT");

  // Completeness counts a TME symbol the same way as a DigiKey number.
  InventoryItem bare;
  bare.partName = "Part";
  bare.manufacturer = "Maker";
  bare.category = "Category";
  bare.datasheetUrl = "https://example.invalid/sheet.pdf";
  bare.productUrl = "https://example.invalid/part";
  bare.vendorMetadata.provider = "tme";
  assert(bare.hasMissingMetadata());
  bare.vendorMetadata.providerProductNumber = "0603X474K100CT";
  assert(!bare.hasMissingMetadata());
}

void testTmeItemsAutoPlaceInRacks() {
  // A TME part is racked by the type its category and parameters give.
  InventoryStore store;
  InventatoryRack capacitors;
  capacitors.id = "tme-capacitors";
  capacitors.code = "R2";
  capacitors.componentType = "Capacitors";
  capacitors.rows = 5;
  capacitors.columns = 5;
  store.racks().push_back(capacitors);
  InventatoryRack fuses;
  fuses.id = "tme-fuses";
  fuses.code = "R3";
  fuses.componentType = "Fuses";
  fuses.rows = 5;
  fuses.columns = 5;
  store.racks().push_back(fuses);

  TmeProductDetails capacitor;
  capacitor.vendorMetadata.provider = "tme";
  capacitor.vendorMetadata.providerProductNumber = "0603X474K100CT";
  capacitor.vendorMetadata.manufacturerPartNumber = "0603X474K100CT";
  capacitor.productDescription = "MLCC SMD capacitor 0.47uF";
  capacitor.manufacturerName = "WALSIN";
  capacitor.categoryName = "MLCC SMD capacitors";
  capacitor.parameters = {{"Mounting Type", "SMD"}, {"Capacitance", "0.47uF"}, {"Tolerance", "10%"},
                          {"Operating Voltage", "10V"}, {"Dielectric", "X5R"}, {"Package / Case", "0603 (1608 Metric)"}};
  capacitor.packageName = "0603 (1608 Metric)";
  InventoryItem cap;
  cap.id = "tme-cap";
  cap.partName = "Scanned TME Item";
  cap.manufacturer = "Unknown";
  cap.category = "Unsorted";
  cap.quantity = 5;
  cap.location = "Scan Inbox";
  app_actions::mergeTmeMetadata(cap, capacitor);
  store.items().push_back(cap);
  assert(reconcileRackAssignment(store, store.items().back()));
  assert(store.items().back().rackId == capacitors.id);
  assert(!store.items().back().rackSlot.empty());

  TmeProductDetails fuse;
  fuse.vendorMetadata.provider = "tme";
  fuse.vendorMetadata.providerProductNumber = "0ZCM0010FF2G";
  fuse.vendorMetadata.manufacturerPartNumber = "0ZCM0010FF2G";
  fuse.productDescription = "Fuse: PTC polymer; SMD; 100mA; Imax: 40A; 0ZCM; 0603";
  fuse.manufacturerName = "BEL FUSE";
  fuse.categoryName = "SMD Polymer Fuses";
  fuse.parameters = {{"Mounting Type", "SMD"}, {"Current rating", "100mA"}, {"Package / Case", "0603"}};
  fuse.packageName = "0603";
  InventoryItem fusePart;
  fusePart.id = "tme-fuse";
  fusePart.partName = "Scanned TME Item";
  fusePart.manufacturer = "Unknown";
  fusePart.category = "Unsorted";
  fusePart.quantity = 5;
  fusePart.location = "Scan Inbox";
  app_actions::mergeTmeMetadata(fusePart, fuse);
  store.items().push_back(fusePart);
  assert(reconcileRackAssignment(store, store.items().back()));
  assert(store.items().back().rackId == fuses.id);
}

void testTmeScannedPartLabelPlan() {
  // The label prints after the lookup merges the fuse record and places the part.
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  TmeProductDetails fuse;
  fuse.vendorMetadata.provider = "tme";
  fuse.vendorMetadata.providerProductNumber = "0ZCM0010FF2G";
  fuse.vendorMetadata.manufacturerPartNumber = "0ZCM0010FF2G";
  fuse.productDescription = "Fuse: PTC polymer; SMD; 100mA; Imax: 40A; 0ZCM; 0603";
  // The parser keeps the description as the vendor title, as for DigiKey.
  fuse.vendorMetadata.title = fuse.productDescription;
  fuse.manufacturerName = "BEL FUSE";
  fuse.categoryName = "SMD Polymer Fuses";
  fuse.parameters = {{"Type of fuse", "PTC polymer"}, {"Mounting Type", "SMD"}, {"Current rating", "0.1A"},
                     {"Maximum current", "40A"},       {"Max. voltage", "15V"},  {"Power", "0.5W"},
                     {"Package / Case", "0603"}};
  fuse.packageName = "0603";
  InventatoryRack fuses;
  fuses.id = "tme-fuses";
  fuses.code = "R3";
  fuses.componentType = "Fuses";
  fuses.rows = 5;
  fuses.columns = 5;
  InventoryStore store;
  store.racks().push_back(fuses);
  InventoryItem part;
  part.id = "tme-scanned-fuse";
  part.partName = "Scanned TME Item";
  part.manufacturer = "Unknown";
  part.category = "Unsorted";
  part.quantity = 5;
  part.location = "Scan Inbox";
  part.inventatoryId = "Inventatory:TME-0ZCM0010FF2G";
  part.machineCode = "0100";
  store.items().push_back(part);
  assert(service.buildLabelPlan(store.items().back()).categoryHeader == "Unsorted");

  assert(app_actions::mergeTmeMetadata(store.items().back(), fuse));
  assert(reconcileRackAssignment(store, store.items().back()));
  const auto& merged = store.items().back();
  const auto placed = rackLocation(merged, store.racks());
  assert(!placed.empty());
  const auto plan = service.buildLabelPlan(merged, placed);
  assert(plan.categoryHeader == "SMD Polymer Fuses");
  // The part number is the printed name; the description is too long for the label.
  assert(plan.mainValue == "0ZCM0010FF2G");
  assert(!plan.mainIsMeasuredValue);
  assert(plan.manufacturerLine == "BEL FUSE");
  assert(plan.packageLine == "0603");
  assert(plan.inventatoryId == "Inventatory:TME-0ZCM0010FF2G");
  assert(plan.barcodeHint == "0100");
  assert(plan.rackCode == "R3");
  assert(!plan.rackCell.empty());
  // The rating and the limits fill the four tiles, as the DigiKey tiles do for a fuse.
  assert(plan.parameters.size() == 4);
  assert(plan.parameters[0].caption == "RATED CURRENT" && plan.parameters[0].value == "100mA");
  assert(plan.parameters[1].caption == "MAX VOLTAGE" && plan.parameters[1].value == "15V");
  assert(plan.parameters[2].caption == "MAX CURRENT" && plan.parameters[2].value == "40A");
  assert(plan.parameters[3].caption == "POWER" && plan.parameters[3].value == "500mW");

  // A typed name prints as is; a supplier's description is replaced by the part number.
  InventoryItem connector;
  connector.id = "connector";
  connector.partName = "CONN HEADER 10POS 2.54MM";
  connector.category = "Connectors";
  connector.quantity = 1;
  connector.vendorMetadata.title = "CONN HEADER 10POS 2.54MM";
  connector.vendorMetadata.manufacturerPartNumber = "B10B-PH-K-S";
  assert(service.buildLabelPlan(connector).mainValue == "B10B-PH-K-S");
  connector.partName = "Panel header";
  assert(service.buildLabelPlan(connector).mainValue == "Panel header");
}

namespace {

// One part as both vendors list it, read from tests/fixtures/tme-digikey-parity.tsv.
struct TmeDigiKeyParityPart {
  std::string mpn;
  TmeProductDetails tme;
  DigiKeyProductDetails digikey;
};

// A check that TME cannot meet for a part, with the reason it is accepted.
struct TmeDigiKeyParityExemption {
  std::string mpn;
  std::string check;
  std::string reason;
};

std::vector<TmeDigiKeyParityPart> readTmeDigiKeyParityFixture(std::vector<TmeDigiKeyParityExemption>& exemptions) {
  const auto path = filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / "tme-digikey-parity.tsv";
  std::ifstream input(path);
  assert(input.good());
  std::vector<TmeDigiKeyParityPart> parts;
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::vector<std::string> fields;
    std::string field;
    std::istringstream stream(line);
    while (std::getline(stream, field, '\t')) fields.push_back(field);
    const auto value = [&](size_t index) { return index < fields.size() ? fields[index] : std::string(); };
    const auto key = value(0);
    if (key == "exempt") {
      exemptions.push_back({value(1), value(2), value(3)});
      continue;
    }
    if (key == "part") {
      parts.push_back({value(1), {}, {}});
      continue;
    }
    assert(!parts.empty());
    auto& part = parts.back();
    auto& tme = part.tme;
    auto& dk = part.digikey;
    if (key == "tme.symbol") {
      tme.vendorMetadata.provider = "tme";
      tme.vendorMetadata.providerProductNumber = value(1);
    } else if (key == "tme.mpn") {
      if (tme.manufacturerPartNumbers.empty()) tme.vendorMetadata.manufacturerPartNumber = value(1);
      tme.manufacturerPartNumbers.push_back(value(1));
    } else if (key == "tme.manufacturer") {
      tme.manufacturerName = value(1);
    } else if (key == "tme.description") {
      tme.productDescription = value(1);
      tme.vendorMetadata.title = value(1);
    } else if (key == "tme.category") {
      tme.categoryName = value(1);
    } else if (key == "tme.categoryId") {
      tme.vendorMetadata.categoryId = value(1);
    } else if (key == "tme.package") {
      tme.packageName = value(1);
    } else if (key == "tme.datasheet") {
      tme.datasheetUrl = value(1);
    } else if (key == "tme.url") {
      tme.productUrl = value(1);
      tme.vendorMetadata.productUrl = value(1);
    } else if (key == "tme.quantity") {
      tme.quantityAvailable = value(1);
    } else if (key == "tme.price") {
      tme.unitPrice = value(1);
    } else if (key == "tme.status") {
      tme.productStatus = value(1);
    } else if (key == "tme.orderable") {
      tme.orderable = value(1) == "1";
    } else if (key == "tme.param") {
      tme.parameters.push_back({value(1), value(2)});
    } else if (key == "dk.mpn") {
      dk.manufacturerPartNumber = value(1);
      dk.vendorMetadata.provider = "digikey";
      dk.vendorMetadata.manufacturerPartNumber = value(1);
    } else if (key == "dk.manufacturer") {
      dk.manufacturerName = value(1);
    } else if (key == "dk.category") {
      dk.categoryName = value(1);
    } else if (key == "dk.categoryId") {
      dk.vendorMetadata.categoryId = value(1);
    } else if (key == "dk.description") {
      dk.productDescription = value(1);
      dk.vendorMetadata.title = value(1);
    } else if (key == "dk.package") {
      dk.packageName = value(1);
    } else if (key == "dk.datasheet") {
      dk.datasheetUrl = value(1);
    } else if (key == "dk.url") {
      dk.productUrl = value(1);
      dk.vendorMetadata.productUrl = value(1);
    } else if (key == "dk.quantity") {
      dk.quantityAvailable = value(1);
    } else if (key == "dk.price") {
      dk.unitPrice = value(1);
    } else if (key == "dk.status") {
      dk.productStatus = value(1);
    } else if (key == "dk.digikeyNumber") {
      dk.lookupKey = value(1);
      dk.vendorMetadata.providerProductNumber = value(1);
    } else if (key == "dk.param") {
      dk.parameters.push_back({value(1), value(2)});
    }
  }
  return parts;
}

// A new stock item as a scan leaves it, before its supplier lookup merges the details.
InventoryItem parityPlaceholder(const std::string& partName, const std::string& id) {
  InventoryItem item;
  item.id = id;
  item.partName = partName;
  item.manufacturer = "Unknown";
  item.category = "Unsorted";
  item.quantity = 1;
  item.location = "Scan Inbox";
  item.inventatoryId = "Inventatory:" + id;
  item.machineCode = "0001";
  return item;
}

void testStockElectricalFieldsForVendorParts() {
  std::vector<TmeDigiKeyParityExemption> exemptions;
  const auto parts = readTmeDigiKeyParityFixture(exemptions);
  const auto checkPart = [&](const char* mpn, std::initializer_list<const char*> expected,
                             std::initializer_list<const char*> absent) {
    const auto part = std::find_if(parts.begin(), parts.end(), [&](const auto& entry) { return entry.mpn == mpn; });
    assert(part != parts.end());
    for (const bool isTme : {true, false}) {
      auto item = parityPlaceholder(isTme ? "Scanned TME Item" : "Scanned DigiKey Item", mpn);
      if (isTme) {
        app_actions::mergeTmeMetadata(item, part->tme);
      } else {
        app_actions::mergeDigiKeyMetadata(item, part->digikey);
      }
      const auto fields = electricalFieldsForItem(item);
      const auto fieldNamed = [&](const char* label) {
        return std::find_if(fields.begin(), fields.end(), [&](const auto& field) { return field.label == label; });
      };
      for (const auto* label : expected) assert(fieldNamed(label) != fields.end());
      for (const auto* label : absent) assert(fieldNamed(label) == fields.end());
      if (part->mpn == "MMBT4403") {
        assert(fieldNamed("Collector Current: ")->value == (isTme ? "0.6A" : "600 mA"));
      }
    }
  };
  for (const auto* mpn : {"1N5819", "SS34", "SS14-E3/61T", "BAT54S-7-F", "1N4148W-7-F", "1N4007-E3/54", "ES1D-13-F"}) {
    checkPart(mpn, {"Forward Voltage: ", "Reverse Voltage: ", "Current: ", "Package: "}, {"Drain-Source Voltage: "});
  }
  checkPart("BZX84C5V1-7-F", {"Zener Voltage: ", "Tolerance: ", "Power Dissipation: "}, {"Current: "});
  checkPart("MMBT4403", {"Collector-Emitter Voltage: ", "Collector Current: ", "DC Current Gain: "}, {"Current: "});
  checkPart("2N7002", {"Drain-Source Voltage: ", "RDS On: "}, {"Collector Current: "});
  checkPart("SMBJ16A", {"Reverse Standoff: ", "Breakdown: "}, {"Zener Voltage: "});
  checkPart("ATMEGA328P-AU", {"Flash: ", "RAM: ", "I/O: ", "Connectivity: ", "Peripherals: "}, {"Memory: "});
  checkPart("STM32F103C8T6", {"Flash: ", "RAM: ", "Core: "}, {"Memory: "});
  checkPart("24LC256-I/SM", {"Memory: ", "Memory Type: "}, {"Flash: ", "RAM: "});

  InventoryItem legacy;
  legacy.category = "Discrete Semiconductor Products";
  legacy.labelOverride = "Stockroom label";
  legacy.parameters = {{"Voltage - DC Reverse (Vr) (Max)", "40 V"}, {"Voltage - Forward (Vf) (Max) @ If", "0.6 V"}};
  const auto fields = electricalFieldsForItem(legacy);
  assert(fields.size() == 2);
  assert(fields[0].label == "Forward Voltage: " && fields[0].value == "0.6 V");
  assert(fields[1].label == "Reverse Voltage: " && fields[1].value == "40 V");
}

// One rack per part type the rack rules place, so each part's rack type matches its class.
InventoryStore parityRacks() {
  InventoryStore store;
  int number = 1;
  for (const auto* type : {"Resistors", "Capacitors", "Inductors", "Diodes", "Indicators", "Timing",
                           "Integrated Circuits", "Transistors", "Connectors", "Fuses"}) {
    InventatoryRack rack;
    rack.id = "parity-rack-" + std::to_string(number);
    rack.code = "R" + std::to_string(number);
    rack.componentType = type;
    rack.rows = 5;
    rack.columns = 5;
    store.racks().push_back(rack);
    ++number;
  }
  return store;
}

std::string parityRackType(const InventoryStore& store, const InventoryItem& item) {
  for (const auto& rack : store.racks()) {
    if (rack.id == item.rackId) return rack.componentType;
  }
  return {};
}

// Case, spacing and the plus-or-minus sign do not change what a label says.
std::string parityText(const std::string& text) {
  std::string out;
  for (size_t index = 0; index < text.size();) {
    if (text.compare(index, 2, "\xC2\xB1") == 0) {
      index += 2;
      continue;
    }
    const auto character = static_cast<unsigned char>(text[index++]);
    if (!isspace(character)) out += static_cast<char>(tolower(character));
  }
  return out;
}

// Letters and digit groups of a package name: "SOT-23-3" is "sot", 23, 3; "SOT23" is "sot", 23.
struct PackageShape {
  std::string letters;
  std::vector<std::string> digits;
};

PackageShape packageShape(const std::string& name) {
  PackageShape shape;
  std::string run;
  for (const unsigned char character : name) {
    if (isdigit(character)) {
      run += static_cast<char>(character);
      continue;
    }
    if (!run.empty()) shape.digits.push_back(run);
    run.clear();
    if (isalpha(character)) shape.letters += static_cast<char>(tolower(character));
  }
  if (!run.empty()) shape.digits.push_back(run);
  return shape;
}

// One outline under two naming systems: the JEDEC name and the maker's name for the same package.
std::string packageAliasKey(const std::string& name) {
  static const std::map<std::string, std::string> aliases = {
      {"do204al", "do41"}, {"do214ab", "smc"}, {"do214ac", "sma"}, {"do214aa", "smb"}, {"micro3", "sot23"},
      {"tsot236", "tsot26"}};
  std::string key;
  for (const unsigned char character : name) {
    if (isalnum(character)) key += static_cast<char>(tolower(character));
  }
  const auto alias = aliases.find(key);
  return alias == aliases.end() ? key : alias->second;
}

// Vendors spell one package differently ("SOT23" and "SOT-23-3"). Same family and size numbers
// are the same package; different size numbers are not, unless the alias table joins them.
bool samePackage(const std::string& reference, const std::string& tme) {
  if (parityText(reference) == parityText(tme) || packageAliasKey(reference) == packageAliasKey(tme)) return true;
  const auto first = packageShape(reference);
  const auto second = packageShape(tme);
  if (first.letters.size() < 2 || second.letters.size() < 2 || first.letters.substr(0, 2) != second.letters.substr(0, 2)) {
    return false;
  }
  const auto& smaller = first.digits.size() <= second.digits.size() ? first.digits : second.digits;
  const auto& larger = first.digits.size() <= second.digits.size() ? second.digits : first.digits;
  if (smaller.empty()) return false;
  return all_of(smaller.begin(), smaller.end(), [&](const std::string& number) {
    return find(larger.begin(), larger.end(), number) != larger.end();
  });
}

// Base-unit form: "600 mV" and "0.6V" are both "0.6|v". Empty for anything else ("-40 to 85°C").
std::string parityQuantity(const std::string& text) {
  std::string compact;
  for (const unsigned char character : text) {
    if (!isspace(character)) compact += static_cast<char>(character);
  }
  size_t index = 0;
  if (index < compact.size() && (compact[index] == '-' || compact[index] == '+')) ++index;
  const auto numberStart = index;
  while (index < compact.size() && (isdigit(static_cast<unsigned char>(compact[index])) || compact[index] == '.')) {
    ++index;
  }
  if (index == numberStart) return {};
  const double number = std::stod(compact.substr(0, index));
  std::string unit = compact.substr(index);
  double factor = 1.0;
  if (unit.rfind("\xC2\xB5", 0) == 0 || unit.rfind("\xCE\xBC", 0) == 0) {  // micro sign, µ or μ (two bytes each)
    factor = 1e-6;
    unit = unit.substr(2);
  } else {
    static const std::map<char, double> prefixes = {{'p', 1e-12}, {'n', 1e-9}, {'m', 1e-3}, {'k', 1e3},
                                                    {'M', 1e6}, {'G', 1e9}};
    const auto prefix = prefixes.find(unit.empty() ? '\0' : unit[0]);
    const auto unitOnly = [&](const std::string& candidate) {
      static const std::set<std::string> units = {"V", "A", "W", "F", "H", "Hz", "\xCE\xA9", "Ohm", "Ohms", "ohm"};
      return units.count(candidate) != 0;
    };
    if (!unitOnly(unit) && prefix != prefixes.end() && unitOnly(unit.substr(1))) {
      factor = prefix->second;
      unit = unit.substr(1);
    }
  }
  static const std::map<std::string, std::string> baseUnits = {
      {"V", "v"}, {"A", "a"}, {"W", "w"}, {"F", "f"}, {"H", "h"}, {"Hz", "hz"}, {"\xCE\xA9", "ohm"},
      {"Ohm", "ohm"}, {"Ohms", "ohm"}, {"ohm", "ohm"}};
  const auto base = baseUnits.find(unit);
  if (base == baseUnits.end()) return {};
  std::ostringstream value;
  value << std::setprecision(9) << number * factor;
  return value.str() + "|" + base->second;
}

// Values agree if they are the same text, or the same quantity with another prefix or unit.
bool sameParityValue(const std::string& reference, const std::string& tme) {
  if (parityText(reference) == parityText(tme)) return true;
  const auto quantity = parityQuantity(reference);
  return !quantity.empty() && quantity == parityQuantity(tme);
}

}  // namespace

void testTmeDigiKeyLabelParity() {
  // Both vendors must give the same label and rack. The DigiKey label is the reference;
  // every field it prints must also appear for TME unless the fixture exempts it.
  std::vector<TmeDigiKeyParityExemption> exemptions;
  const auto parts = readTmeDigiKeyParityFixture(exemptions);
  assert(parts.size() >= 100);

  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");

  std::vector<std::string> mismatches;  // "mpn<TAB>check<TAB>DigiKey<TAB>TME"
  std::map<std::string, std::string> familyOf;  // the DigiKey family of each part, for family-wide exemptions
  for (const auto& part : parts) familyOf[part.mpn] = part.digikey.categoryName;
  const auto compare = [&](const std::string& mpn, const std::string& check, const std::string& reference,
                           const std::string& tme) {
    if (!sameParityValue(reference, tme)) mismatches.push_back(mpn + "\t" + check + "\t" + reference + "\t" + tme);
  };
  for (size_t index = 0; index < parts.size(); ++index) {
    const auto& part = parts[index];
    auto digiKeyItem = parityPlaceholder("Scanned DigiKey Item", "parity-dk-" + std::to_string(index));
    app_actions::mergeDigiKeyMetadata(digiKeyItem, part.digikey);
    // A record that conflicts with the stored value is not merged; report it as a conflict.
    if (const auto conflict = app_actions::tmeRecordConflict(digiKeyItem, part.tme); !conflict.empty()) {
      mismatches.push_back(part.mpn + "\tconflict\t" + conflict + "\tTME record disagrees");
      continue;
    }
    auto tmeItem = parityPlaceholder("Scanned TME Item", "parity-tme-" + std::to_string(index));
    app_actions::mergeTmeMetadata(tmeItem, part.tme);

    auto digiKeyRacks = parityRacks();
    digiKeyRacks.items().push_back(digiKeyItem);
    reconcileRackAssignment(digiKeyRacks, digiKeyRacks.items().back());
    auto tmeRacks = parityRacks();
    tmeRacks.items().push_back(tmeItem);
    reconcileRackAssignment(tmeRacks, tmeRacks.items().back());

    const auto reference = service.buildLabelPlan(digiKeyRacks.items().back());
    const auto tme = service.buildLabelPlan(tmeRacks.items().back());
    compare(part.mpn, "header", reference.categoryHeader, tme.categoryHeader);
    compare(part.mpn, "main", reference.mainValue, tme.mainValue);
    compare(part.mpn, "measured", reference.mainIsMeasuredValue ? "yes" : "no", tme.mainIsMeasuredValue ? "yes" : "no");
    compare(part.mpn, "tolerance", reference.mainTolerance, tme.mainTolerance);
    if (!samePackage(reference.packageLine, tme.packageLine)) {
      mismatches.push_back(part.mpn + "\tpackage\t" + reference.packageLine + "\t" + tme.packageLine);
    }
    // Vendors print one maker in different ways; compare the first word ("Panasonic").
    const auto makerName = [](const std::string& name) {
      std::string word;
      for (const unsigned char character : name.substr(0, name.find(' '))) {
        if (isalnum(character)) word += static_cast<char>(tolower(character));
      }
      return word;
    };
    compare(part.mpn, "manufacturer", makerName(reference.manufacturerLine), makerName(tme.manufacturerLine));
    compare(part.mpn, "rack", parityRackType(digiKeyRacks, digiKeyRacks.items().back()),
            parityRackType(tmeRacks, tmeRacks.items().back()));
    for (const auto& tile : reference.parameters) {
      const auto found = std::find_if(tme.parameters.begin(), tme.parameters.end(),
                                      [&](const LabelParameterTile& candidate) { return candidate.caption == tile.caption; });
      compare(part.mpn, "tile:" + tile.caption, tile.value, found == tme.parameters.end() ? std::string() : found->value);
    }
  }

  // Each difference must be an exempt check for its part, and each exemption must still apply.
  std::vector<std::string> unexplained;
  std::vector<bool> used(exemptions.size(), false);
  for (const auto& mismatch : mismatches) {
    const auto tab1 = mismatch.find('\t');
    const auto tab2 = mismatch.find('\t', tab1 + 1);
    const auto mpn = mismatch.substr(0, tab1);
    const auto check = mismatch.substr(tab1 + 1, tab2 - tab1 - 1);
    bool exempt = false;
    const auto family = familyOf.at(mpn);
    for (size_t index = 0; index < exemptions.size(); ++index) {
      // "family:<name>" exempts a check for a whole DigiKey family; "*" exempts it for all parts.
      const auto& scope = exemptions[index].mpn;
      const bool applies = scope == "*" || scope == mpn || (scope.rfind("family:", 0) == 0 && scope.substr(7) == family);
      if (applies && exemptions[index].check == check) {
        used[index] = true;
        exempt = true;
      }
    }
    if (!exempt) unexplained.push_back(mismatch);
  }
  for (const auto& line : unexplained) std::cerr << "PARITY " << line << "\n";
  for (size_t index = 0; index < exemptions.size(); ++index) {
    if (!used[index]) {
      std::cerr << "STALE EXEMPTION " << exemptions[index].mpn << " " << exemptions[index].check << "\n";
    }
  }
  assert(unexplained.empty());
  assert(std::all_of(used.begin(), used.end(), [](bool value) { return value; }));
}

void testTmeVocabularyMapsKinds() {
  // A TME parameter that names the device becomes the matching DigiKey parameter.
  const string discrete = "Discrete Semiconductor Products";
  const auto nChannel = tmeParameters("Type of transistor", "N-MOSFET", discrete);
  assert(nChannel.size() == 1 && nChannel[0].name == "FET Type" && nChannel[0].value == "N-Channel");
  const auto pChannel = tmeParameters("Type of transistor", "P-MOSFET", discrete);
  assert(pChannel.size() == 1 && pChannel[0].name == "FET Type" && pChannel[0].value == "P-Channel");
  const auto pnp = tmeParameters("Type of transistor", "PNP", discrete);
  assert(pnp.size() == 1 && pnp[0].name == "Transistor Type" && pnp[0].value == "PNP");
  const auto schottky = tmeParameters("Type of diode", "Schottky rectifying", discrete);
  assert(schottky.size() == 2 && schottky[0].name == "Diode Type" && schottky[1].name == "Technology" &&
         schottky[1].value == "Schottky");
  const auto universal = tmeParameters("Type of diode", "universal", discrete);
  assert(universal.size() == 2 && universal[1].value == "Standard");
  const auto tvs = tmeParameters("Type of diode", "TVS", "Circuit Protection");
  assert(tvs.size() == 1 && tvs[0].value == "TVS");
  const auto rectifier = tmeParameters("Diode Type", "rectifying", discrete);
  assert(rectifier.size() == 2 && rectifier[1].name == "Technology" && rectifier[1].value == "Standard");
  // A composite memory field gives the program memory and the RAM, as DigiKey's records do.
  const auto memory = tmeParameters("Memory", "1kB EEPROM, 2kB SRAM, 32kB FLASH", "Integrated Circuits (ICs)");
  const auto figure = [&](const string& name) {
    for (const auto& parameter : memory) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(memory.size() == 3 && figure("Program Memory Size") == "32kB" && figure("RAM Size") == "2kB" &&
         figure("EEPROM Size") == "1kB");
  assert(tmeParameters("Kind of core", "8-bit", "Integrated Circuits (ICs)")[0].name == "Core Size");
  // An LED's operating voltage is its forward voltage; a diode type of LED adds nothing.
  assert(tmeParameterName("Operating voltage", "Optoelectronics") == "Voltage - Forward (Vf) (Typ)");
  assert(tmeParameterName("Operating voltage", "Integrated Circuits (ICs)") == "Operating Voltage");
  assert(tmeParameters("Diode Type", "LED", "Optoelectronics").empty());

  // Ranges and the direct-current qualifier are written as DigiKey writes them.
  assert(tmeParameterValue("-40...85°C") == "-40 to 85°C");
  assert(tmeParameterValue("16V DC") == "16V");
  assert(tmeParameterValue("AC/DC") == "AC/DC");
  assert(tmeParameterName("Max. off-state voltage", "Circuit Protection") == "Voltage - Reverse Standoff (Typ)");
  assert(tmeParameterName("Max. off-state voltage", discrete) == "Voltage - DC Reverse (Vr) (Max)");
  assert(tmeParameterName("Type of integrated circuit", "Integrated Circuits (ICs)") == "Function");
  assert(tmeParameterName("Something TME-only", discrete) == "Something TME-only");

  // Categories map to DigiKey families by whole word: "handled" is not an LED.
  assert(tmeCategoryFamily("SMD resistors") == "Resistors");
  assert(tmeCategoryFamily("THT electrolytic capacitors") == "Capacitors");
  assert(tmeCategoryFamily("Bidirectional TVS SMD diodes") == "Circuit Protection");
  assert(tmeCategoryFamily("SMD Schottky diodes") == "Discrete Semiconductor Products");
  assert(tmeCategoryFamily("LDO fixed voltage regulators") == "Integrated Circuits (ICs)");
  assert(tmeCategoryFamily("Microswitches TACT") == "Switches");
  assert(tmeCategoryFamily("Ferrite - beads") == "Filters");
  assert(tmeCategoryFamily("SMD colour LEDs") == "Optoelectronics");
  assert(tmeCategoryFamily("Handled widgets") == "");
  assert(tmeCategoryFamily("Unknown gadgets") == "");
}

void testTmeRecordConflictGuard() {
  // A TME record for another value of the same part number is not merged into the stored part.
  InventoryItem stored;
  stored.parameters = {{"Resistance", u8"4.7MΩ"}};
  TmeProductDetails other;
  other.parameters = {{"Resistance", u8"4.7Ω"}};
  assert(app_actions::tmeRecordConflict(stored, other) == "Resistance");
  TmeProductDetails same;
  same.parameters = {{"Resistance", u8"4.7 MΩ"}};
  assert(app_actions::tmeRecordConflict(stored, same).empty());
  // Values that differ only in notation agree; a missing value has nothing to compare.
  InventoryItem capacitor;
  capacitor.parameters = {{"Capacitance", u8"100nF"}};
  TmeProductDetails microfarads;
  microfarads.parameters = {{"Capacitance", u8"0.1µF"}};
  assert(app_actions::tmeRecordConflict(capacitor, microfarads).empty());
  InventoryItem blank;
  assert(app_actions::tmeRecordConflict(blank, other).empty());
}

// The header prints the full part name when the short one cuts words and the full one fits,
// and its title always ends at least one character before the brand mark.
struct HeaderTitle {
  int x = 0;
  int size = 0;
  string text;
};

HeaderTitle labelHeaderTitle(const string& zpl) {
  // The title is the first reversed text field: ^FO<x>,<y>^A0N,<h>,<w>^FR^FD<text>^FS
  static const regex field(R"(\^FO(\d+),\d+\^A0N,(\d+),\d+\^FR\^FD([^\^]*)\^FS)");
  smatch match;
  if (!regex_search(zpl, match, field)) return {};
  return {stoi(match[1]), stoi(match[2]), match[3]};
}

void testLabelHeaderUsesFullNameAndKeepsLogoGap() {
  using label_printer_detail::shortNameCutsWords;
  assert(shortNameCutsWords("Buck-Boost Conv.", "Buck-Boost Converter"));
  assert(shortNameCutsWords("Ceramic Cap", "Ceramic Capacitor"));
  assert(shortNameCutsWords("Temp Sensor", "Temperature Sensor"));
  assert(shortNameCutsWords("Switch Regulator", "Switching Regulator"));
  assert(shortNameCutsWords("Hot-Swap Ctrl.", "Hot-Swap Controller"));
  // Acronyms are the names people use.
  assert(!shortNameCutsWords("LED", "Light-Emitting Diode"));
  assert(!shortNameCutsWords("RTC", "Real-Time Clock"));
  assert(!shortNameCutsWords("OP-AMP", "Operational Amplifier"));
  assert(!shortNameCutsWords("SMD Resistor", "Surface-Mount Resistor"));
  assert(!shortNameCutsWords("BJT NPN", "NPN BJT Transistor"));
  assert(!shortNameCutsWords("Pushbutton", "Pushbutton Switch"));

  LabelPrinterService service(make_unique<MockPrinterBackend>());
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  InventoryItem converter;
  converter.id = "tps63031";
  converter.partName = "PMIC DC/DC CONVERTER UIN 1.8\xC3\xB7" "5.5VDC UOUT 3.3VDC 0.5A WSON10";
  converter.manufacturer = "TEXAS INSTRUMENTS";
  converter.category = "Integrated Circuits (ICs)";
  converter.quantity = 1;
  converter.parameters = {{"Function", "PMIC"}, {"Type", "DC/DC converter"}, {"Voltage - Input", "1.8 to 5.5V"}, {"Output Voltage", "3.3V"},
                          {"Output Current", "0.5A"}, {"Topology", "buck-boost"}, {"Package / Case", "WSON10"}};
  const auto plan = service.buildLabelPlan(converter);
  assert(plan.categoryHeader == "Buck-Boost Conv." && plan.categoryHeaderFull == "Buck-Boost Converter");
  const auto title = labelHeaderTitle(service.buildZpl(converter));
  assert(title.text == "BUCK-BOOST CONVERTER");

  // Every header, whatever its length, ends one character of its own size before the mark.
  const int logoX = label_printer_detail::kLabelLeft + label_printer_detail::kLabelWidth -
                    label_printer_detail::kLogoInset - label_printer_detail::kLogoSize;
  for (const char* text : {"BUCK-BOOST CONVERTER", "ALUMINUM ELECTROLYTIC CAPACITOR", "INVENTATORY RACK", "IC",
                           "WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW"}) {
    ostringstream out;
    label_printer_detail::writeBrandHeader(out, {text});
    const auto printed = labelHeaderTitle(out.str());
    assert(!printed.text.empty() && printed.size >= 12 && printed.size <= 16);
    const auto end = printed.x + estimateFont0Width(printed.text, printed.size, printed.size);
    const auto gap = logoX - end;
    if (gap < label_printer_detail::headerLogoGap(printed.size)) {
      cerr << "Header \"" << printed.text << "\" at " << printed.size << " leaves " << gap << " dots to the mark\n";
      assert(false);
    }
  }
  // A long full name falls back to the short one rather than shrinking past readable or being cut.
  ostringstream fallback;
  label_printer_detail::writeBrandHeader(fallback, {"WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW", "FILM CAP"});
  assert(labelHeaderTitle(fallback.str()).text == "FILM CAP");
}

void testLabelsReadTmeValues() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  // A TME resistance already carries its ohm sign, which must print once.
  InventoryItem resistor;
  resistor.id = "tme-resistor";
  resistor.partName = "Resistor: thick film; 1.5kΩ";
  resistor.category = "Resistors";
  resistor.quantity = 1;
  resistor.parameters = {{"Resistance", u8"1.5kΩ"}, {"Tolerance", "±5%"}};
  assert(service.buildLabelPlan(resistor).mainValue == u8"1.5kΩ");
  // An asymmetric TME tolerance prints as its two limits, not as a truncated range.
  InventoryItem capacitor;
  capacitor.id = "tme-capacitor";
  capacitor.partName = "Capacitor: ceramic; MLCC";
  capacitor.category = "Capacitors";
  capacitor.quantity = 1;
  capacitor.parameters = {{"Capacitance", u8"10µF"}, {"Tolerance", "-20 to 80%"}};
  assert(service.buildLabelPlan(capacitor).mainTolerance == "-20/+80%");
}

// Label tiles follow what each field measures, not the record's parameter order. No caption or
// value is cut short, and descriptive fields (a lens, a size, a status) never become tiles.
void testLabelTilesIgnoreRecordOrder() {
  std::vector<TmeDigiKeyParityExemption> exemptions;
  const auto parts = readTmeDigiKeyParityFixture(exemptions);
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  const std::vector<std::string> descriptive = {"LENS", "FEATURE", "DIMENSION", "SIZE", "MOUNTING", "PACKAGE", "PACKAGING",
                                                "STATUS", "QUANTITY", "PRICE", "SERIES", "RATINGS"};
  for (size_t index = 0; index < parts.size(); ++index) {
    for (const bool isTme : {true, false}) {
      const auto& part = parts[index];
      auto item = parityPlaceholder(isTme ? "Scanned TME Item" : "Scanned DigiKey Item",
                                    "order-" + std::to_string(index) + (isTme ? "-tme" : "-dk"));
      if (isTme) {
        app_actions::mergeTmeMetadata(item, part.tme);
      } else {
        app_actions::mergeDigiKeyMetadata(item, part.digikey);
      }
      auto reversed = item;
      std::reverse(reversed.parameters.begin(), reversed.parameters.end());
      const auto plan = service.buildLabelPlan(item).parameters;
      const auto backward = service.buildLabelPlan(reversed).parameters;
      bool same = plan.size() == backward.size();
      for (size_t tile = 0; same && tile < plan.size(); ++tile) {
        same = plan[tile].caption == backward[tile].caption && plan[tile].value == backward[tile].value;
      }
      if (!same) std::cerr << "RECORD ORDER " << part.mpn << (isTme ? " tme" : " digikey") << "\n";
      assert(same);
      for (const auto& tile : plan) {
        const bool cut = tile.caption.find("...") != std::string::npos || tile.value.find("...") != std::string::npos;
        const bool isDescriptive = std::find(descriptive.begin(), descriptive.end(), tile.caption) != descriptive.end();
        if (cut || isDescriptive) std::cerr << "LABEL TILE " << part.mpn << (isTme ? " tme " : " digikey ") << tile.caption << " = " << tile.value << "\n";
        assert(!cut);
        assert(!isDescriptive);
      }
    }
  }
}

void testLabelTilesFollowConcepts() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  const auto tilesOf = [&](const InventoryItem& item) { return service.buildLabelPlan(item).parameters; };
  const auto valueOf = [](const std::vector<LabelParameterTile>& tiles, const std::string& caption) {
    for (const auto& tile : tiles) {
      if (tile.caption == caption) return tile.value;
    }
    return std::string("<none>");
  };

  // An LED's colour is its light's, not its lens's, whichever order the record lists them in.
  InventoryItem led;
  led.id = "led";
  led.partName = "LTST-C170KGKT";
  led.category = "Optoelectronics";
  led.quantity = 1;
  led.parameters = {{"Lens Color", "Colorless"}, {"Color", "Green"}, {"Voltage - Forward (Vf) (Typ)", "2V"},
                    {"Millicandela Rating", "35mcd"}, {"Viewing Angle", "130°"}, {"Lens Transparency", "Clear"},
                    {"Size / Dimension", "2.00mm L x 1.25mm W"}};
  auto reversedLed = led;
  std::reverse(reversedLed.parameters.begin(), reversedLed.parameters.end());
  for (const auto* item : {&led, &reversedLed}) {
    const auto tiles = tilesOf(*item);
    assert(valueOf(tiles, "COLOR") == "Green");
    assert(valueOf(tiles, "FORWARD V.") == "2V");
    assert(valueOf(tiles, "INTENSITY") == "35mcd");
    assert(valueOf(tiles, "VIEWING ANGLE") == u8"130°");
    assert(valueOf(tiles, "LENS TRANSPARENCY") == "<none>");
  }

  // Colours start with a capital letter, whichever vendor supplies them.
  InventoryItem tmeLed;
  tmeLed.id = "tme-led";
  tmeLed.partName = "LTST-C170KGKT";
  tmeLed.category = "Optoelectronics";
  tmeLed.quantity = 1;
  tmeLed.parameters = {{"Color", "green"}, {"Luminous Intensity", "18 to 35mcd"}, {"Voltage - Forward (Vf) (Typ)", "2 to 2.4V"}};
  assert(valueOf(tilesOf(tmeLed), "COLOR") == "Green");

  // Impedance and current get short captions; a tolerance in a frequency field is no frequency.
  InventoryItem filter;
  filter.id = "ferrite";
  filter.partName = "Ferrite bead";
  filter.category = "Filters";
  filter.quantity = 1;
  filter.parameters = {{"Impedance at 100MHz", u8"120Ω"}, {"Current Rating (Amps)", "2A"}, {"Frequency", "±20ppm"},
                       {"Operating Temperature", "-55 to 125°C"}};
  const auto filterTiles = tilesOf(filter);
  assert(valueOf(filterTiles, "IMPEDANCE") == u8"120Ω");
  assert(valueOf(filterTiles, "RATED CURRENT") == "2A");
  assert(valueOf(filterTiles, "TEMPERATURE") == u8"-55 to 125°C");
  for (const auto& tile : filterTiles) assert(tile.value != "±20ppm");

  // A supply range with a DC qualifier keeps the range and the unit on its tile.
  InventoryItem amplifier;
  amplifier.id = "amplifier";
  amplifier.partName = "TL072CDR";
  amplifier.category = "Integrated Circuits (ICs)";
  amplifier.quantity = 1;
  amplifier.parameters = {{"Voltage - Supply", u8"± 2.25 to 20V DC, 4.5 to 40V"}, {"Operating Temperature", "0 to 70°C"}};
  assert(valueOf(tilesOf(amplifier), "SUPPLY VOLTAGE") == u8"± 2.25 to 20V");

  // A timer whose frequency field holds a tolerance is still an IC for its tiles.
  InventoryItem timer;
  timer.id = "timer";
  timer.partName = "NE555 timer oscillator";
  timer.category = "Integrated Circuits (ICs)";
  timer.quantity = 1;
  timer.parameters = {{"Voltage - Supply", "4.5V ~ 16V"}, {"Current - Supply", "10 mA"}, {"Frequency", "±20ppm"}};
  const auto timerTiles = tilesOf(timer);
  assert(valueOf(timerTiles, "SUPPLY VOLTAGE") == "4.5 to 16V");
  assert(valueOf(timerTiles, "CURRENT") == "10mA");
  for (const auto& tile : timerTiles) assert(tile.value != "±20ppm");
}

void testParameterNamesStayApart() {
  // Only "Package" and "Package / Case" name the same thing; the other pairs are distinct.
  assert(!parameterLabelMatches("Lens Color", "Color"));
  assert(!parameterLabelMatches("Mounting Type", "Type"));
  assert(!parameterLabelMatches("Supplier Device Package", "Package"));
  assert(parameterLabelMatches("Package / Case", "Package"));
  assert(parameterLabelMatches("Current - Test", "Current"));

  // An exact name wins over a longer one that starts with it, in any record order.
  InventoryItem item;
  item.parameters = {{"Current - Test", "20mA"}, {"Current", "2A"}};
  assert(parameterValue(item, {"Current"}) == "2A");

  // Merging keeps every parameter; a second one does not overwrite the first.
  InventoryItem diode;
  diode.partName = "1N5819";
  DigiKeyProductDetails details;
  details.parameters = {{"Color", "Green"}, {"Lens Color", "Colorless"}, {"Type", "Schottky"},
                        {"Mounting Type", "Surface Mount"}, {"Supplier Device Package", "SOD-123"},
                        {"Package / Case", "SOD-123F"}};
  app_actions::mergeDigiKeyMetadata(diode, details);
  assert(parameterValue(diode, {"Color"}) == "Green");
  assert(parameterValue(diode, {"Lens Color"}) == "Colorless");
  assert(parameterValue(diode, {"Type"}) == "Schottky");
  assert(parameterValue(diode, {"Mounting Type"}) == "Surface Mount");
  assert(parameterValue(diode, {"Supplier Device Package"}) == "SOD-123");
  assert(parameterValue(diode, {"Package / Case"}) == "SOD-123F");
}

// The package line is never clipped: a long size shows its footprint, a long name its first word.
void testPackageLineIsNeverClipped() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  InventoryItem tactSwitch;
  tactSwitch.id = "tact-switch";
  tactSwitch.partName = "TL3342F160QG";
  tactSwitch.category = "Switches";
  tactSwitch.quantity = 1;
  tactSwitch.parameters = {{"Size / Dimension", "6.6x5.1x1.5mm"}};
  assert(service.buildLabelPlan(tactSwitch).packageLine == "6.6x5.1mm");
  InventoryItem regulator;
  regulator.id = "regulator";
  regulator.partName = "AP63203WU-7";
  regulator.category = "Integrated Circuits (ICs)";
  regulator.quantity = 1;
  regulator.parameters = {{"Package / Case", "14-VFDFN Exposed Pad"}};
  assert(service.buildLabelPlan(regulator).packageLine == "14-VFDFN");
  InventoryItem diode;
  diode.id = "diode";
  diode.partName = "BZX84C5V1-7-F";
  diode.category = "Discrete Semiconductor Products";
  diode.quantity = 1;
  diode.parameters = {{"Package / Case", "SOT-23-6 Thin, TSOT-23-6"}};
  assert(service.buildLabelPlan(diode).packageLine == "SOT-23-6");
  InventoryItem shortName;
  shortName.id = "short";
  shortName.partName = "1N5819";
  shortName.category = "Discrete Semiconductor Products";
  shortName.quantity = 1;
  shortName.parameters = {{"Package / Case", "DO-41"}};
  assert(service.buildLabelPlan(shortName).packageLine == "DO-41");
}

void testTmeRackAndHeaderIgnoreSpecifications() {
  // A spec list does not set the part type: "controlled parameter" is not an LED, and an MCU's
  // bus list does not make it a transceiver.
  InventoryStore store = parityRacks();
  InventoryItem sensor;
  sensor.id = "tme-sensor";
  sensor.partName = "Sensor: temperature and humidity; OUT: I2C";
  sensor.category = "Sensors, Transducers";
  sensor.quantity = 1;
  sensor.parameters = {{"Controlled parameter", "humidity, pressure, temperature"}, {"Output configuration", "I2C"}};
  store.items().push_back(sensor);
  reconcileRackAssignment(store, store.items().back());
  assert(store.items().back().rackId.empty());

  InventoryItem microcontroller;
  microcontroller.id = "tme-mcu";
  microcontroller.partName = "IC: STM32 ARM microcontroller; 72MHz; LQFP48";
  microcontroller.category = "Integrated Circuits (ICs)";
  microcontroller.quantity = 1;
  microcontroller.parameters = {{"Function", "STM32 ARM microcontroller"},
                                {"Interface", "CAN, I2C, SPI, USART, USB"}};
  assert(partShortDescription(microcontroller) != "Transceiver");

  // A transceiver names one bus; an LED stays an indicator even if TME lists a diode type.
  InventoryItem transceiver;
  transceiver.id = "tme-transceiver";
  transceiver.partName = "IC: CAN transceiver";
  transceiver.category = "Integrated Circuits (ICs)";
  transceiver.quantity = 1;
  transceiver.parameters = {{"Function", "CAN transceiver"}, {"Interface", "CAN"}};
  assert(partShortDescription(transceiver) == "Transceiver");

  InventoryStore leds = parityRacks();
  InventoryItem led;
  led.id = "tme-led";
  led.partName = "LED; green; SMD; 0805";
  led.category = "Optoelectronics";
  led.quantity = 1;
  led.parameters = {{"Diode Type", "LED"}, {"Mounting Type", "SMD"}, {"Package / Case", "0805 (2012 Metric)"}};
  leds.items().push_back(led);
  reconcileRackAssignment(leds, leds.items().back());
  assert(parityRackType(leds, leds.items().back()) == "Indicators");
}

void testTmeSearchTokens() {
  // tme: finds a part by TME symbol, as the selected source or a record beside a DigiKey part.
  InventoryItem tmeBound;
  tmeBound.id = "tme-bound";
  tmeBound.partName = "Fuse";
  tmeBound.quantity = 1;
  tmeBound.vendorMetadata.provider = "tme";
  tmeBound.vendorMetadata.providerProductNumber = "0ZCM0010FF2G";
  InventoryItem digiKeyBound;
  digiKeyBound.id = "digikey-bound";
  digiKeyBound.partName = "Capacitor";
  digiKeyBound.quantity = 1;
  digiKeyBound.digikeyPartNumber = "1292-1646-1-ND";
  digiKeyBound.vendorMetadata.provider = "digikey";
  digiKeyBound.vendorMetadata.providerProductNumber = "1292-1646-1-ND";
  VendorProductMetadata tmeRecord;
  tmeRecord.provider = "tme";
  tmeRecord.providerProductNumber = "0603X474K100CT";
  digiKeyBound.vendorSources.push_back(tmeRecord);
  InventoryItem plain;
  plain.id = "plain";
  plain.partName = "Resistor";
  plain.quantity = 1;
  const vector<InventoryItem> items = {tmeBound, digiKeyBound, plain};
  const vector<InventatoryRack> racks;
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, racks, 5)) ids.push_back(items[index].id);
    return ids;
  };
  assert((idsFor("tme:0ZCM0010FF2G") == vector<string>{"tme-bound"}));
  assert((idsFor("tme:0603X474K100CT") == vector<string>{"digikey-bound"}));
  // A partial symbol matches as it does for the other field tokens, such as sku:.
  assert((idsFor("tme:0603X474K100C") == vector<string>{"digikey-bound"}));
  assert((idsFor("tme:0603X474K100CX") == vector<string>{}));
  // Plain text search reaches the TME record beside a DigiKey part as well.
  assert((idsFor("0603X474K100CT") == vector<string>{"digikey-bound"}));
}

void testTmeSettingsPersistOptionalKeys() {
  // Storefront keys are optional: a file written with defaults has none, and still loads.
  const auto path = testTempRoot() / "inventatory-tme-settings-test.conf";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  const auto readText = [](const filesystem::path& file) {
    ifstream input(file);
    return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  };

  const AppSettings defaults;
  assert(saveAppSettings(path, defaults));
  assert(readText(path).find("tme_") == string::npos);
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(loaded.tmeCountry == "PL" && loaded.tmeLanguage == "EN" && loaded.tmeCurrency == "EUR");

  AppSettings changed = defaults;
  changed.tmeCountry = "DE";
  assert(saveAppSettings(path, changed));
  assert(readText(path).find("tme_country=\"DE\"") != string::npos);
  assert(readText(path).find("tme_language") == string::npos);
  assert(loadAppSettings(path, loaded));
  assert(loaded.tmeCountry == "DE");
  assert(loaded.tmeLanguage == "EN");

  // A repeated TME key is refused, as a repeated symbol_standard is.
  {
    ofstream append(path, ios::app);
    append << "tme_country=\"US\"\n";
  }
  AppSettings repeated;
  assert(!loadAppSettings(path, repeated));
  filesystem::remove(path, cleanupError);
}

void testSharedVendorCurrencyPersists() {
  const auto path = testTempRoot() / "inventatory-shared-currency-test.conf";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  // Defaults differ (DigiKey USD, TME EUR), so no shared currency is chosen yet.
  AppSettings settings;
  assert(sharedVendorCurrency(settings).empty());

  // One currency, written into the existing keys only, so an older release still loads the file.
  setSharedVendorCurrency(settings, "PLN");
  assert(settings.digiKeyCurrency == "PLN" && settings.tmeCurrency == "PLN");
  assert(saveAppSettings(path, settings));
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(sharedVendorCurrency(loaded) == "PLN");

  // A file from before the currency was shared, with different values, has none.
  loaded.tmeCurrency = "EUR";
  assert(sharedVendorCurrency(loaded).empty());

  assert(isSupportedVendorCurrency("EUR") && isSupportedVendorCurrency("PLN") && isSupportedVendorCurrency("USD"));
  assert(!isSupportedVendorCurrency("eur") && !isSupportedVendorCurrency("GBP") && !isSupportedVendorCurrency(""));
  filesystem::remove(path, cleanupError);
}

void testSharedVendorRegionAndEnabledPersist() {
  const auto path = testTempRoot() / "inventatory-vendor-enabled-test.conf";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  // Defaults differ (DigiKey US, TME PL), so no shared region is chosen yet; every vendor is on.
  AppSettings settings;
  assert(sharedVendorRegion(settings).empty());
  assert(settings.digiKeyEnabled && settings.tmeEnabled && settings.mouserEnabled);

  setSharedVendorRegion(settings, "DE");
  settings.tmeEnabled = false;
  assert(saveAppSettings(path, settings));
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(sharedVendorRegion(loaded) == "DE");
  assert(loaded.digiKeyEnabled && !loaded.tmeEnabled && loaded.mouserEnabled);

  // An on vendor writes no key, so an older release still reads the file.
  settings.tmeEnabled = true;
  assert(saveAppSettings(path, settings));
  ifstream input(path);
  const string text((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  assert(text.find("digikey_enabled") == string::npos && text.find("tme_enabled") == string::npos &&
         text.find("mouser_enabled") == string::npos);

  assert(isValidVendorRegion("DE") && isValidVendorRegion("PL"));
  assert(!isValidVendorRegion("de") && !isValidVendorRegion("D") && !isValidVendorRegion("DEU") && !isValidVendorRegion(""));
  filesystem::remove(path, cleanupError);
}

void testDigiKeyCsvPolishHeaders() {
  const string csv =
      "Indeks,Nr kat. DigiKey,Manufacturer Part Number,Producent,Opis,Numer referencyjny klienta,IloĹ›Ä‡,"
      "Niezrealizowana pozycja zamĂłwienia,Cena jednostkowa,WartoĹ›Ä‡\n"
      "1,308-1571-1-ND,CDMC6D28NP-4R7MC,Sumida America Components Inc.,FIXED IND 4.7UH 3.7A 46.4 MOHM,,10,0,"
      "\"2,62800 zĹ‚\",\"26,28 zĹ‚\"\n";

  const auto result = parseDigiKeyCsvText(csv, {});
  assert(result.ok);
  assert(result.candidates.size() == 1);
  const auto& candidate = result.candidates.front();
  assert(candidate.item.digikeyPartNumber == "308-1571-1-ND");
  assert(candidate.item.sku == "CDMC6D28NP-4R7MC");
  assert(candidate.item.manufacturer == "Sumida America Components Inc.");
  assert(candidate.item.quantity == 10);
  assert(candidate.item.category == "Inductors");
  assert(candidate.item.reorderThreshold == 0);
  assert(candidate.item.parameters.size() == 4);
}

void testDigiKeyCsvCategoriesFromWholeWords() {
  // Categories come from whole words, so "uf", "nf", "led" and "ic" inside other words are ignored.
  const struct {
    const char* description;
    const char* category;
  } cases[] = {
      {"IC BUF NON-INVERT 5.5V SC70-5", "Integrated Circuits"},
      {"IC FLASH 64MBIT SPI 133MHZ 24UFBGA", "Integrated Circuits"},
      {"SENSOR INFRARED 940NM SMD", "Unsorted"},
      {"CABLE SHIELDED 4 CONDUCTOR", "Unsorted"},
      {"OSC TEMPERATURE CONTROLLED 10MHZ", "Unsorted"},
      {"FERRITE BEAD 600 OHM @ 100MHZ 0603", "Inductors"},
      {"RES SMD 10K OHM 1% 1/10W 0603", "Resistors"},
      {"RES 4.7 OHM 5% 1/4W", "Resistors"},
      {"CAP CER 100NF 50V X7R 0603", "Capacitors"},
      {"1UF 16V X7R 0603", "Capacitors"},
      {"LED GREEN CLEAR 0603 SMD", "Indicators"},
      {"CONN HEADER VERT 10POS 2.54MM", "Connectors"},
      {"CONN IC DIP SOCKET 8POS", "Connectors"},
      {"FIXED IND 4.7UH 3.7A", "Inductors"},
      {"FUSE BOARD MOUNT 1A 32VDC", "Fuses"},
      {"DIODE SCHOTTKY 40V 1A SOD123", "Diodes"},
      {"SWITCH TACTILE SPST-NO 0.05A", "Switches"},
  };
  string csv = "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n";
  int rowNumber = 0;
  for (const auto& entry : cases) {
    ++rowNumber;
    csv += to_string(rowNumber) + ",100-" + to_string(rowNumber) + "-ND,MPN-" + to_string(rowNumber) + ",Acme,\"" +
           entry.description + "\",1\n";
  }
  const auto categorized = parseDigiKeyCsvText(csv, {});
  assert(categorized.ok);
  assert(categorized.candidates.size() == sizeof(cases) / sizeof(cases[0]));
  for (size_t index = 0; index < categorized.candidates.size(); ++index) {
    assert(categorized.candidates[index].item.category == cases[index].category);
  }
}

void testDigiKeyCsvCommaDecimalPrices() {
  const string csv =
      "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
      "1,399-C0603C105K4RACTUCT-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,\"0,13420 zĹ‚\",\"6,71 zĹ‚\"\n";

  auto existing = makeSampleInventory();
  InventoryItem duplicate;
  duplicate.id = "existing-cap";
  duplicate.partName = "Existing Cap";
  duplicate.manufacturer = "KEMET";
  duplicate.category = "Capacitors";
  duplicate.quantity = 7;
  duplicate.digikeyPartNumber = "399-C0603C105K4RACTUCT-ND";
  duplicate.sku = "C0603C105K4RACTU";
  existing.push_back(duplicate);

  const auto result = parseDigiKeyCsvText(csv, existing);
  assert(result.ok);
  assert(result.candidates.size() == 1);
  assert(result.candidates.front().hasConflict);
  assert(result.candidates.front().existingItemId == "existing-cap");
  assert(result.candidates.front().matchedField == "DigiKey part");

  mergeImportedMetadata(duplicate, result.candidates.front().item);
  duplicate.quantity += result.candidates.front().item.quantity;
  assert(duplicate.quantity == 57);
}

void testDigiKeyCsvMergesDuplicateRows() {
  const string csv =
      "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
      "1,123-ABC-ND,ABC-123,Acme,Test resistor,3\n"
      "2,123-ABC-ND,ABC-123,Acme,Test resistor,5\n";
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(result.ok);
  assert(result.candidates.size() == 1);
  assert(result.candidates.front().item.quantity == 8);
  assert(result.candidates.front().warnings.size() == 1);
}

void testDigiKeyCsvMergesRowsWithoutDigiKeyNumber() {
  const string csv =
      "Manufacturer Part Number,Manufacturer,Description,Quantity\n"
      "ABC-456,Acme,Fallback part,2\n"
      "ABC-456,Acme,Fallback part,4\n";
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(result.ok);
  assert(result.candidates.size() == 1);
  assert(result.candidates.front().item.quantity == 6);
}

void testCategoryHeadersAndPartDescriptors() {
  auto backend = make_unique<MockPrinterBackend>();
  auto* backendPtr = backend.get();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  const auto expectHeader = [&](const InventoryItem& candidate, const string& expected) {
    const auto plan = service.buildLabelPlan(candidate);
    if (plan.categoryHeader != expected) {
      cerr << "Expected header '" << expected << "' but got '" << plan.categoryHeader << "' for "
           << candidate.id << '\n';
    }
    assert(plan.categoryHeader == expected);
    // The full name prints when the short one cuts words and the full one fits; otherwise the short one.
    const auto zpl = service.buildZpl(candidate);
    const bool printsFull = !plan.categoryHeaderFull.empty() &&
                            zpl.find("^FR^FD" + asciiUpper(plan.categoryHeaderFull) + "^FS") != string::npos;
    assert(printsFull || zpl.find("^FR^FD" + asciiUpper(expected) + "^FS") != string::npos);
    return plan;
  };

  struct DescriptorGoldenCase {
    string id;
    string partName;
    string manufacturer;
    string category;
    vector<Parameter> parameters;
    string notes;
    string expected;
  };

  const vector<DescriptorGoldenCase> descriptorGoldenCases = {
      {"golden-real-ne555", "IC OSC SNGL TIMER 100KHZ 8-SOIC", "Texas Instruments", "Integrated Circuits (ICs)",
       {{"Type", "Surface Mount"},
        {"Count", "-"},
        {"Frequency", "100kHz"},
        {"Voltage - Supply", "4.5V ~ 16V"},
        {"Operating Temperature", "0C ~ 70C"},
        {"Package / Case", "8-SOIC"}},
       "Created from a DigiKey code scan.", "Timer IC"},
      {"golden-voltage-ref", "Precision voltage reference", "Microchip", "Integrated Circuits",
       {{"Voltage Reference Type", "Shunt"}, {"Package / Case", "SOT-23"}}, {}, "Voltage Ref."},
      {"golden-buck", "IC REG BUCK 3.3V 2A TSOT23-6", "Monolithic Power", "Integrated Circuits",
       {{"Function", "DC-DC converter"}, {"Topology", "Buck"}, {"Package / Case", "TSOT-23-6"}}, {}, "Buck Converter"},
      {"golden-boost", "Boost converter", "Analog Devices", "Power Management ICs",
       {{"Function", "DC-DC converter"}, {"Topology", "Boost"}}, {}, "Boost Converter"},
      {"golden-buck-boost", "Buck-boost converter", "Texas Instruments", "Power Management ICs",
       {{"Function", "DC-DC converter"}, {"Topology", "Buck-Boost"}}, {}, "Buck-Boost Conv."},
      {"golden-ldo", "Low dropout linear regulator", "Microchip", "Voltage Regulators",
       {{"Output Voltage", "3.3V"}, {"Type", "LDO"}}, {}, "Linear Regulator"},
      {"golden-charger", "Li-ion battery charger", "Microchip", "Power Management ICs",
       {{"Function", "Battery Charger"}}, {}, "Battery Charger"},
      {"golden-load-switch", "Power distribution load switch", "Texas Instruments", "Power Management ICs",
       {{"Function", "Load Switch"}}, {}, "Load Switch"},
      {"golden-supervisor", "Voltage supervisor reset IC", "onsemi", "Power Management ICs",
       {{"Type", "Voltage Supervisor"}}, {}, "Volt Supervisor"},
      {"golden-protection", "ESD protection array", "Nexperia", "Integrated Circuits",
       {{"Function", "Protection"}, {"Type", "ESD"}}, {}, "Protection IC"},
      {"golden-opamp", "Dual operational amplifier", "Texas Instruments", "Linear - Amplifiers",
       {{"Gain Bandwidth", "10MHz"}, {"Slew Rate", "5V/us"}}, {}, "OP-AMP"},
      {"golden-comparator", "Dual comparator", "onsemi", "Linear - Comparators",
       {{"Function", "Comparator"}}, {}, "Comparator"},
      {"golden-adc", "12-bit analog to digital converter", "Microchip", "Data Acquisition",
       {{"Resolution", "12 bit"}, {"Interface", "SPI"}}, {}, "ADC"},
      {"golden-dac", "Digital to analog converter", "Microchip", "Data Acquisition",
       {{"Resolution", "12 bit"}, {"Interface", "I2C"}}, {}, "DAC"},
      {"golden-rtc", "Real-time clock IC", "NXP", "Clock/Timing",
       {{"Interface", "I2C"}}, {}, "RTC"},
      {"golden-clock-gen", "Clock generator PLL", "Skyworks", "Clock/Timing",
       {{"Frequency", "100MHz"}}, {}, "Clock Gen."},
      {"golden-memory", "Serial EEPROM memory", "Microchip", "Memory",
       {{"Memory Type", "EEPROM"}, {"Memory Size", "256Kbit"}, {"Memory Interface", "I2C"}}, {}, "EEPROM"},
      {"golden-logic-gate", "Quad NAND gate", "Texas Instruments", "Logic",
       {{"Function", "Logic Gate"}}, {}, "Logic Gate"},
      {"golden-logic-buffer", "Tri-state bus buffer", "Nexperia", "Logic",
       {{"Function", "Logic Buffer"}}, {}, "Logic Buffer"},
      {"golden-level-shifter", "Voltage level shifter", "Nexperia", "Logic",
       {{"Function", "Voltage Translator"}}, {}, "Level Shifter"},
      {"golden-transceiver", "CAN bus transceiver", "Texas Instruments", "Interface",
       {{"Interface", "CAN"}}, {}, "Transceiver"},
      {"golden-mux", "Analog multiplexer demultiplexer", "Analog Devices", "Interface",
       {{"Function", "Multiplexer"}}, {}, "Mux/Demux"},
      {"golden-hbridge", "H-bridge motor driver", "STMicroelectronics", "Integrated Circuits",
       {{"Function", "Motor control"}, {"Output Type", "H-Bridge"}}, {}, "H-Bridge"},
      {"golden-motor-driver", "Dual motor driver", "Texas Instruments", "Integrated Circuits",
       {{"Function", "Motor Driver"}, {"Output Type", "Half Bridge"}}, {}, "Motor Driver"},
      {"golden-gate-driver", "MOSFET gate driver", "Microchip", "Integrated Circuits",
       {{"Function", "Gate Driver"}}, {}, "Gate Driver"},
      {"golden-temp-sensor", "Digital temperature sensor", "Texas Instruments", "Sensors",
       {{"Sensor Type", "Temperature"}, {"Output", "I2C"}}, {}, "Temp Sensor"},
      {"golden-pressure-sensor", "Board mount pressure sensor", "Bosch", "Sensors",
       {{"Sensor Type", "Pressure"}, {"Output", "I2C"}}, {}, "Pressure Sensor"},
      {"golden-imu", "3-axis IMU", "TDK InvenSense", "Sensors",
       {{"Sensor Type", "3-axis accelerometer / gyroscope"}, {"Output", "I2C"}}, {}, "3 Axis IMU"},
      {"golden-current-sensor", "Current monitor sensor", "Allegro", "Sensors",
       {{"Function", "Current Monitor"}, {"Output", "Analog"}}, {}, "Current Sensor"},
      {"golden-mcu", "STM32G0 microcontroller", "STMicroelectronics", "MCUs",
       {{"Core Processor", "ARM Cortex-M0+"}, {"Program Memory Size", "128KB"}}, {}, "Microcontroller"},
      {"golden-mosfet", "N-channel MOSFET", "Alpha & Omega", "MOSFETs",
       {{"FET Type", "N-Channel"}, {"Drain-Source Voltage", "30V"}, {"Rds On", "12mOhm"}}, {}, "N-MOSFET"},
      {"golden-bjt", "NPN transistor", "onsemi", "Transistors",
       {{"Transistor Type", "NPN"}, {"Collector Current", "600mA"}}, {}, "BJT NPN"},
      {"golden-tvs", "ESD TVS diode", "Littelfuse", "Transient Voltage Suppressors",
       {{"Voltage - Reverse Standoff (Typ)", "16V"}}, {}, "TVS Diode"},
      {"golden-schottky", "Schottky rectifier diode", "Diodes Inc.", "Schottky Diodes",
       {{"Forward Voltage", "0.38V"}, {"Reverse Voltage", "40V"}}, {}, "Schottky Diode"},
      {"golden-connector", "Board header connector", "Harwin", "Connectors",
       {{"Number of Positions", "8"}, {"Connector Type", "Header"}}, {}, "Connector"},
      {"golden-resistor", "RES 10K OHM 1% 0603", "Yageo", "Resistors",
       {{"Resistance", "10k Ohm"}, {"Tolerance", "1%"}}, {}, "Resistor"},
      {"golden-capacitor", "CAP CER 1UF 16V X7R 0603", "Murata", "Capacitors",
       {{"Capacitance", "1uF"}, {"Voltage - Rated", "16V"}}, {}, "Capacitor"},
      {"golden-inductor", "FIXED IND 4.7UH 3.7A", "Sumida", "Inductors",
       {{"Inductance", "4.7uH"}, {"Current Rating", "3.7A"}}, {}, "Inductor"},
      {"golden-crystal", "16MHz crystal", "Abracon", "Crystals",
       {{"Frequency", "16MHz"}, {"Load Capacitance", "18pF"}}, {}, "Crystal"},
  };

  for (const auto& golden : descriptorGoldenCases) {
    InventoryItem candidate;
    candidate.id = golden.id;
    candidate.partName = golden.partName;
    candidate.manufacturer = golden.manufacturer;
    candidate.category = golden.category;
    candidate.parameters = golden.parameters;
    candidate.notes = golden.notes;
    expectHeader(candidate, golden.expected);
    assert(partShortDescription(candidate) == golden.expected);
  }

  const auto vendorFixture = [&](const string& provider, const string& category, const string& title,
                                 vector<Parameter> parameters, const string& purpose, const string& print,
                                 PartLabelSource source) {
    InventoryItem candidate;
    candidate.vendorMetadata.provider = provider;
    candidate.vendorMetadata.categoryPath = {category};
    candidate.vendorMetadata.title = title;
    candidate.vendorMetadata.parameters = std::move(parameters);
    const auto descriptor = describePart(candidate);
    if (descriptor.purposeLabel != purpose || descriptor.printLabel != print || descriptor.source != source) {
      cerr << "Descriptor mismatch for category '" << category << "': expected '" << purpose << "' / '" << print
           << "', got '" << descriptor.purposeLabel << "' / '" << descriptor.printLabel << "'\n";
    }
    assert(descriptor.purposeLabel == purpose);
    assert(descriptor.printLabel == print);
    assert(descriptor.source == source);
  };

  // Each vendor supplies the same metadata contract, so categories are checked offline.
  vendorFixture("digikey", "Fuses", "Fuse with ADC monitoring", {{"Resolution", "12 bit"}},
                "Fuse", "Fuse", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Circuit Protection - Fuses", "FUSE GLASS 1A 250VAC", {},
                "Fuse", "Fuse", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Inductors, Coils, Chokes - Fixed Inductors", "FIXED IND 4.7UH", {},
                "Fixed Inductor", "Fixed Inductor", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Diodes - Rectifiers - Single", "DIODE SCHOTTKY 40V", {},
                "Schottky Diode", "Schottky Diode", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Data Acquisition", "12-bit analog-to-digital converter", {{"Resolution", "12 bit"}},
                "Analog-to-Digital Converter", "ADC", PartLabelSource::VendorRule);
  vendorFixture("tme", "Memory", "EEPROM timing controller", {{"Function", "Timer"}},
                "EEPROM", "EEPROM", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Clock/Timing", "Single timer oscillator", {},
                "Timer IC", "Timer IC", PartLabelSource::VendorRule);
  vendorFixture("mouser", "Voltage Regulators", "LDO regulator", {{"Type", "LDO"}},
                "Linear Voltage Regulator", "Linear Regulator", PartLabelSource::VendorRule);
  vendorFixture("tme", "Connectors", "Header", {{"Number of Positions", "8"}},
                "Connector", "Connector", PartLabelSource::VendorCategory);

  // Keep the concrete subtype of a DigiKey discrete leaf, not the generic semiconductor family.
  vendorFixture("digikey", "Transistors - Bipolar (BJT) - Single", "TRANS NPN 40V 0.2A SOT-23",
                {{"Transistor Type", "NPN"}}, "NPN BJT Transistor", "BJT NPN", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Transistors - FETs, MOSFETs - Single", "MOSFET P-CH 30V 4A SOT-23",
                {{"FET Type", "P-Channel"}}, "P-Channel MOSFET", "P-MOSFET", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Diodes - Zener - Single", "DIODE ZENER 5.1V 500MW SOD-123",
                {{"Diode Type", "Zener"}}, "Zener Diode", "Zener Diode", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Diodes - TVS - Single", "TVS DIODE 24VWM 38.9VC SMA",
                {{"Type", "Zener"}}, "TVS Diode", "TVS Diode", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Discrete Semiconductor Products", "DIODE SCHOTTKY 40V 3A DO214AC",
                {{"Technology", "Schottky"}}, "Schottky Diode", "Schottky Diode", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Discrete Semiconductor Products", "TRANS PNP 40V 0.6A SOT23-3", {},
                "PNP BJT Transistor", "BJT PNP", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Thyristors - TRIACs", "TRIAC 600V 4A TO-220", {},
                "TRIAC", "TRIAC", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Capacitors - Ceramic Capacitors", "CAP CER 1UF 16V X7R 0603", {},
                "Ceramic Capacitor", "Ceramic Cap", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Switches - Tactile Switches", "SWITCH TACTILE SPST-NO 0.05A 12V", {},
                "Tactile Switch", "Tactile Switch", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Connectors, Interconnects - USB, DVI, HDMI Connectors", "CONN USB TYPE-C", {},
                "USB Connector", "USB Connector", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Power Supplies - Board Mount - AC DC Converters", "AC/DC CONVERTER 5V 5W", {},
                "AC-DC Converter", "AC-DC Converter", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Integrated Circuits (ICs)", "IC REG BUCK 3.3V 2A TSOT23-6",
                {{"Topology", "Buck"}}, "Buck Converter", "Buck Converter", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Integrated Circuits (ICs)", "IC EEPROM 32KBIT I2C 8SOIC",
                {{"Memory Type", "EEPROM"}}, "EEPROM", "EEPROM", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Integrated Circuits (ICs)", "IC USB TO UART BRIDGE SSOP-28",
                {{"Function", "USB to UART"}}, "USB-UART Bridge", "USB-UART Bridge", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Logic", "IC 8-BIT SHIFT REGISTER SOIC-16",
                {{"Function", "Shift Register"}}, "Shift Register", "Shift Register", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Clock/Timing", "IC RTC I2C 8SOIC",
                {{"Function", "Real Time Clock"}}, "Real-Time Clock", "RTC", PartLabelSource::VendorRule);

  // Categories, not loose words in the title, decide the printed type.
  vendorFixture("digikey", "Switches - Tactile Switches", "TACTILE SWITCH", {},
                "Tactile Switch", "Tactile Switch", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Pushbutton Switches", "Illuminated pushbutton", {},
                "Pushbutton Switch", "Pushbutton", PartLabelSource::VendorCategory);
  vendorFixture("tme", "Diodes - Zener Diodes", "Zener diode 5.1V", {},
                "Zener Diode", "Zener Diode", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Circuit Protection - Varistors, MOVs", "MOV 275VAC", {},
                "Varistor", "Varistor", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Resistors - Chip Resistor - Surface Mount", "RES 10K", {},
                "Surface-Mount Resistor", "SMD Resistor", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Capacitors - Ceramic Capacitors", "CAP CER 1UF", {},
                "Ceramic Capacitor", "Ceramic Cap", PartLabelSource::VendorCategory);
  vendorFixture("tme", "Inductors, Coils, Chokes - Ferrite Beads and Chips", "FERRITE BEAD", {},
                "Ferrite Bead", "Ferrite Bead", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Connectors, Interconnects - USB, DVI, HDMI Connectors", "USB TYPE-C", {},
                "USB Connector", "USB Connector", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Optocouplers", "Phototransistor output", {},
                "Optocoupler", "Optocoupler", PartLabelSource::VendorCategory);
  vendorFixture("tme", "Relays - Signal Relays", "SIGNAL RELAY", {},
                "Signal Relay", "Signal Relay", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Sensors, Transducers - Temperature Sensors - Analog and Digital Output", "I2C SENSOR", {},
                "Temperature Sensor", "Temp Sensor", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Power Supplies - Board Mount - DC DC Converters", "DC/DC MODULE", {},
                "DC-DC Converter", "DC-DC Converter", PartLabelSource::VendorCategory);
  vendorFixture("tme", "PMIC - Voltage Regulators - DC DC Switching Regulators", "BUCK REGULATOR", {},
                "Switching Regulator", "Switch Regulator", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "RF and Wireless - RF Transceiver Modules and Modems", "WIRELESS MODULE", {},
                "RF Module", "RF Module", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Development Boards, Kits, Programmers", "EVALUATION BOARD", {},
                "Development Board", "Dev Board", PartLabelSource::VendorCategory);

  InventoryItem genericConverter;
  genericConverter.vendorMetadata.provider = "digikey";
  genericConverter.vendorMetadata.categoryPath = {"Data Acquisition"};
  genericConverter.vendorMetadata.parameters = {{"Resolution", "12 bit"}};
  assert(describePart(genericConverter).printLabel == "Data Converter");

  InventoryItem overrideItem;
  overrideItem.labelOverride = "Workshop custom fuse";
  const auto overridden = describePart(overrideItem);
  assert(overridden.purposeLabel == "Workshop custom fuse");
  assert(overridden.printLabel == "Workshop custom fuse");
  assert(overridden.source == PartLabelSource::ManualOverride);

  const auto info = service.configuredPrinterInfo();
  assert(info.has_value());
  assert(info->portName == "USB001");

  const auto check = service.probeConfiguredPrinter();
  assert(check.ok);

  InventoryItem item;
  item.id = "res-0603-10k";
  item.partName = "10k resistor";
  item.manufacturer = "Yageo";
  item.category = "Resistors";
  item.quantity = 100;
  item.reorderThreshold = 20;
  item.lastUpdated = 1710000000;
  item.createdAt = 1710000000;
  item.inventatoryId = "Inventatory:R-00123";
  item.machineCode = "0002";
  item.sku = "RC0603FR-0710KL";
  item.digikeyPartNumber = "311-10.0KHRCT-ND";
  item.parameters = {{"Resistance", "10k Ohm"}, {"Tolerance", "1%"}, {"Power Dissipation", "0.125W"}};

  const auto plan = service.buildLabelPlan(item);
  assert(plan.categoryHeader == "Resistor");
  assert(plan.mainIsMeasuredValue);
  assert(plan.mainValue == u8"10k\u03A9");
  assert(plan.mainTolerance == "1%");
  assert(plan.packageLine.empty());
  assert(plan.manufacturerLine == "Yageo");
  assert(plan.parameters.size() == 1);
  assert(labelTile(plan, "POWER") == "125mW");
  assert(labelTile(plan, "RESISTANCE").empty());
  assert(plan.inventatoryId == "Inventatory:R-00123");
  assert(plan.scannerHint == "R-0002");
  assert(plan.barcodeHint == "0002");
  const auto zpl = service.buildZpl(item);
  assert(!zpl.empty());
  assert(zpl.find("10kOhms") == string::npos);
  assert(zpl.find("Tol ") == string::npos);
  assert(zpl.find("Tempco") == string::npos);
  assert(zpl.find("^FO13,5^A0N,16,16^FR^FDRESISTOR^FS") != string::npos);
  // Number, smaller unit and tolerance share one baseline, centred between header and package.
  assert(zpl.find("^FO30,34^A0N,46,46^FD10k^FS") != string::npos);
  assert(zpl.find(u8"^FD\u03A9^FS") != string::npos);
  assert(zpl.find("^A0N,18,18^FD1%^FS") != string::npos);
  assert(zpl.find("^FDPOWER^FS") != string::npos);
  assert(zpl.find("^FD125mW^FS") != string::npos);
  assert(zpl.find("^FDYageo^FS") != string::npos);
  assert(zpl.find("^FO180,18^BQN,2,3^FDLA,0002^FS") != string::npos);
  // The short ID sits under the QR code for manual lookup, centred on its 63-dot symbol.
  assert(zpl.find("^FO188,94^A0N,14,14^FDR-0002^FS") != string::npos);
  // Header bar starts at y 0 (prints land ~10 dots low) and carries the 5 x 5 logo.
  assert(zpl.find("^FO7,0^GB236,22,22,B,4^FS") != string::npos);
  assert(zplOccurrences(zpl, "^GB3,3,3^FS") == 10);
  assert(zpl.find("^FO224,4^FR^GB3,3,3^FS") != string::npos);
  assert(zpl.find("^FO236,10^FR^GB3,3,3^FS") != string::npos);
  // Without a rack slot the pen field is the only slot area.
  assert(zpl.find("^FDSLOT^FS") != string::npos);
  assert(zpl.find("^FDNEW SLOT^FS") == string::npos);
  assert(zpl.find("^FO180,111^GB63,23,2,B,3^FS") == string::npos);
  // The caption moves up into the chip's place and the pen field grows to fill it.
  assert(zpl.find("^FO180,111^A0N,11,11^FDSLOT^FS") != string::npos);
  assert(zpl.find("^FO180,123^GB7,2,2^FS") != string::npos);
  const auto rackPlan = service.buildLabelPlan(item, "R3-E3");
  assert(rackPlan.rackLocation == "R3-E3");
  assert(rackPlan.rackCode == "R3");
  assert(rackPlan.rackCell == "E3");
  const auto rackZpl = service.buildZpl(item, "R3-E3");
  assert(rackZpl.find("^FO180,111^GB63,23,2,B,3^FS") != string::npos);
  assert(rackZpl.find("^FO180,111^GB40,23,23,B,3^FS") != string::npos);
  assert(rackZpl.find("^FO190,116^A0N,17,17^FR^FDR3^FS") != string::npos);
  assert(rackZpl.find("^FO221,115^A0N,19,19^FDE3^FS") != string::npos);
  assert(rackZpl.find("^FDNEW SLOT^FS") != string::npos);
  // The pen field is plain corner brackets: no tick marks at the rack/cell split.
  assert(rackZpl.find("^GB1,5,1^FS") == string::npos);
  assert(zplOccurrences(rackZpl, "^GB7,2,2^FS") == 4);
  assert(zplOccurrences(rackZpl, "^GB2,7,2^FS") == 4);
  // Three-digit racks stay inside the black half of the slot chip.
  const auto wideRackPlan = service.buildLabelPlan(item, "R123-b2");
  assert(wideRackPlan.rackCode == "R123");
  assert(wideRackPlan.rackCell == "B2");
  const auto wideRackZpl = service.buildZpl(item, "R123-b2");
  const auto wideRackField = wideRackZpl.find("^FR^FDR123^FS");
  assert(wideRackField != string::npos);
  const auto wideRackFont = wideRackZpl.rfind("^A0N,", wideRackField);
  const auto wideRackSize = stoi(wideRackZpl.substr(wideRackFont + 5));
  assert(wideRackSize >= 13 && wideRackSize <= 17);
  assert(estimateFont0Width("R123", wideRackSize, wideRackSize) <= 35);
  assert(wideRackZpl.find("^FDB2^FS") != string::npos);
  assert(zpl.find("^BC") == string::npos);

  string error;
  assert(service.printItemLabel(item, &error));
  assert(error.empty());
  assert(backendPtr->lastPrinterName_ == "ZDesigner LP 2824 Plus (ZPL)");
  assert(backendPtr->lastJobName_.find("Inventatory Label") == 0);
  assert(backendPtr->lastZpl_.find("^FDLA,0002^FS") != string::npos);
  const auto wireZpl = service.buildWireLabelZpl("12V");
  assert(wireZpl.find("^A0N,68,58^FB236,1,0,C^FD12V^FS") != string::npos);
  assert(wireZpl.find("^FO10,112^A0N,68,58^FB236,1,0,C^FD12V^FS") != string::npos);
  const auto longWireZpl = service.buildWireLabelZpl("CONTROL SIGNAL +5V");
  assert(longWireZpl.find("^A0N,28,16^FB236,1,0,C^FDCONTROL SIGNAL +5V^FS") != string::npos);
  assert(longWireZpl.find("^FO10,112^A0N,28,16^FB236,1,0,C^FDCONTROL SIGNAL +5V^FS") != string::npos);
  assert(service.printWireLabel("GND", &error));
  assert(backendPtr->lastJobName_ == "Inventatory Wire Label");

  InventatoryRack resistorRack;
  resistorRack.id = "rack-res-1";
  resistorRack.code = "R1";
  resistorRack.componentType = "resistors";
  const auto rackLabelPlan = service.buildRackLabelPlan(resistorRack);
  assert(rackLabelPlan.categoryText == "RESISTORS");
  assert(rackLabelPlan.shortCategoryText.empty());
  assert(rackLabelPlan.rackNumber == "01");
  assert(rackLabelPlan.symbolKey == "resistor");
  const auto rackLabelZpl = service.buildRackLabelZpl(resistorRack);
  assert(rackLabelZpl.find("^FDINVENTATORY RACK^FS") != string::npos);
  assert(rackLabelZpl.find("^FDRESISTORS^FS") != string::npos);
  assert(rackLabelZpl.find("^FD01^FS") != string::npos);
  assert(rackLabelZpl.find("^FDRACK^FS") != string::npos);
  // The title starts at the left of the header bar and the brand mark sits at its right end.
  assert(rackLabelZpl.find("^FO7,0^GB236,22,22,B,4^FS") != string::npos);
  assert(rackLabelZpl.find("^FO224,4^FR^GB3,3,3^FS") != string::npos);
  assert(rackLabelZpl.find("^FO13,5^A0N,16,16^FR^FDINVENTATORY RACK^FS") != string::npos);
  // No horizontal division line between the symbol and the type name.
  assert(rackLabelZpl.find("^GB120,1,1^FS") == string::npos);
  // The IEC resistor is a 120 x 34 dot graphic, the ANSI zigzag 120 x 42.
  assert(rackLabelZpl.find("^GFA,510,510,15,") != string::npos);
  const auto usResistorZpl = service.buildRackLabelZpl(resistorRack, SymbolStandard::Us);
  assert(usResistorZpl.find("^GFA,630,630,15,") != string::npos);
  assert(usResistorZpl != rackLabelZpl);

  // Only the resistor and the fuse differ between the standards.
  const auto sameInBothStandards = [&](const string& type) {
    InventatoryRack rack;
    rack.code = "R5";
    rack.componentType = type;
    return service.buildRackLabelZpl(rack, SymbolStandard::Eu) == service.buildRackLabelZpl(rack, SymbolStandard::Us);
  };
  for (const auto* type : {"Capacitors", "Inductors", "Diodes", "Indicators", "Transistors", "Integrated Circuits",
                           "Timing", "Connectors", "smd widgets"}) {
    assert(sameInBothStandards(type));
  }
  assert(!sameInBothStandards("Fuses"));
  assert(!sameInBothStandards("resistor"));

  InventatoryRack customRack;
  customRack.id = "rack-custom-1";
  customRack.code = "R12";
  customRack.componentType = "smd widgets";
  const auto customRackPlan = service.buildRackLabelPlan(customRack);
  assert(customRackPlan.categoryText == "SMD WIDGETS");
  assert(customRackPlan.rackNumber == "12");
  assert(customRackPlan.symbolKey == "grid");
  const auto customRackZpl = service.buildRackLabelZpl(customRack);
  // A custom type has no electrical symbol: it gets the 5 x 5 grid, and its name splits.
  assert(customRackZpl.find("^GFA,594,594,9,") != string::npos);
  assert(customRackZpl.find("^FDSMD^FS") != string::npos);
  assert(customRackZpl.find("^FDWIDGETS^FS") != string::npos);

  // The full name is used while it fits; otherwise the short form.
  InventatoryRack longRack;
  longRack.id = "rack-long-1";
  longRack.code = "R13";
  longRack.componentType = "integrated circuits";
  const auto longRackPlan = service.buildRackLabelPlan(longRack);
  assert(longRackPlan.categoryText == "INTEGRATED CIRCUITS");
  assert(longRackPlan.shortCategoryText == "ICs");
  const auto longRackZpl = service.buildRackLabelZpl(longRack);
  assert(longRackZpl.find("^FDICs^FS") != string::npos);
  assert(longRackZpl.find("INTEGRATED") == string::npos);
  const auto rackNameSize = [&](const string& type, const string& text) {
    InventatoryRack rack;
    rack.code = "R2";
    rack.componentType = type;
    const auto zpl = service.buildRackLabelZpl(rack);
    const auto field = zpl.find("^FD" + text + "^FS");
    assert(field != string::npos);
    return stoi(zpl.substr(zpl.rfind("^A0N,", field) + 5));
  };
  assert(rackNameSize("Indicators", "INDICATORS") >= 22);
  assert(rackNameSize("Capacitors", "CAPACITORS") >= 22);
  assert(rackNameSize("Timing", "TIMING") >= 22);
  InventatoryRack ledRack;
  ledRack.code = "R5";
  ledRack.componentType = "LEDs";
  assert(service.buildRackLabelPlan(ledRack).symbolKey == "led");

  // Every symbol is centred in the space between the header bar and the type name.
  for (const auto& [type, nameText] : vector<pair<string, string>>{{"Transistors", "TRANSISTORS"},
                                                                    {"Resistors", "RESISTORS"},
                                                                    {"Integrated Circuits", "ICs"},
                                                                    {"Fuses", "FUSES"}}) {
    InventatoryRack rack;
    rack.code = "R4";
    rack.componentType = type;
    for (const auto standard : {SymbolStandard::Eu, SymbolStandard::Us}) {
      const auto zpl = service.buildRackLabelZpl(rack, standard);
      const auto graphic = zpl.find("^GFA,");
      const auto origin = zpl.rfind("^FO", graphic);
      const auto symbolY = stoi(zpl.substr(zpl.find(',', origin) + 1));
      const auto bytes = stoi(zpl.substr(graphic + 5));
      const auto bytesPerRow = stoi(zpl.substr(zpl.find(',', zpl.find(',', graphic + 5) + 1) + 1));
      const auto nameField = zpl.find("^FD" + nameText + "^FS");
      assert(nameField != string::npos);
      const auto nameOrigin = zpl.rfind("^FO", nameField);
      const auto nameY = stoi(zpl.substr(zpl.find(',', nameOrigin) + 1));
      const auto symbolCenter = symbolY + bytes / bytesPerRow / 2.0;
      assert(abs(symbolCenter - (22 + nameY) / 2.0) <= 1.0);
    }
  }

  // Three-digit racks step down but never below 48 dots, and nothing leaves the safe area.
  InventatoryRack wideRack;
  wideRack.code = "R128";
  wideRack.componentType = "Transistors";
  const auto wideRackLabelZpl = service.buildRackLabelZpl(wideRack);
  const auto wideRackNumberField = wideRackLabelZpl.find("^FD128^FS");
  assert(wideRackNumberField != string::npos);
  const auto wideRackNumberSize = stoi(wideRackLabelZpl.substr(wideRackLabelZpl.rfind("^A0N,", wideRackNumberField) + 5));
  assert(wideRackNumberSize >= 48 && wideRackNumberSize < 88);
  assert(estimateFont0Width("128", wideRackNumberSize, wideRackNumberSize) <= 90);
  for (const auto* type : {"Resistors", "Capacitors", "Inductors", "Diodes", "Indicators", "Transistors",
                           "Integrated Circuits", "Timing", "Fuses", "Connectors", "smd widgets",
                           "Very long custom rack type name"}) {
    for (const auto standard : {SymbolStandard::Eu, SymbolStandard::Us}) {
      InventatoryRack rack;
      rack.code = "R99";
      rack.componentType = type;
      const auto zpl = service.buildRackLabelZpl(rack, standard);
      for (auto at = zpl.find("^FO"); at != string::npos; at = zpl.find("^FO", at + 3)) {
        const auto comma = zpl.find(',', at);
        const auto fieldX = stoi(zpl.substr(at + 3));
        const auto fieldY = stoi(zpl.substr(comma + 1));
        const auto end = zpl.find("^FS", at);
        const auto field = zpl.substr(at, end - at);
        assert(fieldX >= 7);
        if (const auto graphic = field.find("^GFA,"); graphic != string::npos) {
          const auto bytesPerRow = stoi(field.substr(field.find(',', field.find(',', graphic + 5) + 1) + 1));
          const auto bytes = stoi(field.substr(graphic + 5));
          assert(fieldX + bytesPerRow * 8 <= 243 && fieldY + bytes / bytesPerRow <= 179);
        } else if (const auto box = field.find("^GB"); box != string::npos) {
          const auto width = stoi(field.substr(box + 3));
          const auto height = stoi(field.substr(field.find(',', box) + 1));
          assert(fieldX + width <= 243 && fieldY + height <= 179);
        } else if (const auto font = field.find("^A0N,"); font != string::npos) {
          const auto size = stoi(field.substr(font + 5));
          const auto text = field.substr(field.find("^FD") + 3);
          assert(fieldX + estimateFont0Width(text, size, size) <= 243 && fieldY + size <= 179 + 4);
        }
      }
    }
  }

  // Symbol lookup follows the rack allocator's singular and plural spellings.
  assert(rackSymbolKey("Resistor") == "resistor" && rackSymbolKey("  RESISTORS ") == "resistor");
  assert(rackSymbolKey("Integrated Circuits") == "ic" && rackSymbolKey("ICs") == "ic");
  assert(rackSymbolKey("Timing") == "crystal" && rackSymbolKey("Crystals") == "crystal");
  assert(rackSymbolKey("Indicators") == "led" && rackSymbolKey("Fuses") == "fuse");
  assert(rackSymbolKey("") == "grid" && rackSymbolKey("Widgets") == "grid");
  for (size_t index = 0; index < kRackSymbolSetCount; ++index) {
    for (const auto* bitmap : {kRackSymbolSets[index].eu, kRackSymbolSets[index].us}) {
      assert(bitmap != nullptr && bitmap->width > 0 && bitmap->width <= 120 && bitmap->height > 0 &&
             bitmap->height <= 80 && bitmap->bytesPerRow == (bitmap->width + 7) / 8);
      bool anyBlack = false;
      for (int byte = 0; byte < bitmap->bytesPerRow * bitmap->height; ++byte) anyBlack = anyBlack || bitmap->data[byte] != 0;
      assert(anyBlack);
    }
  }
  // The connector's pin array is centred in its outline; the transistor is centred on its circle
  // rather than on a bounding box that also holds the long base lead.
  const auto symbolBitmap = [&](const string& key) -> const RackSymbolBitmap& {
    for (size_t index = 0; index < kRackSymbolSetCount; ++index) {
      if (key == kRackSymbolSets[index].key) return *kRackSymbolSets[index].eu;
    }
    assert(false);
    return *kRackSymbolSets[0].eu;
  };
  const auto mirrorMismatch = [](const RackSymbolBitmap& bitmap) {
    const auto black = [&](int x, int y) { return (bitmap.data[y * bitmap.bytesPerRow + x / 8] >> (7 - x % 8)) & 1; };
    int mismatched = 0;
    int total = 0;
    for (int y = 0; y < bitmap.height; ++y) {
      for (int x = 0; x < bitmap.width / 2; ++x) {
        total += 1;
        mismatched += black(x, y) != black(bitmap.width - 1 - x, y) ? 1 : 0;
      }
    }
    return 100.0 * mismatched / total;
  };
  assert(mirrorMismatch(symbolBitmap("connector")) < 4.0);
  assert(mirrorMismatch(symbolBitmap("grid")) < 4.0);
  assert(abs(symbolBitmap("transistor").width - symbolBitmap("transistor").height) <= 1);

  SymbolStandard parsedStandard = SymbolStandard::Us;
  assert(parseSymbolStandard(" EU ", parsedStandard) && parsedStandard == SymbolStandard::Eu);
  assert(parseSymbolStandard("us", parsedStandard) && parsedStandard == SymbolStandard::Us);
  assert(!parseSymbolStandard("iso", parsedStandard) && parsedStandard == SymbolStandard::Us);

  error.clear();
  assert(service.printRackLabel(resistorRack, &error));
  assert(error.empty());
  assert(backendPtr->lastJobName_ == "Inventatory Rack R1");
  assert(backendPtr->lastZpl_.find("^FD01^FS") != string::npos);
  assert(backendPtr->lastZpl_.find("^GFA,510,510,15,") != string::npos);
  assert(service.printRackLabel(resistorRack, &error, SymbolStandard::Us));
  assert(backendPtr->lastZpl_.find("^GFA,630,630,15,") != string::npos);

  InventoryItem tvsDiode;
  tvsDiode.id = "tvs-1";
  tvsDiode.partName = "ESD clamp";
  tvsDiode.manufacturer = "Littelfuse";
  tvsDiode.category = "Transient Voltage Suppressors";
  tvsDiode.parameters = {{"Voltage - Reverse Standoff (Typ)", "16V"},
                         {"Voltage - Clamping (Max) @ Ipp", "26V"},
                         {"Current - Peak Pulse (10/1000Âµs)", "23.1A"},
                         {"Power - Peak Pulse", "600W"}};
  const auto tvsPlan = service.buildLabelPlan(tvsDiode);
  assert(tvsPlan.categoryHeader == "TVS Diode");
  assert(tvsPlan.parameters.size() == 4);
  assert(tvsPlan.parameters[0].caption == "STANDOFF V." && tvsPlan.parameters[0].value == "16V");
  assert(tvsPlan.parameters[1].caption == "CLAMP VOLTAGE" && tvsPlan.parameters[1].value == "26V");
  assert(tvsPlan.parameters[2].caption == "PEAK PULSE I" && tvsPlan.parameters[2].value == "23.1A");
  assert(labelTile(tvsPlan, "PEAK PULSE P.") == "600W");
  const auto tvsZpl = service.buildZpl(tvsDiode);
  assert(tvsZpl.find("^FR^FDTVS DIODE^FS") != string::npos);
  assert(tvsZpl.find("^FDSTANDOFF V.^FS") != string::npos);
  assert(tvsZpl.find("^FO7,123^A0N,22,22^FD16V^FS") != string::npos);
  assert(tvsZpl.find("^FDCLAMP VOLTAGE^FS") != string::npos);
  assert(tvsZpl.find("^FDPEAK PULSE I^FS") != string::npos);
  assert(tvsZpl.find("^FD23.1A^FS") != string::npos);
  assert(tvsZpl.find("^FDPEAK PULSE P.^FS") != string::npos);
  assert(tvsZpl.find("^FO88,112^GB1,72,1^FS") != string::npos);

  InventoryItem circuitProtectionTvs;
  circuitProtectionTvs.partName = "SURGE SUPPRESSOR 24V";
  circuitProtectionTvs.category = "Circuit Protection";
  circuitProtectionTvs.parameters = {{"Technology", "TVS"}};
  assert(service.buildLabelPlan(circuitProtectionTvs).categoryHeader == "TVS Diode");

  InventoryItem protectionIc;
  protectionIc.id = "prot-ic-1";
  protectionIc.partName = "ESD protection array";
  protectionIc.manufacturer = "Nexperia";
  protectionIc.category = "Integrated Circuits";
  protectionIc.parameters = {{"Function", "Protection"}, {"Type", "ESD"}};
  const auto protectionPlan = service.buildLabelPlan(protectionIc);
  assert(protectionPlan.categoryHeader == "Protection IC");
  assert(service.buildZpl(protectionIc).find("^FR^FDPROTECTION IC^FS") != string::npos);

  {
    InventoryItem buckIc;
    buckIc.id = "buck-ic-1";
    buckIc.partName = "Synchronous buck converter";
    buckIc.manufacturer = "Texas Instruments";
    buckIc.category = "Integrated Circuits";
    buckIc.notes = "Integrated circuit with diode clamp and switching regulator topology from a wide input rail.";
    buckIc.parameters = {{"Function", "DC-DC converter"}, {"Topology", "Buck"}, {"Package / Case", "QFN-16"}};
    const auto buckPlan = expectHeader(buckIc, "Buck Converter");
    assert(buckPlan.mainValue == "Synchronous buck converter");
  }

  {
    InventoryItem boostIc;
    boostIc.id = "boost-ic-1";
    boostIc.partName = "Boost converter";
    boostIc.manufacturer = "Analog Devices";
    boostIc.category = "Integrated Circuits";
    boostIc.parameters = {{"Function", "DC-DC converter"}, {"Topology", "Boost"}, {"Package / Case", "QFN-20"}};
    expectHeader(boostIc, "Boost Converter");
  }

  {
    InventoryItem buckBoostIc;
    buckBoostIc.id = "buck-boost-ic-1";
    buckBoostIc.partName = "Buck-boost converter";
    buckBoostIc.manufacturer = "Texas Instruments";
    buckBoostIc.category = "Integrated Circuits";
    buckBoostIc.parameters = {{"Function", "DC-DC converter"}, {"Topology", "Buck-Boost"}, {"Package / Case", "QFN-24"}};
    expectHeader(buckBoostIc, "Buck-Boost Conv.");
  }

  {
    InventoryItem hBridge;
    hBridge.id = "hbridge-1";
    hBridge.partName = "H-bridge motor driver";
    hBridge.manufacturer = "STMicroelectronics";
    hBridge.category = "Integrated Circuits";
    hBridge.parameters = {{"Function", "Motor control"}, {"Output Type", "H-Bridge"}};
    expectHeader(hBridge, "H-Bridge");
  }

  {
    InventoryItem motorDriver;
    motorDriver.id = "motor-driver-1";
    motorDriver.partName = "Dual motor driver";
    motorDriver.manufacturer = "Texas Instruments";
    motorDriver.category = "Integrated Circuits";
    motorDriver.parameters = {{"Function", "Motor Driver"}, {"Output Type", "Half Bridge"}};
    expectHeader(motorDriver, "Motor Driver");
  }

  {
    InventoryItem voltageRef;
    voltageRef.id = "ref-1";
    voltageRef.partName = "Precision voltage reference";
    voltageRef.manufacturer = "Microchip";
    voltageRef.category = "Integrated Circuits";
    voltageRef.parameters = {{"Voltage Reference Type", "Shunt"}, {"Package / Case", "SOT-23"}};
    expectHeader(voltageRef, "Voltage Ref.");
  }

  {
    InventoryItem comparator;
    comparator.id = "cmp-1";
    comparator.partName = "Dual comparator";
    comparator.manufacturer = "onsemi";
    comparator.category = "Integrated Circuits";
    comparator.parameters = {{"Function", "Comparator"}, {"Package / Case", "SOIC-8"}};
    expectHeader(comparator, "Comparator");
  }

  {
    InventoryItem logicBuffer;
    logicBuffer.id = "logic-buffer-1";
    logicBuffer.partName = "Tri-state buffer";
    logicBuffer.manufacturer = "Nexperia";
    logicBuffer.category = "Integrated Circuits";
    logicBuffer.parameters = {{"Function", "Logic Buffer"}, {"Package / Case", "TSSOP-14"}};
    expectHeader(logicBuffer, "Logic Buffer");
  }

  {
    InventoryItem logicGate;
    logicGate.id = "logic-gate-1";
    logicGate.partName = "Quad NAND gate";
    logicGate.manufacturer = "Texas Instruments";
    logicGate.category = "Integrated Circuits";
    logicGate.parameters = {{"Function", "Logic Gate"}, {"Package / Case", "SOIC-14"}};
    expectHeader(logicGate, "Logic Gate");
  }

  {
    InventoryItem tempSensor;
    tempSensor.id = "temp-sensor-1";
    tempSensor.partName = "Digital temperature sensor";
    tempSensor.manufacturer = "Texas Instruments";
    tempSensor.category = "Sensors";
    tempSensor.parameters = {{"Sensor Type", "Temperature"}, {"Output", "I2C"}, {"Resolution", "12 bit"}};
    expectHeader(tempSensor, "Temp Sensor");
  }

  {
    InventoryItem ne555;
    ne555.id = "ne555-timer-1";
    ne555.partName = "NE555 precision timer";
    ne555.manufacturer = "Texas Instruments";
    ne555.category = "Clock/Timing - Programmable Timers and Oscillators";
    ne555.notes = "Operating temperature -40C to 85C.";
    ne555.parameters = {{"Type", "555 Type, Timer/Oscillator (Single)"},
                        {"Frequency", "100kHz"},
                        {"Package / Case", "8-DIP"}};
    expectHeader(ne555, "Timer IC");
    assert(partShortDescription(ne555) == "Timer IC");
  }

  {
    InventoryItem precisionTimer;
    precisionTimer.id = "generic-precision-timer-1";
    precisionTimer.partName = "Precision timer";
    precisionTimer.manufacturer = "Timer Devices Inc.";
    precisionTimer.category = "Clock/Timing - Programmable Timers and Oscillators";
    precisionTimer.parameters = {{"Type", "555 Type, Timer/Oscillator (Single)"},
                                 {"Frequency", "100kHz"},
                                 {"DigiKey Programmable", "Not Verified"},
                                 {"Package / Case", "8-DIP"}};
    expectHeader(precisionTimer, "Timer IC");
  }

  {
    InventoryItem hostileTimer;
    hostileTimer.id = "timer-hostile-memory-category";
    hostileTimer.partName = "Analog timing controller";
    hostileTimer.manufacturer = "Timer Devices Inc.";
    hostileTimer.category = "Memory";
    hostileTimer.notes = "Timer/Oscillator IC imported with an incorrect broad category.";
    hostileTimer.parameters = {{"Type", "Programmable Timer"}, {"Package / Case", "SOIC-8"}};
    const auto hostileTimerPlan = expectHeader(hostileTimer, "Memory IC");
    assert(hostileTimerPlan.categoryHeader != "Timer IC");
  }

  {
    InventoryItem oneShotTimer;
    oneShotTimer.id = "one-shot-timer-1";
    oneShotTimer.partName = "Monostable multivibrator";
    oneShotTimer.manufacturer = "Timer Devices Inc.";
    oneShotTimer.category = "Integrated Circuits";
    oneShotTimer.parameters = {{"Function", "One-Shot Timer"}, {"Package / Case", "SOIC-14"}};
    expectHeader(oneShotTimer, "Timer IC");
  }

  InventoryItem opAmp;
  opAmp.id = "opamp-1";
  opAmp.partName = "Dual op amp";
  opAmp.manufacturer = "Texas Instruments";
  opAmp.category = "Integrated Circuits";
  opAmp.parameters = {{"Gain Bandwidth", "10MHz"}, {"Slew Rate", "5V/us"}};
  const auto opAmpPlan = service.buildLabelPlan(opAmp);
  assert(opAmpPlan.categoryHeader == "OP-AMP");
  assert(service.buildZpl(opAmp).find("^FR^FDOP-AMP^FS") != string::npos);

  InventoryItem imu;
  imu.id = "imu-1";
  imu.partName = "3-axis IMU";
  imu.manufacturer = "TDK InvenSense";
  imu.category = "Sensors";
  imu.parameters = {{"Sensor Type", "3-axis accelerometer / gyroscope"},
                    {"Output", "I2C"},
                    {"Voltage - Supply", "1.8V"},
                    {"Resolution", "16bit"}};
  const auto imuPlan = service.buildLabelPlan(imu);
  assert(imuPlan.categoryHeader == "3 Axis IMU");
  // The sensor type does not fit a tile whole, so it is left off rather than clipped.
  assert(imuPlan.parameters.size() == 3);
  assert(imuPlan.parameters[0].caption == "OUTPUT");
  assert(imuPlan.parameters[1].caption == "SUPPLY VOLTAGE");
  assert(imuPlan.parameters[2].caption == "RESOLUTION");
  assert(service.buildZpl(imu).find("^FR^FD3 AXIS IMU^FS") != string::npos);

  {
    InventoryItem buckFalsePositive;
    buckFalsePositive.id = "buck-false-positive-1";
    buckFalsePositive.partName = "Buck converter";
    buckFalsePositive.manufacturer = "Texas Instruments";
    buckFalsePositive.category = "Memory";
    buckFalsePositive.notes = "Integrated circuit with diode clamp, memory-mode setup bits, and rectifier-style flyback protection.";
    buckFalsePositive.parameters = {{"Function", "DC-DC converter"}, {"Topology", "Buck"}, {"Package / Case", "QFN-16"}};
    const auto falsePositivePlan = expectHeader(buckFalsePositive, "Memory IC");
    assert(service.buildZpl(buckFalsePositive).find("Rectifier Diode") == string::npos);
    assert(service.buildZpl(buckFalsePositive).find("^FR^FDMEMORY IC^FS") != string::npos);
    assert(falsePositivePlan.packageLine.find("QFN-16") != string::npos);
  }

  {
    InventoryItem genericIc;
    genericIc.id = "generic-ic-from-text";
    genericIc.partName = "Configurable analog controller";
    genericIc.manufacturer = "Acme";
    genericIc.category = "Integrated Circuits";
    genericIc.notes = "Operates from a single supply.";
    genericIc.parameters = {{"Function", "Controller"}, {"Package / Case", "SOIC-8"}};
    const auto genericPlan = service.buildLabelPlan(genericIc);
    assert(genericPlan.categoryHeader == "IC");
    assert(genericPlan.categoryHeader != "Memory IC");
  }

  InventoryItem fallback;
  fallback.id = "misc-1";
  fallback.partName = "Prototype module";
  fallback.manufacturer = "Acme";
  fallback.category = "Misc / Prototype";
  const auto fallbackPlan = service.buildLabelPlan(fallback);
  assert(fallbackPlan.categoryHeader == "Prototype");
  assert(service.buildZpl(fallback).find("^FR^FDPROTOTYPE^FS") != string::npos);

  InventoryItem unclassified;
  unclassified.partName = "Uncatalogued item";
  assert(describePart(unclassified).printLabel == "Unclassified Component");
  assert(describePart(unclassified).printLabel != "Part");

  InventoryItem inductor;
  inductor.id = "ind-1";
  inductor.partName = "RF inductor";
  inductor.manufacturer = "Murata";
  inductor.category = "Inductors";
  inductor.notes = "FIXED IND 27NH 350MA 460 MOHM | DigiKey PN: 490-2628-1-ND";
  inductor.parameters = {{"Value", "100MHz"}, {"Current Rating", "350mA"}, {"Frequency - Self Resonant", "1.7GHz"}};
  const auto inductorFields = electricalFieldsForItem(inductor);
  bool foundInductance = false;
  for (const auto& field : inductorFields) {
    assert(!(field.label.find("Inductance") != string::npos && field.value == "100MHz"));
    if (field.label.find("Inductance") != string::npos) {
      foundInductance = true;
      assert(field.value == "27nH");
    }
  }
  assert(foundInductance);
  const auto inductorPlan = service.buildLabelPlan(inductor);
  assert(inductorPlan.mainValue.find("100MHz") == string::npos);
  assert(inductorPlan.mainValue == "27nH");
  assert(inductorPlan.mainIsMeasuredValue);
  assert(labelTile(inductorPlan, "RATED CURRENT") == "350mA");
  assert(labelTile(inductorPlan, "SELF RESONANCE") == "1.7GHz");
}

void testCompactPartNameWrapping() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  InventoryItem item;
  item.id = "mcu-1";
  item.partName = "STM32G0 demo board";
  item.manufacturer = "STMicroelectronics";
  item.category = "MCUs";
  item.inventatoryId = "Inventatory:M-00045";
  item.quantity = 12;
  item.lastUpdated = 1710000000;
  item.createdAt = 1710000000;
  item.parameters = {
      {"Package / Case", "LQFP-64"},
      {"Operating Voltage", "3.3V"},
      {"Core", "Cortex-M0+"},
      {"Clock Speed", "64MHz"},
      {"Flash", "128KB"},
      {"RAM", "36KB"},
  };

  const auto plan = service.buildLabelPlan(item);
  assert(plan.mainValue == "STM32G0 demo board");
  assert(plan.packageLine.find("LQFP-64") != string::npos);
  assert(plan.manufacturerLine == "STMicroelectronics");
  assert(!plan.mainIsMeasuredValue);
  assert(plan.mainTolerance.empty());
  assert(plan.parameters.size() == 4);
  assert(plan.parameters[0].caption == "CORE" && plan.parameters[0].value == "Cortex-M0+");
  assert(plan.parameters[1].caption == "CLOCK SPEED" && plan.parameters[1].value == "64MHz");
  assert(plan.parameters[2].caption == "FLASH / RAM" && plan.parameters[2].value == "128KB/36KB");
  assert(plan.parameters[3].caption == "SUPPLY VOLTAGE" && plan.parameters[3].value == "3.3V");
  const auto zpl = service.buildZpl(item);
  // A manufacturer that cannot fit beside the package pill uses its short name.
  assert(zpl.find("^FDSTMicro") == string::npos);
  assert(zpl.find("^FDST^FS") != string::npos);
  const auto pillField = zpl.find("^FR^FDLQFP-64^FS");
  assert(pillField != string::npos);
  // A long part name wraps onto two lines instead of being cut.
  const auto firstLine = zpl.find("^FO", zpl.find("^FX --- Main value ---"));
  assert(firstLine != string::npos);
  const auto firstText = zpl.find("^FD", firstLine) + 3;
  const auto secondLine = zpl.find("^FO", firstText);
  const auto secondText = zpl.find("^FD", secondLine) + 3;
  const auto wrapped = zpl.substr(firstText, zpl.find("^FS", firstText) - firstText) + " " +
                       zpl.substr(secondText, zpl.find("^FS", secondText) - secondText);
  assert(wrapped == "STM32G0 demo board");
}

void testPackageAndMosfetTiles() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  InventoryItem item;
  item.id = "mosfet-1";
  item.partName = "N-channel MOSFET";
  item.manufacturer = "Alpha & Omega";
  item.category = "MOSFETs";
  item.sku = "IRLML6344TRPBF";
  item.inventatoryId = "Inventatory:T-00012";
  item.parameters = {
      {"Package / Case", "TO-263-3, D2PAK (2 Leads + Tab)"},
      {"Drain-Source Voltage", "30V"},
      {"Continuous Drain Current", "12A"},
      {"Power - Max", "2W (Ta)"},
  };

  const auto plan = service.buildLabelPlan(item);
  assert(plan.categoryHeader == "N-MOSFET");
  assert(plan.mainValue == "IRLML6344TRPBF");
  assert(plan.packageLine == "TO-263-3");
  assert(plan.manufacturerLine == "Alpha & Omega");
  assert(plan.parameters.size() == 2);
  assert(labelTile(plan, "DRAIN-SOURCE V") == "30V");
  assert(labelTile(plan, "DRAIN CURRENT") == "12A");

  const auto zpl = service.buildZpl(item);
  assert(zpl.find("^FR^FDN-MOSFET^FS") != string::npos);
  assert(zpl.find("^FDIRLML6344TRPBF^FS") != string::npos);
  assert(zpl.find("2W (Ta)") == string::npos);
  assert(zpl.find("TO-263-3,") == string::npos);
  const auto mainField = zpl.find("^FDIRLML6344TRPBF^FS");
  const auto mainFont = zpl.rfind("^A0N,", mainField);
  const auto mainSize = stoi(zpl.substr(mainFont + 5));
  assert(mainSize >= 18 && mainSize <= 40);
  assert(estimateFont0Width("IRLML6344TRPBF", mainSize, mainSize) <= 164);
  assert(zpl.find("^FO12,84^A0N,16,16^FR^FDTO-263-3^FS") != string::npos);
  assert(zpl.find("^FDDRAIN-SOURCE V^FS") != string::npos);
  assert(zpl.find("^FD30V^FS") != string::npos);
  assert(zpl.find("^FDDRAIN CURRENT^FS") != string::npos);
  assert(zpl.find("^FD12A^FS") != string::npos);
  // Two tiles fill one row, so the column rule stops after the first row.
  assert(zpl.find("^FO88,112^GB1,33,1^FS") != string::npos);
}

void testLongHeaderKeepsPartName() {
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  InventoryItem longHeader;
  longHeader.partName = "Part number retained as the main value";
  longHeader.labelOverride = "Custom label beyond sixteen";
  const auto zpl = service.buildZpl(longHeader);
  assert(partShortDescription(longHeader) == "Custom label beyond sixteen");
  // The whole override is printed, upper-cased, not cut at sixteen characters.
  assert(zpl.find("^FR^FDCUSTOM LABEL BEYOND SIXTEEN^FS") != string::npos);
  assert(zpl.find("^FO7,0^GB236,22,22,B,4^FS") != string::npos);
}

void testDiodeParameterTiles() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));

  InventoryItem diode;
  diode.id = "diode-1";
  diode.partName = "SS14";
  diode.manufacturer = "Diodes Inc.";
  diode.category = "Schottky Diodes";
  diode.parameters = {{"Forward Voltage", "0.38V"}, {"Reverse Voltage", "40V"}, {"Current", "1A"}};
  const auto diodePlan = service.buildLabelPlan(diode);
  assert(diodePlan.parameters.size() == 3);
  assert(diodePlan.parameters[0].caption == "REV. VOLTAGE" && diodePlan.parameters[0].value == "40V");
  assert(diodePlan.parameters[1].caption == "AVG CURRENT" && diodePlan.parameters[1].value == "1A");
  assert(diodePlan.parameters[2].caption == "FORWARD V." && diodePlan.parameters[2].value == "380mV");

  InventoryItem connector;
  connector.id = "conn-1";
  connector.partName = "Board header";
  connector.manufacturer = "Harwin";
  connector.category = "Connectors";
  connector.parameters = {{"Pins", "8"}, {"Connector Type", "Header"}, {"Pitch", "2.54mm"}, {"Rows", "2"}};
  const auto connectorPlan = service.buildLabelPlan(connector);
  assert(connectorPlan.parameters.size() == 4);
  assert(labelTile(connectorPlan, "PINS") == "8");
  assert(labelTile(connectorPlan, "TYPE") == "Header");
  assert(labelTile(connectorPlan, "ROWS") == "2");
  assert(labelTile(connectorPlan, "PITCH") == "2.54mm");

  InventoryItem regulator;
  regulator.id = "reg-1";
  regulator.partName = "3.3V LDO";
  regulator.manufacturer = "Microchip";
  regulator.category = "Voltage Regulators";
  regulator.parameters = {{"Output Voltage", "3.3V"}, {"Voltage - Input", "5V"}, {"Output Current", "1A"}, {"Type", "LDO"}};
  const auto regulatorPlan = service.buildLabelPlan(regulator);
  assert(labelTile(regulatorPlan, "OUTPUT VOLTAGE") == "3.3V");
  assert(labelTile(regulatorPlan, "INPUT VOLTAGE") == "5V");
  assert(labelTile(regulatorPlan, "OUTPUT CURRENT") == "1A");
  assert(labelTile(regulatorPlan, "TYPE") == "LDO");

  InventoryItem crystal;
  crystal.id = "xtal-1";
  crystal.partName = "16MHz crystal";
  crystal.manufacturer = "Abracon";
  crystal.category = "Crystals";
  crystal.parameters = {{"Frequency", "16MHz"}, {"Load Capacitance", "18pF"}, {"ESR", "50Ohm"}};
  const auto crystalPlan = service.buildLabelPlan(crystal);
  assert(labelTile(crystalPlan, "FREQUENCY") == "16MHz");
  assert(labelTile(crystalPlan, "LOAD CAP.") == "18pF");
  assert(labelTile(crystalPlan, "ESR") == u8"50\u03A9");
}

void testCapacitorValueAndTiles() {
  LabelPrinterService service(make_unique<MockPrinterBackend>());

  // DigiKey-style MLCC: value as the main text, dielectric and voltage as tiles.
  InventoryItem mlcc;
  mlcc.id = "mlcc-1";
  mlcc.partName = "CAP CER 0.1UF 50V X7R 0402";
  mlcc.manufacturer = "Murata Electronics";
  mlcc.sku = "GRM155R71H104KE14D";
  mlcc.category = "Ceramic Capacitors";
  mlcc.machineCode = "14";
  mlcc.inventatoryId = "Inventatory:C-00014";
  mlcc.parameters = {{"Capacitance", "0.1 \u00B5F"},
                     {"Tolerance", "\u00B110%"},
                     {"Voltage - Rated", "50V"},
                     {"Temperature Coefficient", "X7R"},
                     {"Operating Temperature", "-55\u00B0C ~ 125\u00B0C"},
                     {"Package / Case", "0402 (1005 Metric)"},
                     {"Height - Seated (Max)", "-"},
                     {"Thickness (Max)", "0.022\" (0.55mm)"},
                     {"ESR (Equivalent Series Resistance)", "N/A"}};
  const auto mlccPlan = service.buildLabelPlan(mlcc, "R118-b2");
  assert(mlccPlan.mainIsMeasuredValue);
  // The shared unit rule: the prefix leaving 1 to 999 makes 0.1 uF read as 100 nF.
  assert(mlccPlan.mainValue == "100nF");
  assert(mlccPlan.mainTolerance == u8"\u00B110%");
  assert(mlccPlan.packageLine == "0402");
  assert(mlccPlan.manufacturerLine == "Murata Electronics");
  assert(mlccPlan.parameters.size() == 4);
  assert(labelTile(mlccPlan, "VOLTAGE") == "50V");
  assert(labelTile(mlccPlan, "DIELECTRIC") == "X7R");
  assert(labelTile(mlccPlan, "TEMPERATURE") == u8"-55 to 125\u00B0C");
  assert(labelTile(mlccPlan, "HEIGHT") == "0.55mm");
  assert(labelTile(mlccPlan, "ESR").empty());
  const auto mlccZpl = service.buildZpl(mlcc, "R118-b2");
  assert(mlccZpl.find("^FD-^FS") == string::npos);
  assert(mlccZpl.find("^FDN/A^FS") == string::npos);
  // Printers place labels about 10 dots low: nothing may extend below y 184,
  // and the QR symbol (drawn 10 dots below its origin) must clear the ID.
  for (const auto& zplLabel : {mlccZpl, service.buildZpl(mlcc)}) {
    for (auto at = zplLabel.find("^FO"); at != string::npos; at = zplLabel.find("^FO", at + 3)) {
      const auto comma = zplLabel.find(',', at);
      const auto fieldY = stoi(zplLabel.substr(comma + 1));
      const auto end = zplLabel.find("^FS", at);
      const auto field = zplLabel.substr(at, end - at);
      int fieldBottom = fieldY;
      if (const auto font = field.find("^A0N,"); font != string::npos) {
        fieldBottom = fieldY + stoi(field.substr(font + 5));
      } else if (const auto graphic = field.find("^GB"); graphic != string::npos) {
        fieldBottom = fieldY + stoi(field.substr(field.find(',', graphic) + 1));
      } else if (field.find("^BQN,2,3") != string::npos) {
        fieldBottom = fieldY + 10 + 21 * 3;
        const auto idField = zplLabel.find("^FDC-0014^FS");
        if (idField != string::npos) {
          const auto idOrigin = zplLabel.rfind("^FO", idField);
          assert(stoi(zplLabel.substr(zplLabel.find(',', idOrigin) + 1)) > fieldBottom);
        }
      }
      assert(fieldBottom <= 184);
    }
  }
  assert(mlccZpl.find("GRM155R71H104KE14D") == string::npos);
  // A long manufacturer name is cut to its leading word, not printed smaller.
  assert(mlccZpl.find("^FDMurata^FS") != string::npos);
  assert(mlccZpl.find("^FD100n^FS") != string::npos);
  assert(mlccZpl.find("^FDF^FS") != string::npos);
  assert(mlccZpl.find("^FDC-0014^FS") != string::npos);
  assert(mlccZpl.find("^FDLA,0014^FS") != string::npos);
  assert(mlccZpl.find("^FR^FDR118^FS") != string::npos);
  assert(mlccZpl.find("^FDB2^FS") != string::npos);

  // Supplier package names win over case aliases; nonstandard packages
  // fall back to the metric size.
  InventoryItem mosfet;
  mosfet.category = "MOSFETs";
  mosfet.manufacturer = "Alpha & Omega Semiconductor Inc.";
  mosfet.sku = "AO3400A";
  mosfet.parameters = {{"Package / Case", "TO-236-3, SC-59, SOT-23-3"},
                       {"Supplier Device Package", "SOT-23-3L"},
                       {"Drain to Source Voltage (Vdss)", "30 V"},
                       {"Current - Continuous Drain (Id) @ 25\u00B0C", "5.7A (Ta)"},
                       {"Rds On (Max) @ Id, Vgs", "26.5mOhm @ 5.8A, 10V"},
                       {"Vgs(th) (Max) @ Id", "1.45V @ 250\u00B5A"},
                       {"Gate Charge (Qg) (Max) @ Vgs", "7 nC @ 4.5 V"}};
  const auto mosfetPlan = service.buildLabelPlan(mosfet);
  assert(mosfetPlan.mainValue == "AO3400A");
  assert(!mosfetPlan.mainIsMeasuredValue);
  assert(mosfetPlan.packageLine == "SOT-23-3L");
  assert(mosfetPlan.parameters.size() == 4);
  assert(labelTile(mosfetPlan, "DRAIN-SOURCE V") == "30V");
  assert(labelTile(mosfetPlan, "DRAIN CURRENT") == "5.7A");
  assert(labelTile(mosfetPlan, "ON RESISTANCE") == u8"26.5m\u03A9");
  assert(labelTile(mosfetPlan, "GATE THRESHOLD") == "1.45V");
  assert(labelTile(mosfetPlan, "GATE CHARGE").empty());
  const auto mosfetZpl = service.buildZpl(mosfet);
  // A long manufacturer drops its corporate suffix instead of being cut.
  assert(mosfetZpl.find("^FDAlpha & Omega Semiconductor Inc.^FS") == string::npos);
  assert(mosfetZpl.find("^FDAlpha^FS") != string::npos);
  assert(mosfetZpl.find("Alpha &") == string::npos);

  InventoryItem inductor;
  inductor.category = "Fixed Inductors";
  inductor.manufacturer = "Bourns Inc.";
  inductor.parameters = {{"Inductance", "4.7 \u00B5H"},
                         {"Tolerance", "\u00B120%"},
                         {"Current Rating (Amps)", "3A"},
                         {"Current - Saturation (Isat)", "3.6A"},
                         {"DC Resistance (DCR)", "48mOhm Max"},
                         {"Shielding", "Shielded"},
                         {"Package / Case", "Nonstandard"},
                         {"Size / Dimension", "0.157\" L x 0.157\" W (4.00mm x 4.00mm)"}};
  const auto inductorPlan = service.buildLabelPlan(inductor);
  assert(inductorPlan.mainValue == u8"4.7\u00B5H");
  assert(inductorPlan.packageLine == "4x4mm");
  assert(labelTile(inductorPlan, "RATED CURRENT") == "3A");
  assert(labelTile(inductorPlan, "SAT. CURRENT") == "3.6A");
  assert(labelTile(inductorPlan, "DC RESISTANCE") == u8"48m\u03A9");
  assert(labelTile(inductorPlan, "SHIELDING") == "Shielded");

  // ICs print the manufacturer part number rather than the distributor description.
  InventoryItem mcu;
  mcu.category = "Microcontrollers";
  mcu.partName = "IC MCU 32BIT 64KB FLASH 32LQFP";
  mcu.sku = "STM32G031K8T6";
  mcu.parameters = {{"Program Memory Size", "64KB (64K x 8)"}, {"RAM Size", "8K x 8"}};
  const auto mcuPlan = service.buildLabelPlan(mcu);
  assert(mcuPlan.mainValue == "STM32G031K8T6");
  assert(labelTile(mcuPlan, "FLASH / RAM") == "64KB/8K");

  // Parts without a manufacturer leave the line empty instead of repeating the name.
  InventoryItem anonymous;
  anonymous.partName = "Mystery board";
  assert(service.buildLabelPlan(anonymous).manufacturerLine.empty());

  // Tile values drop vendor qualifiers and marks.
  assert(labelTileValue("0.1W, 1/10W") == "100mW");
  assert(labelTileValue(u8"ARM\u00AE Cortex\u00AE-M0+") == "Cortex-M0+");
  assert(labelTileValue("1.7V ~ 3.6V") == "1.7 to 3.6V");
  assert(labelTileValue("2.7V ~ 5.5V") == "2.7 to 5.5V");
  assert(labelTileValue("8 ~ 12") == "8 to 12");
  assert(labelTileValue("500 mV @ 3 A") == "500mV");

  // Width fitting steps down, then shortens; nothing exceeds the box.
  const auto fits = fitFont0Text("SS34", 166, {40, 36});
  assert(fits.size == 40 && fits.text == "SS34");
  const auto steps = fitFont0Text("STM32G031K8T6", 166, {40, 36, 32, 28, 26, 24, 22});
  assert(steps.size < 40 && steps.text == "STM32G031K8T6" && steps.width <= 166);
  const auto shortened = fitFont0Text("A very long manufacturer name that cannot fit", 60, {16, 12});
  assert(shortened.size == 12);
  assert(shortened.width <= 60);
  assert(shortened.text.size() > 3 && shortened.text.compare(shortened.text.size() - 3, 3, "...") == 0);
  const auto utf8 = fitFont0Text(u8"\u03A9\u03A9\u03A9\u03A9\u03A9\u03A9\u03A9\u03A9", 20, {12});
  // At size 12, one omega plus the ellipsis (18 dots) fits in 20. A cut inside omega must fail.
  assert(utf8.size == 12);
  assert(utf8.width == 18);
  assert(utf8.text == u8"\u03A9...");
  assert(fitFont0Text("", 100, {12}).text.empty());
}

void testFont0TruncationMatchesSearch() {
  // Text that fits is returned unchanged, with its estimated width.
  const auto unchanged = fitFont0Text("SS34", 166, {40, 36});
  assert(unchanged.text == "SS34" && unchanged.size == 40 && unchanged.width == 85);

  // Longest prefix whose width plus "..." fits. The values must not change with the search.
  const auto manufacturer = fitFont0Text("A very long manufacturer name that cannot fit", 60, {16, 12});
  assert(manufacturer.text == "A very lon..." && manufacturer.size == 12 && manufacturer.width == 60);
  const auto part = fitFont0Text("Texas Instruments LM358 dual op-amp, 8-pin SOIC", 100, {16, 14, 12});
  assert(part.text == "Texas Instrumen..." && part.size == 12 && part.width == 95);
  const auto rack = fitFont0Text("R1234567890ABCDEF", 30, {17, 16, 15, 14, 13});
  assert(rack.text == "R1..." && rack.size == 13 && rack.width == 25);
  // A cut ending in a space is measured without it ("Wa Wb..." fits, "Wa Wb ..." would not).
  const auto spaced = fitFont0Text("Wa Wb Wc Wd", 50, {12});
  assert(spaced.text == "Wa Wb..." && spaced.size == 12 && spaced.width == 43);
  const auto spacedWide = fitFont0Text("MMM MMMM", 45, {12});
  assert(spacedWide.text == "MMM..." && spacedWide.width == 39);
  // Multi-byte characters are removed whole.
  const auto euro = fitFont0Text(u8"€€€€€€", 30, {12});
  assert(euro.text == u8"€€..." && euro.size == 12 && euro.width == 25);
  // When even the ellipsis is too wide, the bare ellipsis is returned.
  const auto nothingFits = fitFont0Text("abc", 2, {12});
  assert(nothingFits.text == "..." && nothingFits.size == 12 && nothingFits.width == 11);

  // A 1 MiB name must finish quickly and still fit the box, with the ellipsis at the end.
  string megabyte;
  while (megabyte.size() < (1u << 20)) megabyte += "Resistor 10k 1% 0603 MM ";
  megabyte.resize(1u << 20);
  const auto longName = fitFont0Text(megabyte, 166, {40, 36, 32, 28, 26, 24, 22});
  assert(longName.width <= 166 && longName.text.size() > 3);
  assert(longName.text.compare(0, 8, "Resistor") == 0);
  assert(longName.text.compare(longName.text.size() - 3, 3, "...") == 0);

  // The same for a 1 MiB name of two-byte characters: the cut never splits a character.
  string omegas;
  while (omegas.size() < (1u << 20)) omegas += u8"Ω";
  const auto longOmegas = fitFont0Text(omegas, 60, {12});
  assert(longOmegas.width <= 60 && longOmegas.size == 12);
  assert(longOmegas.text.compare(longOmegas.text.size() - 3, 3, "...") == 0);
  assert((longOmegas.text.size() - 3) % 2 == 0);

  // A 1 MiB string's estimate must not overflow: 78 hundredths per "M" at size 40.
  assert(estimateFont0Width(string(1u << 20, 'M'), 40, 40) == 32715572);
}

void testUnitsManufacturersAndPackagesAgreeAcrossVendors() {
  // One unit form for every vendor: TME's base units and DigiKey's scaled units print alike.
  assert(labelTileValue("0.6V") == "600mV");
  assert(labelTileValue("600 mV") == "600mV");
  assert(labelTileValue("0.25W") == "250mW");
  assert(labelTileValue("250 mW") == "250mW");
  assert(labelTileValue("16 V") == "16V");
  assert(labelTileValue("1000 mV") == "1V");
  assert(labelTileValue("0 V") == "0V");
  assert(labelTileValue("0.6kV") == "600V");
  assert(labelTileValue("0.18A") == "180mA");
  assert(labelTileValue("0.1 µF") == "100nF");
  // Electrolytic values stay in microfarads, as they are written: 4700 uF is not 4.7 mF.
  assert(labelTileValue("4700 µF") == "4700µF");
  assert(labelTileValue("1000 µF") == "1000µF");
  assert(labelTileValue("0.5 F") == "500mF");
  assert(labelTileValue("100 to 600 mV") == "100 to 600mV");
  assert(labelTileValue("3.8V ~ 32V") == "3.8 to 32V");
  // A value this rule does not own is printed as it was sent.
  assert(labelTileValue("1.5µH") == "1.5µH");
  assert(labelTileValue("±20%") == "±20%");
  assert(labelTileValue("2000h") == "2000h");
  assert(labelTileValue("Ø5x11mm") == "Ø5x11mm");
  assert(labelTileValue("-40°C ~ 85°C") == "-40 to 85°C");
  assert(labelTileValue("± 2.25 to 20V") == "± 2.25 to 20V");

  // The label falls back to the leading word, "Panasonic".
  const auto panasonic = label_printer_detail::manufacturerWordCandidates("Panasonic Industry");
  assert(panasonic.size() == 2 && panasonic.front() == "Panasonic Industry" && panasonic.back() == "Panasonic");
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  InventoryItem radialCapacitor;
  radialCapacitor.id = "radial-capacitor";
  radialCapacitor.partName = "ECA-1CM101I";
  radialCapacitor.manufacturer = "Panasonic Industry";
  radialCapacitor.category = "Capacitors";
  radialCapacitor.quantity = 1;
  radialCapacitor.parameters = {{"Capacitance", u8"100 µF"},
                                {"Voltage - Rated", "16 V"},
                                {"Height - Seated (Max)", "0.472\" (12.00mm)"},
                                {"Package / Case", "Radial, Can"},
                                {"Size / Dimension", "0.197\" Dia (5.00mm)"}};
  const auto radialPlan = service.buildLabelPlan(radialCapacitor, "R1-a1");
  assert(radialPlan.manufacturerLine == "Panasonic Industry");
  assert(radialPlan.packageLine == u8"Ø5mm");
  assert(labelTile(radialPlan, "VOLTAGE") == "16V");
  assert(labelTile(radialPlan, "HEIGHT") == "12mm");
  assert(service.buildZpl(radialCapacitor, "R1-a1").find("^FDPanasonic^FS") != string::npos);

  // A lead style is not a package, and a cylinder shows its diameter. Aliases print one name:
  // DO-204AL and DO41 are DO-41; TSOT26 is TSOT-23-6.
  InventoryItem radial;
  radial.parameters = {{"Package / Case", "Radial, Can"}, {"Size / Dimension", "0.197\" Dia (5.00mm)"}};
  assert(label_printer_detail::shortPackageLine(radial) == u8"Ø5mm");
  InventoryItem cylinder;
  cylinder.parameters = {{"Size / Dimension", u8"Ø5x11mm"}};
  assert(label_printer_detail::shortPackageLine(cylinder) == u8"Ø5mm");
  InventoryItem digikeyDiode;
  digikeyDiode.parameters = {{"Supplier Device Package", "DO-204AL (DO-41)"}};
  InventoryItem tmeDiode;
  tmeDiode.parameters = {{"Package / Case", "DO41"}};
  assert(label_printer_detail::shortPackageLine(digikeyDiode) == "DO-41");
  assert(label_printer_detail::shortPackageLine(tmeDiode) == "DO-41");
  InventoryItem tmeTsot;
  tmeTsot.parameters = {{"Package / Case", "TSOT26"}};
  InventoryItem digikeyTsot;
  digikeyTsot.parameters = {{"Supplier Device Package", "TSOT-23-6"}};
  assert(label_printer_detail::shortPackageLine(tmeTsot) == "TSOT-23-6");
  assert(label_printer_detail::shortPackageLine(digikeyTsot) == "TSOT-23-6");
  InventoryItem tmeSot;
  tmeSot.parameters = {{"Package / Case", "SOT23"}};
  InventoryItem digikeySot;
  digikeySot.parameters = {{"Supplier Device Package", "SOT-23 (TO-236)"}};
  assert(label_printer_detail::shortPackageLine(tmeSot) == "SOT-23");
  assert(label_printer_detail::shortPackageLine(digikeySot) == "SOT-23");
}

void testLabelTextScannersAreLinear() {
  // Bracketed metric in a tile value; a non-matching suffix must not match.
  assert(labelTileValue("0.472\" (12.50 mm)") == "12.5mm");
  assert(labelTileValue("0.472\" (12.50 mmx)") != "12.5mm");

  // Size line: the leftmost "N mm x N mm" wins, and a fraction can start a later match.
  InventoryItem footprint;
  footprint.parameters = {{"Size / Dimension", "0.157\" L x 0.157\" W (4.00mm x 4.00mm)"}};
  assert(label_printer_detail::shortPackageLine(footprint) == "4x4mm");
  footprint.parameters = {{"Size / Dimension", "2.50 mm X 1.00mm"}};
  assert(label_printer_detail::shortPackageLine(footprint) == "2.5x1mm");
  footprint.parameters = {{"Size / Dimension", "1.2.5 mm x 3mm"}};
  assert(label_printer_detail::shortPackageLine(footprint) == "2.5x3mm");

  // Unit checks (the tile for a rated voltage): accepted units and rejected trailing letters.
  const auto voltageTile = [](const string& rated) {
    InventoryItem capacitor;
    capacitor.category = "Aluminum Electrolytic Capacitors";
    capacitor.parameters = {{"Capacitance", u8"100 µF"}, {"Voltage - Rated", rated}};
    LabelPrinterService service(make_unique<MockPrinterBackend>());
    return labelTile(service.buildLabelPlan(capacitor), "VOLTAGE");
  };
  assert(!voltageTile("16 V").empty());
  assert(!voltageTile("16V").empty());
  assert(!voltageTile("16 VDC").empty());
  assert(!voltageTile("16 Vdc").empty());
  assert(voltageTile("16 VDCX").empty());
  assert(voltageTile("16 Vx").empty());
  assert(voltageTile("16 F").empty());
  assert(voltageTile("V16").empty());

  // Hostile inputs must return quickly, without recursion, and without a match.
  const string digits(1000000, '7');
  assert(labelTileValue("\"(" + digits + ")").find("mm") == string::npos);
  footprint.parameters = {{"Size / Dimension", digits}};
  assert(label_printer_detail::shortPackageLine(footprint).find("mm") == string::npos);
  footprint.parameters = {{"Size / Dimension", digits + " mm x 2mm"}};
  const auto longSize = label_printer_detail::shortPackageLine(footprint);
  // A size too long for the line is left off rather than clipped, so the line is empty or whole.
  assert(longSize.size() <= 12 && longSize.find("...") == string::npos);
  assert(voltageTile(digits).empty());
  assert(voltageTile("1" + string(1000000, ' ')).empty());
}

void testDigiKeyPackageSearchIsBounded() {
  using digikey_detail::extractComponentPackageFromText;
  assert(extractComponentPackageFromText("IC REG LDO 3.3V SOT-23-5").value_or("") == "SOT-23-5");
  assert(extractComponentPackageFromText("Microchip QFN-32 package").value_or("") == "QFN-32");
  assert(extractComponentPackageFromText("10uF 16V 1206 X5R").value_or("") == "1206");
  assert(!extractComponentPackageFromText("no package named here").has_value());

  // Only the first 4096 bytes are searched, so a long digit run cannot exhaust the matcher stack.
  const auto longRun = extractComponentPackageFromText("SOIC-" + string(1000000, '7'));
  assert(longRun.has_value() && longRun->size() <= 4096 && longRun->rfind("SOIC-", 0) == 0);
  assert(!extractComponentPackageFromText(string(4096, ' ') + "SOIC-16").has_value());
}

void testDielectricNeverComesFromMountingType() {
  LabelPrinterService service(make_unique<MockPrinterBackend>());

  // "Mounting Type" must never reach the dielectric tile; electrolytics have none.
  InventoryItem electrolytic;
  electrolytic.id = "cap-electrolytic";
  electrolytic.category = "Aluminum Electrolytic Capacitors";
  electrolytic.manufacturer = "Panasonic Industry";
  electrolytic.inventatoryId = "Inventatory:C-00007";
  electrolytic.machineCode = "0007";
  electrolytic.parameters = {{"Capacitance", u8"100 \u00B5F"},
                             {"Tolerance", u8"\u00B120%"},
                             {"Voltage - Rated", "16 V"},
                             {"Operating Temperature", u8"-40\u00B0C ~ 85\u00B0C"},
                             {"Mounting Type", "Through Hole"},
                             {"Package / Case", "Radial, Can"},
                             {"Type", "Through Hole"},
                             {"Height - Seated (Max)", "0.472\" (12.00mm)"}};
  const auto electrolyticPlan = service.buildLabelPlan(electrolytic);
  assert(labelTile(electrolyticPlan, "DIELECTRIC").empty());
  assert(labelTile(electrolyticPlan, "VOLTAGE") == "16V");
  assert(labelTile(electrolyticPlan, "TEMPERATURE") == u8"-40 to 85\u00B0C");
  assert(labelTile(electrolyticPlan, "HEIGHT") == "12mm");
  assert(electrolyticPlan.parameters.size() == 3);
  const auto electrolyticZpl = service.buildZpl(electrolytic);
  assert(electrolyticZpl.find("Through") == string::npos);
  assert(electrolyticZpl.find("...") == string::npos);
  assert(electrolyticZpl.find("..") == string::npos);
  // The tolerance sign sits 3 dots above its digits' baseline offset.
  const auto signField = electrolyticZpl.find(u8"^FD\u00B1^FS");
  const auto percentField = electrolyticZpl.find("^FD20%^FS");
  assert(signField != string::npos && percentField != string::npos);
  const auto fieldY = [&](size_t field) {
    const auto origin = electrolyticZpl.rfind("^FO", field);
    return stoi(electrolyticZpl.substr(electrolyticZpl.find(',', origin) + 1));
  };
  assert(fieldY(signField) == fieldY(percentField) - 3);

  // Film capacitors name their material instead of a coefficient.
  InventoryItem film;
  film.category = "Film Capacitors";
  film.parameters = {{"Capacitance", "0.1 \u00B5F"},
                     {"Dielectric Material", "Polypropylene (PP), Metallized"},
                     {"Mounting Type", "Through Hole"}};
  assert(labelTile(service.buildLabelPlan(film), "DIELECTRIC") == "PP");

  // A value without the unit its caption promises is a mismatched parameter.
  InventoryItem mismatched;
  mismatched.category = "Capacitors";
  mismatched.parameters = {{"Capacitance", "1 nF"},
                           {"Voltage - Rated", "Polar"},
                           {"Operating Temperature", "Industrial"},
                           {"Height - Seated (Max)", "Tall"},
                           {"ESR (Equivalent Series Resistance)", "50 mOhm @ 100kHz"}};
  const auto mismatchedPlan = service.buildLabelPlan(mismatched);
  assert(labelTile(mismatchedPlan, "VOLTAGE").empty());
  assert(labelTile(mismatchedPlan, "TEMPERATURE").empty());
  assert(labelTile(mismatchedPlan, "HEIGHT").empty());
  assert(labelTile(mismatchedPlan, "ESR") == u8"50m\u03A9");

  // Short names match whole: "Type" never picks up "Mounting Type".
  InventoryItem regulator;
  regulator.category = "Voltage Regulators";
  regulator.parameters = {{"Mounting Type", "Surface Mount"}, {"Output Type", "Fixed"}};
  const auto regulatorPlan = service.buildLabelPlan(regulator);
  assert(labelTile(regulatorPlan, "TYPE") == "Fixed");
  regulator.parameters = {{"Mounting Type", "Surface Mount"}};
  assert(labelTile(service.buildLabelPlan(regulator), "TYPE").empty());

  // A tile value is printed whole or not at all, and ranges keep their
  // meaning: a thousands separator is not a list separator.
  InventoryItem sensor;
  sensor.category = "Sensors";
  sensor.parameters = {{"Output Type", "Pulse Width Modulation, 12-bit"}, {"Resolution", "1,024 steps"}};
  const auto sensorPlan = service.buildLabelPlan(sensor);
  assert(labelTile(sensorPlan, "OUTPUT").empty());
  assert(labelTile(sensorPlan, "RESOLUTION") == "1,024 steps");
  assert(labelTileValue("Polyester, Metallized") == "Polyester");
  assert(labelTileValue("0.472\" (12.50mm)") == "12.5mm");
  assert(labelTileValue(u8"-55\u00B0C ~ 150\u00B0C (TJ)") == u8"-55 to 150\u00B0C");
}

void testDiscreteSemiconductorKinds() {
  LabelPrinterService service(make_unique<MockPrinterBackend>());

  // Real DigiKey scans file diodes and MOSFETs under "Discrete Semiconductor
  // Products"; their kind comes from the parameters.
  InventoryItem schottky;
  schottky.partName = "DIODE SCHOTTKY 60V 5A DO214AB";
  schottky.manufacturer = "Comchip Technology";
  schottky.category = "Discrete Semiconductor Products";
  schottky.sku = "641-1127-1-ND";
  schottky.digikeyPartNumber = "641-1127-1-ND";
  schottky.vendorMetadata.manufacturerPartNumber = "CDBC560-G";
  schottky.machineCode = "0023";
  schottky.parameters = {{"Technology", "Schottky"},
                         {"Voltage - DC Reverse (Vr) (Max)", "60 V"},
                         {"Current - Average Rectified (Io)", "5A"},
                         {"Voltage - Forward (Vf) (Max) @ If", "750 mV @ 5 A"},
                         {"Speed", "Fast Recovery =< 500ns, > 200mA (Io)"},
                         {"Mounting Type", "Surface Mount"},
                         {"Package / Case", "DO-214AB, SMC"},
                         {"Supplier Device Package", "DO-214AB (SMC)"}};
  const auto schottkyPlan = service.buildLabelPlan(schottky, "R3-A3");
  assert(schottkyPlan.mainValue == "CDBC560-G");
  assert(labelTile(schottkyPlan, "REV. VOLTAGE") == "60V");
  assert(labelTile(schottkyPlan, "AVG CURRENT") == "5A");
  assert(labelTile(schottkyPlan, "FORWARD V.") == "750mV");
  assert(labelTile(schottkyPlan, "TECHNOLOGY") == "Schottky");
  const auto schottkyZpl = service.buildZpl(schottky, "R3-A3");
  assert(schottkyZpl.find("641-1127") == string::npos);
  assert(schottkyZpl.find("^FDComchip^FS") != string::npos);

  InventoryItem fet;
  fet.partName = "MOSFET N-CH 30V 5A MICRO3/SOT23";
  fet.manufacturer = "Infineon Technologies";
  fet.category = "Discrete Semiconductor Products";
  fet.sku = "IRLML6344TRPBF";
  fet.vendorMetadata.manufacturerPartNumber = "IRLML6344TRPBF";
  fet.parameters = {{"FET Type", "N-Channel"},
                    {"Drain to Source Voltage (Vdss)", "30 V"},
                    {"Current - Continuous Drain (Id) @ 25\u00B0C", "5A (Ta)"},
                    {"Rds On (Max) @ Id, Vgs", "29mOhm @ 5A, 4.5V"},
                    {"Vgs(th) (Max) @ Id", u8"1.1V @ 10\u00B5A"},
                    {"Gate Charge (Qg) (Max) @ Vgs", "6.8 nC @ 4.5 V"},
                    {"Supplier Device Package", u8"Micro3\u2122/SOT-23"},
                    {"Mounting Type", "Surface Mount"}};
  const auto fetPlan = service.buildLabelPlan(fet, "R6-A2");
  assert(fetPlan.parameters.size() == 4);
  assert(labelTile(fetPlan, "DRAIN-SOURCE V") == "30V");
  assert(labelTile(fetPlan, "DRAIN CURRENT") == "5A");
  assert(labelTile(fetPlan, "ON RESISTANCE") == u8"29m\u03A9");
  assert(labelTile(fetPlan, "GATE THRESHOLD") == "1.1V");
  assert(fetPlan.packageLine == "Micro3");
  assert(service.buildZpl(fet, "R6-A2").find("^FDInfineon^FS") != string::npos);

  // Candidates run from the full name to the shortest.
  const auto names = label_printer_detail::manufacturerCandidates("Infineon Technologies");
  assert(names.size() == 2 && names[0] == "Infineon Technologies" && names[1] == "Infineon");
  assert(label_printer_detail::manufacturerCandidates("Nexperia USA Inc.").back() == "Nexperia");
  assert(label_printer_detail::manufacturerCandidates("Murata").size() == 1);
  const auto alpha = label_printer_detail::manufacturerCandidates("Alpha & Omega Semiconductor Inc.");
  assert(alpha.size() == 4 && alpha[2] == "Alpha & Omega" && alpha[3] == "Alpha");
  const auto shenzhen = label_printer_detail::manufacturerCandidates("Shenzhen Slkormicro Semicon Co., Ltd.");
  assert(shenzhen.back() == "Slkormicro");
  assert(label_printer_detail::manufacturerCandidates("Texas Instruments").back() == "TI");

  // A DigiKey buck converter mentions "Synchronous Rectifier" and a TVS is
  // named "DIODE": neither may be classified as an ordinary diode.
  InventoryItem buck;
  buck.partName = "IC REG BUCK 3.3V 2A TSOT23-6";
  buck.category = "Integrated Circuits (ICs)";
  buck.parameters = {{"Topology", "Buck"},
                     {"Output Type", "Fixed"},
                     {"Voltage - Input (Max)", "32V"},
                     {"Voltage - Output (Min/Fixed)", "3.3V"},
                     {"Current - Output", "2A"},
                     {"Synchronous Rectifier", "Yes"},
                     {"Type", "Surface Mount"}};
  const auto buckPlan = service.buildLabelPlan(buck);
  assert(labelTile(buckPlan, "OUTPUT VOLTAGE") == "3.3V");
  assert(labelTile(buckPlan, "INPUT VOLTAGE") == "32V");
  assert(labelTile(buckPlan, "OUTPUT CURRENT") == "2A");
  assert(labelTile(buckPlan, "REV. VOLTAGE").empty());

  InventoryItem smdFuse;
  smdFuse.partName = "FUSE BRD MT 500MA 125VAC 63VDC";
  smdFuse.category = "Circuit Protection";
  smdFuse.parameters = {{"Fuse Type", "Board Mount"},
                        {"Current Rating (Amps)", "500 mA"},
                        {"Voltage Rating - AC", "125 V"},
                        {"Voltage Rating - DC", "63 V"},
                        {"Response Time", "Fast Blow"}};
  const auto fusePlan = service.buildLabelPlan(smdFuse);
  assert(fusePlan.parameters.size() == 4);
  assert(labelTile(fusePlan, "DC VOLTAGE") == "63V" && labelTile(fusePlan, "SPEED") == "Fast Blow");

  InventoryItem timer;
  timer.partName = "IC OSC SNGL TIMER 100KHZ 8-SOIC";
  timer.category = "Integrated Circuits (ICs)";
  timer.parameters = {{"Type", "Surface Mount"},
                      {"Frequency", "100kHz"},
                      {"Voltage - Supply", "4.5V ~ 16V"},
                      {"Operating Temperature", u8"0\u00B0C ~ 70\u00B0C"}};
  const auto timerPlan = service.buildLabelPlan(timer);
  assert(labelTile(timerPlan, "SUPPLY VOLTAGE") == "4.5 to 16V");
  assert(labelTile(timerPlan, "FREQUENCY") == "100kHz");
  assert(labelTile(timerPlan, "REV. VOLTAGE").empty());
  // A hyphen prints wider than a digit; the estimate must not under-count it.
  assert(estimateFont0Width("641-1127-1-ND", 22, 22) > estimateFont0Width("641112711ND", 22, 22) + 20);
}

void testDigiKeyCsvMissingManufacturerPartNumber() {
  const string csv = "Digi-Key Part Number,Manufacturer,Description,Quantity\n"
                     "123-ND,Acme,Missing manufacturer part,3\n";
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(!result.ok);
}

void testDigiKeyCsvOverflowingQuantity() {
  const string csv = "Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
                     "123-ND,ABC-123,Acme,Overflow quantity,2147483648\n";
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(!result.ok);
}

void testDeviceQuantityDeltaClamping() {
  DeviceQuantityRequest request;
  InventoryStore store;
  InventoryItem item;
  item.id = "scan-r1-item";
  item.inventatoryId = "Inventatory:R-00123";
  item.machineCode = "0002";
  item.partName = "10k resistor";
  item.quantity = 5;
  store.items().push_back(item);
  request = {"r1-a", "req-3", "0002", -12};
  const auto clamped = applyDeviceQuantity(store, request);
  assert(clamped.ok);
  assert(clamped.requestedDelta == -12);
  assert(clamped.appliedDelta == -5);
  assert(clamped.quantity == 0);
  request = {"r1-a", "req-4", "Inventatory:R-0002", 2};
  assert(applyDeviceQuantity(store, request).httpStatus == 400);
  request = {"r1-a", "req-5", "R123", 2};
  assert(applyDeviceQuantity(store, request).httpStatus == 400);
  request = {"r1-a", "req-6", "308-1571-1-ND", 2};
  assert(applyDeviceQuantity(store, request).httpStatus == 400);
}

void testScanConfigSaveAndLoad() {
  const auto configPath = testTempRoot() / "inventatory-scanner-config-test.conf";
  const InventatoryScanConfig expected{"r1-test", string(64, 'a'), "192.168.1.2", 8080, true};
  assert(saveInventatoryScanConfig(configPath, expected));
  InventatoryScanConfig loaded;
  assert(loadInventatoryScanConfig(configPath, loaded));
  assert(loaded.deviceId == expected.deviceId);
  assert(loaded.token.empty());
  assert(loaded.fallbackHost == expected.fallbackHost);
  assert(loaded.fallbackPort == expected.fallbackPort);
  assert(loaded.setupComplete);
  assert(loaded.paired());

  const auto pendingPath = testTempRoot() / "inventatory-scanner-config-pending-test.conf";
  const InventatoryScanConfig pending{"", string(64, 'b'), "", 0, true};
  assert(saveInventatoryScanConfig(pendingPath, pending));
  InventatoryScanConfig pendingLoaded;
  assert(loadInventatoryScanConfig(pendingPath, pendingLoaded));
  assert(pendingLoaded.setupComplete);
  assert(pendingLoaded.paired());
  filesystem::remove(pendingPath);

  const auto legacyPath = testTempRoot() / "inventatory-scanner-config-legacy-test.conf";
  {
    ofstream legacy(legacyPath, ios::trunc);
    legacy << "device_id=r1-legacy\n"
           << "fallback_host=192.168.1.3\n"
           << "fallback_port=8081\n";
  }
  InventatoryScanConfig legacyLoaded;
  assert(loadInventatoryScanConfig(legacyPath, legacyLoaded));
  assert(legacyLoaded.setupComplete);
  filesystem::remove(legacyPath);

  {
    ofstream truncated(configPath, ios::trunc);
    truncated << "device_id=r1-test\n";
  }
  assert(!loadInventatoryScanConfig(configPath, loaded));
  filesystem::remove(configPath);
  assert(generateInventatoryScanToken().size() == 64);
  assert(deviceRequestMac("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", "POST",
                          "/api/v1/device/sync", "r1-test", 42, R"({"protocolVersion":1})") ==
         "ae44ba492ad3904c9cc811175493d3be47f86b46c8f91389471716142986a018");
  assert(deviceResponseMac("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", 42, 200,
                           R"({"ok":true})") ==
         "8ecd193c2722b403a2424662a00f80010bbeef54076bbefb9c9f68c95976113f");
}

void testPrinterConfigAtomicReplacement() {
  // Config is replaced only after the temp file is flushed. A failed replacement must leave the
  // old file intact, and malformed or oversized files are refused.
#ifdef _WIN32
  const auto directory = testTempRoot() / L"inventatory-printer-\u017c\u00f3\u0142\u0107";
#else
  const auto directory = testTempRoot() / "inventatory-printer-config-test";
#endif
  error_code cleanupError;
  filesystem::remove_all(directory, cleanupError);

  const auto configPath = directory / "printer.conf";
  const string configuredName = "Zebra " + string("\xCE\xBB") + " label printer";
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  service.setConfiguredPrinter(configuredName);
  assert(service.saveConfig(configPath));

  LabelPrinterService loaded(make_unique<MockPrinterBackend>());
  assert(loaded.loadConfig(configPath));
  assert(loaded.configuredPrinter() == configuredName);

  {
    ofstream malformed(configPath, ios::binary | ios::trunc);
    assert(malformed);
    malformed << quoted(configuredName) << " trailing-data\n";
    malformed.flush();
    assert(malformed);
  }
  LabelPrinterService malformedService(make_unique<MockPrinterBackend>());
  assert(!malformedService.loadConfig(configPath));
  assert(!malformedService.hasConfiguredPrinter());

  {
    ofstream oversized(configPath, ios::binary | ios::trunc);
    assert(oversized);
    oversized << '"' << string(5000, 'x') << "\"\n";
    oversized.flush();
    assert(oversized);
  }
  assert(!malformedService.loadConfig(configPath));

  // A directory at the destination makes the final replacement fail; it must stay intact.
  const auto replacementFailurePath = directory / "existing-destination";
  assert(filesystem::create_directory(replacementFailurePath, cleanupError));
  assert(!service.saveConfig(replacementFailurePath));
  assert(filesystem::is_directory(replacementFailurePath, cleanupError));
  assert(!cleanupError);

  // An unconfigured service still writes the empty configuration used on first run.
  const auto emptyConfigPath = directory / "empty.conf";
  LabelPrinterService empty(make_unique<MockPrinterBackend>());
  assert(empty.saveConfig(emptyConfigPath));
  ifstream emptyConfig(emptyConfigPath, ios::binary);
  string emptyContents((istreambuf_iterator<char>(emptyConfig)), istreambuf_iterator<char>());
  assert(emptyContents == "\"\"\n");
  emptyConfig.close();

  {
    const auto readConfig = [](const filesystem::path& path) {
      ifstream input(path, ios::binary);
      return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
    };
    const auto writeConfig = [](const filesystem::path& path, const string& text) {
      ofstream output(path, ios::binary | ios::trunc);
      output << text;
    };

    // An unchanged configuration is not rewritten on every save; a changed one is.
    const auto stablePath = directory / "stable.conf";
    LabelPrinterService stable(make_unique<MockPrinterBackend>());
    stable.setConfiguredPrinter("Queue A");
    assert(stable.saveConfig(stablePath));
    writeConfig(stablePath, "\"Queue External\"\n");
    assert(stable.saveConfig(stablePath));
    assert(readConfig(stablePath) == "\"Queue External\"\n");
    stable.setConfiguredPrinter("Queue C");
    assert(stable.saveConfig(stablePath));
    assert(readConfig(stablePath) == "\"Queue C\"\n");
    // The file is restored when it disappeared meanwhile.
    filesystem::remove(stablePath, cleanupError);
    assert(stable.saveConfig(stablePath));
    assert(readConfig(stablePath) == "\"Queue C\"\n");

    // A workspace without a printer file does not get an empty one created at every save.
    const auto missingPath = directory / "missing.conf";
    LabelPrinterService fresh(make_unique<MockPrinterBackend>());
    assert(!fresh.loadConfig(missingPath));
    assert(fresh.saveConfig(missingPath));
    assert(!filesystem::exists(missingPath, cleanupError));
    fresh.setConfiguredPrinter("Queue D");
    assert(fresh.saveConfig(missingPath));
    assert(readConfig(missingPath) == "\"Queue D\"\n");

    // An unreadable file is never replaced by an empty configuration, only by a chosen printer.
    const auto damagedPath = directory / "damaged.conf";
    const string damaged = "\"Queue E\" trailing-data\n";
    writeConfig(damagedPath, damaged);
    LabelPrinterService unreadable(make_unique<MockPrinterBackend>());
    assert(!unreadable.loadConfig(damagedPath));
    assert(unreadable.saveConfig(damagedPath));
    assert(unreadable.saveConfig(damagedPath));
    assert(readConfig(damagedPath) == damaged);
    unreadable.setConfiguredPrinter("Queue F");
    assert(unreadable.saveConfig(damagedPath));
    assert(readConfig(damagedPath) == "\"Queue F\"\n");
  }

  filesystem::remove_all(directory, cleanupError);
  assert(!cleanupError);
}

void testHttpWorkspaceIsolationAndPortSelection() {
  const auto stateDirectory = testTempRoot() / "inventatory-http-test";
  error_code cleanupError;
  filesystem::remove_all(stateDirectory, cleanupError);
  const auto replayState = stateDirectory / "replay.state";
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const string deviceId = "r1-secure";
  const string body =
      R"({"protocolVersion":1,"requestId":"secure-sync","deviceId":"r1-secure","firmwareVersion":"0.1.0","mode":"ready","rssi":-40,"queueDepth":0,"events":[],"resultAcks":[]})";
  atomic<int> syncCalls{0};
  auto onSync = [&syncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++syncCalls;
    response.requestId = request.requestId;
    return true;
  };

  // Replay files are per workspace: a new token rejects the old one and restarts counters at one.
  const auto workspaceA = stateDirectory / "workspace-a";
  const auto workspaceB = stateDirectory / "workspace-b";
  const auto replayA = inventatoryScanReplayStatePath(workspaceA);
  const auto replayB = inventatoryScanReplayStatePath(workspaceB);
  const string workspaceBToken = "222202030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  atomic<int> isolatedSyncCalls{0};
  auto isolatedOnSync = [&isolatedSyncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response,
                                             string&) {
    ++isolatedSyncCalls;
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer workspaceServerA;
  workspaceServerA.setDeviceCredentials(deviceId, token, replayA);
  assert(workspaceServerA.start(freeScannerTestPort(), isolatedOnSync));
  const auto workspaceAResponse = sendLocalHttpRequest(
      workspaceServerA.port(), signedSyncRequest(token, deviceId, 7, body));
  assert(workspaceAResponse.rfind("HTTP/1.1 200 OK", 0) == 0);
  workspaceServerA.stop();
  assert(filesystem::exists(replayA));

  LocalHttpServer workspaceServerB;
  workspaceServerB.setDeviceCredentials(deviceId, workspaceBToken, replayB);
  assert(workspaceServerB.start(freeScannerTestPort(), isolatedOnSync));
  const auto oldWorkspaceRequest = sendLocalHttpRequest(
      workspaceServerB.port(), signedSyncRequest(token, deviceId, 8, body));
  assert(oldWorkspaceRequest.rfind("HTTP/1.1 401 Unauthorized", 0) == 0);
  const auto workspaceBResponse = sendLocalHttpRequest(
      workspaceServerB.port(), signedSyncRequest(workspaceBToken, deviceId, 1, body));
  assert(workspaceBResponse.rfind("HTTP/1.1 200 OK", 0) == 0);
  workspaceServerB.stop();
  assert(filesystem::exists(replayB));
  assert(isolatedSyncCalls == 2);

  {
    // A port that already has a listener is never shared: the second server moves to the next one.
    LocalHttpServer firstListener;
    firstListener.setDeviceCredentials(deviceId, token, stateDirectory / "listener-first.state");
    LocalHttpServer secondListener;
    secondListener.setDeviceCredentials(deviceId, token, stateDirectory / "listener-second.state");
    assert(firstListener.start(freeScannerTestPort(), isolatedOnSync));
    assert(secondListener.start(freeScannerTestPort(), isolatedOnSync));
    assert(secondListener.port() != firstListener.port());
    secondListener.stop();
    firstListener.stop();
  }

  LocalHttpServer server;
  server.setDeviceCredentials(deviceId, token, replayState);
  assert(server.start(freeScannerTestPort(), onSync));
  const auto boundAddresses = server.addresses();
  const auto privateAddresses = privateLocalAddresses();
  assert(boundAddresses.size() == 1);
  assert(boundAddresses.front() == (privateAddresses.empty() ? "127.0.0.1" : privateAddresses.front()));
  assert(boundAddresses.front() != "0.0.0.0");
  const auto firstRequest = signedSyncRequest(token, deviceId, 42, body);
  const auto accepted = sendLocalHttpRequest(server.port(), firstRequest);
  assert(accepted.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(accepted.find("X-Inventatory-Mac:") != string::npos);
  assert(accepted.find(token) == string::npos);
  assert(syncCalls == 1);

  auto modifiedRequest = firstRequest;
  const auto firmwareVersion = modifiedRequest.find("0.1.0");
  assert(firmwareVersion != string::npos);
  modifiedRequest.replace(firmwareVersion, 5, "9.9.9");
  const auto modified = sendLocalHttpRequest(server.port(), modifiedRequest);
  assert(modified.rfind("HTTP/1.1 401 Unauthorized", 0) == 0);
  assert(syncCalls == 1);

  auto duplicateLength = firstRequest;
  const auto lengthEnd = duplicateLength.find("\r\n", duplicateLength.find("Content-Length:"));
  assert(lengthEnd != string::npos);
  duplicateLength.insert(lengthEnd + 2, "Content-Length: " + to_string(body.size()) + "\r\n");
  const auto duplicateLengthResponse = sendLocalHttpRequest(server.port(), duplicateLength);
  assert(duplicateLengthResponse.rfind("HTTP/1.1 400 Bad Request", 0) == 0);
  assert(syncCalls == 1);

  const auto replayed = sendLocalHttpRequest(server.port(), firstRequest);
  assert(replayed.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 1);

  vector<NativeSocket> slowClients;
  for (int index = 0; index < 4; ++index) slowClients.push_back(connectSlowLocalClient(server.port()));
  this_thread::sleep_for(chrono::milliseconds(100));
  const auto before = chrono::steady_clock::now();
  const auto nextResponse = sendLocalHttpRequest(server.port(), signedSyncRequest(token, deviceId, 43, body));
  const auto elapsed = chrono::steady_clock::now() - before;
  for (const auto client : slowClients) closeSocket(client);
  assert(nextResponse.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(elapsed < chrono::seconds(1));
  assert(syncCalls == 2);

  // Past the per-address cap a new connection is refused, and served again once idle ones close.
  vector<NativeSocket> floodClients;
  for (int index = 0; index < 8; ++index) floodClients.push_back(connectSlowLocalClient(server.port()));
  this_thread::sleep_for(chrono::milliseconds(100));
  const auto refusedResponse = sendLocalHttpRequest(server.port(), signedSyncRequest(token, deviceId, 44, body));
  assert(refusedResponse.rfind("HTTP/1.1 200 OK", 0) != 0);
  assert(syncCalls == 2);
  for (const auto client : floodClients) closeSocket(client);
  this_thread::sleep_for(chrono::milliseconds(300));
  const auto recoveredResponse = sendLocalHttpRequest(server.port(), signedSyncRequest(token, deviceId, 44, body));
  assert(recoveredResponse.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 3);

  const string rotatedToken = "111102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  server.setDeviceCredentials(deviceId, rotatedToken, replayState);
  const auto oldTokenAfterRotation = sendLocalHttpRequest(server.port(), signedSyncRequest(token, deviceId, 44, body));
  assert(oldTokenAfterRotation.rfind("HTTP/1.1 401 Unauthorized", 0) == 0);
  const auto newTokenAfterRotation = sendLocalHttpRequest(server.port(), signedSyncRequest(rotatedToken, deviceId, 44, body));
  assert(newTokenAfterRotation.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 4);
  server.stop();

  LocalHttpServer restarted;
  restarted.setDeviceCredentials(deviceId, rotatedToken, replayState);
  assert(restarted.start(freeScannerTestPort(), onSync));
  const auto persistedReplay = sendLocalHttpRequest(restarted.port(), signedSyncRequest(rotatedToken, deviceId, 44, body));
  assert(persistedReplay.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 4);
  restarted.stop();

#ifndef _WIN32
  {
    // Sockets must be close-on-exec, so a helper spawned while the service runs (xdg-open, a
    // browser) cannot keep the scanner port bound.
    const auto cloexecSocketsOnPort = [](uint16_t port, size_t& found) {
      bool allCloexec = true;
      found = 0;
      for (const auto& entry : filesystem::directory_iterator("/proc/self/fd")) {
        const int descriptor = atoi(entry.path().filename().string().c_str());
        sockaddr_in local{};
        socklen_t localSize = sizeof(local);
        if (getsockname(descriptor, reinterpret_cast<sockaddr*>(&local), &localSize) != 0 ||
            local.sin_family != AF_INET || ntohs(local.sin_port) != port) continue;
        ++found;
        const int flags = fcntl(descriptor, F_GETFD);
        if (flags < 0 || (flags & FD_CLOEXEC) == 0) allCloexec = false;
      }
      return allCloexec;
    };

    // The child and the rebinding server must reuse this port.
    const uint16_t reusedPort = freeScannerTestPort();
    LocalHttpServer inheritServer;
    inheritServer.setDeviceCredentials(deviceId, rotatedToken, replayState);
    assert(inheritServer.start(reusedPort, onSync));
    const uint16_t inheritPort = inheritServer.port();
    assert(inheritPort == reusedPort);
    const NativeSocket inheritClient = connectSlowLocalClient(inheritPort);
    // Wait for the accepted connection; the listener and that socket must both be close-on-exec.
    size_t socketsOnPort = 0;
    bool allCloexec = false;
    for (int tick = 0; tick < 500 && socketsOnPort < 2; ++tick) {
      allCloexec = cloexecSocketsOnPort(inheritPort, socketsOnPort);
      if (socketsOnPort < 2) this_thread::sleep_for(chrono::milliseconds(10));
    }
    assert(socketsOnPort == 2);
    assert(allCloexec);

    inheritServer.stop();
    closeSocket(inheritClient);

    // A previous instance spawns a helper, as opening a link does, then exits without stop().
    // The helper must not keep the port in LISTEN.
    int execReady[2]{-1, -1};
    int helperReport[2]{-1, -1};
    assert(pipe2(execReady, O_CLOEXEC) == 0);
    assert(pipe2(helperReport, O_CLOEXEC) == 0);
    const pid_t previousInstance = fork();
    assert(previousInstance >= 0);
    if (previousInstance == 0) {
      LocalHttpServer previous;
      previous.setDeviceCredentials(deviceId, rotatedToken, replayState);
      if (!previous.start(reusedPort, onSync)) _exit(2);
      const pid_t helper = fork();
      if (helper < 0) _exit(3);
      if (helper == 0) {
        execl("/bin/sleep", "sleep", "30", static_cast<char*>(nullptr));
        _exit(127);
      }
      close(execReady[1]);
      char readyByte = 0;
      // EOF arrives only once the helper has exec'd (or died): its inherited copies are final.
      while (read(execReady[0], &readyByte, 1) < 0 && errno == EINTR) {}
      if (write(helperReport[1], &helper, sizeof(helper)) != static_cast<ssize_t>(sizeof(helper))) _exit(4);
      _exit(0);
    }
    close(execReady[0]);
    close(execReady[1]);
    close(helperReport[1]);
    pid_t helperPid = -1;
    const ssize_t reported = read(helperReport[0], &helperPid, sizeof(helperPid));
    close(helperReport[0]);
    int previousStatus = 0;
    assert(waitpid(previousInstance, &previousStatus, 0) == previousInstance);
    assert(reported == static_cast<ssize_t>(sizeof(helperPid)));
    assert(WIFEXITED(previousStatus) && WEXITSTATUS(previousStatus) == 0);

    LocalHttpServer rebound;
    rebound.setDeviceCredentials(deviceId, rotatedToken, replayState);
    const bool reboundStarted = rebound.start(reusedPort, onSync);
    const uint16_t reboundPort = reboundStarted ? rebound.port() : 0;
    rebound.stop();
    kill(helperPid, SIGKILL);
    waitpid(helperPid, nullptr, 0);
    assert(reboundStarted);
    assert(reboundPort == reusedPort);
  }
#endif

  const auto concurrentReplayState = stateDirectory / "concurrent-replay.state";
  atomic<int> concurrentSyncCalls{0};
  atomic<bool> duplicateRequestStarted{false};
  string duplicateResponse;
  uint16_t concurrentPort = 0;
  auto concurrentOnSync = [&](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++concurrentSyncCalls;
    if (!duplicateRequestStarted.exchange(true)) {
      duplicateResponse = sendLocalHttpRequest(
          concurrentPort, signedSyncRequest(token, deviceId, 100, body), 1000);
    }
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer concurrentServer;
  concurrentServer.setDeviceCredentials(deviceId, token, concurrentReplayState);
  assert(concurrentServer.start(freeScannerTestPort(), concurrentOnSync));
  concurrentPort = concurrentServer.port();
  const auto concurrentAccepted =
      sendLocalHttpRequest(concurrentServer.port(), signedSyncRequest(token, deviceId, 100, body));
  assert(concurrentAccepted.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(duplicateResponse.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(concurrentSyncCalls == 1);
  concurrentServer.stop();

  const auto rotationReplayState = stateDirectory / "rotation-replay.state";
  atomic<bool> rotationCallbackEntered{false};
  atomic<bool> releaseRotationCallback{false};
  atomic<bool> rotationFinished{false};
  string rotationResponse;
  auto rotationOnSync = [&](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    rotationCallbackEntered.store(true);
    while (!releaseRotationCallback.load()) this_thread::sleep_for(chrono::milliseconds(1));
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer rotationServer;
  rotationServer.setDeviceCredentials(deviceId, token, rotationReplayState);
  assert(rotationServer.start(freeScannerTestPort(), rotationOnSync));
  const auto rotationRequest = signedSyncRequest(token, deviceId, 200, body);
  thread rotationRequestThread([&] { rotationResponse = sendLocalHttpRequest(rotationServer.port(), rotationRequest); });
  for (int attempt = 0; attempt < 100 && !rotationCallbackEntered.load(); ++attempt) {
    this_thread::sleep_for(chrono::milliseconds(5));
  }
  assert(rotationCallbackEntered.load());
  thread credentialRotationThread([&] {
    rotationServer.setDeviceCredentials(deviceId, rotatedToken, rotationReplayState);
    rotationFinished.store(true);
  });
  for (int attempt = 0; attempt < 100 && !rotationFinished.load(); ++attempt) {
    this_thread::sleep_for(chrono::milliseconds(5));
  }
  // Rotation must not wait for a callback; the epoch invalidates the in-flight request.
  assert(rotationFinished.load());
  releaseRotationCallback.store(true);
  rotationRequestThread.join();
  credentialRotationThread.join();
  assert(rotationResponse.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  rotationServer.stop();

  const auto retryReplayState = stateDirectory / "retry-replay.state";
  atomic<int> retrySyncCalls{0};
  auto retryOnSync = [&retrySyncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response,
                                       string& error) {
    if (++retrySyncCalls == 1) {
      error.assign(9000, 'E');
      return false;
    }
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer retryServer;
  retryServer.setDeviceCredentials(deviceId, token, retryReplayState);
  assert(retryServer.start(freeScannerTestPort(), retryOnSync));
  const auto failedSync =
      sendLocalHttpRequest(retryServer.port(), signedSyncRequest(token, deviceId, 101, body));
  assert(failedSync.rfind("HTTP/1.1 503 Service Unavailable", 0) == 0);
  assert(failedSync.size() < 5000);
  assert(failedSync.find(string(257, 'E')) == string::npos);
  const auto retriedSync =
      sendLocalHttpRequest(retryServer.port(), signedSyncRequest(token, deviceId, 101, body));
  assert(retriedSync.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(retrySyncCalls == 2);
  retryServer.stop();

  const auto overflowReplayState = stateDirectory / "overflow-replay.state";
  atomic<int> overflowSyncCalls{0};
  auto overflowOnSync = [&overflowSyncCalls](const DeviceSyncRequest&, DeviceSyncResponse& response, string&) {
    ++overflowSyncCalls;
    response.requestId = string(kInventatoryScanResponseBodyLimit + 1U, 'X');
    return true;
  };
  LocalHttpServer overflowServer;
  overflowServer.setDeviceCredentials(deviceId, token, overflowReplayState);
  assert(overflowServer.start(freeScannerTestPort(), overflowOnSync));
  const auto oversizedResponse =
      sendLocalHttpRequest(overflowServer.port(), signedSyncRequest(token, deviceId, 300, body));
  assert(oversizedResponse.rfind("HTTP/1.1 500 Internal Server Error", 0) == 0);
  assert(oversizedResponse.find("Device sync response exceeds the scanner limit") != string::npos);
  const auto oversizedResponseReplay =
      sendLocalHttpRequest(overflowServer.port(), signedSyncRequest(token, deviceId, 300, body));
  assert(oversizedResponseReplay.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(overflowSyncCalls == 1);
  overflowServer.stop();

  // A failed replay-marker write fails closed after the callback; the counter must not run again.
  const auto replayFailureParent = stateDirectory / "replay-failure-parent";
  {
    ofstream parentFile(replayFailureParent, ios::binary | ios::trunc);
    parentFile << "not a directory";
  }
  atomic<int> replayFailureSyncCalls{0};
  auto replayFailureOnSync = [&replayFailureSyncCalls](const DeviceSyncRequest& request,
                                                       DeviceSyncResponse& response, string&) {
    ++replayFailureSyncCalls;
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer replayFailureServer;
  replayFailureServer.setDeviceCredentials(deviceId, token, replayFailureParent / "replay.state");
  assert(replayFailureServer.start(freeScannerTestPort(), replayFailureOnSync));
  const auto markerFailure = sendLocalHttpRequest(
      replayFailureServer.port(), signedSyncRequest(token, deviceId, 201, body));
  assert(markerFailure.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(replayFailureSyncCalls == 1);
  const auto markerFailureReplay = sendLocalHttpRequest(
      replayFailureServer.port(), signedSyncRequest(token, deviceId, 201, body));
  assert(markerFailureReplay.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(replayFailureSyncCalls == 1);
  replayFailureServer.stop();

  const auto corruptReplayState = stateDirectory / "corrupt-replay.state";
  {
    ofstream corrupt(corruptReplayState, ios::trunc);
    corrupt << "fingerprint=" << deviceTransportStateFingerprint(rotatedToken) << '\n'
            << "counter=not-a-counter\n";
  }
  LocalHttpServer corruptStateServer;
  corruptStateServer.setDeviceCredentials(deviceId, rotatedToken, corruptReplayState);
  assert(corruptStateServer.start(freeScannerTestPort(), onSync));
  const auto rejectedWithCorruptState =
      sendLocalHttpRequest(corruptStateServer.port(), signedSyncRequest(rotatedToken, deviceId, 1, body));
  assert(rejectedWithCorruptState.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 4);
  corruptStateServer.stop();

  const auto malformedFingerprintState = stateDirectory / "malformed-fingerprint.state";
  {
    ofstream malformed(malformedFingerprintState, ios::trunc);
    malformed << "fingerprint=short\n"
              << "counter=1\n";
  }
  LocalHttpServer malformedFingerprintServer;
  malformedFingerprintServer.setDeviceCredentials(deviceId, rotatedToken, malformedFingerprintState);
  assert(malformedFingerprintServer.start(freeScannerTestPort(), onSync));
  const auto rejectedWithMalformedFingerprint = sendLocalHttpRequest(
      malformedFingerprintServer.port(), signedSyncRequest(rotatedToken, deviceId, 1, body));
  assert(rejectedWithMalformedFingerprint.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 4);
  malformedFingerprintServer.stop();

  // State from an older pairing secret (a rotation that crashed before cleanup) is for another key.
  // The new key starts a fresh sequence, and the first accepted request rewrites the file.
  const auto foreignReplayState = stateDirectory / "foreign-replay.state";
  {
    ofstream foreign(foreignReplayState, ios::trunc);
    foreign << "fingerprint=" << deviceTransportStateFingerprint(token) << '\n' << "counter=50\n";
  }
  LocalHttpServer foreignStateServer;
  foreignStateServer.setDeviceCredentials(deviceId, rotatedToken, foreignReplayState);
  assert(foreignStateServer.start(freeScannerTestPort(), onSync));
  const auto acceptedWithForeignState =
      sendLocalHttpRequest(foreignStateServer.port(), signedSyncRequest(rotatedToken, deviceId, 1, body));
  assert(acceptedWithForeignState.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 5);
  {
    ifstream rewritten(foreignReplayState);
    stringstream rewrittenText;
    rewrittenText << rewritten.rdbuf();
    assert(rewrittenText.str() ==
           "fingerprint=" + deviceTransportStateFingerprint(rotatedToken) + "\ncounter=1\n");
  }
  const auto replayedAfterForeignState =
      sendLocalHttpRequest(foreignStateServer.port(), signedSyncRequest(rotatedToken, deviceId, 1, body));
  assert(replayedAfterForeignState.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 5);
  foreignStateServer.stop();

  LocalHttpServer queuedStopServer;
  queuedStopServer.setDeviceCredentials(deviceId, rotatedToken, stateDirectory / "queued-stop.state");
  assert(queuedStopServer.start(freeScannerTestPort(), onSync));
  vector<NativeSocket> queuedSlowClients;
  for (int index = 0; index < 20; ++index) queuedSlowClients.push_back(connectSlowLocalClient(queuedStopServer.port()));
  this_thread::sleep_for(chrono::milliseconds(100));
  const auto stopStarted = chrono::steady_clock::now();
  queuedStopServer.stop();
  const auto stopElapsed = chrono::steady_clock::now() - stopStarted;
  for (const auto client : queuedSlowClients) closeSocket(client);
  assert(stopElapsed < chrono::seconds(4));

  filesystem::remove_all(stateDirectory, cleanupError);
}

void testDeviceQuantityAdjustmentsApplyOnce() {
  InventoryStore store;
  InventoryItem item;
  item.id = "scan-r1-item";
  item.inventatoryId = "Inventatory:R-00123";
  item.machineCode = "0002";
  item.partName = "10k resistor";
  item.quantity = 5;
  store.items().push_back(item);
  InventoryItem secondItem = item;
  secondItem.id = "scan-r1-second-item";
  secondItem.machineCode = "0003";
  secondItem.partName = "1k resistor";
  secondItem.quantity = 7;
  store.items().push_back(secondItem);

  DeviceQuantityRequest request{"r1-a", "req-9", "0002", -2};
  unordered_map<string, DeviceQuantityCacheEntry> cache;
  deque<string> order;
  const auto first = applyDeviceQuantityCached(store, request, 1, cache, order);
  const auto second = applyDeviceQuantityCached(store, request, 1, cache, order);
  assert(first.ok);
  assert(second.ok);
  assert(first.appliedDelta == -2);
  assert(second.appliedDelta == -2);
  assert(store.items().front().quantity == 3);

  auto changedDelta = request;
  changedDelta.delta = -1;
  const auto deltaResult = applyDeviceQuantityCached(store, changedDelta, 1, cache, order);
  assert(deltaResult.ok);
  assert(deltaResult.appliedDelta == -1);
  assert(store.items().front().quantity == 2);

  auto changedDevice = changedDelta;
  changedDevice.deviceId = "r1-b";
  const auto deviceResult = applyDeviceQuantityCached(store, changedDevice, 1, cache, order);
  assert(deviceResult.ok);
  assert(deviceResult.appliedDelta == -1);
  assert(store.items().front().quantity == 1);

  auto changedCode = changedDevice;
  changedCode.code = "0003";
  const auto codeResult = applyDeviceQuantityCached(store, changedCode, 1, cache, order);
  assert(codeResult.ok);
  assert(codeResult.item == "1k resistor");
  assert(codeResult.appliedDelta == -1);
  assert(store.items().back().quantity == 6);

  auto changedWorkspace = request;
  const auto workspaceResult = applyDeviceQuantityCached(store, changedWorkspace, 2, cache, order);
  assert(workspaceResult.ok);
  assert(workspaceResult.appliedDelta == -1);
  assert(store.items().front().quantity == 0);
  assert(statusResultJson(false, "Unauthorized device").find("Unauthorized device") != string::npos);
}

void testDeviceSyncRequestParsing() {
  DeviceSyncRequest request;
  string error;
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-1","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"capabilities":["lcd.128x64"],"events":[{"eventId":"r1-a-77","type":"inventory.adjust","code":"0002","value":2}],"resultAcks":["r1-a-76-result"]})",
      request, error));
  assert(request.protocolVersion == kInventatoryScanTransportProtocolVersion);
  assert(request.events.size() == 1);
  assert(request.events.front().value == 2);
  assert(request.resultAcks.size() == 1);
  assert(!request.hasLookup);
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"lookup-9","code":"0002"}})",
      request, error));
  assert(request.hasLookup);
  assert(request.lookup.lookupId == "lookup-9");
  assert(request.lookup.code == "0002");
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-digikey-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"lookup-dk-1","code":"718-2362-1-ND"}})",
      request, error));
  assert(request.hasLookup);
  assert(request.lookup.code == "718-2362-1-ND");
  // A component Data Matrix carries the manufacturer part number, spaces and all.
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-mpn-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"lookup-mpn-1","code":"C1F 500"}})",
      request, error));
  assert(request.hasLookup);
  assert(request.lookup.code == "C1F 500");
  // A TME manufacturer part number with a '*' is a lookup code too.
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-star-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"lookup-star-1","code":"DS1023-1*40S21"}})",
      request, error));
  assert(request.hasLookup);
  assert(request.lookup.code == "DS1023-1*40S21");
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-label","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"label_print","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"quickLabelPrint":{"requestId":"r1-a-label-1","presetIndex":2,"revision":3}})",
      request, error));
  assert(request.hasQuickLabelPrint);
  assert(request.quickLabelPrint.presetIndex == 2);
  assert(request.quickLabelPrint.revision == 3);

  // One decoder serves event fields and acks, so an identifier decodes the same in both places.
  const auto syncWith = [](const string& eventId, const string& code, const string& ack) {
    return R"({"protocolVersion":1,"requestId":"sync-json","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"events":[{"eventId":")" +
           eventId + R"(","type":"inventory.adjust","code":")" + code +
           R"(","value":1}],"resultAcks":[")" + ack + R"("]})";
  };
  assert(parseDeviceSyncRequestJson(syncWith(R"(a\nb\tc\b\f\"\\\/)", R"(µF)", R"(a\nb\tc\b\f\"\\\/)"),
                                    request, error));
  assert(request.events.front().eventId == "a\nb\tc\b\f\"\\/");
  assert(request.resultAcks.front() == request.events.front().eventId);
  assert(request.events.front().code == "\xC2\xB5" "F");
  assert(parseDeviceSyncRequestJson(syncWith("e1", R"(€😀)", "e1-result"), request, error));
  assert(request.events.front().code == "\xE2\x82\xAC\xF0\x9F\x98\x80");
  assert(parseDeviceSyncRequestJson(syncWith("e1", "\xC2\xB5" "F", "e1-result"), request, error));
  assert(request.events.front().code == "\xC2\xB5" "F");
  assert(parseDeviceSyncRequestJson(syncWith(R"(idé)", "0002", R"(idé)"), request, error));
  assert(request.events.front().eventId == "id\xC3\xA9" && request.resultAcks.front() == "id\xC3\xA9");
  // A NUL escape, unpaired surrogates and raw control characters are refused, not altered.
  assert(!parseDeviceSyncRequestJson(syncWith("e1", R"(ab\u0000c)", "e1-result"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", "0002", R"(ack\u0000)"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", R"(\ud83d)", "e1-result"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", R"(\ud83dx)", "e1-result"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", R"(\ude00)", "e1-result"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", "0002", string("a") + '\x01' + "b"), request, error));
  // An unresolvable lookup code is dropped so the events it travels with are
  // still delivered; only a structurally broken lookup rejects the envelope.
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-odd-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[{"eventId":"r1-a-7","type":"inventory.receive","code":"C1F 500","value":5}],"resultAcks":[],"lookup":{"lookupId":"lookup-10","code":"AB;C"}})",
      request, error));
  assert(!request.hasLookup);
  assert(request.events.size() == 1);
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-bad-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"","code":"0002"}})",
      request, error));

  DeviceSyncResponse quickLabelResponse;
  quickLabelResponse.requestId = "sync-label";
  quickLabelResponse.hasQuickLabels = true;
  quickLabelResponse.quickLabelRevision = 3;
  quickLabelResponse.quickLabelPresets = {"5V", "12V"};
  quickLabelResponse.hasQuickLabelPrintResult = true;
  quickLabelResponse.quickLabelPrintResult = {"r1-a-label-1", "completed", "", "Label sent"};
  const auto quickLabelJson = deviceSyncResponseJson(quickLabelResponse);
  assert(quickLabelJson.find("\"quickLabels\":{\"revision\":3") != string::npos);
  assert(quickLabelJson.find("\"quickLabelPrintResult\":{\"requestId\":\"r1-a-label-1\"") != string::npos);
  quickLabelResponse.lookupResult = {"lookup-control", "found", string("part") + '\x01'};
  quickLabelResponse.hasLookupResult = true;
  assert(deviceSyncResponseJson(quickLabelResponse).find("part\\u0001") != string::npos);
  // The scanner refuses malformed UTF-8, so each bad byte goes out as U+FFFD and valid text stays.
  quickLabelResponse.lookupResult = {"lookup-utf8", "found",
                                     string("10\xC2\xB5" "F ") + "\xC3" "A \xC0\xAF \xED\xA0\x80 \xF4\x90\x80\x80 \xE2\x82"};
  assert(deviceSyncResponseJson(quickLabelResponse)
             .find("10\xC2\xB5" "F \xEF\xBF\xBD" "A \xEF\xBF\xBD\xEF\xBF\xBD \xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD "
                   "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD \xEF\xBF\xBD\xEF\xBF\xBD\"") != string::npos);

  DeviceSyncResponse realisticResponse;
  realisticResponse.requestId = "Inventatory-SCANNER-R1-sync-42";
  realisticResponse.acceptedEventIds = {"Inventatory-SCANNER-R1-41"};
  realisticResponse.results.push_back({"Inventatory-SCANNER-R1-41-result", "Inventatory-SCANNER-R1-41", "",
                                       "completed", false, "10k resistor", -3, -3, 17, "R2-B4", "0002",
                                       "Quantity updated"});
  realisticResponse.hasLookupResult = true;
  realisticResponse.lookupResult = {"lookup-9", "found", "10k resistor"};
  realisticResponse.hasQuickLabels = true;
  realisticResponse.quickLabelRevision = 7;
  realisticResponse.quickLabelPresets = {"5V", "12V", "GND"};
  const auto realisticResponseJson = deviceSyncResponseJson(realisticResponse);
  assert(realisticResponseJson.size() <= kInventatoryScanResponseBodyLimit);

  DeviceSyncResponse maximumResponse;
  maximumResponse.requestId = string(96, 'R');
  maximumResponse.acceptedEventIds = {string(96, 'A'), string(96, 'B'), string(96, 'C'), string(96, 'D')};
  for (int index = 0; index < 4; ++index) {
    maximumResponse.results.push_back({string(96, static_cast<char>('0' + index)), string(96, 'E'), "",
                                       "completed_with_warning", false, string(4096, 'N'), -1, -1, 1,
                                       string(4096, 'L'), string(128, 'C'), string(4096, 'M')});
  }
  maximumResponse.hasLookupResult = true;
  maximumResponse.lookupResult = {string(96, 'U'), "found", string(4096, 'I')};
  maximumResponse.hasQuickLabels = true;
  maximumResponse.quickLabelRevision = 9;
  maximumResponse.quickLabelPresets.assign(12, string(1024, 'P'));
  maximumResponse.hasQuickLabelPrintResult = true;
  maximumResponse.quickLabelPrintResult = {string(96, 'Q'), "failed", string(1024, 'C'), string(4096, 'M')};
  const auto maximumResponseJson = deviceSyncResponseJson(maximumResponse);
  assert(maximumResponseJson.size() <= kInventatoryScanResponseBodyLimit);
  auto escapedMaximumResponse = maximumResponse;
  const string controlText(4096, '\x01');
  for (auto& result : escapedMaximumResponse.results) {
    result.itemName = controlText;
    result.location = controlText;
    result.message = controlText;
  }
  escapedMaximumResponse.lookupResult.itemName = controlText;
  escapedMaximumResponse.quickLabelPresets.assign(12, controlText);
  escapedMaximumResponse.quickLabelPrintResult.message = controlText;
  const auto escapedMaximumResponseJson = deviceSyncResponseJson(escapedMaximumResponse);
  assert(escapedMaximumResponseJson.size() <= kInventatoryScanResponseBodyLimit);
  DeviceSyncResponse exactBoundaryResponse;
  exactBoundaryResponse.requestId = "R";
  const auto exactBoundaryBase = deviceSyncResponseJson(exactBoundaryResponse);
  exactBoundaryResponse.requestId.append(
      kInventatoryScanResponseBodyLimit - exactBoundaryBase.size(), 'X');
  const auto exactBoundaryJson = deviceSyncResponseJson(exactBoundaryResponse);
  assert(exactBoundaryJson.size() == kInventatoryScanResponseBodyLimit);
  exactBoundaryResponse.requestId.push_back('X');
  assert(deviceSyncResponseJson(exactBoundaryResponse).size() == kInventatoryScanResponseBodyLimit + 1U);
  cout << "Scan R1 response sizes: realistic=" << realisticResponseJson.size()
       << " maximum=" << maximumResponseJson.size() << " escaped-maximum="
       << escapedMaximumResponseJson.size() << " exact=" << exactBoundaryJson.size() << " limit="
       << kInventatoryScanResponseBodyLimit << '\n';

  // The baseline accepts only protocol v1 envelopes.
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":99,"requestId":"sync-2","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[]})",
      request, error));
  assert(error == "Unsupported protocol version");
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-malformed-array","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":0,"events":[1],"resultAcks":[]})",
      request, error));
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-malformed-ack","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[1]})",
      request, error));
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-duplicate-event","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":2,"events":[{"eventId":"same","type":"inventory.adjust","code":"0002","value":1},{"eventId":"same","type":"inventory.adjust","code":"0002","value":1}],"resultAcks":[]})",
      request, error));
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-missing-comma","deviceId":"r1-a","firmwareVersion":"0.1.0" "mode":"ready","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[]})",
      request, error));
  string deeplyNested = R"({"protocolVersion":1,"requestId":"sync-deep","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"extra":)";
  deeplyNested.append(33, '[');
  deeplyNested += "0";
  deeplyNested.append(33, ']');
  deeplyNested += '}';
  assert(!parseDeviceSyncRequestJson(deeplyNested, request, error));

  // Escapes decode, nested keys are ignored, and ambiguous or truncated bodies are rejected.
  const string syncEnvelope =
      R"({"protocolVersion":1,"requestId":"sync-json","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"resultAcks":[],"events":[)";
  assert(parseDeviceSyncRequestJson(
      syncEnvelope +
          R"({"eventId":"e1","type":"inventory.adjust","code":"[)>\u001e06\u001dP718-2362-1-ND\u001dQ2\u001e\u0004","value":2}]})",
      request, error));
  assert(request.events.size() == 1 && request.events.front().value == 2);
  assert(request.events.front().code ==
         string("[)>") + '\x1e' + "06" + '\x1d' + "P718-2362-1-ND" + '\x1d' + "Q2" + '\x1e' + '\x04');
  assert(parseDeviceSyncRequestJson(
      syncEnvelope +
          R"({"eventId":"e2","type":"inventory.adjust","code":"ABC123","metadata":{"code":"ignored"},"value":1}]})",
      request, error));
  assert(request.events.front().code == "ABC123");
  assert(!parseDeviceSyncRequestJson(
      syncEnvelope + R"({"eventId":"e3","type":"inventory.adjust","code":"ABC123","code":"ambiguous","value":1}]})",
      request, error));
  assert(!parseDeviceSyncRequestJson(
      syncEnvelope + R"({"eventId":"e4","type":"inventory.adjust","code":"ABC123","value":1}])", request, error));

  const auto databasePath = testTempRoot() / "inventatory-device-sync-v1-test.db";
  filesystem::remove(databasePath);
  InventoryStore store;
  InventoryItem item;
  item.id = "sync-item";
  item.machineCode = "0002";
  item.partName = "10k resistor";
  item.digikeyPartNumber = "718-2362-1-ND";
  item.quantity = 5;
  item.location = "R1-A1";
  store.items().push_back(item);
  assert(store.save(databasePath));

  const auto beforeLookupQuantity = store.items().front().quantity;
  const auto foundLookup = lookupDeviceItem(databasePath, {"lookup-9", "0002"});
  assert(foundLookup.status == "found");
  assert(foundLookup.itemName == "10k resistor");
  const auto digiKeyLookup = lookupDeviceItem(databasePath, {"lookup-dk-1", "718-2362-1-ND"});
  assert(digiKeyLookup.status == "found");
  assert(digiKeyLookup.itemName == "10k resistor");
  const auto missingLookup = lookupDeviceItem(databasePath, {"lookup-10", "9999"});
  assert(missingLookup.status == "not_found");
  InventoryStore lookupSnapshot;
  assert(lookupSnapshot.load(databasePath));
  assert(lookupSnapshot.items().front().quantity == beforeLookupQuantity);

  DeviceSyncResponse lookupResponse;
  lookupResponse.requestId = "sync-lookup";
  lookupResponse.hasLookupResult = true;
  lookupResponse.lookupResult = foundLookup;
  const auto lookupJson = deviceSyncResponseJson(lookupResponse);
  assert(lookupJson.find("\"lookupId\":\"lookup-9\"") != string::npos);
  assert(lookupJson.find("\"status\":\"found\"") != string::npos);
  assert(lookupJson.find("10k resistor") != string::npos);
  lookupResponse.lookupResult = {"lookup-10", "unavailable", {}};
  const auto unavailableJson = deviceSyncResponseJson(lookupResponse);
  assert(unavailableJson.find("\"status\":\"unavailable\"") != string::npos);
  lookupResponse.lookupResult = missingLookup;
  const auto missingJson = deviceSyncResponseJson(lookupResponse);
  assert(missingJson.find("\"status\":\"not_found\"") != string::npos);

  request = {};
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-3","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"events":[{"eventId":"r1-a-77","type":"inventory.adjust","code":"0002","value":2}],"resultAcks":[]})",
      request, error));
  DeviceSyncResponse response;
  assert(acceptDeviceSyncEvents(databasePath, request, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(response.results.empty());
  const auto pending = loadPendingDeviceSyncEvents(databasePath);
  assert(pending.size() == 1);
  assert(pending.front().deviceId == "r1-a");

  auto candidate = store;
  DeviceQuantityRequest quantityRequest{"r1-a", pending.front().eventId, pending.front().code,
                                        pending.front().value};
  const auto quantity = applyDeviceQuantity(candidate, quantityRequest);
  assert(quantity.ok);
  DeviceSyncResult result;
  result.resultId = pending.front().eventId + "-result";
  result.eventId = pending.front().eventId;
  result.status = "completed";
  result.existing = true;
  result.itemName = quantity.item;
  result.requestedDelta = pending.front().value;
  result.appliedDelta = quantity.appliedDelta;
  result.quantity = quantity.quantity;
  result.location = "R1-A1";
  result.message = "Quantity updated";

  // An auto-printed new item needs the same identifiers as its SQLite snapshot.
  InventoryItem autoLabelItem;
  autoLabelItem.id = "auto-label-new-item";
  autoLabelItem.partName = "Auto label IC";
  autoLabelItem.category = "Integrated Circuits";
  autoLabelItem.lastUpdated = time(nullptr);
  autoLabelItem.createdAt = autoLabelItem.lastUpdated;
  candidate.items().push_back(autoLabelItem);
  assert(completeDeviceSyncEvent(candidate, databasePath, result, &store));
  const auto* finalizedAutoLabelItem = candidate.findById(autoLabelItem.id);
  assert(finalizedAutoLabelItem != nullptr);
  assert(isInventatoryId(finalizedAutoLabelItem->inventatoryId));
  assert(finalizedAutoLabelItem->machineCode.size() == 4);
  const auto autoLabelPlan = LabelPrinterService{}.buildLabelPlan(*finalizedAutoLabelItem);
  assert(autoLabelPlan.scannerHint == buildVisibleInventatoryId(*finalizedAutoLabelItem));
  assert(autoLabelPlan.barcodeHint == finalizedAutoLabelItem->machineCode);

  response = {};
  assert(acceptDeviceSyncEvents(databasePath, request, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(response.results.size() == 1);
  assert(response.results.front().deviceId == "r1-a");
  assert(response.results.front().quantity == 7);
  InventoryStore reloaded;
  assert(reloaded.load(databasePath));
  assert(reloaded.findByMachineCode("0002")->quantity == 7);
  vector<InventoryCommit> eventCommits;
  assert(loadInventoryCommits(databasePath, eventCommits));
  assert(eventCommits.size() == 2);
  assert(eventCommits.front().source == "scanner");
  assert(eventCommits.front().reference == result.eventId);
  assert(eventCommits.front().parentId == eventCommits.back().id);
  const auto eventMovements = loadInventoryMovements(databasePath);
  bool foundEventMovement = false;
  for (const auto& movement : eventMovements) {
    if (movement.itemId == "sync-item" && movement.reference == result.eventId && movement.delta == 2) {
      foundEventMovement = true;
      break;
    }
  }
  assert(foundEventMovement);

  request.events.clear();
  request.resultAcks = {result.resultId};
  request.requestId = "sync-4";
  response = {};
  assert(acceptDeviceSyncEvents(databasePath, request, response, error));
  assert(response.results.empty());
  filesystem::remove(databasePath);
}

void testBoxContains() {
  const ftxui::Box box{2, 6, 4, 8};
  assert(uiBoxContains(box, 2, 4));
  assert(uiBoxContains(box, 6, 8));
  assert(uiBoxContains(box, 4, 6));
  assert(!uiBoxContains(box, 1, 6));
  assert(!uiBoxContains(box, 4, 9));
}

void testPrinterQueueSelectionStaging() {
  const vector<PrinterQueueInfo> queues = {
      {"Queue A", "Driver A", "PORTA", "Ready", false, true},
      {"Queue B", "Driver B", "PORTB", "Ready", false, true},
  };
  string draft = "Existing queue";
  bool dirty = false;
  assert(stagePrinterQueueSelection(queues, 1, draft, dirty));
  assert(draft == "Queue B");
  assert(dirty);

  draft = "Existing queue";
  dirty = false;
  assert(!stagePrinterQueueSelection(queues, queues.size(), draft, dirty));
  assert(draft == "Existing queue");
  assert(!dirty);
}

void testParseIntegerInRange() {
  int parsed = 0;
  assert(parseIntegerInRange("42", 0, 100, parsed) && parsed == 42);
  assert(!parseIntegerInRange("42x", 0, 100, parsed));
  assert(!parseIntegerInRange(" 42", 0, 100, parsed));
  assert(!parseIntegerInRange("", 0, 100, parsed));
  assert(!parseIntegerInRange("2147483648", 0, (numeric_limits<int>::max)(), parsed));
  assert(!parseIntegerInRange("-1", 0, 100, parsed));
}

void testAppSettingsRoundTrip() {
  const auto path = testTempRoot() / "inventatory-app-settings-test.conf";
  AppSettings expected;
  expected.dataDirectory = testTempRoot() / "Inventatory test data";
  expected.printerQueue = "ZDesigner Test Queue";
  expected.autoPrintScannedLabels = false;
  expected.backgroundServiceEnabled = true;
  expected.backgroundConsentAsked = true;
  expected.completedOnboardingVersion = 1;
  expected.updateChecksEnabled = false;
  expected.lastUpdateCheckUnixSeconds = 123456789;
  expected.latestAvailableVersion = "0.1.1";
  expected.latestReleaseUrl = "https://example.invalid/Inventatory/releases/tag/v0.1.1";
  expected.deviceServicePort = 8181;
  expected.digiKeyClientId = "client-id";
  expected.digiKeyAccountId = "account-id";
  expected.digiKeySite = "PL";
  expected.digiKeyLanguage = "pl";
  expected.digiKeyCurrency = "PLN";
  expected.lowStockThreshold = 12;
  expected.appearance.theme = AppearanceTheme::Custom;
  expected.appearance.colors[static_cast<size_t>(AppearanceColorRole::CanvasBg)] = 0x123456;
  expected.appearance.colors[static_cast<size_t>(AppearanceColorRole::Interactive)] = 0xABCDEF;
  expected.appearance.colors[static_cast<size_t>(AppearanceColorRole::DangerBg)] = 0x000000;
  assert(saveAppSettings(path, expected));

  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(loaded.schemaVersion == 1);
  assert(loaded.completedOnboardingVersion == 1);
  assert(loaded.dataDirectory == expected.dataDirectory);
  assert(loaded.printerQueue == expected.printerQueue);
  assert(!loaded.autoPrintScannedLabels);
  assert(loaded.backgroundServiceEnabled);
  assert(loaded.backgroundConsentAsked);
  assert(!loaded.updateChecksEnabled);
  assert(loaded.lastUpdateCheckUnixSeconds == 123456789);
  assert(loaded.latestAvailableVersion == "0.1.1");
  assert(loaded.latestReleaseUrl == expected.latestReleaseUrl);
  assert(loaded.deviceServicePort == 8181);
  assert(loaded.digiKeyClientId == "client-id");
  assert(loaded.digiKeyAccountId == "account-id");
  assert(loaded.digiKeySite == "PL");
  assert(loaded.digiKeyLanguage == "pl");
  assert(loaded.digiKeyCurrency == "PLN");
  assert(loaded.lowStockThreshold == 12);
  assert(loaded.appearance.theme == AppearanceTheme::Custom);
  assert(loaded.appearance.colors[static_cast<size_t>(AppearanceColorRole::CanvasBg)] == 0x123456);
  assert(loaded.appearance.colors[static_cast<size_t>(AppearanceColorRole::Interactive)] == 0xABCDEF);
  assert(loaded.appearance.colors[static_cast<size_t>(AppearanceColorRole::DangerBg)] == 0x000000);

  uint32_t parsedColor = 0;
  assert(parseAppearanceColorHex(" #aBcDeF ", parsedColor));
  assert(parsedColor == 0xABCDEF);
  assert(appearanceColorHex(parsedColor) == "#ABCDEF");
  assert(parseAppearanceColorHex("000000", parsedColor));
  assert(parsedColor == 0x000000);
  assert(parseAppearanceColorHex("#FFFFFF", parsedColor));
  assert(parsedColor == 0xFFFFFF);
  assert(!parseAppearanceColorHex("#12345", parsedColor));
  assert(!parseAppearanceColorHex("#12345G", parsedColor));

  applyUiAppearance(expected.appearance);
  assert(uiCanvasBg() == ftxui::Color::RGB(0x12, 0x34, 0x56));
  assert(uiAccentColor() == ftxui::Color::RGB(0xAB, 0xCD, 0xEF));
  assert(uiPanelLeftBg() == uiSurfaceBg());
  assert(uiRowSelectedBg() == uiSelectionBg());
  applyUiAppearance(AppearanceSettings{});

  ifstream persisted(path);
  const string text((istreambuf_iterator<char>(persisted)), istreambuf_iterator<char>());
  assert(text.find("client_secret") == string::npos);
  assert(text.find("secret") == string::npos);
  assert(text.find("device_service_port=8181") != string::npos);
  assert(text.find("low_stock_threshold=12") != string::npos);
  assert(text.find("theme=\"custom\"") != string::npos);
  assert(text.find("appearance_canvas_bg=#123456") != string::npos);
  assert(text.find("appearance_interactive=#ABCDEF") != string::npos);
  assert(text.find("quick_label") == string::npos);
  assert(text.find("tolerance_") == string::npos);
  persisted.close();
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testDataPathSwitchRollsBackWhenSaveFails() {
  auto activePaths = makeInventatoryDataPaths(filesystem::path("C:/Inventatory/current"));
  const auto originalPaths = activePaths;
  int saveAttempts = 0;
  assert(!switchInventatoryDataPathsAfterSaving(activePaths, filesystem::path("C:/Inventatory/new"), [&] {
    ++saveAttempts;
    return false;
  }));
  assert(saveAttempts == 1);
  assert(activePaths.dataDirectory == originalPaths.dataDirectory);
  assert(activePaths.inventory == originalPaths.inventory);
  assert(activePaths.printer == originalPaths.printer);
  assert(activePaths.activity == originalPaths.activity);
  assert(activePaths.scanConfig == originalPaths.scanConfig);

  assert(switchInventatoryDataPathsAfterSaving(activePaths, filesystem::path("C:/Inventatory/new"), [] {
    return true;
  }));
  assert(activePaths.dataDirectory == filesystem::path("C:/Inventatory/new"));
  assert(activePaths.inventory == activePaths.dataDirectory / "inventory.db");
  assert(activePaths.printer == activePaths.dataDirectory / "printer.conf");
}

void testQuickLabelPresetPersistence() {
  // Quick label presets live in the data folder, not the machine-local settings file.
  const auto path = testTempRoot() / "inventatory-quick-labels-test.conf";
  error_code removeError;
  filesystem::remove(path, removeError);

  vector<string> missingPresets;
  uint32_t missingRevision = 1;
  assert(!loadQuickLabels(path, missingPresets, missingRevision));

  const vector<string> presets = {"5V", "GND", "12V"};
  assert(saveQuickLabels(path, presets, 9));

  vector<string> loadedPresets;
  uint32_t loadedRevision = 1;
  assert(loadQuickLabels(path, loadedPresets, loadedRevision));
  assert(loadedPresets == presets);
  assert(loadedRevision == 9);

  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testAtomicAuxiliaryFiles() {
  // Small files validate before publication and keep the last good bytes on rejection.
  const auto root = testTempRoot() / "inventatory-atomic-auxiliary-test";
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  assert(!cleanupError);
  assert(filesystem::create_directories(root));

  const auto readBytes = [](const filesystem::path& path) {
    ifstream input(path, ios::binary);
    return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  };

  AppSettings original;
  original.dataDirectory = root / "unicode-данные-测试";
  original.printerQueue = "Queue";
  const auto settingsPath = root / "settings.conf";
  assert(saveAppSettings(settingsPath, original));
  const auto settingsBytes = readBytes(settingsPath);

  auto oversizedSettings = original;
  oversizedSettings.printerQueue.assign(1025, 'x');
  assert(!saveAppSettings(settingsPath, oversizedSettings));
  assert(readBytes(settingsPath) == settingsBytes);

  const auto replacementTarget = root / "replacement-target";
  assert(filesystem::create_directory(replacementTarget));
  assert(!saveAppSettings(replacementTarget, original));
  assert(filesystem::is_directory(replacementTarget));

  const auto quickPath = quickLabelsPath(original.dataDirectory);
  const vector<string> labels = {"5V", "GND"};
  assert(saveQuickLabels(quickPath, labels, 4));
  const auto quickBytes = readBytes(quickPath);
  auto tooManyLabels = labels;
  tooManyLabels.resize(kQuickLabelPresetLimit + 1, "extra");
  assert(!saveQuickLabels(quickPath, tooManyLabels, 4));
  assert(readBytes(quickPath) == quickBytes);
  assert(!saveQuickLabels(quickPath, {string(kQuickLabelPresetTextLimit + 1, 'x')}, 4));
  assert(readBytes(quickPath) == quickBytes);

  const auto malformedQuickPath = root / "malformed-quick-labels.conf";
  {
    ofstream malformed(malformedQuickPath, ios::binary | ios::trunc);
    malformed << "quick_label=\"unterminated\n";
  }
  vector<string> preservedLabels = labels;
  uint32_t preservedRevision = 4;
  assert(!loadQuickLabels(malformedQuickPath, preservedLabels, preservedRevision));
  assert(preservedLabels == labels);
  assert(preservedRevision == 4);
  {
    ofstream oversized(malformedQuickPath, ios::binary | ios::trunc);
    oversized << string(16U * 1024U + 1U, 'x');
  }
  assert(!loadQuickLabels(malformedQuickPath, preservedLabels, preservedRevision));

  const auto activityPath = root / "activity.tsv";
  const vector<ActivityEntry> activities = {{123, "scan", "unicode-данные-测试"}};
  assert(saveActivities(activityPath, activities));
  const auto activityBytes = readBytes(activityPath);
  assert(!saveActivities(activityPath, {{123, "bad\nkind", "message"}}));
  assert(readBytes(activityPath) == activityBytes);
  const auto activityReplacementTarget = root / "activity-replacement-target";
  assert(filesystem::create_directory(activityReplacementTarget));
  assert(!saveActivities(activityReplacementTarget, activities));
  assert(filesystem::is_directory(activityReplacementTarget));

  AppSettings loadedSettings;
  assert(loadAppSettings(settingsPath, loadedSettings));
  assert(loadedSettings.dataDirectory == original.dataDirectory);
  vector<string> loadedLabels;
  uint32_t loadedRevision = 1;
  assert(loadQuickLabels(quickPath, loadedLabels, loadedRevision));
  assert(loadedLabels == labels);
  assert(loadedRevision == 4);
  vector<ActivityEntry> loadedActivities;
  assert(loadActivities(activityPath, loadedActivities));
  assert(loadedActivities.size() == activities.size());
  assert(loadedActivities[0].timestamp == activities[0].timestamp);
  assert(loadedActivities[0].kind == activities[0].kind);
  {
    ofstream trailingActivity(activityPath, ios::binary | ios::trunc);
    trailingActivity << "123 \"scan\" \"valid prefix\" trailing-garbage\n";
  }
  loadedActivities.clear();
  assert(!loadActivities(activityPath, loadedActivities));
  assert(saveActivities(activityPath, activities));
  assert(loadActivities(activityPath, loadedActivities));
  assert(loadedActivities[0].message == activities[0].message);
  {
    ofstream malformed(activityPath, ios::binary | ios::trunc);
    malformed << "123 \"scan\" \"unterminated\n";
  }
  const vector<ActivityEntry> preservedActivities = loadedActivities;
  assert(!loadActivities(activityPath, loadedActivities));
  assert(loadedActivities.size() == preservedActivities.size());
  assert(loadedActivities[0].message == preservedActivities[0].message);

  // Doubled quotes can push a valid message past the loader's line limit, so save cuts it.
  {
    const string quotes(64U * 1024U, '"');
    string multibyte;
    while (multibyte.size() < 64U * 1024U - 4U) multibyte += "\xC5\x82\"";
    const vector<ActivityEntry> oversized = {{1, "import", quotes}, {2, "import", multibyte}, {3, "scan", "short"}};
    assert(saveActivities(activityPath, oversized));
    vector<ActivityEntry> reloaded;
    assert(loadActivities(activityPath, reloaded));
    assert(reloaded.size() == 3);
    assert(reloaded[0].message.size() < quotes.size() && reloaded[0].message.size() > 1024U);
    assert(reloaded[0].message.substr(reloaded[0].message.size() - 3) == "...");
    assert(reloaded[1].message.size() < multibyte.size());
    assert(reloaded[1].message.substr(reloaded[1].message.size() - 3) == "...");
    // The cut never leaves half a two-byte character in front of the marker.
    const auto body = reloaded[1].message.substr(0, reloaded[1].message.size() - 3);
    assert(!body.empty());
    assert(body.back() == '"' || body.substr(body.size() - 2) == "\xC5\x82");
    assert(reloaded[2].message == "short");
  }

  filesystem::remove_all(root, cleanupError);
  assert(!cleanupError);
}

void testBackgroundStartupLauncherPath() {
  const auto executablePath = L"C:\\Program Files\\Inventatory\\inventatory.exe";
  const auto launcherPath = buildBackgroundStartupLauncherPath(executablePath);
  assert(launcherPath == L"C:\\Program Files\\Inventatory\\inventatory-background.exe");
  assert(buildBackgroundStartupCommand(launcherPath) ==
         L"\"C:\\Program Files\\Inventatory\\inventatory-background.exe\" --background");
  assert(buildDesktopShortcutPath(L"C:\\Users\\user\\Desktop") ==
         L"C:\\Users\\user\\Desktop\\Inventatory.lnk");
  assert(buildDesktopShortcutPath(L"C:\\Users\\user\\Desktop\\") ==
         L"C:\\Users\\user\\Desktop\\Inventatory.lnk");
}

#ifndef _WIN32
void testLinuxDesktopShortcuts() {
  const auto tempDir = testTempRoot() / ("inventatory-shortcut-test-" + to_string(getpid()));
  const auto testData = tempDir / "data";
  const auto testConfig = tempDir / "config";
  const auto testDesktop = tempDir / "desktop";
  filesystem::create_directories(testData);
  filesystem::create_directories(testConfig);
  filesystem::create_directories(testDesktop);

  const ScopedEnvironment dataHome("XDG_DATA_HOME", testData.string());
  const ScopedEnvironment configHome("XDG_CONFIG_HOME", testConfig.string());
  const ScopedEnvironment desktopDirectory("XDG_DESKTOP_DIR", testDesktop.string());

  string shortcutError;
  assert(createDesktopShortcut(shortcutError));
  assert(shortcutError.empty());

  const auto launcher = testData / "applications" / "inventatory.desktop";
  assert(filesystem::is_regular_file(launcher));
  ifstream launcherStream(launcher);
  const string launcherContent((istreambuf_iterator<char>(launcherStream)), istreambuf_iterator<char>());
  assert(launcherContent.find("Icon=inventatory") != string::npos);
  assert(launcherContent.find("Terminal=false") != string::npos);
  assert(launcherContent.find("StartupWMClass=inventatory") != string::npos);
  assert(launcherContent.find("[Desktop Entry]") != string::npos);

  // A second launch must not replace the launcher or icons: Plasma would revert the taskbar icon.
  const auto iconPath = testData / "icons" / "hicolor" / "48x48" / "apps" / "inventatory.png";
  struct stat launcherBefore{}, iconBefore{}, desktopBefore{};
  const auto desktopLauncherPath = testDesktop / "inventatory.desktop";
  assert(stat(launcher.c_str(), &launcherBefore) == 0);
  assert(stat(iconPath.c_str(), &iconBefore) == 0);
  assert(stat(desktopLauncherPath.c_str(), &desktopBefore) == 0);
  assert(createDesktopShortcut(shortcutError));
  struct stat launcherAfter{}, iconAfter{}, desktopAfter{};
  assert(stat(launcher.c_str(), &launcherAfter) == 0);
  assert(stat(iconPath.c_str(), &iconAfter) == 0);
  assert(stat(desktopLauncherPath.c_str(), &desktopAfter) == 0);
  assert(launcherAfter.st_ino == launcherBefore.st_ino);
  assert(iconAfter.st_ino == iconBefore.st_ino);
  assert(desktopAfter.st_ino == desktopBefore.st_ino);
  {
    ofstream stale(launcher, ios::trunc);
    stale << "[Desktop Entry]\nName=stale\n";
  }
  assert(createDesktopShortcut(shortcutError));
  ifstream repaired(launcher);
  const string repairedContent((istreambuf_iterator<char>(repaired)), istreambuf_iterator<char>());
  assert(repairedContent.find("Icon=inventatory") != string::npos);

  char* testArgv[] = {const_cast<char*>("inventatory"), nullptr};
  if (isatty(STDIN_FILENO) != 0) {
    assert(ensureTerminalAttached(1, testArgv));
  }

  const auto konsoleArgs = buildTerminalCandidateArgs("konsole", "/usr/bin/inventatory", {"--debug"});
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "--separate") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "--hide-menubar") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "--hide-tabbar") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "--hide-toolbars") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "--desktopfile") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "-qwindowicon") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "Icon=inventatory") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "LocalTabTitleFormat=%w") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "ScrollBarPosition=2") != konsoleArgs.end());
  assert(find(konsoleArgs.begin(), konsoleArgs.end(), "--debug") != konsoleArgs.end());

  const auto gnomeArgs = buildTerminalCandidateArgs("gnome-terminal", "/usr/bin/inventatory");
  assert(find(gnomeArgs.begin(), gnomeArgs.end(), "--hide-menubar") != gnomeArgs.end());
  assert(find(gnomeArgs.begin(), gnomeArgs.end(), "--class=inventatory") != gnomeArgs.end());

  const auto ptyxisArgs = buildTerminalCandidateArgs("ptyxis", "/usr/bin/inventatory");
  assert(find(ptyxisArgs.begin(), ptyxisArgs.end(), "--standalone") != ptyxisArgs.end());
  assert(find(ptyxisArgs.begin(), ptyxisArgs.end(), "--app-id=inventatory") != ptyxisArgs.end());

  const auto xtermArgs = buildTerminalCandidateArgs("xterm", "/usr/bin/inventatory");
  assert(find(xtermArgs.begin(), xtermArgs.end(), "+sb") != xtermArgs.end());
  assert(find(xtermArgs.begin(), xtermArgs.end(), "-class") != xtermArgs.end());

  const auto desktopLauncher = testDesktop / "inventatory.desktop";
  assert(filesystem::is_regular_file(desktopLauncher));

  const vector<int> expectedSizes = {16, 24, 32, 48, 64, 128, 256, 512};
  for (int size : expectedSizes) {
    const auto iconPath = testData / "icons" / "hicolor" / (to_string(size) + "x" + to_string(size)) / "apps" / "inventatory.png";
    assert(filesystem::is_regular_file(iconPath));
    ifstream iconStream(iconPath, ios::binary);
    char header[8] = {};
    iconStream.read(header, 8);
    assert(memcmp(header, "\x89PNG\r\n\x1a\n", 8) == 0);
  }

  error_code cleanupEc;
  filesystem::remove_all(tempDir, cleanupEc);
}

#endif
void testApplicationIconAsset() {
  // Resolved from the source tree, since CTest runs from the build directory.
#ifdef Inventatory_TEST_SOURCE_DIR
  const auto icoPath = filesystem::path(Inventatory_TEST_SOURCE_DIR) / "branding" / "icons" / "inventatory.ico";
#else
  const auto icoPath = filesystem::path("branding") / "icons" / "inventatory.ico";
#endif
  // The icon is part of the source tree, so a missing file is a failure, not a skip.
  assert(filesystem::is_regular_file(icoPath));
  {
    ifstream icoStream(icoPath, ios::binary);
    uint16_t reserved = 0, type = 0, count = 0;
    icoStream.read(reinterpret_cast<char*>(&reserved), 2);
    icoStream.read(reinterpret_cast<char*>(&type), 2);
    icoStream.read(reinterpret_cast<char*>(&count), 2);
    assert(reserved == 0 && type == 1 && count == 7);
    for (int i = 0; i < count; ++i) {
      icoStream.seekg(6 + i * 16);
      uint8_t w = 0, h = 0, colors = 0, res = 0;
      uint16_t planes = 0, bpp = 0;
      uint32_t bytesInRes = 0, imageOffset = 0;
      icoStream.read(reinterpret_cast<char*>(&w), 1);
      icoStream.read(reinterpret_cast<char*>(&h), 1);
      icoStream.read(reinterpret_cast<char*>(&colors), 1);
      icoStream.read(reinterpret_cast<char*>(&res), 1);
      icoStream.read(reinterpret_cast<char*>(&planes), 2);
      icoStream.read(reinterpret_cast<char*>(&bpp), 2);
      icoStream.read(reinterpret_cast<char*>(&bytesInRes), 4);
      icoStream.read(reinterpret_cast<char*>(&imageOffset), 4);
      assert(bpp == 32);
      icoStream.seekg(imageOffset);
      if (w == 0 && h == 0) {
        char magic[4] = {};
        icoStream.read(magic, 4);
        assert(memcmp(magic, "\x89PNG", 4) == 0);
      } else {
        uint32_t biSize = 0;
        int32_t biWidth = 0, biHeight = 0;
        uint16_t biPlanes = 0, biBitCount = 0;
        uint32_t biCompression = 0;
        icoStream.read(reinterpret_cast<char*>(&biSize), 4);
        icoStream.read(reinterpret_cast<char*>(&biWidth), 4);
        icoStream.read(reinterpret_cast<char*>(&biHeight), 4);
        icoStream.read(reinterpret_cast<char*>(&biPlanes), 2);
        icoStream.read(reinterpret_cast<char*>(&biBitCount), 2);
        icoStream.read(reinterpret_cast<char*>(&biCompression), 4);
        assert(biSize == 40);
        assert(biWidth == w);
        assert(biHeight == h * 2);
        assert(biPlanes == 1);
        assert(biBitCount == 32);
        assert(biCompression == 0);
      }
    }
  }
}

void testUnsupportedSettingsSchemaIsRejected() {
  const auto path = testTempRoot() / "inventatory-unsupported-settings-test.conf";
  ofstream unsupported(path, ios::trunc);
  unsupported << "schema_version=0\n";
  unsupported.close();
  AppSettings loaded;
  assert(!loadAppSettings(path, loaded));
  ifstream preserved(path);
  const string preservedText((istreambuf_iterator<char>(preserved)), istreambuf_iterator<char>());
  assert(preservedText.find("schema_version=0") != string::npos);
  preserved.close();
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testLegacySettingsAppearanceFallback() {
  const auto path = testTempRoot() / "inventatory-legacy-settings-test.conf";
  ofstream legacy(path, ios::trunc);
  legacy << "schema_version=1\n";
  legacy << "data_directory=\"legacy\"\n";
  legacy << "appearance_canvas_bg=#1234G7\n";
  legacy << "tolerance_capacitance=0.02\n";
  legacy.close();
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  // The malformed colour falls back to the default, so the file holds the Light palette and becomes Light.
  assert(loaded.appearance.theme == AppearanceTheme::Light);
  assert(loaded.appearance.colors == kLightAppearancePalette);
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testLegacyWarningDangerColorsUpgradeToCurrentDefaults() {
  AppearanceSettings appearance;
  const auto at = [&](AppearanceColorRole role) -> uint32_t& { return appearance.colors[static_cast<size_t>(role)]; };
  const auto current = [&](AppearanceColorRole role) { return kSlateAppearancePalette[static_cast<size_t>(role)]; };
  // Old Slate values upgrade to the last Slate value, but a colour the user customised (DangerBg) is kept.
  at(AppearanceColorRole::WarningText) = 0xD8B56B;
  at(AppearanceColorRole::DangerText) = 0xE08C83;
  at(AppearanceColorRole::WarningBg) = 0x3A3327;
  at(AppearanceColorRole::DangerBg) = 0x112233;
  at(AppearanceColorRole::DangerFlashBg) = 0x70403B;
  assert(upgradeLegacyAppearanceDefaults(appearance));
  assert(at(AppearanceColorRole::WarningText) == current(AppearanceColorRole::WarningText));
  assert(at(AppearanceColorRole::DangerText) == current(AppearanceColorRole::DangerText));
  assert(at(AppearanceColorRole::WarningBg) == current(AppearanceColorRole::WarningBg));
  assert(at(AppearanceColorRole::DangerFlashBg) == current(AppearanceColorRole::DangerFlashBg));
  assert(at(AppearanceColorRole::DangerBg) == 0x112233);
  assert(!upgradeLegacyAppearanceDefaults(appearance));

  // Earlier palettes upgrade too; a customised colour is never touched.
  AppearanceSettings apricot;
  const auto role = [&](AppearanceColorRole r) -> uint32_t& { return apricot.colors[static_cast<size_t>(r)]; };
  role(AppearanceColorRole::PrimaryText) = 0xF1EEE5;
  role(AppearanceColorRole::SecondaryText) = 0xCAD0CA;
  role(AppearanceColorRole::Success) = 0xA5C9A5;
  role(AppearanceColorRole::WarningText) = 0xE5A77C;
  role(AppearanceColorRole::DangerText) = 0xE4707C;
  role(AppearanceColorRole::WarningBg) = 0x3B2F28;
  role(AppearanceColorRole::DangerBg) = 0x43262B;
  role(AppearanceColorRole::DangerFlashBg) = 0x123456;
  assert(upgradeLegacyAppearanceDefaults(apricot));
  for (const auto r : {AppearanceColorRole::PrimaryText, AppearanceColorRole::SecondaryText, AppearanceColorRole::Success,
                       AppearanceColorRole::WarningText, AppearanceColorRole::DangerText, AppearanceColorRole::WarningBg,
                       AppearanceColorRole::DangerBg}) {
    assert(role(r) == current(r));
  }
  assert(role(AppearanceColorRole::DangerFlashBg) == 0x123456);
  assert(!upgradeLegacyAppearanceDefaults(apricot));

  // A file from before themes: no theme line. An old Slate palette becomes Dark, custom colours stay Custom.
  const auto path = testTempRoot() / "inventatory-legacy-palette-settings-test.conf";
  const auto saveWithoutTheme = [&](const AppearancePalette& colors) {
    AppSettings settings;
    settings.dataDirectory = "legacy-palette";
    settings.appearance.theme = AppearanceTheme::Custom;
    settings.appearance.colors = colors;
    assert(saveAppSettings(path, settings));
    ifstream in(path);
    string line, kept;
    while (getline(in, line)) {
      if (line.rfind("theme=", 0) != 0) kept += line + "\n";
    }
    in.close();
    ofstream out(path, ios::trunc);
    out << kept;
  };
  auto slate = kSlateAppearancePalette;
  slate[static_cast<size_t>(AppearanceColorRole::WarningText)] = 0xD8B56B;
  saveWithoutTheme(slate);
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(loaded.appearance.theme == AppearanceTheme::Dark);
  assert(loaded.appearance.colors == kDarkAppearancePalette);

  auto custom = kSlateAppearancePalette;
  custom[static_cast<size_t>(AppearanceColorRole::CanvasBg)] = 0x101820;
  saveWithoutTheme(custom);
  assert(loadAppSettings(path, loaded));
  assert(loaded.appearance.theme == AppearanceTheme::Custom);
  assert(loaded.appearance.colors == custom);

  // A built-in theme always loads its current palette, whatever colours the file holds.
  AppSettings dark;
  dark.dataDirectory = "legacy-palette";
  selectAppearanceTheme(dark.appearance, AppearanceTheme::Dark);
  dark.appearance.colors[0] = 0x000000;
  assert(saveAppSettings(path, dark));
  assert(loadAppSettings(path, loaded));
  assert(loaded.appearance.theme == AppearanceTheme::Dark);
  assert(loaded.appearance.colors == kDarkAppearancePalette);

  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testInvalidLowStockThresholdIsRejected() {
  const auto path = testTempRoot() / "inventatory-invalid-threshold-settings-test.conf";
  ofstream invalid(path, ios::trunc);
  invalid << "schema_version=1\n";
  invalid << "low_stock_threshold=0\n";
  invalid.close();
  AppSettings loaded;
  assert(!loadAppSettings(path, loaded));
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testDigiKeySettingsFieldLimits() {
  // Editor and validator share these limits, so any value accepted on screen saves.
  const auto path = testTempRoot() / "inventatory-digikey-field-limits-test.conf";
  AppSettings limits;
  limits.digiKeyClientId = string(kMaxDigiKeyFieldBytes, 'c');
  limits.digiKeyAccountId = string(kMaxDigiKeyFieldBytes, 'a');
  limits.digiKeySite = string(kMaxDigiKeyLocaleFieldBytes, 's');
  limits.digiKeyLanguage = string(kMaxDigiKeyLocaleFieldBytes, 'l');
  limits.digiKeyCurrency = string(kMaxDigiKeyLocaleFieldBytes, 'u');
  assert(saveAppSettings(path, limits));
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(loaded.digiKeySite == limits.digiKeySite);
  assert(loaded.digiKeyCurrency == limits.digiKeyCurrency);

  // One byte over each limit must be rejected, and the last good file must stay in place.
  const auto oneOver = [&](AppSettings candidate, auto mutate) {
    mutate(candidate);
    return !saveAppSettings(path, candidate);
  };
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeyClientId.push_back('c'); }));
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeyAccountId.push_back('a'); }));
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeySite.push_back('s'); }));
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeyLanguage.push_back('l'); }));
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeyCurrency.push_back('u'); }));
  AppSettings afterRejects;
  assert(loadAppSettings(path, afterRejects));
  assert(afterRejects.digiKeySite == limits.digiKeySite);
  assert(afterRejects.digiKeyCurrency == limits.digiKeyCurrency);
  assert(afterRejects.digiKeyClientId == limits.digiKeyClientId);
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testSymbolStandardPersistence() {
  // The EU default is not written, so older releases can still read the file.
  const auto path = testTempRoot() / "inventatory-symbol-standard-settings-test.conf";
  AppSettings defaults;
  defaults.dataDirectory = "data";
  assert(saveAppSettings(path, defaults));
  {
    ifstream saved(path);
    const string text((istreambuf_iterator<char>(saved)), istreambuf_iterator<char>());
    assert(text.find("symbol_standard") == string::npos);
  }
  AppSettings loaded;
  loaded.symbolStandard = SymbolStandard::Us;
  assert(loadAppSettings(path, loaded) && loaded.symbolStandard == SymbolStandard::Eu);

  defaults.symbolStandard = SymbolStandard::Us;
  assert(saveAppSettings(path, defaults));
  string savedText;
  {
    ifstream saved(path);
    savedText.assign((istreambuf_iterator<char>(saved)), istreambuf_iterator<char>());
  }
  assert(savedText.find("symbol_standard=\"us\"\n") != string::npos);
  AppSettings reloaded;
  assert(loadAppSettings(path, reloaded) && reloaded.symbolStandard == SymbolStandard::Us);

  // An unknown value and a repeated key both invalidate the file rather than silently falling back.
  const auto writeWith = [&](const string& extra) {
    ofstream out(path, ios::trunc);
    out << savedText.substr(0, savedText.find("symbol_standard=")) << extra;
  };
  writeWith("symbol_standard=\"iso\"\n");
  assert(!loadAppSettings(path, reloaded));
  writeWith("symbol_standard=\"us\"\nsymbol_standard=\"eu\"\n");
  assert(!loadAppSettings(path, reloaded));
  writeWith("symbol_standard=us\n");
  assert(!loadAppSettings(path, reloaded));
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testUpdatePreviewPresentation() {
  const auto previewHints = updatePreviewControlHints();
  assert(string(previewHints.title) == "Inventatory Update Available");
  assert(updatePreviewVersionLine("0.1.0", "v0.2.0-rc.2") == "0.1.0 -> v0.2.0-rc.2");
  assert(string(previewHints.releaseNotesHeading) == "Release notes");
  assert(string(previewHints.start) == "Enter");
  assert(string(previewHints.cancel) == "Esc");
  assert(string(previewHints.readNotes) == "Up/Down read notes");
  assert(updatePreviewStartsOnKey(KeyEvent{KeyType::Enter, '\0', ""}));
  assert(!updatePreviewStartsOnKey(KeyEvent{KeyType::Character, 's', ""}));
  assert(!updatePreviewStartsOnKey(KeyEvent{KeyType::Character, 'S', ""}));

  assert(cleanMarkdownInline("[PR #12](https://github.com/pull/12)") == "PR #12");
  assert(cleanMarkdownInline("**Notice:** See [`readme`](https://example.com)") == "Notice: See readme");

  const auto emptyNotes = formatUpdateNotes("", 50);
  assert(emptyNotes.size() == 1);
  assert(emptyNotes[0].kind == UpdateNoteLineKind::Paragraph);
  assert(emptyNotes[0].text == "No release notes were provided for this release.");

  const string sampleMarkdown =
      "### Highlights\n"
      "- Added brand new application icon.\n"
      "- Refined rack labels to make barcode scanning much easier on long shelves.\n"
      "\n"
      "### Fixes\n"
      "- Resolved [`locale bug`](https://github.com/issues/1) on Linux.";

  const auto formatted = formatUpdateNotes(sampleMarkdown, 45);
  assert(!formatted.empty());
  assert(formatted[0].kind == UpdateNoteLineKind::Heading);
  assert(formatted[0].text == "Highlights");
  assert(formatted[1].kind == UpdateNoteLineKind::BulletStart);
  assert(formatted[1].text == "Added brand new application icon.");
  // Long bullet should have wrapped into BulletStart followed by BulletContinuation
  assert(formatted[2].kind == UpdateNoteLineKind::BulletStart);
  assert(formatted[3].kind == UpdateNoteLineKind::BulletContinuation);
  // Followed by empty spacer line
  size_t fixesHeadingIndex = 0;
  for (size_t i = 0; i < formatted.size(); ++i) {
    if (formatted[i].kind == UpdateNoteLineKind::Heading && formatted[i].text == "Fixes") {
      fixesHeadingIndex = i;
      break;
    }
  }
  assert(fixesHeadingIndex > 0);
  assert(formatted[fixesHeadingIndex - 1].kind == UpdateNoteLineKind::Empty);
  assert(formatted[fixesHeadingIndex + 1].kind == UpdateNoteLineKind::BulletStart);
  assert(formatted[fixesHeadingIndex + 1].text == "Resolved locale bug on Linux.");

  // Empty notes width remains within the minimum and available bounds.
  const auto emptyWidth = updateNotesPanelWidth(emptyNotes, 80);
  assert(emptyWidth >= 56);
  assert(emptyWidth <= 80);

  // Formatted notes width is consistent and bounded.
  const auto fullWidth = updateNotesPanelWidth(formatted, 60);
  assert(fullWidth >= 56);
  assert(fullWidth <= 60);

  // Line width helper measures according to kind indents.
  assert(updateNotesLineWidth(formatted[fixesHeadingIndex - 1]) == 0);
  assert(updateNotesLineWidth(formatted[0]) == 2 + static_cast<int>(displayWidth("Highlights")) + 2);
  assert(updateNotesLineWidth(formatted[1]) == 4 + static_cast<int>(displayWidth("Added brand new application icon.")) + 2);

  // Panel width is stable across repeated calls.
  const auto scroll0 = updateNotesPanelWidth(formatted, 60);
  const auto scroll5 = updateNotesPanelWidth(formatted, 60);
  assert(scroll0 == scroll5);
}

void testUtf8TextInputEditing() {
  // Typed characters keep their UTF-8 sequence, and Backspace removes whole characters.
  string buffer;
  appendKeyText(buffer, KeyEvent{KeyType::Character, 'a', ""});
  appendKeyText(buffer, KeyEvent{KeyType::Character, '\0', "\xC5\x82"});      // ł
  appendKeyText(buffer, KeyEvent{KeyType::Character, '\0', "\xC2\xB5"});      // µ
  appendKeyText(buffer, KeyEvent{KeyType::Character, '\0', "\xE2\x84\xA6"});  // Ω
  assert(buffer == "a\xC5\x82\xC2\xB5\xE2\x84\xA6");
  eraseLastCharacter(buffer);
  assert(buffer == "a\xC5\x82\xC2\xB5");
  eraseLastCharacter(buffer);
  eraseLastCharacter(buffer);
  assert(buffer == "a");
  eraseLastCharacter(buffer);
  assert(buffer.empty());
  eraseLastCharacter(buffer);
  assert(buffer.empty());
  appendKeyText(buffer, KeyEvent{KeyType::Character, '\0', ""});
  assert(buffer.empty());
}

void testCupsQueueLineParsing() {
  // CUPS lpstat -p lines (parsed under LC_ALL=C): a disabled queue must not be ready.
  const auto idle = parseCupsQueueLine("printer Zebra is idle.  enabled since Tue 05 Oct 2026 10:00:00");
  assert(idle.has_value());
  assert(idle->name == "Zebra");
  assert(idle->ready);
  assert(idle->status.rfind("idle.", 0) == 0);

  const auto printing = parseCupsQueueLine("printer Zebra now printing Zebra-12.  enabled since Tue 05 Oct 2026 10:00:00");
  assert(printing.has_value());
  assert(printing->name == "Zebra");
  assert(printing->ready);

  const auto disabled = parseCupsQueueLine("printer Zebra disabled since Tue 05 Oct 2026 10:00:00 -");
  assert(disabled.has_value());
  assert(disabled->name == "Zebra");
  assert(!disabled->ready);

  assert(!parseCupsQueueLine("system default destination: Zebra").has_value());
  assert(!parseCupsQueueLine("\treason unknown").has_value());
  assert(!parseCupsQueueLine("").has_value());
  assert(!parseCupsQueueLine("printer ").has_value());
  assert(!parseCupsQueueLine("printer Zebra").has_value());
}

void testParameterLabelMatchingIgnoresNonAscii() {
  // A parameter name without ASCII letters/digits must not match every lookup.
  assert(!parameterLabelMatches("\xE7\x94\xB5\xE5\xAE\xB9", "Package"));  // CJK name
  assert(!parameterLabelMatches("Package", "\xE7\x94\xB5\xE5\xAE\xB9"));
  assert(!parameterLabelMatches("", "Package"));
  assert(parameterLabelMatches("Package / Case", "Package"));
  assert(parameterLabelMatches("Capacitance", "capacitance"));
}

void testVersionComparison() {
  assert(isVersionNewer("v0.1.1", "0.1.0"));
  assert(isVersionNewer("0.1.1", "0.1.0"));
  assert(isVersionNewer("v1.2.3.1", "1.2.3"));
  assert(!isVersionNewer("0.1.0", "0.1.0"));
  assert(!isVersionNewer("preview", "0.1.0"));
  assert(isUpdateCheckDue(true, 0, 100));
  assert(!isUpdateCheckDue(false, 0, 100));
  assert(!isUpdateCheckDue(true, 100, 100 + 60));
  assert(isUpdateCheckDue(true, 100, 100 + 24 * 60 * 60));
  // A stored time in the future (a clock that was once ahead) must not postpone checks.
  assert(isUpdateCheckDue(true, 100 + 30 * 24 * 60 * 60, 100));
  assert(!isUpdateCheckDue(false, 100 + 30 * 24 * 60 * 60, 100));
  assert(updateEtaSeconds(50, 100, 10.0) == 5.0);
  assert(updateEtaSeconds(100, 100, 10.0) == 0.0);
  assert(updateEtaSeconds(0, 0, 10.0) == 0.0);
}

void testReleaseMetadataParsing() {
  const string releaseJson = currentPlatformReleaseFixture(
      R"({
          "tag_name": "v1.2.3",
          "html_url": "https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.3",
          "body": "Fixes\n\u2605 safer updates",
          "assets": [
            {"name": "Inventatory-win-x64.zip"},
            {"name": "SHA256SUMS.txt"},
            {"name": "Install-Inventatory.ps1"}
          ]
        })");
  const auto metadata = parseReleaseMetadata(releaseJson, "1.2.0", "Kwiatens/Inventatory-Software");
  assert(metadata.completed);
  assert(metadata.updateAvailable);
  assert(metadata.latestVersion == "v1.2.3");
  assert(metadata.releaseNotes == "Fixes\n\xE2\x98\x85 safer updates");

  const auto prereleaseMetadata = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"([{"tag_name":"v1.2.4-rc.1","html_url":"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.4-rc.1","body":"candidate","assets":[{"name":"Inventatory-win-x64.zip"},{"name":"SHA256SUMS.txt"},{"name":"Install-Inventatory.ps1"}]}])"),
      "1.2.3", "Kwiatens/Inventatory-Software");
  assert(prereleaseMetadata.completed);
  assert(prereleaseMetadata.updateAvailable);
  assert(prereleaseMetadata.latestVersion == "v1.2.4-rc.1");
  const auto nestedUrlMetadata = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"({"tag_name":"v1.2.5","html_url":"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.5","body":"notes","author":{"html_url":"https://github.com/example"},"assets":[{"name":"Inventatory-win-x64.zip","uploader":{"html_url":"https://github.com/example"}},{"name":"SHA256SUMS.txt"},{"name":"Install-Inventatory.ps1"}]})"),
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(nestedUrlMetadata.completed);
  assert(nestedUrlMetadata.updateAvailable);
  assert(nestedUrlMetadata.latestVersion == "v1.2.5");
  const auto emptyOptionalChannel = parseReleaseMetadata(
      "[]", "0.1.0", "Kwiatens/Inventatory-Firmware", false);
  assert(emptyOptionalChannel.completed);
  assert(!emptyOptionalChannel.updateAvailable);
  assert(emptyOptionalChannel.latestVersion.empty());
  assert(isVersionNewer("v1.2.0-rc.2", "v1.2.0-rc.1"));
  assert(isVersionNewer("v1.2.0", "v1.2.0-rc.1"));
  assert(!isVersionNewer("v1.2.0-rc.1", "v1.2.0"));

  const auto missingAsset = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"({"tag_name":"v1.2.3","html_url":"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.3","body":"notes","assets":[{"name":"Inventatory-win-x64.zip"},{"name":"SHA256SUMS.txt"}]})"),
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!missingAsset.completed);
  const auto invalidTag = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"({"tag_name":"release","html_url":"https://github.com/Kwiatens/Inventatory-Software/releases/tag/release","body":"notes","assets":[{"name":"Inventatory-win-x64.zip"},{"name":"SHA256SUMS.txt"},{"name":"Install-Inventatory.ps1"}]})"),
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!invalidTag.completed);
  const auto invalidUrl = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          R"({"tag_name":"v1.2.3","html_url":"https://example.com/release","body":"notes","assets":[{"name":"Inventatory-win-x64.zip"},{"name":"SHA256SUMS.txt"},{"name":"Install-Inventatory.ps1"}]})"),
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!invalidUrl.completed);
  string oversizedNotes(64U * 1024U + 1U, 'x');
  const auto oversized = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          "{\"tag_name\":\"v1.2.3\",\"html_url\":\"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.3\",\"body\":\"" +
          oversizedNotes +
          "\",\"assets\":[{\"name\":\"Inventatory-win-x64.zip\"},{\"name\":\"SHA256SUMS.txt\"},{\"name\":\"Install-Inventatory.ps1\"}]}") ,
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!oversized.completed);
  const auto malformedNotes = parseReleaseMetadata(
      currentPlatformReleaseFixture(
          "{\"tag_name\":\"v1.2.3\",\"html_url\":\"https://github.com/Kwiatens/Inventatory-Software/releases/tag/v1.2.3\",\"body\":\"bad\nnotes\",\"assets\":[{\"name\":\"Inventatory-win-x64.zip\"},{\"name\":\"SHA256SUMS.txt\"},{\"name\":\"Install-Inventatory.ps1\"}]}") ,
      "1.2.0", "Kwiatens/Inventatory-Software");
  assert(!malformedNotes.completed);

  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v1.2.3", kTestApplicationArchive) ==
         string("https://github.com/Kwiatens/Inventatory-Software/releases/download/v1.2.3/") + kTestApplicationArchive);
  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v1.2.3-rc.1", kTestApplicationArchive) ==
         string("https://github.com/Kwiatens/Inventatory-Software/releases/download/v1.2.3-rc.1/") + kTestApplicationArchive);
  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v0.2.0-rc.2", kTestApplicationArchive) ==
         string("https://github.com/Kwiatens/Inventatory-Software/releases/download/v0.2.0-rc.2/") + kTestApplicationArchive);
  assert(buildReleaseAssetUrl("Kwiatens/Inventatory-Software", "v1.2", kTestApplicationArchive).empty());
  assert(buildReleaseAssetUrl("evil/repo/extra", "v1.2.3", kTestApplicationArchive).empty());

  string downloadError;
  assert(!downloadReleaseAsset(string("https://example.invalid/") + kTestApplicationArchive,
                               testTempRoot() / "inventatory-update-url-test.zip", {}, downloadError));
  assert(downloadError == "The update asset URL is not an approved GitHub download");

  const string archiveHash(64U, 'a');
  const string installerHash(64U, 'b');
  string expectedChecksum = string(archiveHash + "  ") + kTestApplicationArchive + "\n" + installerHash + " *" +
                            kTestApplicationInstaller + "\n";
  string parsedHash;
  assert(parseSha256Checksum(expectedChecksum, kTestApplicationArchive, parsedHash));
  assert(parsedHash == archiveHash);
  assert(parseSha256Checksum(expectedChecksum, kTestApplicationInstaller, parsedHash));
  assert(parsedHash == installerHash);
  assert(!parseSha256Checksum(expectedChecksum, kTestApplicationChecksums, parsedHash));
  assert(!parseSha256Checksum(string(archiveHash + "  ") + kTestApplicationArchive + "\n" + archiveHash + "  " +
                              kTestApplicationArchive + "\n", kTestApplicationArchive, parsedHash));

  const auto hashPath = testTempRoot() / "inventatory-update-hash-test.txt";
  ofstream hashFile(hashPath, ios::binary | ios::trunc);
  hashFile << "abc";
  hashFile.close();
  string hashError;
  assert(verifyReleaseFileSha256(hashPath,
                                 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", hashError));
  assert(!verifyReleaseFileSha256(hashPath, string(64U, '0'), hashError));
  error_code removeError;
  filesystem::remove(hashPath, removeError);
  assert(!removeError);
}

// Trimmed KiCad grouped export: semicolons, a non-orderable REF** row, and an unescaped inch mark.
const string kicadBom =
    "\"Id\";\"Designator\";\"Footprint\";\"Quantity\";\"Designation\";\"Supplier and ref\";\n"
    "1;\"C1, C15, C16, C22, C23, C25\";\"C_0603_1608Metric\";6;\"1uF\";;;\n"
    "2;\"C2, C4\";\"C_0603_1608Metric\";2;\"100nF\";;;\n"
    "3;\"C9\";\"C_0603_1608Metric\";1;\"0.01uF\";;;\n"
    "4;\"C19, C30\";\"CP_Radial_D5.0mm_P2.50mm\";2;\"100uF\";;;\n"
    "5;\"R1\";\"R_0603_1608Metric\";1;\"10K\";;;\n"
    "6;\"REF**, REF**, REF**, REF**\";\"TestPoint_Bridge_Pitch2.0mm_Drill0.7mm\";4;"
    "\"TestPoint_Bridge_Pitch2.0mm_Drill0.7mm\";;;\n"
    "7;\"U2\";\"JST_PH_B8B-PH-K_1x08_P2.00mm_Vertical\";1;\"2.13\" ePaper\";;;\n"
    "8;\"U3\";\"ESP32-S3-WROOM-1\";1;\"ESP32-S3-WROOM-1\";;;\n";

void testCsvDelimiterSniffing() {
  assert(sniffDelimiter(kicadBom) == ';');
  assert(sniffDelimiter("Digi-Key Part Number,Quantity\n1276-1000-1-ND,25\n") == ',');
  // A quoted comma inside a semicolon file must not swing the vote.
  assert(sniffDelimiter("\"a;b\";\"2,62800\";\"c\"\n") == ';');
  assert(stripByteOrderMark("\xEF\xBB\xBFId") == "Id");
}

void testCsvInchMarkInUnquotedField() {
  // A quote in the middle of an unquoted field is an inch mark, not the start of a quoted section.
  string csvError;
  const string inchText = "Ref;Value\nR1;2.13\" ePaper\nR2;10k\n";
  assert(sniffDelimiter(inchText) == ';');
  const auto rows = parseCsv(inchText, ';', csvError);
  assert(csvError.empty());
  assert(rows.size() == 3);
  assert(rows[1][0] == "R1" && rows[1][1] == "2.13\" ePaper");
  assert(rows[2][0] == "R2" && rows[2][1] == "10k");
  // Several marks and delimiters after the quote stay in their own fields.
  const auto multi = parseCsv("a,5\" x 7\",c\nd,e,f\n", ',', csvError);
  assert(csvError.empty() && multi.size() == 2);
  assert(multi[0].size() == 3 && multi[0][1] == "5\" x 7\"" && multi[0][2] == "c");
  // Quoting at the start of a field (also after a blank) still works, with embedded delimiters.
  const auto quoted = parseCsv("x; \"a;b\";\"c\"\"d\"\n", ';', csvError);
  assert(csvError.empty() && quoted.size() == 1);
  assert(quoted[0].size() == 3 && quoted[0][1] == "a;b" && quoted[0][2] == "c\"d");
  assert(sniffDelimiter("\"a,b\";\"c,d\";e\n") == ';');
  // A multi-line quoted cell stays one line; the row after it is still its own row.
  const auto multiline = parseCsv("a,\"first\r\nsecond\nthird\",c\r\nd,e,f\r\n", ',', csvError);
  assert(csvError.empty() && multiline.size() == 2);
  assert(multiline[0].size() == 3 && multiline[0][1] == "first second third");
  assert(multiline[1][0] == "d");
}

void testCsvEncodingValidation() {
  // CSV bytes become UTF-8 text, or the import is refused: invalid bytes never reach part names.
  string utf8;
  string encodingError;
  assert(decodeCsvBytes("\xEF\xBB\xBFRef;Ilo\xC5\x9B\xC4\x87\n", utf8, encodingError));
  assert(utf8 == "Ref;Ilo\xC5\x9B\xC4\x87\n" && encodingError.empty());

  const auto utf16 = [](const string& ascii, bool littleEndian, const vector<unsigned>& extraUnits) {
    string bytes = littleEndian ? string("\xFF\xFE", 2) : string("\xFE\xFF", 2);
    const auto appendUnit = [&](unsigned unit) {
      const char high = static_cast<char>((unit >> 8U) & 0xFFU);
      const char low = static_cast<char>(unit & 0xFFU);
      if (littleEndian) {
        bytes.push_back(low);
        bytes.push_back(high);
      } else {
        bytes.push_back(high);
        bytes.push_back(low);
      }
    };
    for (const unsigned char ch : ascii) appendUnit(ch);
    for (const unsigned unit : extraUnits) appendUnit(unit);
    return bytes;
  };
  for (const bool littleEndian : {true, false}) {
    // 0xB5 is the micro sign, 0xD83D 0xDE00 a surrogate pair (U+1F600).
    const auto bytes = utf16("Ref;Value\r\nR1;10", littleEndian, {0x00B5U, 'F', 0xD83DU, 0xDE00U});
    assert(decodeCsvBytes(bytes, utf8, encodingError));
    assert(utf8 == "Ref;Value\r\nR1;10\xC2\xB5" "F\xF0\x9F\x98\x80");
  }
  // Truncated, lone-surrogate and UTF-32 input is refused with a message that says what to do.
  assert(!decodeCsvBytes(utf16("abc", true, {}) + "x", utf8, encodingError));
  assert(encodingError.find("UTF-8") != string::npos);
  assert(!decodeCsvBytes(utf16("abc", true, {0xDC00U}), utf8, encodingError));
  assert(!decodeCsvBytes(utf16("abc", false, {0xD83DU}), utf8, encodingError));
  assert(!decodeCsvBytes(string("\xFF\xFE\x00\x00x\x00\x00\x00", 8), utf8, encodingError));
  assert(encodingError.find("UTF-32") != string::npos);
  // A U+0000 unit would make an embedded NUL byte, so UTF-16 must be refused like UTF-8.
  for (const bool littleEndian : {true, false}) {
    assert(!decodeCsvBytes(utf16("R1;a", littleEndian, {0x0000U, 'b'}), utf8, encodingError));
    assert(encodingError.find("NUL") != string::npos && utf8.empty());
  }
  // Windows-1250 (0xB5 micro, 0xB3 l-stroke), overlong or truncated UTF-8, and NULs without a BOM.
  for (const string& bad : {string("Description\n10\xB5" "F\n"), string("Ilo\xB3\xE6\n"), string("a\xC0\x80" "b"),
                           string("a\xE2\x82"), string("a\xED\xA0\x80" "b"), string("a\xF5\x80\x80\x80"),
                           string("R\0e\0f\0", 6)}) {
    utf8 = "unchanged";
    assert(!decodeCsvBytes(bad, utf8, encodingError));
    assert(!encodingError.empty());
    assert(utf8 == "unchanged");
  }
  assert(isValidUtf8("zażółć gęślą jaźń \xF0\x9F\x98\x80"));
  assert(!isValidUtf8("\xC3"));
  assert(isValidUtf8("\xF4\x8F\xBF\xBF"));    // U+10FFFF, the last scalar value
  assert(!isValidUtf8("\x80"));                // stray continuation byte
  assert(!isValidUtf8("\xC0\x80"));            // overlong two-byte form
  assert(!isValidUtf8("\xE0\x80\x80"));        // overlong three-byte form
  assert(!isValidUtf8("\xED\xA0\x80"));        // surrogate
  assert(!isValidUtf8("\xF4\x90\x80\x80"));    // above U+10FFFF
  assert(!isValidUtf8("\xF8\x88\x80\x80\x80"));  // five-byte form
  assert(!isValidUtf8("\xE2\x82"));            // truncated

  // The file loaders use the same conversion.
  const auto encodingRoot = testTempRoot() / "inventatory-csv-encoding-test";
  error_code encodingCleanup;
  filesystem::remove_all(encodingRoot, encodingCleanup);
  filesystem::create_directories(encodingRoot);
  const auto writeBytes = [](const filesystem::path& path, const string& bytes) {
    ofstream output(path, ios::binary | ios::trunc);
    output.write(bytes.data(), static_cast<streamsize>(bytes.size()));
  };
  const string digiKeyHeader = "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n";
  writeBytes(encodingRoot / "cp1250.csv", digiKeyHeader + "1,100-1-ND,MPN-1,Acme,CAP CER 10\xB5" "F,2\n");
  const auto legacy = loadDigiKeyCsvFile(encodingRoot / "cp1250.csv", {});
  assert(!legacy.ok && legacy.error.find("UTF-8") != string::npos && legacy.candidates.empty());
  string digiKeyUtf16 = string("\xFF\xFE", 2);
  for (const unsigned char ch : string("Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,"
                                       "Quantity\n1,100-1-ND,MPN-1,Acme,RES 10K OHM,2\n")) {
    digiKeyUtf16.push_back(static_cast<char>(ch));
    digiKeyUtf16.push_back('\0');
  }
  writeBytes(encodingRoot / "utf16.csv", digiKeyUtf16);
  const auto converted = loadDigiKeyCsvFile(encodingRoot / "utf16.csv", {});
  assert(converted.ok && converted.candidates.size() == 1);
  assert(converted.candidates.front().item.partName == "RES 10K OHM");
  writeBytes(encodingRoot / "legacy-bom.csv", "Id;Designator;Footprint;Quantity;Designation\n1;R1;R_0603;1;10k\xB5\n");
  const auto legacyBom = loadKicadBomFile(encodingRoot / "legacy-bom.csv");
  assert(!legacyBom.ok && legacyBom.error.find("UTF-8") != string::npos);
  filesystem::remove_all(encodingRoot, encodingCleanup);
}

void testCsvFormatDetection() {
  assert(detectCsvFormat(kicadBom) == CsvFormat::KicadBom);
  assert(detectCsvFormat(
             "Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
             "1276-1000-1-ND,CL10B104KB8NNNC,Samsung,CAP CER 100NF 50V X7R 0603,25\n") ==
         CsvFormat::DigiKeyOrder);
  assert(detectCsvFormat("alpha,beta\n1,2\n") == CsvFormat::Unknown);
  assert(detectCsvFormat("") == CsvFormat::Unknown);
}

void testKicadBomQuantityAndDuplicateDesignators() {
  // Quantity 1 for two designators: plan both and ask for confirmation, as Altium and EasyEDA do.
  const auto conflict = parseKicadBomText("Reference,Value,Footprint,Quantity\nR1 R2,10k,R_0603,1\n", "q");
  assert(conflict.ok);
  assert(conflict.lines.size() == 1);
  assert(conflict.lines.front().quantityPerBoard == 2);
  assert(conflict.lines.front().quantityConflict);
  assert(conflict.warnings.size() == 1);

  // A designator on two rows would be bought twice: the file is refused.
  const auto duplicate =
      parseKicadBomText("Reference,Value,Footprint,Quantity\nR1,10k,R_0603,1\nR1,1k,R_0603,1\n", "d");
  assert(!duplicate.ok);
  assert(duplicate.error.find("R1") != string::npos);
}

void testKicadBomParsing() {
  const auto bom = parseKicadBomText(kicadBom, "Astro Arrow");
  assert(bom.ok);
  assert(bom.projectName == "Astro Arrow");
  // Seven orderable rows: the REF** test-point row is excluded.
  assert(bom.lines.size() == 7);
  assert(bom.warnings.size() == 1);
  assert(bom.lines.front().designators.size() == 6);
  assert(bom.lines.front().designators.front() == "C1");
  assert(bom.lines.front().designators.back() == "C25");
  assert(bom.lines.front().quantityPerBoard == 6);
  assert(bom.lines.front().designation == "1uF");
  assert(bom.lines.front().footprint == "C_0603_1608Metric");
  // Lenient quote recovery keeps this row from swallowing the rest of the file.
  const auto epaper = find_if(bom.lines.begin(), bom.lines.end(), [](const BomLine& line) {
    return !line.designators.empty() && line.designators.front() == "U2";
  });
  assert(epaper != bom.lines.end());
  assert(epaper->designation == "2.13\" ePaper");
  assert(epaper->quantityPerBoard == 1);

  assert(isNonOrderableDesignator("REF**", "TestPoint_Bridge"));
  assert(isNonOrderableDesignator("H1", "MountingHole_3.2mm"));
  assert(isNonOrderableDesignator("TP4", ""));
  assert(!isNonOrderableDesignator("U3", "ESP32-S3-WROOM-1"));
  assert(!isNonOrderableDesignator("HDR1", "PinHeader_1x04"));

  assert(projectNameFromPath("C:/tmp/Astro_Arrow_PCB_R1_2.1.csv") == "Astro Arrow PCB R1 2.1");

  const auto inferred = parseKicadBomText("Designator,Designation\nR1 R2,10k\n", "inferred");
  assert(inferred.ok);
  assert(inferred.lines.front().quantityPerBoard == 2);
  const auto malformed = parseKicadBomText("Designator,Designation,Quantity\nR1 R2,10k,two\n", "malformed");
  assert(!malformed.ok);
  assert(!malformed.warnings.empty());
  const auto explicitQuantity = parseKicadBomText("Designator,Designation,Quantity\nR1 R2,10k,7\n", "explicit");
  assert(explicitQuantity.ok);
  assert(explicitQuantity.lines.front().quantityPerBoard == 7);

  // A part row without a value is reported and skipped; the rest of the BOM still imports.
  const auto noValue = parseKicadBomText("Designator,Designation,Footprint\nR1,10k,R_0603\nC1 C2,,C_0603\n", "no value");
  assert(noValue.ok && noValue.lines.size() == 1U);
  assert(noValue.warnings.size() == 1U && noValue.warnings.front() == "Row 3: no value for C1,C2");
  // A non-orderable row without a value is still only a warning.
  const auto holeNoValue =
      parseKicadBomText("Designator,Designation,Footprint\nR1,10k,R_0603\nH1,,MountingHole_3.2mm\n", "hole");
  assert(holeNoValue.ok && holeNoValue.lines.size() == 1U);
  assert(holeNoValue.warnings.size() == 1U && holeNoValue.warnings.front() == "Row 3: H1 is not orderable");
  // A row with no designators is not a part and is still skipped.
  const auto blankRow = parseKicadBomText("Designator,Designation\nR1,10k\n,\n", "blank");
  assert(blankRow.ok && blankRow.lines.size() == 1U && blankRow.warnings.empty());
}

void testDroppedPathParsing() {
  assert(parseDroppedPath("/home/a/BOM.csv").value() == filesystem::path("/home/a/BOM.csv"));
  assert(parseDroppedPath("'/home/a/My BOM.csv' \n").value() == filesystem::path("/home/a/My BOM.csv"));
  assert(parseDroppedPath("\"/home/a/b.csv\"").value() == filesystem::path("/home/a/b.csv"));
  assert(parseDroppedPath("/home/a/My\\ BOM.csv ").value() == filesystem::path("/home/a/My BOM.csv"));
  assert(parseDroppedPath("file:///home/a/My%20BOM.csv\r\n").value() == filesystem::path("/home/a/My BOM.csv"));
  assert(!parseDroppedPath("BOM.csv"));
  assert(!parseDroppedPath("/"));
}

void testKicadBomAnyLanguage() {
  // A KiCad set to Polish names the columns Id;Oznaczenie;Footprint;Liczba;Oznaczenie (twice). The columns are
  // found from their cells, not their names.
  const string polish =
      "\"Id\";\"Oznaczenie\";\"Footprint\";\"Liczba\";\"Oznaczenie\";\"Dostawca i numer artykułu\";\n"
      "1;\"C1, C5, C7\";\"C_0603_1608Metric\";3;\"100nF\";;;\n"
      "2;\"J1\";\"PinHeader_1x02_P1.27mm_Vertical\";1;\"RESET\";;;\n"
      "3;\"R2, R6\";\"R_0603_1608Metric\";2;\"10k\";;;\n"
      "4;\"U1\";\"SOIC-8_5.3x5.3mm_P1.27mm\";1;\"W25Q128JVSIQ\";;;\n";
  assert(detectCsvFormat(polish) == CsvFormat::KicadBom);
  const auto bom = parseBomText(polish, "Polish");
  assert(bom.ok && bom.lines.size() == 4U);
  assert(bom.lines.front().designators.size() == 3U);
  assert(bom.lines.front().designation == "100nF");
  assert(bom.lines.front().footprint == "C_0603_1608Metric");
  assert(bom.lines.front().quantityPerBoard == 3);
  assert(bom.lines.back().designation == "W25Q128JVSIQ");

  // Columns in another order, with a datasheet link column and no quantity.
  const auto reordered = parseBomText("Wartość,Karta,Obudowa,Elementy\n"
                                      "10k,https://x/y.pdf,R_0603,\"R1 R2 R3\"\n"
                                      "1uF,https://x/z.pdf,C_0603,C4\n", "order");
  assert(reordered.ok && reordered.lines.size() == 2U);
  assert(reordered.lines.front().designation == "10k");
  assert(reordered.lines.front().quantityPerBoard == 3);

  // The real export that failed on 2026-11-23.
  const auto real = loadKicadBomFile(filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / "kicad-polish-headers.csv");
  assert(real.ok && real.lines.size() == 51U);  // JP1 is a solder jumper, not a part to buy
  assert(real.warnings.size() == 1U);
}

void testBomAnalysisHugeDescriptionAndTieBreak() {
  // An item with a megabyte of text and no value parameter must not make every BOM line re-read it.
  InventoryItem huge;
  huge.id = "huge";
  huge.partName = "Resistor 10k 0603";
  huge.notes.reserve(1024U * 1024U);
  while (huge.notes.size() < 1024U * 1024U) huge.notes += "10k ";
  huge.quantity = 5;
  InventoryItem bigger;
  bigger.id = "bigger";
  bigger.partName = "Resistor 10k 0603";
  bigger.quantity = 500;
  const vector<InventoryItem> items = {huge, bigger};
  BomLine line;
  line.designators = {"R1"};
  line.footprint = "R_0603_1608Metric";
  line.designation = "10k";
  line.quantityPerBoard = 1;
  KicadBomFile bom;
  bom.ok = true;
  bom.lines.assign(300, line);
  const auto analysis = analyzeBom(bom, items, 1, {});
  assert(analysis.matches.size() == 300);
  // Equal scores are ordered by stock, so the bigger reel comes first.
  assert(!analysis.matches.front().candidates.empty());
  assert(analysis.matches.front().candidates.front().itemId == "bigger");
}

void testElectricalValueParsing() {
  const auto value = [](const string& text, ValueKind expected) {
    ValueKind kind = ValueKind::None;
    const auto parsed = parseElectricalValue(text, kind);
    assert(parsed.has_value());
    assert(kind == expected);
    return *parsed;
  };
  const auto near = [](double lhs, double rhs) { return fabs(lhs - rhs) <= fabs(rhs) * 1e-9 + 1e-18; };

  assert(near(value("1uF", ValueKind::Capacitance), 1e-6));
  assert(near(value("100nF", ValueKind::Capacitance), 1e-7));
  assert(near(value("0.01uF", ValueKind::Capacitance), 1e-8));
  assert(near(value("330nF", ValueKind::Capacitance), 3.3e-7));
  assert(near(value("0.47uF", ValueKind::Capacitance), 4.7e-7));
  assert(near(value("22uF", ValueKind::Capacitance), 2.2e-5));
  assert(near(value("10K", ValueKind::Resistance), 1e4));
  assert(near(value("500k", ValueKind::Resistance), 5e5));
  assert(near(value("2M", ValueKind::Resistance), 2e6));
  // Under an explicit ohm unit a lowercase m is milli and only an uppercase M is mega.
  assert(near(value("10mOhm", ValueKind::Resistance), 1e-2));
  assert(near(value("0.01R", ValueKind::Resistance), 1e-2));
  assert(near(value("10 MOhms", ValueKind::Resistance), 1e7));
  assert(near(value("10MOhm", ValueKind::Resistance), 1e7));
  // The micro and ohm signs read as the ASCII units.
  assert(near(value("0.1\xC2\xB5" "F", ValueKind::Capacitance), 1e-7));
  assert(near(value("0.1\xCE\xBC" "F", ValueKind::Capacitance), 1e-7));
  assert(near(value("10k\xCE\xA9", ValueKind::Resistance), 1e4));
  assert(near(value("10m\xE2\x84\xA6", ValueKind::Resistance), 1e-2));
  assert(near(value("280R", ValueKind::Resistance), 280.0));
  assert(near(value("270 ohm", ValueKind::Resistance), 270.0));
  // Leading R is RKM notation for a sub-ohm value.
  assert(near(value("R280", ValueKind::Resistance), 0.28));
  assert(near(value("4R7", ValueKind::Resistance), 4.7));
  assert(near(value("4.7uH", ValueKind::Inductance), 4.7e-6));
  assert(near(value("32.768KHz", ValueKind::Frequency), 32768.0));

  ValueKind kind = ValueKind::None;
  assert(!parseElectricalValue("ESP32-S3-WROOM-1", kind).has_value());
  assert(!parseElectricalValue("RGBW_Strip", kind).has_value());
  assert(!parseElectricalValue("", kind).has_value());

  // Real RKM resistor notation keeps working.
  assert(near(value("4R7", ValueKind::Resistance), 4.7));
  assert(near(value("4K7", ValueKind::Resistance), 4700.0));
  assert(near(value("2M2", ValueKind::Resistance), 2.2e6));
  assert(near(value("100", ValueKind::Resistance), 100.0));
  assert(near(value("4.7mF", ValueKind::Capacitance), 4.7e-3));
  // Unitless designations, package codes and capacitor markers are not ohms.
  assert(!parseElectricalValue("M3", kind).has_value());
  assert(!parseElectricalValue("M4", kind).has_value());
  assert(!parseElectricalValue("K4", kind).has_value());
  assert(!parseElectricalValue("G1", kind).has_value());
  assert(!parseElectricalValue("U1", kind).has_value());
  assert(!parseElectricalValue("4u7", kind).has_value());
  assert(!parseElectricalValue("4n7", kind).has_value());
  assert(!parseElectricalValue("100n", kind).has_value());
  assert(!parseElectricalValue("1e3", kind).has_value());
  for (const char* chipCode : {"0402", "0603", "0805", "1206", "1210", "2010", "2512", "01005"}) {
    assert(!parseElectricalValue(chipCode, kind).has_value());
  }
  assert(near(value("4u7F", ValueKind::Capacitance), 4.7e-6));

  assert(looksLikePartNumber("ESP32-S3-WROOM-1"));
  assert(looksLikePartNumber("AP63203WU"));
  assert(!looksLikePartNumber("100nF"));
  assert(!looksLikePartNumber("10K"));
}

void testPackageFromFootprint() {
  assert(packageFromFootprint("C_0603_1608Metric") == "0603");
  assert(packageFromFootprint("R_0603_1608Metric") == "0603");
  assert(packageFromFootprint("LED_0603_1608Metric_Pad1.05x0.95mm_HandSolder") == "0603");
  assert(packageFromFootprint("Fuse_1206_3216Metric") == "1206");
  assert(packageFromFootprint("TSOT-23-6") == "TSOT-23-6");
  assert(packageFromFootprint("SOIC-8_3.9x4.9mm_P1.27mm") == "SOIC-8");
  assert(packageFromFootprint("HTSSOP-16-1EP_4.4x5mm_P0.65mm_EP3.4x5mm") == "HTSSOP-16-1EP");
  assert(packageFromFootprint("CP_Radial_D5.0mm_P2.50mm") == "Radial 5.0mm");
  assert(packageFromFootprint("JST_PH_B3B-PH-K_1x03_P2.00mm_Vertical") == "JST PH 3");
  assert(packageFromFootprint("") == "");

  assert(packageMatches("0603", "0603 (1608 Metric)"));
  assert(!packageMatches("0603", "0805"));
  assert(packageMatches("SOT-23-6", "SOT-23-6"));
  // Short tokens must not match by substring, or "TO" would swallow the world.
  assert(!packageMatches("TO", "TO-220-3"));
  assert(!packageMatches("0603", ""));
}

void testEasyEdaAndIpcPackageNames() {
  // EasyEDA and JLCPCB footprints lead with the chip code.
  assert(packageFromFootprint("R0402") == "0402");
  assert(packageFromFootprint("C0402") == "0402");
  assert(packageFromFootprint("C0402_NEW") == "0402");
  assert(packageFromFootprint("C0603") == "0603");
  // IPC-7351 names carry the metric size between the letters and an X.
  assert(packageFromFootprint("CAPC1608X90N") == "0603");
  assert(packageFromFootprint("RESC2012X70N") == "0805");
  assert(packageFromFootprint("CAPC3216X180N") == "1206");
  // Other packages keep the name KiCad and EasyEDA give them.
  assert(packageFromFootprint("SOT-23-3") == "SOT-23-3");
  assert(packageFromFootprint("LED-SMD_L3.5-W3.5-P1.10-BR") == "LED-SMD");
  assert(packageFromFootprint("CASTELLATED_PAD_2") == "CASTELLATED");

  // The EasyEDA footprint of a chip matches the same chip in stock, and not another size.
  assert(packageMatches(packageFromFootprint("R0402"), "0402 (1005 Metric)"));
  assert(packageMatches(packageFromFootprint("CAPC1608X90N"), "0603 (1608 Metric)"));
  assert(!packageMatches(packageFromFootprint("C0402"), "0603 (1608 Metric)"));
  assert(!packageMatches("0402", "0201 (0603 Metric)"));
  // Chip codes must be the same chip, not merely contain the same digits.
  assert(packageMatches("0603", "0603 (1608 Metric)"));
  assert(!packageMatches("0603", "0805 (2012 Metric)"));
}

void testMatchingPrefersValueAndPackage() {
  vector<InventoryItem> items;

  InventoryItem cap;
  cap.id = "cap-100nf-0603";
  cap.partName = "CAP CER 100NF 50V X7R 0603";
  cap.category = "Capacitors";
  cap.quantity = 340;
  cap.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0603 (1608 Metric)"}};
  items.push_back(cap);

  InventoryItem wrongPackage = cap;
  wrongPackage.id = "cap-100nf-0805";
  wrongPackage.partName = "CAP CER 100NF 50V X7R 0805";
  wrongPackage.quantity = 9000;
  wrongPackage.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0805 (2012 Metric)"}};
  items.push_back(wrongPackage);

  InventoryItem noPackage = cap;
  noPackage.id = "cap-100nf-unknown";
  noPackage.partName = "Bulk 100nF";
  noPackage.quantity = 5;
  noPackage.parameters = {{"Capacitance", "100 nF"}};
  items.push_back(noPackage);

  InventoryItem module;
  module.id = "esp32-module";
  module.partName = "IC RF TXRX+MCU MODULE";
  module.category = "Integrated Circuits";
  module.quantity = 7;
  module.sku = "ESP32-S3-WROOM-1-N16R8";
  items.push_back(module);

  InventoryItem exactModule;
  exactModule.id = "esp32-exact";
  exactModule.partName = "Espressif module";
  exactModule.category = "Integrated Circuits";
  exactModule.quantity = 1;
  exactModule.sku = "ESP32-S3-WROOM-1";
  items.push_back(exactModule);

  const auto bom = parseKicadBomText(kicadBom, "Astro Arrow");
  auto analysis = analyzeBom(bom, items, 1, {});
  assert(analysis.lines.size() == analysis.matches.size());

  const auto lineIndexOf = [&](const string& designation) {
    for (size_t index = 0; index < analysis.lines.size(); ++index) {
      if (analysis.lines[index].designation == designation) return index;
    }
    assert(false);
    return size_t{0};
  };

  // Value plus package ranks the 0603 part first; the package-less part also fits, so confirm.
  const auto capIndex = lineIndexOf("100nF");
  assert(analysis.matches[capIndex].chosenItemId() == "cap-100nf-0603");
  assert(analysis.matches[capIndex].needed == 2);
  assert(analysis.matches[capIndex].available == 340);
  assert(!analysis.matches[capIndex].confirmed);
  assert(!analysis.matches[capIndex].sufficient);
  assert(analysis.matches[capIndex].check == BomCheckReason::Ambiguous);
  // The 0805 part is rejected outright; only the 0603 and the package-less
  // fallback are offered as alternates.
  assert(analysis.matches[capIndex].candidates.size() == 2);

  // An exact SKU match outranks a substring hit on a bigger reel.
  const auto moduleIndex = lineIndexOf("ESP32-S3-WROOM-1");
  assert(analysis.matches[moduleIndex].chosenItemId() == "esp32-exact");

  // Nothing in stock is a 100uF radial, so that line is a shortage.
  const auto radialIndex = lineIndexOf("100uF");
  assert(analysis.matches[radialIndex].candidates.empty());
  assert(!analysis.matches[radialIndex].sufficient);
  assert(analysis.shortCount == 5);  // five of the seven orderable lines are not covered by this stock
  assert(analysis.confirmCount == 1);  // the 100nF line waits for the user to pick its part
  assert(analysis.readyCount == 1);    // only the exact module match is authorised on identity alone
  assert(!bomBuildReady(analysis));

  // A line needing more than the shelf holds is short.
  const auto oneMicroIndex = lineIndexOf("1uF");
  assert(!analysis.matches[oneMicroIndex].sufficient);

  // A confirmation pins the chosen part across re-analysis, while that part is unchanged.
  const auto& noPackageItem = items[2];
  map<string, string> confirmations;
  confirmations[bomLineKey(analysis.lines[capIndex])] =
      encodeBomConfirmation({noPackageItem.id, bomItemFingerprint(noPackageItem)});
  const auto pinned = analyzeBom(bom, items, 1, confirmations);
  assert(pinned.matches[capIndex].chosenItemId() == "cap-100nf-unknown");
  assert(pinned.matches[capIndex].confirmed);
  assert(pinned.matches[capIndex].sufficient);
  assert(pinned.matches[capIndex].check == BomCheckReason::None);

  // A bare item id from earlier versions is not a confirmation.
  map<string, string> bareId;
  bareId[bomLineKey(analysis.lines[capIndex])] = "cap-100nf-unknown";
  const auto unpinned = analyzeBom(bom, items, 1, bareId);
  assert(!unpinned.matches[capIndex].confirmed);
  assert(unpinned.matches[capIndex].check == BomCheckReason::OverrideLost);
  assert(unpinned.matches[capIndex].chosenItemId() == "cap-100nf-0603");

  // A confirmation whose item has changed is lost. Nothing is put in its place silently.
  InventoryItem changedItem = noPackageItem;
  changedItem.partName = "Bulk 100nF, different reel";
  vector<InventoryItem> changedItems = items;
  changedItems[2] = changedItem;
  const auto stale = analyzeBom(bom, changedItems, 1, confirmations);
  assert(!stale.matches[capIndex].confirmed);
  assert(stale.matches[capIndex].check == BomCheckReason::OverrideLost);
  assert(stale.matches[capIndex].chosenItemId() == "cap-100nf-0603");

  // Board count scales every requirement and can flip a line into shortage.
  const auto doubled = analyzeBom(bom, items, 2, {});
  assert(doubled.boards == 2);
  for (size_t index = 0; index < doubled.matches.size(); ++index) {
    assert(doubled.matches[index].needed == analysis.matches[index].needed * 2);
  }
  const auto exactIndex = lineIndexOf("ESP32-S3-WROOM-1");
  assert(analysis.matches[exactIndex].sufficient);   // 1 needed, 1 in stock
  assert(!doubled.matches[exactIndex].sufficient);   // 2 needed, 1 in stock
  assert(bomBuildReady(analysis) == (analysis.shortCount == 0 && analysis.confirmCount == 0 && !analysis.matches.empty()));
}

// Builds a hand-made analysis so the pick route is tested independently of the matcher.
BomAnalysis pickPlanAnalysis(const vector<tuple<string, string, int, vector<string>>>& lines) {
  BomAnalysis analysis;
  for (const auto& [designation, itemId, needed, designators] : lines) {
    BomLine line;
    line.designation = designation;
    line.footprint = "C_0603_1608Metric";
    line.designators = designators;
    line.quantityPerBoard = needed;
    BomMatch match;
    match.lineIndex = analysis.lines.size();
    if (!itemId.empty()) match.candidates.push_back({itemId, 100});
    // The pick walkthrough only uses confirmed matches, so model confirmed lines.
    match.confirmed = !itemId.empty();
    match.needed = needed;
    analysis.lines.push_back(line);
    analysis.matches.push_back(match);
  }
  return analysis;
}

// Stock covering the KiCad matching cases: value, package and part number.
vector<InventoryItem> characterisationStock() {
  InventoryItem cap;
  cap.id = "cap-100nf-0603";
  cap.partName = "CAP CER 100NF 50V X7R 0603";
  cap.category = "Capacitors";
  cap.quantity = 340;
  cap.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0603 (1608 Metric)"}};

  InventoryItem wrongPackage = cap;
  wrongPackage.id = "cap-100nf-0805";
  wrongPackage.partName = "CAP CER 100NF 50V X7R 0805";
  wrongPackage.quantity = 9000;
  wrongPackage.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0805 (2012 Metric)"}};

  InventoryItem noPackage = cap;
  noPackage.id = "cap-100nf-unknown";
  noPackage.partName = "Bulk 100nF";
  noPackage.quantity = 5;
  noPackage.parameters = {{"Capacitance", "100 nF"}};

  InventoryItem oneMicro = cap;
  oneMicro.id = "cap-1uf-0603";
  oneMicro.partName = "CAP CER 1UF 25V X7R 0603";
  oneMicro.quantity = 1;
  oneMicro.parameters = {{"Capacitance", "1 uF"}, {"Package / Case", "0603 (1608 Metric)"}};

  InventoryItem module;
  module.id = "esp32-module";
  module.partName = "IC RF TXRX+MCU MODULE";
  module.category = "Integrated Circuits";
  module.quantity = 7;
  module.sku = "ESP32-S3-WROOM-1-N16R8";

  InventoryItem exactModule;
  exactModule.id = "esp32-exact";
  exactModule.partName = "Espressif module";
  exactModule.category = "Integrated Circuits";
  exactModule.quantity = 1;
  exactModule.sku = "ESP32-S3-WROOM-1";

  return {cap, wrongPackage, noPackage, oneMicro, module, exactModule};
}

// One line per BOM match: key, quantities, chosen item, candidates with scores, and the totals.
string describeBomAnalysis(const BomAnalysis& analysis) {
  string text;
  for (const auto& match : analysis.matches) {
    const auto& line = analysis.lines[match.lineIndex];
    text += bomLineKey(line) + " | needed " + to_string(match.needed) + " | available " +
            to_string(match.available) + " | sufficient " + (match.sufficient ? "yes" : "no") + " | chosen " +
            match.chosenItemId() + " |";
    for (const auto& candidate : match.candidates) text += " " + candidate.itemId + ":" + to_string(candidate.score);
    text += "\n";
  }
  text += "ready " + to_string(analysis.readyCount) + " short " + to_string(analysis.shortCount) + " pieces " +
          to_string(analysis.totalPieces) + "\n";
  return text;
}

void testKicadBomCharacterisation() {
  // KiCad lines have no supplier identity, so this snapshot must stay byte-identical.
  // Intended changes: the 100nF line now needs confirmation (two equal parts), and "esp32-module"
  // is not a candidate, since a part number matches a whole word, not a substring of "...-N16R8".
  const auto bom = parseKicadBomText(kicadBom, "Astro Arrow");
  const auto analysis = analyzeBom(bom, characterisationStock(), 1, {});
  const string expected = R"SNAP(1uf|c06031608metric | needed 6 | available 1 | sufficient no | chosen cap-1uf-0603 | cap-1uf-0603:90
100nf|c06031608metric | needed 2 | available 340 | sufficient no | chosen cap-100nf-0603 | cap-100nf-0603:90 cap-100nf-unknown:70
001uf|c06031608metric | needed 1 | available 0 | sufficient no | chosen  |
100uf|cpradiald50mmp250mm | needed 2 | available 0 | sufficient no | chosen  |
10k|r06031608metric | needed 1 | available 0 | sufficient no | chosen  |
213epaper|jstphb8bphk1x08p200mmvertical | needed 1 | available 0 | sufficient no | chosen  |
esp32s3wroom1|esp32s3wroom1 | needed 1 | available 1 | sufficient yes | chosen esp32-exact | esp32-exact:100
ready 1 short 5 pieces 14
)SNAP";
  const string actual = describeBomAnalysis(analysis);
  if (actual != expected) {
    fputs(actual.c_str(), stderr);
    assert(false);
  }
}

// Synthetic EasyEDA Standard BOM: UTF-8 with a byte order mark, tab delimited, quoted cells.
// The Ohm sign is U+03A9 (bytes CE A9), as EasyEDA writes it.
const string easyedaBom =
    "\xEF\xBB\xBF"
    "ID\tName\tDesignator\tFootprint\tQuantity\tSupplier\tSupplier Part\tPrice\n"
    "\"1\"\t\"100nF\"\t\"C1,C3,C4,C6\"\t\"C0402\"\t\"4\"\t\"LCSC\"\t\"C60474\"\t\"0.001\"\n"
    "\"2\"\t\"10k\xCE\xA9\"\t\"R1\"\t\"R0402\"\t\"1\"\t\"LCSC\"\t\"C25744\"\t\"0.001\"\n"
    "\"3\"\t\"Castellated_Pad x1\"\t\"+5V,GND,BI\"\t\"CASTELLATED_PAD_2\"\t\"3\"\t\"\"\t\"\"\t\"\"\n"
    "\"4\"\t\"ESP32-S3-WROOM-1\"\t\"U1\"\t\"ESP32-S3-WROOM-1\"\t\"1\"\t\"DigiKey\"\t\"1965-ESP32S3\"\t\"5.50\"\n";

// A BOM line as the importers make it, for matching tests.
BomLine bomTestLine(const string& designation, const string& footprint, int quantity, const string& supplier = "",
                    const string& supplierPart = "", const string& manufacturerPart = "") {
  BomLine line;
  line.designators = {"U1"};
  line.designation = designation;
  line.footprint = footprint;
  line.quantityPerBoard = quantity;
  line.supplier = supplier;
  line.supplierPartNumber = supplierPart;
  line.manufacturerPartNumber = manufacturerPart;
  return line;
}

KicadBomFile bomTestFile(const vector<BomLine>& lines) {
  KicadBomFile bom;
  bom.ok = true;
  bom.lines = lines;
  return bom;
}

void testEasyEdaBomParsing() {
  assert(detectCsvFormat(easyedaBom) == CsvFormat::EasyEdaBom);
  const auto bom = parseBomText(easyedaBom, "Rydful");
  assert(bom.ok);
  assert(bom.projectName == "Rydful");
  // Three orderable rows; the castellated pads lack a supplier part, so a warning names them.
  assert(bom.lines.size() == 3);
  assert(bom.warnings.size() == 1);
  assert(bom.warnings.front().find("Castellated_Pad x1 is not orderable") != string::npos);

  const auto& capacitors = bom.lines[0];
  assert(capacitors.designators == (vector<string>{"C1", "C3", "C4", "C6"}));
  assert(capacitors.quantityPerBoard == 4);
  assert(capacitors.designation == "100nF");
  assert(capacitors.footprint == "C0402");
  assert(capacitors.supplier == "LCSC");
  assert(capacitors.supplierPartNumber == "C60474");
  assert(capacitors.manufacturerPartNumber.empty());
  assert(!capacitors.quantityConflict);

  assert(bom.lines[1].designation == "10k\xCE\xA9");
  assert(bom.lines[1].footprint == "R0402");
  ValueKind kind = ValueKind::None;
  const auto resistance = parseElectricalValue(bom.lines[1].designation, kind);
  assert(resistance.has_value() && kind == ValueKind::Resistance && fabs(*resistance - 10000.0) < 1e-6);

  const auto& module = bom.lines[2];
  assert(module.supplier == "DigiKey");
  assert(module.supplierPartNumber == "1965-ESP32S3");
  assert(module.designators == vector<string>{"U1"});
}

void testEasyEdaBomRefusesAmbiguousRows() {
  const string header = "Name\tDesignator\tFootprint\tQuantity\tSupplier Part\n";

  // A repeated designator would count one physical part twice, so the whole file is refused.
  const auto duplicate = parseEasyEdaBomText(header + "100nF\tC1,C2\tC0402\t2\tC60474\n" + "10k\tC2\tR0402\t1\tC25744\n",
                                             "duplicate");
  assert(!duplicate.ok);
  assert(duplicate.error.find("Designator C2 appears on rows 2 and 3") != string::npos);

  // A row without a name or designator cannot be placed or priced, so it is refused, not dropped.
  const auto noName = parseEasyEdaBomText(header + "\tR1\tR0402\t1\tC25744\n", "no name");
  assert(!noName.ok && noName.error.find("has no Name for R1") != string::npos);
  const auto noDesignator = parseEasyEdaBomText(header + "10k\t\tR0402\t1\tC25744\n", "no designator");
  assert(!noDesignator.ok && noDesignator.error.find("has no designator") != string::npos);

  // A quantity that is not a whole number means the export is damaged.
  const auto badQuantity = parseEasyEdaBomText(header + "10k\tR1\tR0402\ttwo\tC25744\n", "bad quantity");
  assert(!badQuantity.ok && badQuantity.error.find("is not a whole number") != string::npos);

  const auto noNameColumn = parseEasyEdaBomText("Designator\tFootprint\tQuantity\nR1\tR0402\t1\n", "no column");
  assert(!noNameColumn.ok && noNameColumn.error.find("missing the Name") != string::npos);

  // A mismatched Quantity stays visible; demand is never less than the designators placed.
  const auto mismatch = parseEasyEdaBomText(header + "10k\tR1,R2,R3\tR0402\t2\tC25744\n", "mismatch");
  assert(mismatch.ok);
  assert(mismatch.lines.size() == 1);
  assert(mismatch.lines.front().quantityConflict);
  assert(mismatch.lines.front().quantityPerBoard == 3);
  assert(mismatch.warnings.size() == 1);

  const auto matching = parseEasyEdaBomText(header + "10k\tR1,R2\tR0402\t2\tC25744\n", "matching");
  assert(matching.ok && !matching.lines.front().quantityConflict && matching.lines.front().quantityPerBoard == 2);
}

void testEasyEdaRowWithPartNumberKept() {
  const string header = "Name\tDesignator\tFootprint\tQuantity\tSupplier\tSupplier Part\n";
  // A row with an LCSC part number is kept; the same row without one is skipped with a warning.
  const string rowWithPart = header + "Standoff M3\tH1\tMountingHole_3.2mm\t1\tLCSC\tC12345\n";
  const auto bomKept = parseEasyEdaBomText(rowWithPart, "kept");
  assert(bomKept.ok);
  assert(bomKept.lines.size() == 1);
  assert(bomKept.warnings.empty());
  assert(bomKept.lines.front().designators == vector<string>{"H1"});
  assert(bomKept.lines.front().supplierPartNumber == "C12345");
  assert(bomKept.lines.front().supplier == "LCSC");

  const string rowWithoutPart = header + "Standoff M3\tH1\tMountingHole_3.2mm\t1\t\t\n";
  const auto bomSkipped = parseEasyEdaBomText(rowWithoutPart, "skipped");
  assert(!bomSkipped.ok);
  assert(bomSkipped.lines.empty());
  assert(bomSkipped.warnings.size() == 1);
  assert(bomSkipped.warnings.front().find("Standoff M3 is not orderable") != string::npos);

  // With another orderable row, the BOM succeeds, keeps that row, and warns.
  const string mixed = rowWithoutPart + "10k\tR1\tR0402\t1\tLCSC\tC25744\n";
  const auto bomMixed = parseEasyEdaBomText(mixed, "mixed");
  assert(bomMixed.ok);
  assert(bomMixed.lines.size() == 1);
  assert(bomMixed.lines.front().designators == vector<string>{"R1"});
  assert(bomMixed.warnings.size() == 1);
  assert(bomMixed.warnings.front().find("Standoff M3 is not orderable") != string::npos);
}

void testEasyEdaProDialectDetectionAndParsing() {
  const string proBom =
      "No.,Quantity,Comment,Designator,Footprint,Value,Manufacturer Part,Manufacturer,Supplier Part,Supplier\n"
      "1,1,100nF 50V,C1,0402,100nF,CL05B104KO5NNNC,Samsung,C60474,LCSC\n"
      "2,2,10k 1%,R1 R2,0402,10k,RC0402FR-0710KL,Yageo,C25744,LCSC\n";

  // Detected as EasyEdaBom before KiCad
  assert(detectCsvFormat(proBom) == CsvFormat::EasyEdaBom);

  // Parsed with part numbers and value priority (Value over Comment)
  const auto bom = parseEasyEdaBomText(proBom, "ProProject");
  assert(bom.ok);
  assert(bom.lines.size() == 2);
  assert(bom.lines[0].designators == vector<string>{"C1"});
  assert(bom.lines[0].designation == "100nF");
  assert(bom.lines[0].footprint == "0402");
  assert(bom.lines[0].manufacturerPartNumber == "CL05B104KO5NNNC");
  assert(bom.lines[0].supplierPartNumber == "C60474");
  assert(bom.lines[0].supplier == "LCSC");
  assert(bom.lines[0].quantityPerBoard == 1);

  assert((bom.lines[1].designators == vector<string>{"R1", "R2"}));
  assert(bom.lines[1].designation == "10k");
  assert(bom.lines[1].manufacturerPartNumber == "RC0402FR-0710KL");
  assert(bom.lines[1].supplierPartNumber == "C25744");
  assert(bom.lines[1].quantityPerBoard == 2);

  // Rejects a duplicated designator across rows
  const string duplicateProBom =
      proBom + "3,1,100nF,C1,0402,100nF,CL05B104KO5NNNC,Samsung,C60474,LCSC\n";
  const auto duplicate = parseEasyEdaBomText(duplicateProBom, "DuplicatePro");
  assert(!duplicate.ok);
  assert(duplicate.error.find("Designator C1 appears on rows 2 and 4") != string::npos);

  // Plain KiCad header files without part-number columns are still KicadBom
  const string plainKicad =
      "Designator,Footprint,Value,Quantity\n"
      "C1,C_0402,100nF,1\n";
  assert(detectCsvFormat(plainKicad) == CsvFormat::KicadBom);
  assert(detectCsvFormat(kicadBom) == CsvFormat::KicadBom);

  const string kicadWithComment =
      "Reference,Footprint,Comment,Quantity\n"
      "R1,R_0402,10k,1\n";
  assert(detectCsvFormat(kicadWithComment) == CsvFormat::KicadBom);
}

void testBomDialectDetection() {
  assert(detectCsvFormat(kicadBom) == CsvFormat::KicadBom);
  assert(detectCsvFormat(easyedaBom) == CsvFormat::EasyEdaBom);
  // Designator and footprint but no readable value column: a BOM problem, not a DigiKey one.
  assert(detectCsvFormat("Designator\tFootprint\tQuantity\nR1\tR0402\t1\n") == CsvFormat::BomMissingValue);
  assert(detectCsvFormat("alpha,beta\n1,2\n") == CsvFormat::Unknown);
  // Each dialect is parsed by its own reader, and the KiCad path is unchanged.
  assert(parseBomText(easyedaBom, "x").lines.size() == 3);
  assert(parseBomText(kicadBom, "x").lines.size() == 7);
}

void testBomIdentityMatching() {
  InventoryItem plain;
  plain.id = "cap-100n-plain";
  plain.partName = "CAP CER 100NF 16V X7R 0402";
  plain.quantity = 100;
  plain.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem withMpn = plain;
  withMpn.id = "cap-100n-mpn";
  withMpn.sku = "CL05B104KO5NNNC";
  withMpn.quantity = 50;

  // The manufacturer part number identifies one item, so that item is accepted on identity alone.
  const auto mpnLine = bomTestLine("100nF", "C0402", 4, "", "", "CL05B104KO5NNNC");
  const auto identified = analyzeBom(bomTestFile({mpnLine}), {plain, withMpn}, 1, {}).matches.front();
  assert(identified.confirmed && identified.check == BomCheckReason::None);
  assert(identified.chosenItemId() == "cap-100n-mpn" && identified.sufficient);

  // The named part is not in stock, so the user decides, even though the value fits.
  const auto notInStock = analyzeBom(bomTestFile({mpnLine}), {plain}, 1, {}).matches.front();
  assert(!notInStock.confirmed && !notInStock.sufficient);
  assert(notInStock.check == BomCheckReason::IdentityNotInStock);
  assert(notInStock.needsConfirmation());

  // An LCSC number the stock cannot identify never matches on value alone.
  const auto lcscLine = bomTestLine("100nF", "C0402", 4, "LCSC", "C60474");
  const auto lcsc = analyzeBom(bomTestFile({lcscLine}), {plain}, 1, {}).matches.front();
  assert(!lcsc.confirmed && lcsc.check == BomCheckReason::IdentityNotInStock);

  // A DigiKey part number identifies its item, even when another item fits by value.
  InventoryItem digiKeyResistor;
  digiKeyResistor.id = "res-dk";
  digiKeyResistor.partName = "RES 10K 1% 0402";
  digiKeyResistor.digikeyPartNumber = "311-10.0KLRCT-ND";
  digiKeyResistor.quantity = 20;
  digiKeyResistor.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem otherResistor = digiKeyResistor;
  otherResistor.id = "res-other";
  otherResistor.digikeyPartNumber = "311-OTHER-ND";
  const auto dkLine = bomTestLine("10k", "R0402", 1, "DigiKey", "311-10.0KLRCT-ND");
  const auto dk = analyzeBom(bomTestFile({dkLine}), {otherResistor, digiKeyResistor}, 1, {}).matches.front();
  assert(dk.confirmed && dk.chosenItemId() == "res-dk");

  // Part numbers match whole words: LM3585 is not LM358.
  InventoryItem lm3585 = plain;
  lm3585.id = "opamp-lm3585";
  lm3585.partName = "LM3585 OPAMP SOIC-8";
  lm3585.parameters.clear();
  InventoryItem lm358 = lm3585;
  lm358.id = "opamp-lm358";
  lm358.partName = "LM358 OPAMP SOIC-8";
  const auto opampLine = bomTestLine("LM358", "SOIC-8", 1);
  const auto opamp = analyzeBom(bomTestFile({opampLine}), {lm3585}, 1, {}).matches.front();
  assert(opamp.candidates.empty() && !opamp.confirmed);
  const auto opampFound = analyzeBom(bomTestFile({opampLine}), {lm3585, lm358}, 1, {}).matches.front();
  assert(opampFound.confirmed && opampFound.chosenItemId() == "opamp-lm358");
  assert(opampFound.candidates.size() == 1 && opampFound.candidates.front().identity);

  // Two equally good parts and no identifier: the user decides; the best is only suggested.
  InventoryItem tight = otherResistor;
  tight.id = "res-01pct";
  tight.partName = "RES 10K 0.1% 0402";
  tight.digikeyPartNumber.clear();
  tight.quantity = 500;
  InventoryItem loose = otherResistor;
  loose.id = "res-1pct";
  loose.partName = "RES 10K 1% 0402";
  loose.digikeyPartNumber.clear();
  loose.quantity = 0;
  const auto ambiguous = analyzeBom(bomTestFile({bomTestLine("10k", "R0402", 1)}), {loose, tight}, 1, {}).matches.front();
  assert(!ambiguous.confirmed && !ambiguous.sufficient);
  assert(ambiguous.check == BomCheckReason::Ambiguous);
  assert(ambiguous.chosenItemId() == "res-01pct");  // the suggestion is the larger reel, never the authority

  // A part with a matching value but no package on either side is offered, not accepted.
  InventoryItem noPackage = plain;
  noPackage.id = "cap-no-package";
  noPackage.partName = "CAP CER 100NF 16V X7R";
  noPackage.parameters = {{"Capacitance", "100 nF"}};
  const auto unverified = analyzeBom(bomTestFile({bomTestLine("100nF", "C0402", 4)}), {noPackage}, 1, {}).matches.front();
  assert(!unverified.confirmed && unverified.check == BomCheckReason::Unverified);
  assert(analyzeBom(bomTestFile({bomTestLine("100nF", "C0402", 4)}), {plain}, 1, {}).matches.front().confirmed);

  // A quantity that disagrees with the designators waits for the user, even with one part in stock.
  auto conflicted = bomTestLine("10k", "R0402", 3);
  conflicted.quantityConflict = true;
  const auto conflict = analyzeBom(bomTestFile({conflicted}), {loose}, 1, {}).matches.front();
  assert(!conflict.confirmed && conflict.check == BomCheckReason::QuantityConflict);
}

void testBomLcscPartNumberMatching() {
  InventoryItem plain;
  plain.id = "cap-100n-plain";
  plain.partName = "CAP CER 100NF 16V X7R 0402";
  plain.quantity = 100;
  plain.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0402 (1005 Metric)"}};

  InventoryItem lcscItem = plain;
  lcscItem.id = "cap-100n-lcsc";
  lcscItem.sku = "C60474";
  lcscItem.quantity = 50;

  InventoryItem differentSkuItem = plain;
  differentSkuItem.id = "cap-100n-diff";
  differentSkuItem.sku = "C99999";
  differentSkuItem.quantity = 50;

  // An LCSC line whose supplier part equals a stock sku is an identity match.
  const auto lcscLine = bomTestLine("100nF", "C0402", 4, "LCSC", "C60474");
  const auto matched = analyzeBom(bomTestFile({lcscLine}), {lcscItem}, 1, {}).matches.front();
  assert(matched.confirmed);
  assert(matched.check == BomCheckReason::None);
  assert(matched.chosenItemId() == "cap-100n-lcsc");
  assert(matched.sufficient);
  assert(matched.candidates.size() == 1 && matched.candidates.front().identity && matched.candidates.front().score == 100);

  // Also matches when vendorMetadata.provider is LCSC and providerProductNumber matches.
  InventoryItem metaItem = plain;
  metaItem.id = "cap-100n-meta";
  metaItem.vendorMetadata.provider = "LCSC";
  metaItem.vendorMetadata.providerProductNumber = "C60474";
  const auto metaMatched = analyzeBom(bomTestFile({lcscLine}), {metaItem}, 1, {}).matches.front();
  assert(metaMatched.confirmed && metaMatched.chosenItemId() == "cap-100n-meta");

  // A different SKU does not match, and the line is not confirmed on value alone.
  const auto unmatched = analyzeBom(bomTestFile({lcscLine}), {differentSkuItem}, 1, {}).matches.front();
  assert(!unmatched.confirmed);
  assert(unmatched.check == BomCheckReason::IdentityNotInStock);

  // A DigiKey-supplier line does NOT match via sku.
  InventoryItem dkSkuItem = plain;
  dkSkuItem.id = "cap-dk-sku";
  dkSkuItem.sku = "1276-1000-1-ND";
  const auto dkLine = bomTestLine("100nF", "C0402", 4, "DigiKey", "1276-1000-1-ND");
  const auto dkResult = analyzeBom(bomTestFile({dkLine}), {dkSkuItem}, 1, {}).matches.front();
  assert(!dkResult.confirmed);
  assert(dkResult.check == BomCheckReason::IdentityNotInStock);
}

void testBomConfirmationLifecycle() {
  InventoryItem loose;
  loose.id = "res-1pct";
  loose.partName = "RES 10K 1% 0402";
  loose.quantity = 0;
  loose.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem tight = loose;
  tight.id = "res-01pct";
  tight.partName = "RES 10K 0.1% 0402";
  tight.quantity = 500;
  const vector<InventoryItem> items = {loose, tight};
  const auto bom = bomTestFile({bomTestLine("10k", "R0402", 1)});
  const auto key = bomLineKey(bom.lines.front());

  // Confirming the 1% part pins it, even though the 0.1% reel ranks first.
  map<string, string> confirmations = {{key, encodeBomConfirmation({loose.id, bomItemFingerprint(loose)})}};
  const auto confirmed = analyzeBom(bom, items, 1, confirmations).matches.front();
  assert(confirmed.confirmed && confirmed.chosenItemId() == "res-1pct");

  // Stock moving does not invalidate a confirmation: quantity is not part of the fingerprint.
  auto moved = items;
  moved[0].quantity = 3;
  assert(analyzeBom(bom, moved, 1, confirmations).matches.front().confirmed);

  // Changing what the matcher reads invalidates it; nothing is swapped in silently.
  auto edited = items;
  edited[0].partName = "RES 10K 1% 0402 reel replaced";
  const auto lost = analyzeBom(bom, edited, 1, confirmations).matches.front();
  assert(!lost.confirmed && lost.check == BomCheckReason::OverrideLost);
  assert(lost.chosenItemId() == "res-01pct");

  // A confirmation for an item that has gone is lost the same way.
  const auto gone = analyzeBom(bom, {tight}, 1, confirmations).matches.front();
  assert(!gone.confirmed && gone.check == BomCheckReason::OverrideLost);

  // "Next match" moves the suggestion but never confirms it.
  const auto suggested = analyzeBom(bom, items, 1, {}, {{key, loose.id}}).matches.front();
  assert(!suggested.confirmed && suggested.chosenItemId() == "res-1pct");
  assert(suggested.check == BomCheckReason::Ambiguous);

  // A bare item id from earlier versions is not a confirmation.
  const auto bare =analyzeBom(bom, items, 1, {{key, loose.id}}).matches.front();
  assert(!bare.confirmed && bare.check == BomCheckReason::OverrideLost);

  // Only a complete, well-formed confirmation decodes.
  assert(!decodeBomConfirmation("").has_value());
  assert(!decodeBomConfirmation("res-1pct").has_value());
  assert(!decodeBomConfirmation("res-1pct\x1e").has_value());
  assert(!decodeBomConfirmation("res-1pct\x1e" "xyz").has_value());
  assert(!decodeBomConfirmation("\x1e" "0123456789abcdef").has_value());
  const auto decoded = decodeBomConfirmation("res-1pct\x1e" "0123456789abcdef");
  assert(decoded.has_value() && decoded->itemId == "res-1pct" && decoded->fingerprint == "0123456789abcdef");

  // Fingerprints are stable: the same item always gives the same text, and an edit changes it.
  assert(bomItemFingerprint(loose) == bomItemFingerprint(loose));
  assert(bomItemFingerprint(loose) != bomItemFingerprint(edited.front()));
  assert(bomItemFingerprint(loose).size() == 16);
  // A TME record kept beside the source is matched, so changing it invalidates the confirmation.
  auto withTme = loose;
  VendorProductMetadata tmeRecord;
  tmeRecord.provider = "tme";
  tmeRecord.providerProductNumber = "LM358D";
  withTme.vendorSources.push_back(tmeRecord);
  auto changedTme = withTme;
  changedTme.vendorSources.front().providerProductNumber = "LM358DT";
  assert(bomItemFingerprint(withTme) != bomItemFingerprint(loose));
  assert(bomItemFingerprint(withTme) != bomItemFingerprint(changedTme));
}

// Reads a synthetic Altium fixture; its SYNTHETIC notice line is dropped before parsing.
string readAltiumFixture(const string& name) {
  const auto path = filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / name;
  ifstream input(path);
  assert(input.good());
  string line;
  const bool notice = static_cast<bool>(getline(input, line));
  assert(notice && line.rfind("# SYNTHETIC", 0) == 0);
  string text;
  while (getline(input, line)) text += line + "\n";
  return text;
}

bool altiumWarningContains(const vector<string>& warnings, const string& text) {
  return any_of(warnings.begin(), warnings.end(), [&](const string& warning) {
    return warning.find(text) != string::npos;
  });
}

// Reads a fixture copied from a public Altium Designer project; its REAL notice line is dropped.
string readRealAltiumFixture(const string& name) {
  const auto path = filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / name;
  ifstream input(path);
  assert(input.good());
  string line;
  const bool notice = static_cast<bool>(getline(input, line));
  assert(notice && line.rfind("# REAL", 0) == 0);
  string text;
  while (getline(input, line)) text += line + "\n";
  return text;
}

void testAltiumRealExportsParse() {
  // Public Altium Designer projects: the default layout, a Value column, a comma-only row after the
  // header, UTF-8 text, multi-channel designators and an LCSC part number column.
  for (const char* name : {"altium-real-gbpp.csv", "altium-real-ledsp.csv", "altium-real-dsi-shield.csv",
                           "altium-real-battman.csv"}) {
    const auto bom = parseBomText(readRealAltiumFixture(name), name);
    assert(bom.ok);
    assert(!bom.lines.empty());
    for (const auto& line : bom.lines) {
      assert(!line.designation.empty() && !line.designators.empty() && !line.footprint.empty());
    }
  }
  const auto ledsp = parseBomText(readRealAltiumFixture("altium-real-ledsp.csv"), "ledsp");
  assert(ledsp.ok && ledsp.lines.front().designation == "2u2" && ledsp.lines.front().quantityPerBoard == 10);
  assert(ledsp.lines.front().supplier == "LCSC" && ledsp.lines.front().supplierPartNumber == "C23630");
  const auto battman = parseBomText(readRealAltiumFixture("altium-real-battman.csv"), "battman");
  assert(battman.ok && battman.lines[1].designators.size() == 12 && battman.lines[1].designators.front() == "C1_S1");
}

void testAltiumReadsPartNumberParameters() {
  const auto bom = parseBomText(
      "LibRef,Internal PN,Quantity,Designator,Description,Footprint,Comment,MFG,MPN\n"
      ",,,,,,,,\n"
      "ANT-A-1JB,CON-0006,1,ANT_UFL,,UFL,ANT-A-1JB,Amphenol,A-1JB\n",
      "parameters");
  assert(bom.ok && bom.lines.size() == 1);
  assert(bom.lines.front().manufacturerPartNumber == "A-1JB");
}

void testAltiumSkipsHeadingRows() {
  const auto bom = parseAltiumBomText(
      "Comment,Designator,Footprint,LibRef,Quantity\n"
      "10k,R1,R0402,RES,1\n"
      "\"Through Hole Items \",,,,\n"
      "USB-C,J2,USB_C,USB,1\n",
      "headings");
  assert(bom.ok && bom.lines.size() == 2);
  assert(altiumWarningContains(bom.warnings, "Row 3: \"Through Hole Items\" has no designator and looks like a heading"));
  // A row with a footprint but no designator is still a part that lost its designator.
  const auto lost = parseAltiumBomText("Comment,Designator,Footprint,LibRef\n10k,,R0402,RES\n", "lost");
  assert(!lost.ok && lost.error.rfind("Row 2: has no designator", 0) == 0);
}

void testExcelWorkbookIsNamedNotMisread() {
  string text, error;
  assert(!decodeCsvBytes(string("PK\x03\x04\x14\x00\x00\x00", 8), text, error));
  assert(error.find("Excel workbook") != string::npos);
  error.clear();
  assert(!decodeCsvBytes(string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8), text, error));
  assert(error.find("Excel workbook") != string::npos);
}

void testAltiumDefaultFixtureParses() {
  const auto text = readAltiumFixture("altium-default.csv");
  // The Import screen sends an Altium export to the BOM flow, as it does a KiCad BOM.
  assert(detectCsvFormat(text) == CsvFormat::KicadBom);
  const auto bom = parseBomText(text, "Altium sample");
  assert(bom.ok);
  assert(bom.projectName == "Altium sample");
  assert(bom.lines.size() == 3);

  // A quoted Comment keeps its comma, and the quoted designators split into one designator each.
  const auto& resistors = bom.lines[0];
  assert(resistors.designation == "10k, 1%");
  assert(resistors.designators == (vector<string>{"R1", "R2"}));
  assert(resistors.footprint == "R0402");
  assert(resistors.quantityPerBoard == 2);
  assert(!resistors.quantityConflict);

  const auto& capacitors = bom.lines[1];
  assert(capacitors.designation == "100nF");
  assert(capacitors.designators == (vector<string>{"C1", "C3", "C4"}));
  assert(capacitors.quantityPerBoard == 3);

  // A blank Quantity counts the designators placed.
  const auto& led = bom.lines[2];
  assert(led.designation == "LED" && led.designators == (vector<string>{"D1"}));
  assert(led.quantityPerBoard == 1 && !led.quantityConflict);

  // Test point, mounting hole and fiducial rows are never bought: each is left out with a warning.
  assert(bom.warnings.size() == 3);
  assert(altiumWarningContains(bom.warnings, "(TP1) is not orderable"));
  assert(altiumWarningContains(bom.warnings, "(MH1) is not orderable"));
  assert(altiumWarningContains(bom.warnings, "(FID1) is not orderable"));
}

void testAltiumSupplierFixtureFillsSupplierColumns() {
  const auto bom = parseBomText(readAltiumFixture("altium-supplier.csv"), "Altium supplier");
  assert(bom.ok);
  assert(bom.lines.size() == 3);

  // Supplier columns are read by name, and the supplier name is kept as the file gives it.
  const auto& resistors = bom.lines[0];
  assert(resistors.supplier == "Mouser");
  assert(resistors.supplierPartNumber == "999-SYN-RES-10K");
  assert(resistors.manufacturerPartNumber == "SYN-RES-10K");
  assert(bom.lines[1].supplier == "DigiKey");
  assert(bom.lines[1].supplierPartNumber == "1000-SYN-CAP-100N");

  // A row whose supplier columns are blank leaves them empty.
  const auto& mcu = bom.lines[2];
  assert(mcu.designation == "Synthetic microcontroller");
  assert(mcu.supplier.empty() && mcu.supplierPartNumber.empty());
  assert(mcu.manufacturerPartNumber == "SYN-MCU-0001");
}

void testAltiumQuotedCellsKeepCommas() {
  const auto bom = parseAltiumBomText("Comment,Designator,Footprint,LibRef\n\"10k, 1%\",\"R1,R2\",R0402,SYN_RES\n",
                                      "quoted");
  assert(bom.ok && bom.lines.size() == 1);
  assert(bom.lines.front().designation == "10k, 1%");
  assert(bom.lines.front().designators == (vector<string>{"R1", "R2"}));
  assert(bom.lines.front().quantityPerBoard == 2);
}

void testAltiumRefusesAmbiguousRows() {
  const string header = "Comment,Designator,Footprint,Quantity\n";

  // A repeated designator would count one part twice, so the whole file is refused.
  const auto duplicate = parseAltiumBomText(header + "100nF,\"C1,C2\",C0402,2\n10k,C2,R0402,1\n", "duplicate");
  assert(!duplicate.ok);
  assert(duplicate.error.find("Designator C2 appears on rows 2 and 3") != string::npos);

  // A row with no designator cannot be placed, so it is refused rather than dropped.
  const auto noDesignator = parseAltiumBomText(header + "10k,,R0402,1\n", "no designator");
  assert(!noDesignator.ok && noDesignator.error.find("has no designator") != string::npos);

  // A row with no value cannot be priced or matched, so it is refused too.
  const auto noValue = parseAltiumBomText(header + ",R1,R0402,1\n", "no value");
  assert(!noValue.ok && noValue.error.find("has no Comment, Description or Name") != string::npos);
  const auto emptyName =
      parseAltiumBomText("Comment,Description,Designator,Name,LibRef,Quantity\n,,R1,,,1\n", "empty name");
  assert(!emptyName.ok && emptyName.error.find("has no Comment, Description or Name") != string::npos);

  // A quantity that is not a whole number means the export is damaged.
  const auto badQuantity = parseAltiumBomText(header + "10k,R1,R0402,two\n", "bad quantity");
  assert(!badQuantity.ok && badQuantity.error.find("is not a whole number") != string::npos);

  // A cell past the last column means a misread quote: the row is refused. Empty ones are fine.
  const auto shifted = parseAltiumBomText(header + "10k,R1,R0402,1,extra\n", "shifted");
  assert(!shifted.ok && shifted.error.find("has a cell past the last column") != string::npos);
  const auto trailingCommas = parseAltiumBomText(header + "10k,R1,R0402,1,,\n", "trailing commas");
  assert(trailingCommas.ok && trailingCommas.lines.size() == 1);

  // A part with a part number but no designator is still refused, so a total row cannot hide it.
  const auto partWithoutDesignator =
      parseAltiumBomText("Comment,Designator,Manufacturer Part Number 1\n,,SYN-PART-1\n", "part without designator");
  assert(!partWithoutDesignator.ok && partWithoutDesignator.error.find("has no designator") != string::npos);
}

void testAltiumHeaderErrors() {
  const auto noDesignatorColumn =
      parseAltiumBomText("Comment,Footprint,Quantity\n10k,R0402,1\n", "no designator column");
  assert(!noDesignatorColumn.ok && noDesignatorColumn.error.find("missing the Designator column") != string::npos);

  const auto noValueColumn = parseAltiumBomText("Designator,Footprint,Quantity\nR1,R0402,1\n", "no value column");
  assert(!noValueColumn.ok && noValueColumn.error.find("both the Comment and Description") != string::npos);

  // Description stands in for Comment when a report has no Comment column.
  const auto described =
      parseAltiumBomText("Description,Designator,Footprint\nSynthetic resistor,R1,R0402\n", "described");
  assert(described.ok && described.lines.size() == 1);
  assert(described.lines.front().designation == "Synthetic resistor");
}

void testAltiumEmptyCommentFallsBackPerRow() {
  // Real exports leave Comment empty on some rows; each such row takes its own Value, Description or LibRef.
  const auto bom = parseAltiumBomText(
      "Comment,Description,Designator,Footprint,LibRef,Quantity,Value\n"
      "10k,Synthetic resistor,R1,R0402,SYN_RES,1,\n"
      ",Synthetic op amp,U1,SOIC8,SYN_IC,1,\n"
      ",Synthetic capacitor,C1,C0603,SYN_CAP,1,2.2uF\n"
      ",,D1,SOD123,SYN-ZENER-1,1,\n",
      "fallback");
  assert(bom.ok && bom.lines.size() == 4);
  assert(bom.lines[0].designation == "10k");
  assert(bom.lines[1].designation == "Synthetic op amp");
  assert(bom.lines[2].designation == "2.2uF");
  assert(bom.lines[3].designation == "SYN-ZENER-1");
}

void testAltiumValueColumnStaysAltium() {
  // Altium parts often carry a Value parameter; LibRef still marks the file as Altium, so Comment is read.
  const string withValue =
      "Comment,Description,Designator,Footprint,LibRef,Quantity,Value\n"
      "0.1uF,Synthetic capacitor,C1,C0603,SYN_CAP,1,\n";
  assert(detectCsvFormat(withValue) == CsvFormat::KicadBom);
  const auto bom = parseBomText(withValue, "value column");
  assert(bom.ok && bom.lines.size() == 1 && bom.lines.front().designation == "0.1uF");

  // Without a Footprint column the file is still found to be a BOM.
  const string noFootprint = "Quantity,Designator,Value,Comment,Description,LibRef\n1,R1,10k,,Synthetic,SYN_RES\n";
  assert(detectCsvFormat(noFootprint) == CsvFormat::KicadBom);
  const auto noFootprintBom = parseBomText(noFootprint, "no footprint");
  assert(noFootprintBom.ok && noFootprintBom.lines.front().designation == "10k");

  // A KiCad BOM with Value and no Altium-only column stays on the KiCad parser.
  const string kicadWithDescription =
      "Designator,Value,Description,Footprint,Manufacturer Part Number\nR1,10k,Synthetic,R0402,SYN-RES\n";
  const auto kicad = parseBomText(kicadWithDescription, "kicad");
  assert(kicad.ok && kicad.lines.front().manufacturerPartNumber.empty());
}

void testBomRowLabelsCountBlankLines() {
  // The reader reports the file line each row starts on, counting blank lines and quoted line breaks.
  string error;
  vector<size_t> rowLines;
  const auto rows = parseCsv("a,b\n\n\"x\ny\",1\nz,2\n", ',', error, (numeric_limits<size_t>::max)(), &rowLines);
  assert(error.empty() && rows.size() == 3);
  assert(rowLines == (vector<size_t>{1, 3, 5}));

  // Altium exports put a blank line after the header; messages name the line the user sees.
  const auto altium = parseAltiumBomText("Comment,Designator,Footprint,Quantity\n\n10k,R1,R0402,1\n100nF,,C0402,1\n",
                                         "blank line");
  assert(!altium.ok && altium.error.rfind("Row 4: has no designator", 0) == 0);
  const auto kicad = parseKicadBomText("Reference,Value,Footprint,Qty\n\nR1,,R0402,1\n", "blank line");
  assert(!kicad.ok && !kicad.warnings.empty() && kicad.warnings.front().rfind("Row 3: no value", 0) == 0);
}

void testAltiumQuantityConflictIsKept() {
  const string header = "Comment,Designator,Footprint,Quantity\n";

  // A mismatched Quantity stays visible; demand is never less than the designators placed.
  const auto mismatch = parseAltiumBomText(header + "10k,\"R1,R2,R3\",R0402,2\n", "mismatch");
  assert(mismatch.ok && mismatch.lines.size() == 1);
  assert(mismatch.lines.front().quantityConflict);
  assert(mismatch.lines.front().quantityPerBoard == 3);
  assert(mismatch.warnings.size() == 1);

  const auto matching = parseAltiumBomText(header + "10k,\"R1,R2\",R0402,2\n", "matching");
  assert(matching.ok && !matching.lines.front().quantityConflict && matching.lines.front().quantityPerBoard == 2);
}

void testAltium365ExportReachesAltiumParser() {
  // An Altium 365 export has no Comment column, so its value comes from Description.
  const auto text = readAltiumFixture("altium-365.csv");
  assert(detectCsvFormat(text) == CsvFormat::KicadBom);
  const auto bom = parseBomText(text, "Altium 365");
  assert(bom.ok && bom.lines.size() == 4);

  // The resistors have two designators and the Mouser supplier columns.
  const auto& resistors = bom.lines[0];
  assert(resistors.designation == "Synthetic resistor, 10k 1%");
  assert(resistors.designators == (vector<string>{"R1", "R2"}));
  assert(resistors.quantityPerBoard == 2 && !resistors.quantityConflict);
  assert(resistors.supplier == "Mouser" && resistors.supplierPartNumber == "999-SYN-RES-10K");

  // A \" inside a quoted cell stays a quote, and later cells keep their own columns.
  const auto& header = bom.lines[1];
  assert(header.designation == "10 Pin Shrouded Header, 0.050\", Key Pin 7");
  assert(header.designators == (vector<string>{"J4"}) && header.quantityPerBoard == 1);
  assert(header.supplier == "Digikey" && header.supplierPartNumber == "SYN-HDR-1000-ND");
  assert(header.manufacturerPartNumber == "SYN-HDR-10");

  // The microcontroller has no supplier, so its supplier columns stay empty.
  const auto& mcu = bom.lines[2];
  assert(mcu.designators == (vector<string>{"U1"}) && mcu.supplier.empty());

  // A row with an empty Description takes its Name as the part name, as an EasyEDA row does.
  const auto& connector = bom.lines[3];
  assert(connector.designation == "SYN-CONN-0001" && connector.designators == (vector<string>{"P7"}));
  assert(connector.supplier == "Digikey" && connector.supplierPartNumber == "SYN-CONN-1000-ND");

  // The total at the foot holds a price and no part, so it is neither a line nor a warning.
  assert(bom.warnings.empty());
}

void testAltiumBackslashQuotes() {
  // In the backslash reader, \" is one quote, and the cell ends at its real closing quote.
  string error;
  const auto escaped = parseCsvBackslashQuotes("\"0.050\\\", key\",x\n", ',', error);
  assert(error.empty() && escaped.size() == 1 && escaped.front().size() == 2);
  assert(escaped.front()[0] == "0.050\", key" && escaped.front()[1] == "x");

  // The shared reader still ends the cell at the backslash.
  const auto shared = parseCsv("\"0.050\\\", key\",x\n", ',', error);
  assert(error.empty() && shared.size() == 1 && shared.front().size() == 3);
  assert(shared.front()[0] == "0.050\\");
}

void testAltiumDetectionKeepsOtherDialects() {
  // An Altium export reaches the Altium parser: only that parser reads the Supplier 1 columns.
  const auto altium = readAltiumFixture("altium-supplier.csv");
  const auto altiumBom = parseBomText(altium, "dispatch");
  assert(altiumBom.ok && altiumBom.lines.front().supplierPartNumber == "999-SYN-RES-10K");
  const auto kicadReading = parseKicadBomText(altium, "dispatch");
  assert(kicadReading.ok && kicadReading.lines.front().supplierPartNumber.empty());

  // A KiCad BOM stays on the KiCad parser, with the same lines and warnings.
  const auto viaDispatch = parseBomText(kicadBom, "kicad");
  const auto direct = parseKicadBomText(kicadBom, "kicad");
  assert(viaDispatch.ok == direct.ok && viaDispatch.lines.size() == direct.lines.size());
  for (size_t index = 0; index < direct.lines.size(); ++index) {
    const auto& got = viaDispatch.lines[index];
    const auto& want = direct.lines[index];
    assert(got.designators == want.designators && got.designation == want.designation);
    assert(got.footprint == want.footprint && got.quantityPerBoard == want.quantityPerBoard);
    assert(got.supplier == want.supplier && got.supplierPartNumber == want.supplierPartNumber);
  }
  assert(viaDispatch.warnings == direct.warnings);

  // An EasyEDA export still goes to the EasyEDA parser.
  assert(detectCsvFormat(easyedaBom) == CsvFormat::EasyEdaBom);
  assert(parseBomText(easyedaBom, "easyeda").lines.size() == 3);

  // A file with a KiCad-only Qty column is not Altium, even with Altium-shaped columns.
  const string withQty = "Comment,Designator,Footprint,Description,Qty,Supplier 1\n10k,R1,R0402,Synthetic,1,Mouser\n";
  const auto kicadShaped = parseBomText(withQty, "qty");
  assert(kicadShaped.ok && kicadShaped.lines.size() == 1);
  assert(kicadShaped.lines.front().supplier.empty());
}

void testBomLineKeysSeparateEasyEdaParts() {
  // Rows differing only by LCSC number are different parts, with different keys.
  const auto first = bomTestLine("10k\xCE\xA9", "R0402", 1, "LCSC", "C25744");
  const auto second = bomTestLine("10k\xCE\xA9", "R0402", 1, "LCSC", "C25745");
  assert(bomLineKey(first) != bomLineKey(second));
  // A KiCad line has no supplier identity, so its key stays as it was.
  assert(bomLineKey(bomTestLine("10k", "R_0402_1005Metric", 1)) == "10k|r04021005metric");

  // A confirmation for one row never applies to the other.
  InventoryItem reel;
  reel.id = "res-reel";
  reel.partName = "RES 10K 1% 0402";
  reel.quantity = 40;
  reel.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  const auto file = bomTestFile({first, second});
  const map<string, string> confirmations = {{bomLineKey(first), encodeBomConfirmation({reel.id, bomItemFingerprint(reel)})}};
  const auto analysis = analyzeBom(file, {reel}, 1, confirmations);
  assert(analysis.matches[0].confirmed);
  assert(!analysis.matches[1].confirmed);
}

void testBomPickCommitsAndProblems() {
  InventoryStore store;
  InventoryItem dk;
  dk.id = "res-dk";
  dk.partName = "RES 10K 1% 0402";
  dk.digikeyPartNumber = "311-10.0KLRCT-ND";
  dk.quantity = 20;
  dk.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  store.items().push_back(dk);

  // Two lines draw on one item. Both are identified by the same DigiKey number, so both confirm.
  const auto bom = bomTestFile({bomTestLine("10k", "R0402", 5, "DigiKey", "311-10.0KLRCT-ND"),
                                bomTestLine("10k", "R0402", 7, "DigiKey", "311-10.0KLRCT-ND")});
  const auto analysis = analyzeBom(bom, store.items(), 1, {});
  const auto plan = planBomPicks(analysis, store);
  const auto commits = bomPickCommits(plan, analysis, store);
  assert(commits.size() == 2);
  assert(commits[0].quantity == 5 && commits[1].quantity == 7);
  assert(sameBomPickCommits(commits, commits));
  assert(bomPickProblems(commits, {5, 7}, store).empty());

  // Stock below the walkthrough's take is reported with its units. Nothing is clamped.
  store.items()[0].quantity = 10;
  const auto shortage = bomPickProblems(commits, {5, 7}, store);
  assert(shortage.size() == 1);
  assert(shortage.front().find("has 10 on hand, but the walkthrough takes 12") != string::npos);

  // An item edited after the walkthrough began is reported as changed.
  store.items()[0].quantity = 20;
  store.items()[0].partName = "RES 10K 0.1% 0402";
  const auto changed = bomPickProblems(commits, {5, 7}, store);
  assert(!changed.empty() && changed.front().find("changed since the walkthrough began") != string::npos);

  // An item that has gone is reported. A pick the user took zero from is not a problem.
  store.items().clear();
  const auto gone = bomPickProblems(commits, {5, 7}, store);
  assert(!gone.empty() && gone.front().find("is no longer in stock") != string::npos);
  assert(bomPickProblems(commits, {0, 0}, store).empty());

  // The commit list differs when the plan does, so a deduction against a changed plan is refused.
  auto other = commits;
  other[1].quantity = 6;
  assert(!sameBomPickCommits(commits, other));
}

void testBomUnconfirmedLinesAreNeverPicked() {
  InventoryStore store;
  InventoryItem loose;
  loose.id = "res-1pct";
  loose.partName = "RES 10K 1% 0402";
  loose.quantity = 40;
  loose.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem tight = loose;
  tight.id = "res-01pct";
  tight.partName = "RES 10K 0.1% 0402";
  store.items() = {loose, tight};

  const auto analysis = analyzeBom(bomTestFile({bomTestLine("10k", "R0402", 3)}), store.items(), 1, {});
  const auto plan = planBomPicks(analysis, store);
  assert(plan.empty());  // nothing is picked from a match the user has not confirmed
  assert(plan.pickLines == 0 && plan.pieces == 0);
  assert(plan.unconfirmedMatches == vector<size_t>{0});
  assert(!bomBuildReady(analysis));
  assert(analysis.confirmCount == 1 && analysis.shortCount == 0);
  assert(voiceText(bomProjectSummary(analysis, 0)) == "You have 0 of 1 parts. 1 needs your confirmation.");
}

void testBomSuggestionVerification() {
  // A supplier suggestion is verified against its line by the same rules that accept stock.
  InventoryItem capacitor;
  capacitor.partName = "CAP CER 100NF 16V X7R 0402";
  capacitor.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0402 (1005 Metric)"}};
  const auto valueLine = bomTestLine("100nF", "C0402", 4);
  assert(bomSuggestionFitsLine(valueLine, capacitor));

  InventoryItem wrongPackage = capacitor;
  wrongPackage.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0603 (1608 Metric)"}};
  assert(!bomSuggestionFitsLine(valueLine, wrongPackage));

  InventoryItem unknownPackage = capacitor;
  unknownPackage.partName = "CAP CER 100NF 16V X7R";  // no package in the parameters or the name
  unknownPackage.parameters = {{"Capacitance", "100 nF"}};
  assert(!bomSuggestionFitsLine(valueLine, unknownPackage));

  // A line that names a manufacturer part is only verified by that part, never by value alone.
  const auto mpnLine = bomTestLine("100nF", "C0402", 4, "", "", "CL05B104KO5NNNC");
  InventoryItem samePart = capacitor;
  samePart.sku = "CL05B104KO5NNNC";
  assert(bomSuggestionFitsLine(mpnLine, samePart));
  assert(!bomSuggestionFitsLine(mpnLine, capacitor));
}

void testBomPickPlanRoute() {
  InventoryStore store;
  InventatoryRack rack1{"rack-1", "R1", "Capacitors", 5, 5, 0};
  InventatoryRack rack4{"rack-4", "R4", "Resistors", 5, 5, 0};
  store.racks() = {rack4, rack1};  // stored out of order on purpose
  const auto addItem = [&](const string& id, int quantity, const string& rackId, const string& slot, const string& location) {
    InventoryItem item;
    item.id = id;
    item.partName = id;
    item.quantity = quantity;
    item.rackId = rackId;
    item.rackSlot = slot;
    item.location = location;
    store.items().push_back(item);
  };
  addItem("cap-100n", 41, "rack-1", "E3", "");
  addItem("cap-1u", 7, "rack-1", "C5", "");
  addItem("cap-10n", 3, "rack-1", "E2", "");  // short: 4 needed, 3 on hand
  addItem("res-1k", 84, "rack-4", "D4", "");
  addItem("switch", 5, "", "", "Drawer 2");
  addItem("empty", 0, "rack-1", "A1", "");    // matched but nothing on hand

  auto analysis = pickPlanAnalysis({
      {"100nF", "cap-100n", 10, {"C1", "C2"}},
      {"1uF", "cap-1u", 6, {"C4"}},
      {"10nF", "cap-10n", 4, {"C20"}},
      {"1K", "res-1k", 6, {"R1"}},
      {"RST", "switch", 2, {"SW1", "SW2"}},
      {"ESP32", "", 1, {"U1"}},       // no stock at all
      {"22uF", "empty", 3, {"C17"}},  // matched, but the shelf is empty
  });
  recomputeBomTotals(analysis, store.items());

  const auto plan = planBomPicks(analysis, store);
  // Racks in rack order, then the loose stop. Lines with nothing on hand never become picks.
  assert(plan.stops.size() == 3);
  assert(plan.stops[0].title == "Rack 1" && plan.stops[0].rackId == "rack-1");
  assert(plan.stops[1].title == "Rack 4");
  assert(plan.stops[2].rackId.empty() && plan.stops[2].title == "Outside racks");
  assert(plan.stops[2].picks.front().slot == "Drawer 2");
  assert(plan.pickLines == 5);
  for (const auto& stop : plan.stops) {
    for (const auto& pick : stop.picks) assert(pick.designation != "ESP32" && pick.designation != "22uF");
  }

  // Rack 1 is sorted by slot, and the short line takes what the shelf has.
  const auto& rack = plan.stops[0];
  assert(rack.picks.size() == 3);
  assert(rack.picks[0].slot == "C5" && rack.picks[1].slot == "E2" && rack.picks[2].slot == "E3");
  assert(rack.picks[1].needed == 4 && rack.picks[1].quantity == 3);
  assert(rack.pieces() == 6 + 3 + 10);
  assert(plan.pieces == 19 + 6 + 2);

  // Every line that is not fully covered is on the shopping list, including the partly covered one.
  assert(plan.shortMatches.size() == 3);

  // The guiding sentences read as plain text.
  assert(voiceText(bomPickStopTitle(rack)) == "Rack 1: take 19 pieces from 3 slots");
  assert(voiceText(bomPickStopTitle(plan.stops[2])) == "Collect 2 pieces kept outside racks");
  assert(voiceText(bomPickNextStop(plan, 0)) == "Then Rack 4: 6 pieces from 1 slot.");
  assert(voiceText(bomPickNextStop(plan, 1)) == "Then 2 pieces kept outside racks.");
  assert(voiceText(bomPickNextStop(plan, 2)) == "This is the last stop.");

  // Project summary and finish lines.
  assert(voiceText(bomProjectSummary(analysis, 1)) ==
         "You have 4 of 7 parts. The other 3 need ordering, 1 has a supplier match.");
  BomAnalysis covered = analysis;
  covered.shortCount = 0;
  assert(voiceText(bomProjectSummary(covered, 0)) == "You have all 7 parts for 1 board.");
  BomAnalysis none = analysis;
  none.readyCount = 0;
  assert(voiceText(bomProjectSummary(none, 0)) == "None of the 7 parts are in stock.");
  assert(voiceText(bomPickFinishTitle(27, 27)) == "All 27 pieces are picked");
  assert(voiceText(bomPickFinishTitle(25, 27)) == "25 of 27 pieces are picked");
  assert(voiceText(bomPickFinishGuide({"1uF", "10nF"}, 3)) ==
         "Deducting leaves 1uF and 10nF low. 3 lines are still on the shopping list.");
  assert(voiceText(bomPickFinishGuide({}, 0)) == "Nothing runs low after deducting.");
  assert(voiceText(bomPickFinishGuide({"a", "b", "c", "d"}, 1)) ==
         "Deducting leaves 4 parts low. 1 line is still on the shopping list.");

  // Two lines drawing on the same item share what is on the shelf.
  auto shared = pickPlanAnalysis({{"100nF", "cap-100n", 30, {"C1"}}, {"0.1uF", "cap-100n", 30, {"C2"}}});
  recomputeBomTotals(shared, store.items());
  const auto sharedPlan = planBomPicks(shared, store);
  assert(sharedPlan.pieces == 41);
  assert(sharedPlan.stops.front().picks.size() == 2);

  // An analysis with no stock at all has no route.
  auto bare = pickPlanAnalysis({{"ESP32", "", 1, {"U1"}}});
  recomputeBomTotals(bare, store.items());
  assert(planBomPicks(bare, store).empty());
}

void testMatchingIgnoresPackageCodesAndPinCounts() {
  // Package codes and pin counts inside part names are not component values.
  vector<InventoryItem> items;
  InventoryItem cap;
  cap.id = "cap-100nf-0603";
  cap.partName = "CAP CER 100NF 16V X7R 0603";
  cap.category = "Capacitors";
  cap.quantity = 500;
  items.push_back(cap);

  InventoryItem header;
  header.id = "header-10";
  header.partName = "CONN HEADER 10 POS 2.54MM";
  header.category = "Connectors";
  header.quantity = 50;
  items.push_back(header);

  InventoryItem standoff;
  standoff.id = "standoff-m3";
  standoff.partName = "M3 STANDOFF 10MM";
  standoff.category = "Hardware";
  standoff.quantity = 20;
  items.push_back(standoff);

  InventoryItem resistor;
  resistor.id = "res-604-0603";
  resistor.partName = "RES 604 OHM 1% 0603";
  resistor.category = "Resistors";
  resistor.quantity = 100;
  items.push_back(resistor);

  KicadBomFile bom;
  bom.ok = true;
  const auto addLine = [&](const string& designation, const string& footprint) {
    BomLine line;
    line.designation = designation;
    line.footprint = footprint;
    line.designators = {"X1"};
    line.quantityPerBoard = 1;
    bom.lines.push_back(line);
  };
  addLine("604", "R_0603_1608Metric");
  addLine("10", "");
  addLine("300k", "R_0603_1608Metric");
  addLine("4R7", "R_0603_1608Metric");

  const auto analysis = analyzeBom(bom, items, 1, {});
  // The capacitor's 0603 must not become a 603 ohm candidate for a 604 ohm line.
  assert(analysis.matches[0].candidates.size() == 1);
  assert(analysis.matches[0].chosenItemId() == "res-604-0603");
  // "10 POS" is a pin count, so the 10 ohm line has no candidate.
  assert(analysis.matches[1].candidates.empty());
  assert(analysis.matches[2].candidates.empty());
  assert(analysis.matches[3].candidates.empty());
}

void testProjectStorePersistence() {
  const auto path = testTempRoot() / "inventatory-bom-projects-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  BomProject project;
  project.id = "bom-roundtrip";
  project.name = "Astro Arrow PCB R1 2.1";
  project.sourcePath = "C:/tmp/Astro_Arrow_PCB_R1_2.1.csv";
  project.boards = 3;
  project.createdAt = 1710000000;
  project.lastOpened = 1710000100;
  project.lastBuilt = 1710000200;
  project.bomText = kicadBom;  // multi-line, quoted, semicolon delimited
  project.overrides = {{"100nf|c06031608metric", "cap-100nf-0603"}, {"a=b;c", "weird|id"}};
  project.enrichment = {{"100uf|cpradiald50mmp250mm", "493-13399-ND"}};

  assert(saveBomProjects(path, {project}));
  vector<BomProject> loaded;
  assert(loadBomProjects(path, loaded));
  assert(loaded.size() == 1);
  assert(loaded.front().id == project.id);
  assert(loaded.front().name == project.name);
  assert(loaded.front().boards == 3);
  assert(loaded.front().lastBuilt == 1710000200);
  assert(loaded.front().bomText == kicadBom);
  assert(loaded.front().overrides == project.overrides);
  assert(loaded.front().enrichment == project.enrichment);

  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "UPDATE inventatory_bom_projects SET overrides='v1:malformed'"));
  }
  loaded.clear();
  assert(!loadBomProjects(path, loaded));

  // Saving is a full snapshot, so an empty list clears the table.
  assert(saveBomProjects(path, {}));
  vector<BomProject> empty;
  assert(loadBomProjects(path, empty));
  assert(empty.empty());

  filesystem::remove(path, cleanupError);
}

void testEnrichmentCacheRules() {
  // A failed DigiKey lookup must never be cached (it would stop the line from being retried);
  // only an authoritative answer is. The shortage export never shows the markers.
  assert(!bomEnrichmentEntry(BomLookupOutcome::Failed, "ignored").has_value());
  assert(!bomEnrichmentEntry(BomLookupOutcome::Failed, "").has_value());
  assert(bomEnrichmentEntry(BomLookupOutcome::Found, " 493-13399-ND ") == string("493-13399-ND"));
  assert(bomEnrichmentEntry(BomLookupOutcome::Found, "") == string(kBomEnrichmentNoMatch));
  assert(bomEnrichmentEntry(BomLookupOutcome::Found, "-") == string(kBomEnrichmentNoMatch));
  assert(bomEnrichmentEntry(BomLookupOutcome::NoMatch, "") == string(kBomEnrichmentNoMatch));

  map<string, string> enrichment = {{"kept", "493-13399-ND"},
                                    {"nomatch", kBomEnrichmentNoMatch},
                                    {"legacy", "-"},
                                    {"blank", ""}};
  assert(bomEnrichmentCached(enrichment, "kept"));
  assert(bomEnrichmentCached(enrichment, "nomatch"));
  assert(!bomEnrichmentCached(enrichment, "legacy"));  // stored by earlier versions for any failure
  assert(!bomEnrichmentCached(enrichment, "blank"));
  assert(!bomEnrichmentCached(enrichment, "absent"));

  assert(bomEnrichmentExportText("493-13399-ND") == "493-13399-ND");
  assert(bomEnrichmentExportText("-").empty());
  assert(bomEnrichmentExportText(kBomEnrichmentNoMatch).empty());
  assert(bomEnrichmentExportText("").empty());

  // The shortage export keeps markers out, cells formula-safe, and in-stock lines out.
  KicadBomFile shortageBom;
  shortageBom.ok = true;
  const auto addShortageLine = [&](const string& designation, const string& footprint, const string& designator,
                                   int quantity) {
    BomLine line;
    line.designation = designation;
    line.footprint = footprint;
    line.designators = {designator};
    line.quantityPerBoard = quantity;
    shortageBom.lines.push_back(line);
  };
  addShortageLine("100uF", "CP_Radial_D5.0mm_P2.50mm", "C1", 2);
  addShortageLine("10k", "R_0603_1608Metric", "R1", 1);
  addShortageLine("=SUM(1)", "", "U1", 3);
  addShortageLine("1k", "R_0603_1608Metric", "R2", 1);
  InventoryItem stocked;
  stocked.id = "stocked-1k";
  stocked.partName = "RES 1K OHM 0603";
  stocked.category = "Resistors";
  stocked.quantity = 10;
  stocked.parameters = {{"Resistance", "1 kOhms"}, {"Package / Case", "0603 (1608 Metric)"}};
  const auto shortageAnalysis = analyzeBom(shortageBom, {stocked}, 1, {});
  map<string, string> shortageEnrichment;
  shortageEnrichment[bomLineKey(shortageBom.lines[0])] = "493-13399-ND";
  shortageEnrichment[bomLineKey(shortageBom.lines[1])] = "-";
  shortageEnrichment[bomLineKey(shortageBom.lines[2])] = kBomEnrichmentNoMatch;
  const auto shortageCsv = buildBomShortageCsv(shortageAnalysis, shortageEnrichment);
  assert(shortageCsv.rows == 3);
  // A suggestion stored before verification existed is exported as "check before ordering".
  assert(shortageCsv.text ==
         "Designation,Footprint,Package,Designators,Needed,On hand,Suggested part,Supplier,Suggestion check\r\n"
         "\"100uF\",\"CP_Radial_D5.0mm_P2.50mm\",\"Radial 5.0mm\",\"C1\",2,0,\"493-13399-ND\",\"DigiKey\","
         "\"check before ordering\"\r\n"
         "\"10k\",\"R_0603_1608Metric\",\"0603\",\"R1\",1,0,\"\",\"\",\"\"\r\n"
         "\"\t=SUM(1)\",\"\",\"\",\"U1\",3,0,\"\",\"\",\"\"\r\n");
  assert(shortageCsv.text.find("\"-\"") == string::npos);

  // A verified suggestion is exported as verified, and the prefix never reaches the part number.
  map<string, string> verifiedEnrichment;
  verifiedEnrichment[bomLineKey(shortageBom.lines[0])] = bomEnrichmentEntry(BomLookupOutcome::Found, "493-13399-ND", true).value();
  const auto verifiedCsv = buildBomShortageCsv(shortageAnalysis, verifiedEnrichment);
  assert(verifiedCsv.text.find("\"493-13399-ND\",\"DigiKey\",\"verified\"") != string::npos);
  assert(verifiedCsv.text.find(kBomEnrichmentVerified) == string::npos);
  assert(bomEnrichmentPart(verifiedEnrichment[bomLineKey(shortageBom.lines[0])]) == "493-13399-ND");
  assert(bomEnrichmentVerified(verifiedEnrichment[bomLineKey(shortageBom.lines[0])]));
  assert(!bomEnrichmentVerified("493-13399-ND"));  // stored before verification existed
  assert(bomEnrichmentSupplier("493-13399-ND") == "DigiKey");

  // A TME suggestion has its own marker: the part reads back without it, and the supplier is TME.
  const auto tmeEntry = bomEnrichmentEntry(BomLookupOutcome::Found, "0ZCM0010FF2G", true, true).value();
  assert(bomEnrichmentPart(tmeEntry) == "0ZCM0010FF2G");
  assert(bomEnrichmentSupplier(tmeEntry) == "TME");
  assert(bomEnrichmentVerified(tmeEntry));
  assert(bomEnrichmentPart(bomEnrichmentEntry(BomLookupOutcome::Found, "0ZCM0010FF2G", false, true).value())
         == "0ZCM0010FF2G");
  assert(bomEnrichmentSupplier(kBomEnrichmentNoMatch).empty());
  map<string, string> tmeEnrichment;
  tmeEnrichment[bomLineKey(shortageBom.lines[0])] = tmeEntry;
  assert(buildBomShortageCsv(shortageAnalysis, tmeEnrichment).text.find("\"0ZCM0010FF2G\",\"TME\",\"verified\"") !=
         string::npos);

  // A line awaiting confirmation is listed with nothing on hand; its stock is not yet accepted.
  InventoryItem candidate;
  candidate.id = "res-1pct";
  candidate.partName = "RES 10K 1% 0402";
  candidate.quantity = 40;
  candidate.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem candidateTight = candidate;
  candidateTight.id = "res-01pct";
  candidateTight.partName = "RES 10K 0.1% 0402";
  const auto waitingAnalysis = analyzeBom(bomTestFile({bomTestLine("10k", "R0402", 3)}), {candidate, candidateTight}, 1, {});
  const auto waitingCsv = buildBomShortageCsv(waitingAnalysis, {});
  assert(waitingCsv.rows == 1);
  assert(waitingCsv.text.find(",3,0,") != string::npos);
}

void testBackupExportAndRestoreWorkflow() {
  const auto source = testTempRoot() / "inventatory-transfer-source";
  const auto bundle = testTempRoot() / "inventatory-transfer-bundle";
  const auto restoreTarget = testTempRoot() / "inventatory-transfer-restore-target";
  const auto invalidOptionalBundle = testTempRoot() / "inventatory-transfer-invalid-optional-bundle";
  const auto invalidBomBundle = testTempRoot() / "inventatory-transfer-invalid-bom-bundle";
  const auto settingsPath = testTempRoot() / "inventatory-transfer-settings.conf";
  const auto targetSettingsPath = testTempRoot() / "inventatory-transfer-target-settings.conf";
  const auto csv = testTempRoot() / "inventatory-transfer-export.csv";
  error_code cleanupError;
  filesystem::remove_all(source, cleanupError);
  filesystem::remove_all(bundle, cleanupError);
  filesystem::remove_all(invalidOptionalBundle, cleanupError);
  filesystem::remove_all(invalidBomBundle, cleanupError);
  filesystem::remove_all(restoreTarget, cleanupError);
  filesystem::remove(settingsPath, cleanupError);
  filesystem::remove(targetSettingsPath, cleanupError);
  filesystem::remove(csv, cleanupError);
  filesystem::create_directories(source);

  InventoryStore store;
  InventoryItem item;
  item.id = "transfer-item";
  item.partName = "Transfer resistor";
  item.manufacturer = "Inventatory Test";
  item.category = "Resistors";
  item.quantity = 12;
  item.location = "Drawer 1";
  item.lastUpdated = 1710000000;
  item.tags = {"test", "release"};
  item.parameters = {{"Resistance", "10k"}};
  item.notes = " =HYPERLINK(\"https://example.invalid\")";
  store.items().push_back(item);
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(source / "inventory.db"));
  assert(ensureInventoryCommitHistory(source / "inventory.db", store));
  InventoryStore changedStore = store;
  changedStore.items().front().quantity = 13;
  InventoryCommitDraft changedDraft;
  changedDraft.source = "manual";
  changedDraft.message = "Backup history fixture";
  assert(changedStore.saveWithCommit(source / "inventory.db", store, changedDraft));
  {
    ofstream(source / "activity.tsv") << "1710000000 \"test\" \"test activity\"\n";
    ofstream(source / "quick_labels.conf") << "quick_label_revision=1\n";
  }

  string error;
  assert(exportInventoryCsv(store, csv, error));
  ifstream exported(csv);
  const string exportedText((istreambuf_iterator<char>(exported)), istreambuf_iterator<char>());
  assert(exportedText.find("Transfer resistor") != string::npos);
  assert(exportedText.find("Quantity") != string::npos);
  assert(exportedText.find(",TME part,Mouser part") != string::npos);
  assert(exportedText.find("\"\t =HYPERLINK(\"\"https://example.invalid\"\")\"") != string::npos);
  // An export replaces the file whole, leaves no temp file, and reports a failed write.
  {
    error_code ignoredExportError;
    exported.close();  // Windows cannot replace a file that is still open
    {
      ofstream previousExport(csv, ios::binary | ios::trunc);
      previousExport << string("previous export that is longer than the new one ").append(4096, 'x');
    }
    assert(exportInventoryCsv(store, csv, error));
    {
      ifstream replacedExport(csv);  // same text mode as the baseline read
      assert(string((istreambuf_iterator<char>(replacedExport)), istreambuf_iterator<char>()) == exportedText);
    }
    size_t siblings = 0;
    for (const auto& entry : filesystem::directory_iterator(csv.parent_path())) {
      if (entry.path().filename().string().find(csv.filename().string()) == 0) ++siblings;
    }
    assert(siblings == 1);
    const auto blocked = testTempRoot() / "inventatory-transfer-export-blocked";
    filesystem::remove_all(blocked, ignoredExportError);
    filesystem::create_directories(blocked / "keep");
    assert(!exportInventoryCsv(store, blocked, error) && !error.empty());
    assert(filesystem::is_directory(blocked / "keep"));
    filesystem::remove_all(blocked, ignoredExportError);
  }
  assert(csvTextCell("=1+1") == "\"\t=1+1\"");
  assert(csvTextCell("+SUM(A1:A2)") == "\"\t+SUM(A1:A2)\"");
  assert(csvTextCell(" -1+1") == "\"\t -1+1\"");
  assert(csvTextCell("@SUM(A1:A2)") == "\"\t@SUM(A1:A2)\"");
  assert(csvTextCell("\n=1+1") == "\"\t\n=1+1\"");
  assert(csvTextCell("\xEF\xBC\x9D" "1+1") == "\"\t\xEF\xBC\x9D" "1+1\"");
  assert(csvTextCell("ordinary text") == "\"ordinary text\"");
  assert(csvTextCell("a,\"b\"") == "\"a,\"\"b\"\"\"");
  AppSettings backupSettings;
  backupSettings.dataDirectory = source;
  backupSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(settingsPath, backupSettings));
  const bool bundleCreated = createInventatoryBackup(source, settingsPath, bundle, "1.0.0", error);
  if (!bundleCreated) cerr << "Backup creation failed: " << error << '\n';
  assert(bundleCreated);
  assert(filesystem::exists(bundle / "manifest.tsv"));
  assert(filesystem::exists(bundle / "inventory.db"));
  assert(!filesystem::exists(bundle / "inventatory_scanner.conf"));
  assert(validateInventatoryBackup(bundle, error));
  {
    SqliteConnection bundleConnection;
    assert(openDatabaseReadOnly(bundle / "inventory.db", bundleConnection));
    SqliteStatement countStatement;
    assert(sqliteApi().prepare_v2(bundleConnection.db,
                                  "SELECT COUNT(*) FROM inventatory_inventory_commits", -1,
                                  &countStatement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(countStatement.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_int64(countStatement.stmt, 0) == 2);
  }
  {
    ifstream snapshotInput(bundle / "inventory.db", ios::binary);
    const string snapshotBytes((istreambuf_iterator<char>(snapshotInput)), istreambuf_iterator<char>());
    assert(validateInventatoryBackup(bundle, error));
    ifstream snapshotInputAgain(bundle / "inventory.db", ios::binary);
    const string snapshotBytesAgain((istreambuf_iterator<char>(snapshotInputAgain)), istreambuf_iterator<char>());
    assert(snapshotBytes == snapshotBytesAgain);
  }
  {
    ofstream extra(bundle / "unexpected.txt", ios::binary);
    extra << "must not be silently included";
    extra.close();
    assert(!validateInventatoryBackup(bundle, error));
    filesystem::remove(bundle / "unexpected.txt", cleanupError);
    assert(validateInventatoryBackup(bundle, error));
  }
  {
    ifstream manifestInput(bundle / "manifest.tsv", ios::binary);
    const string manifest((istreambuf_iterator<char>(manifestInput)), istreambuf_iterator<char>());
    ofstream malformed(bundle / "manifest.tsv", ios::binary | ios::trunc);
    malformed << manifest << "unknown\trow\n";
    malformed.close();
    assert(!validateInventatoryBackup(bundle, error));
    ofstream restoredManifest(bundle / "manifest.tsv", ios::binary | ios::trunc);
    restoredManifest << manifest;
    restoredManifest.close();
    assert(validateInventatoryBackup(bundle, error));
  }
  filesystem::create_directories(restoreTarget);
  InventoryStore protectedStore;
  InventoryItem protectedItem;
  protectedItem.id = "protected-restore-item";
  protectedItem.partName = "Protected current item";
  protectedStore.items().push_back(protectedItem);
  assert(protectedStore.save(restoreTarget / "inventory.db"));
  AppSettings targetSettings;
  targetSettings.dataDirectory = restoreTarget;
  assert(saveAppSettings(targetSettingsPath, targetSettings));
  {
    ofstream corrupt(bundle / "activity.tsv", ios::app);
    corrupt << "corrupt\n";
  }
  assert(!validateInventatoryBackup(bundle, error));
  assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error));
  InventoryStore unchangedStore;
  assert(unchangedStore.load(restoreTarget / "inventory.db"));
  assert(unchangedStore.items().front().id == "protected-restore-item");
  filesystem::remove_all(bundle, cleanupError);
  assert(createInventatoryBackup(source, settingsPath, bundle, "1.0.0", error));
  assert(validateInventatoryBackup(bundle, error));
  {
    ofstream malformedQuickLabels(source / "quick_labels.conf", ios::trunc);
    malformedQuickLabels << "quick_label_revision=1\nunknown=value\n";
    malformedQuickLabels.close();
    assert(!createInventatoryBackup(source, settingsPath, invalidOptionalBundle, "1.0.0", error));
    assert(!filesystem::exists(invalidOptionalBundle));
    ofstream validQuickLabels(source / "quick_labels.conf", ios::trunc);
    validQuickLabels << "quick_label_revision=1\n";
    validQuickLabels.close();
  }
  {
    SqliteConnection malformedBomConnection;
    assert(openDatabase(source / "inventory.db", malformedBomConnection));
    assert(execSql(malformedBomConnection,
                   "INSERT INTO inventatory_bom_projects "
                   "(id,name,source_path,boards,created_at,last_opened,last_built,bom_text,overrides,enrichment) "
                   "VALUES ('malformed-bom','Malformed BOM','',1,1710000000,1710000000,0,'R1','v1:malformed','')"));
  }
  assert(!createInventatoryBackup(source, settingsPath, invalidBomBundle, "1.0.0", error));
  assert(!filesystem::exists(invalidBomBundle));
  {
    SqliteConnection cleanupBomConnection;
    assert(openDatabase(source / "inventory.db", cleanupBomConnection));
    assert(execSql(cleanupBomConnection, "DELETE FROM inventatory_bom_projects WHERE id='malformed-bom'"));
  }
  {
    InventoryTransferTestHooks hooks;
    hooks.renamePath = [](const filesystem::path& sourcePath, const filesystem::path& targetPath, string& injectedError) {
      if (sourcePath.filename().u8string().find(".restore-staging-") != string::npos) {
        injectedError = "injected activation failure";
        return false;
      }
      error_code injectedFilesystemError;
      filesystem::rename(sourcePath, targetPath, injectedFilesystemError);
      if (injectedFilesystemError) {
        injectedError = injectedFilesystemError.message();
        return false;
      }
      return true;
    };
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks));
    InventoryStore stillProtected;
    assert(stillProtected.load(restoreTarget / "inventory.db"));
    assert(stillProtected.items().front().id == "protected-restore-item");
  }
  {
    InventoryTransferTestHooks hooks;
    hooks.saveSettings = [](const filesystem::path&, const AppSettings&, string& injectedError) {
      injectedError = "injected settings activation failure";
      return false;
    };
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks));
    InventoryStore stillProtected;
    assert(stillProtected.load(restoreTarget / "inventory.db"));
    assert(stillProtected.items().front().id == "protected-restore-item");
  }
  {
    InventoryTransferTestHooks hooks;
    bool replacementWorkspaceActive = false;
    hooks.removeAll = [](const filesystem::path& path, string& injectedError) {
      if (path.filename().u8string().find(".restore-old-data-") != string::npos) {
        injectedError = "injected cleanup failure";
        return false;
      }
      error_code injectedFilesystemError;
      filesystem::remove_all(path, injectedFilesystemError);
      if (injectedFilesystemError) {
        injectedError = injectedFilesystemError.message();
        return false;
      }
      return true;
    };
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks,
                                     &replacementWorkspaceActive));
    assert(replacementWorkspaceActive);
    assert(recoverInventatoryRestore(restoreTarget, targetSettingsPath, error));
  }
  {
    // cleanup_pending is the commit point; recovery must survive a crash after old data is gone.
    InventoryStore cleanupOldStore;
    InventoryItem cleanupOldItem;
    cleanupOldItem.id = "cleanup-old-item";
    cleanupOldItem.partName = "Cleanup old item";
    cleanupOldStore.items().push_back(cleanupOldItem);
    assert(cleanupOldStore.save(restoreTarget / "inventory.db"));
    InventoryTransferTestHooks hooks;
    hooks.removeAll = [](const filesystem::path& path, string& injectedError) {
      if (path.filename().u8string().find(".restore-old-") != string::npos &&
          path.filename().u8string().find(".restore-old-data-") == string::npos) {
        injectedError = "injected interruption after old-data cleanup";
        return false;
      }
      error_code removeError;
      filesystem::remove_all(path, removeError);
      if (removeError) {
        injectedError = removeError.message();
        return false;
      }
      return true;
    };
    bool replacementWorkspaceActive = false;
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks,
                                     &replacementWorkspaceActive));
    assert(replacementWorkspaceActive);
    assert(recoverInventatoryRestore(restoreTarget, targetSettingsPath, error));
    InventoryStore recoveredStore;
    assert(recoveredStore.load(restoreTarget / "inventory.db"));
    assert(recoveredStore.items().front().id == "transfer-item");
  }
  {
    // A crash after rollback artifacts are gone, but before journal removal, must stay recoverable.
    InventoryStore cleanupOldStore;
    InventoryItem cleanupOldItem;
    cleanupOldItem.id = "journal-cleanup-old-item";
    cleanupOldItem.partName = "Journal cleanup old item";
    cleanupOldStore.items().push_back(cleanupOldItem);
    assert(cleanupOldStore.save(restoreTarget / "inventory.db"));
    const auto targetJournal = targetSettingsPath.parent_path() /
                               filesystem::u8path(targetSettingsPath.filename().u8string() + ".restore-journal");
    InventoryTransferTestHooks hooks;
    hooks.removeAll = [&targetJournal](const filesystem::path& path, string& injectedError) {
      if (path == targetJournal) {
        injectedError = "injected journal cleanup interruption";
        return false;
      }
      error_code removeError;
      filesystem::remove_all(path, removeError);
      if (removeError) {
        injectedError = removeError.message();
        return false;
      }
      return true;
    };
    bool replacementWorkspaceActive = false;
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks,
                                     &replacementWorkspaceActive));
    assert(replacementWorkspaceActive);
    assert(filesystem::exists(targetJournal));
    assert(recoverInventatoryRestore(restoreTarget, targetSettingsPath, error));
    assert(!filesystem::exists(targetJournal));
    InventoryStore recoveredStore;
    assert(recoveredStore.load(restoreTarget / "inventory.db"));
    assert(recoveredStore.items().front().id == "transfer-item");
  }
  {
    // A failure after the settings backup is created must clean that artifact, not the active data.
    InventoryTransferTestHooks hooks;
    bool settingsBackupCreated = false;
    hooks.copyFile = [&targetSettingsPath, &settingsBackupCreated](const filesystem::path& sourcePath,
                                                                     const filesystem::path& targetPath,
                                                                     string& injectedError) {
      error_code injectedFilesystemError;
      filesystem::copy_file(sourcePath, targetPath, filesystem::copy_options::overwrite_existing,
                            injectedFilesystemError);
      if (injectedFilesystemError) {
        injectedError = injectedFilesystemError.message();
        return false;
      }
      if (sourcePath == targetSettingsPath) {
        settingsBackupCreated = true;
        injectedError = "injected settings-backup staging failure";
        return false;
      }
      return true;
    };
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks));
    assert(settingsBackupCreated);
    const auto targetJournal = targetSettingsPath.parent_path() /
                               filesystem::u8path(targetSettingsPath.filename().u8string() + ".restore-journal");
    assert(!filesystem::exists(targetJournal));
    for (const auto& entry : filesystem::directory_iterator(targetSettingsPath.parent_path())) {
      assert(entry.path().filename().u8string().find(targetSettingsPath.filename().u8string() + ".restore-old-") != 0);
    }
    InventoryStore stillProtected;
    assert(stillProtected.load(restoreTarget / "inventory.db"));
    assert(stillProtected.items().front().id == "transfer-item");
  }
  assert(restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error));
  InventoryStore restoredStore;
  assert(restoredStore.load(restoreTarget / "inventory.db"));
  assert(restoredStore.items().size() == 1);
  vector<InventoryCommit> restoredCommits;
  assert(loadInventoryCommits(restoreTarget / "inventory.db", restoredCommits));
  assert(restoredCommits.size() == 2);
  AppSettings restoredSettings;
  assert(loadAppSettings(targetSettingsPath, restoredSettings));
  assert(restoredSettings.dataDirectory == restoreTarget);
  assert(!filesystem::exists(restoreTarget / "manifest.tsv"));
  assert(!filesystem::exists(restoreTarget / "settings.conf"));

  {
    // Restore replaces only managed files; other data-folder entries must survive every outcome:
    // success, refusal, a failed move, and a crash followed by recovery.
    const auto tempRoot = testTempRoot();
    const auto keepTarget = tempRoot / "inventatory-transfer-preserve-target";
    const auto keepSettings = tempRoot / "inventatory-transfer-preserve-settings.conf";
    const auto keepJournal = tempRoot / "inventatory-transfer-preserve-settings.conf.restore-journal";
    const auto keepOutsideFile = tempRoot / "inventatory-transfer-preserve-outside.txt";
    const auto keepOutsideDir = tempRoot / "inventatory-transfer-preserve-outside-dir";
    const string targetName = keepTarget.filename().u8string();
    const string settingsName = keepSettings.filename().u8string();
    const auto writeBytes = [](const filesystem::path& path, const string& bytes) {
      filesystem::create_directories(path.parent_path());
      ofstream output(path, ios::binary | ios::trunc);
      output.write(bytes.data(), static_cast<streamsize>(bytes.size()));
    };
    const auto readBytes = [](const filesystem::path& path) {
      ifstream input(path, ios::binary);
      return string(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
    };
    const map<string, string> unmanagedFiles = {
        {"notes.txt", "datasheet notes\n"},
        {"sub/x.bin", string("\0\1\2\xff binary", 11)},
        {"sub/deeper/y.txt", "nested file"},
        {"Datasheets/part.pdf", "%PDF-1.4 not really"},
        {"inventory.db.bak", "a hand-made backup that only looks managed"},
        {"inventory-export.csv", "id,name\n1,thing\n"}};
    // Full, non-following picture of a tree so "unchanged" means unchanged.
    const auto snapshotTree = [&readBytes](const filesystem::path& root) {
      map<string, string> tree;
      for (filesystem::recursive_directory_iterator iterator(root), end; iterator != end; ++iterator) {
        const auto relative = filesystem::relative(iterator->path(), root).generic_u8string();
        const auto status = iterator->symlink_status();
        if (status.type() == filesystem::file_type::symlink) {
          tree[relative] = "L:" + filesystem::read_symlink(iterator->path()).generic_u8string();
        } else if (status.type() == filesystem::file_type::directory) {
          tree[relative] = "D";
        } else {
          tree[relative] = "F:" + readBytes(iterator->path());
        }
      }
      return tree;
    };
    const auto restoreArtifacts = [&]() {
      vector<string> artifacts;
      for (const auto& entry : filesystem::directory_iterator(tempRoot)) {
        const string name = entry.path().filename().u8string();
        if (name.find(".tmp-") != string::npos || name.find(".restore-copy-") != string::npos) continue;
        if (name.rfind(targetName + ".restore-", 0) == 0 || name.rfind(settingsName + ".restore-", 0) == 0) {
          artifacts.push_back(name);
        }
      }
      return artifacts;
    };
    const auto resetWorkspace = [&]() {
      error_code resetError;
      filesystem::remove_all(keepTarget, resetError);
      filesystem::remove_all(keepOutsideDir, resetError);
      filesystem::remove(keepOutsideFile, resetError);
      filesystem::remove(keepSettings, resetError);
      for (const auto& name : restoreArtifacts()) filesystem::remove_all(tempRoot / filesystem::u8path(name), resetError);
      filesystem::remove(keepJournal, resetError);
      filesystem::create_directories(keepTarget);
      InventoryStore original;
      InventoryItem originalItem;
      originalItem.id = "preserve-original";
      originalItem.partName = "Original item";
      original.items().push_back(originalItem);
      assert(original.save(keepTarget / "inventory.db"));
      writeBytes(keepTarget / "inventatory_scanner.conf", "old pairing identity");
      writeBytes(keepTarget / "inventatory-scanner-replay.state", "old replay state");
      for (const auto& file : unmanagedFiles) writeBytes(keepTarget / filesystem::u8path(file.first), file.second);
      filesystem::create_directories(keepTarget / "empty-folder");
#ifndef _WIN32
      writeBytes(keepOutsideFile, "outside the data folder");
      writeBytes(keepOutsideDir / "kept.txt", "outside folder content");
      filesystem::create_symlink(keepOutsideFile, keepTarget / "link-to-file");
      filesystem::create_directory_symlink(keepOutsideDir, keepTarget / "link-to-folder");
#endif
      AppSettings keepAppSettings;
      keepAppSettings.dataDirectory = keepTarget;
      assert(saveAppSettings(keepSettings, keepAppSettings));
    };
    const auto expectUnmanagedIntact = [&]() {
      for (const auto& file : unmanagedFiles) {
        const auto path = keepTarget / filesystem::u8path(file.first);
        assert(filesystem::is_regular_file(path));
        assert(readBytes(path) == file.second);
      }
      assert(filesystem::is_directory(keepTarget / "empty-folder"));
#ifndef _WIN32
      assert(filesystem::is_symlink(keepTarget / "link-to-file"));
      assert(filesystem::read_symlink(keepTarget / "link-to-file") == keepOutsideFile);
      assert(filesystem::is_symlink(keepTarget / "link-to-folder"));
      assert(readBytes(keepOutsideFile) == "outside the data folder");
      assert(readBytes(keepOutsideDir / "kept.txt") == "outside folder content");
#endif
    };
    const auto loadItemId = [&]() {
      InventoryStore loaded;
      assert(loaded.load(keepTarget / "inventory.db"));
      assert(loaded.items().size() == 1);
      return loaded.items().front().id;
    };
    // Real operations with injected crashes; each hook is counted so a crash can land at any step.
    struct CrashPlan {
      size_t operations = 0;
      size_t crashAt = 0;  // 1-based; 0 never crashes
      bool crashAfter = false;
      bool crashed = false;
    };
    const auto makeCrashHooks = [](CrashPlan& plan) {
      InventoryTransferTestHooks hooks;
      const auto step = [&plan](const function<bool()>& action) {
        const size_t index = ++plan.operations;
        const bool crashHere = plan.crashAt == index;
        if (crashHere && !plan.crashAfter) {
          plan.crashed = true;
          throw runtime_error("injected crash");
        }
        const bool ok = action();
        if (crashHere) {
          plan.crashed = true;
          throw runtime_error("injected crash");
        }
        return ok;
      };
      hooks.copyFile = [step](const filesystem::path& from, const filesystem::path& to, string& injected) {
        return step([&]() {
          error_code ec;
          filesystem::copy_file(from, to, filesystem::copy_options::overwrite_existing, ec);
          if (ec) injected = ec.message();
          return !ec;
        });
      };
      hooks.renamePath = [step](const filesystem::path& from, const filesystem::path& to, string& injected) {
        return step([&]() {
          error_code ec;
          filesystem::rename(from, to, ec);
          if (ec) injected = ec.message();
          return !ec;
        });
      };
      hooks.removeAll = [step](const filesystem::path& path, string& injected) {
        return step([&]() {
          error_code ec;
          filesystem::remove_all(path, ec);
          if (ec) injected = ec.message();
          return !ec;
        });
      };
      hooks.replaceFile = [step](const filesystem::path& from, const filesystem::path& to, string& injected) {
        return step([&]() {
          error_code ec;
          filesystem::rename(from, to, ec);
          if (ec) injected = ec.message();
          return !ec;
        });
      };
      return hooks;
    };

    // 1. Success: unmanaged entries are untouched, managed files are the
    //    backup's, and workspace-bound state of the old data is gone.
    resetWorkspace();
    assert(restoreInventatoryBackup(bundle, keepTarget, keepSettings, error));
    expectUnmanagedIntact();
    assert(loadItemId() == "transfer-item");
    assert(!filesystem::exists(keepTarget / "inventatory_scanner.conf"));
    assert(!filesystem::exists(keepTarget / "inventatory-scanner-replay.state"));
    assert(!filesystem::exists(keepTarget / "manifest.tsv"));
    assert(!filesystem::exists(keepTarget / "settings.conf"));
    assert(restoreArtifacts().empty());

    // 2. Names that collide with managed or bundle files are refused before
    //    anything is moved, and nothing is deleted.
    vector<pair<string, bool>> conflicts = {{"manifest.tsv", false}, {"settings.conf", false}, {"activity.tsv", true}};
#ifndef _WIN32
    // A case variant is a separate entry only on a case-sensitive filesystem; on Windows it would
    // be the managed file itself.
    conflicts.insert(conflicts.begin(), {"Inventory.DB", false});
#endif
    for (const auto& conflict : conflicts) {
      resetWorkspace();
      error_code conflictError;
      filesystem::remove(keepTarget / "inventatory-scanner-replay.state", conflictError);
      if (conflict.second) {
        filesystem::create_directories(keepTarget / filesystem::u8path(conflict.first));
        writeBytes(keepTarget / filesystem::u8path(conflict.first) / "inside.txt", "folder content");
      } else {
        writeBytes(keepTarget / filesystem::u8path(conflict.first), "user file");
      }
      const auto before = snapshotTree(keepTarget);
      bool replacementActive = true;
      assert(!restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, nullptr, &replacementActive));
      assert(!replacementActive);
      assert(error.find(conflict.first) != string::npos);
      assert(snapshotTree(keepTarget) == before);
      assert(restoreArtifacts().empty());
      assert(!filesystem::exists(keepJournal));
      assert(loadItemId() == "preserve-original");
    }

    // 3. A failed move of any unmanaged entry rolls back completely.
    for (size_t failingMove = 0; failingMove < 4; ++failingMove) {
      resetWorkspace();
      const auto before = snapshotTree(keepTarget);
      size_t seenMoves = 0;
      InventoryTransferTestHooks hooks;
      hooks.renamePath = [&](const filesystem::path& from, const filesystem::path& to, string& injected) {
        if (from.parent_path().filename().u8string().find(".restore-old-data-") != string::npos &&
            seenMoves++ == failingMove) {
          injected = "injected move failure";
          return false;
        }
        error_code ec;
        filesystem::rename(from, to, ec);
        if (ec) injected = ec.message();
        return !ec;
      };
      bool replacementActive = true;
      assert(!restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, &hooks, &replacementActive));
      assert(seenMoves > failingMove);
      assert(!replacementActive);
      assert(snapshotTree(keepTarget) == before);
      assert(restoreArtifacts().empty());
      assert(!filesystem::exists(keepJournal));
    }

    // 4. A crash before or after any single step leaves a state that startup
    //    recovery resolves without losing a byte of unmanaged data.
    resetWorkspace();
    CrashPlan countingPlan;
    {
      auto hooks = makeCrashHooks(countingPlan);
      assert(restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, &hooks));
    }
    assert(countingPlan.operations > 20);
    size_t committedRecoveries = 0;
    size_t rolledBackRecoveries = 0;
    for (size_t crashAt = 1; crashAt <= countingPlan.operations; ++crashAt) {
      for (const bool crashAfter : {false, true}) {
        resetWorkspace();
        CrashPlan plan;
        plan.crashAt = crashAt;
        plan.crashAfter = crashAfter;
        auto hooks = makeCrashHooks(plan);
        assert(!restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, &hooks));
        assert(plan.crashed);
        string recoveryError;
        const bool recovered = recoverInventatoryRestore(keepTarget, keepSettings, recoveryError);
        if (!recovered) {
          cerr << "recovery failed at step " << crashAt << (crashAfter ? " (after)" : " (before)") << ": "
               << recoveryError << '\n';
        }
        assert(recovered);
        expectUnmanagedIntact();
        if (crashAt == 1 && !crashAfter) {
          // Before the journal exists only the empty staging directory remains.
          for (const auto& name : restoreArtifacts()) {
            assert(name.find(".restore-staging-") != string::npos);
            assert(filesystem::is_empty(tempRoot / filesystem::u8path(name)));
          }
        } else {
          assert(restoreArtifacts().empty());
        }
        assert(!filesystem::exists(keepJournal));
        assert(!filesystem::exists(keepTarget / "manifest.tsv"));
        const auto itemId = loadItemId();
        assert(itemId == "preserve-original" || itemId == "transfer-item");
        if (itemId == "transfer-item") {
          ++committedRecoveries;
          assert(!filesystem::exists(keepTarget / "inventatory_scanner.conf"));
          assert(!filesystem::exists(keepTarget / "inventatory-scanner-replay.state"));
        } else {
          ++rolledBackRecoveries;
          assert(readBytes(keepTarget / "inventatory_scanner.conf") == "old pairing identity");
        }
      }
    }
    // Crashes before the commit point roll back, later ones complete; both outcomes must occur.
    assert(committedRecoveries > 0 && rolledBackRecoveries > 0);

    // 5. Cleanup moves leftover unmanaged entries into the workspace before deleting old data.
    //    On a name clash the protected data stays in place.
    const auto crashAtCleanupCommit = [&](const string& leftoverName) {
      resetWorkspace();
      InventoryTransferTestHooks hooks;
      hooks.replaceFile = [&](const filesystem::path& from, const filesystem::path& to, string& injected) {
        if (to == keepJournal && readBytes(from).find("cleanup_pending") != string::npos) {
          for (const auto& entry : filesystem::directory_iterator(tempRoot)) {
            if (entry.path().filename().u8string().rfind(targetName + ".restore-old-data-", 0) == 0) {
              writeBytes(entry.path() / filesystem::u8path(leftoverName), "left in protected data");
            }
          }
          throw runtime_error("injected crash");
        }
        error_code ec;
        filesystem::rename(from, to, ec);
        if (ec) injected = ec.message();
        return !ec;
      };
      assert(!restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, &hooks));
      assert(filesystem::exists(keepJournal));
    };
    crashAtCleanupCommit("late.txt");
    assert(recoverInventatoryRestore(keepTarget, keepSettings, error));
    expectUnmanagedIntact();
    assert(readBytes(keepTarget / "late.txt") == "left in protected data");
    assert(loadItemId() == "transfer-item");
    assert(restoreArtifacts().empty());
    crashAtCleanupCommit("notes.txt");
    assert(!recoverInventatoryRestore(keepTarget, keepSettings, error));
    assert(error.find("notes.txt") != string::npos);
    assert(filesystem::exists(keepJournal));
    expectUnmanagedIntact();
    bool leftoverKept = false;
    for (const auto& entry : filesystem::directory_iterator(tempRoot)) {
      if (entry.path().filename().u8string().rfind(targetName + ".restore-old-data-", 0) == 0) {
        assert(readBytes(entry.path() / "notes.txt") == "left in protected data");
        leftoverKept = true;
      }
    }
    assert(leftoverKept);

    error_code keepCleanupError;
    filesystem::remove_all(keepTarget, keepCleanupError);
    filesystem::remove_all(keepOutsideDir, keepCleanupError);
    filesystem::remove(keepOutsideFile, keepCleanupError);
    filesystem::remove(keepSettings, keepCleanupError);
    filesystem::remove(keepJournal, keepCleanupError);
    for (const auto& name : restoreArtifacts()) filesystem::remove_all(tempRoot / filesystem::u8path(name), keepCleanupError);
  }

  // If the protected old directory vanishes before rollback, the active destination stays intact.
  const auto missingOldTarget = testTempRoot() / "inventatory-transfer-missing-old-target";
  const auto missingOldSettings = testTempRoot() / "inventatory-transfer-missing-old-settings.conf";
  filesystem::remove_all(missingOldTarget, cleanupError);
  filesystem::remove(missingOldSettings, cleanupError);
  filesystem::create_directories(missingOldTarget);
  InventoryStore missingOldProtected;
  InventoryItem missingOldItem;
  missingOldItem.id = "protected-missing-old";
  missingOldItem.partName = "Protected missing-old item";
  missingOldProtected.items().push_back(missingOldItem);
  assert(missingOldProtected.save(missingOldTarget / "inventory.db"));
  AppSettings missingOldAppSettings;
  missingOldAppSettings.dataDirectory = missingOldTarget;
  assert(saveAppSettings(missingOldSettings, missingOldAppSettings));
  InventoryTransferTestHooks missingOldHooks;
  missingOldHooks.saveSettings = [missingOldTarget](const filesystem::path&, const AppSettings&, string& injectedError) {
    error_code removeError;
    for (const auto& entry : filesystem::directory_iterator(missingOldTarget.parent_path(), removeError)) {
      if (removeError) break;
      if (entry.path().filename().u8string().find(missingOldTarget.filename().u8string() + ".restore-old-data-") == 0) {
        filesystem::remove_all(entry.path(), removeError);
        break;
      }
    }
    injectedError = "injected settings activation failure after old-data loss";
    return false;
  };
  assert(!restoreInventatoryBackup(bundle, missingOldTarget, missingOldSettings, error, &missingOldHooks));
  InventoryStore stillActiveAfterLostRollback;
  assert(stillActiveAfterLostRollback.load(missingOldTarget / "inventory.db"));
  assert(stillActiveAfterLostRollback.items().front().id == "transfer-item");
  assert(!recoverInventatoryRestore(missingOldTarget, missingOldSettings, error));
  filesystem::remove_all(missingOldTarget, cleanupError);
  filesystem::remove(missingOldSettings, cleanupError);
  filesystem::remove(missingOldSettings.parent_path() /
                         filesystem::u8path(missingOldSettings.filename().u8string() + ".restore-journal"),
                     cleanupError);

  const auto preparedTarget = testTempRoot() / "inventatory-transfer-prepared-target";
  const auto preparedSettings = testTempRoot() / "inventatory-transfer-prepared-settings.conf";
  filesystem::remove_all(preparedTarget, cleanupError);
  filesystem::remove(preparedSettings, cleanupError);
  filesystem::create_directories(preparedTarget);
  InventoryStore preparedStore;
  InventoryItem preparedItem;
  preparedItem.id = "prepared-protected";
  preparedItem.partName = "Prepared protected item";
  preparedStore.items().push_back(preparedItem);
  assert(preparedStore.save(preparedTarget / "inventory.db"));
  AppSettings preparedAppSettings;
  preparedAppSettings.dataDirectory = preparedTarget;
  assert(saveAppSettings(preparedSettings, preparedAppSettings));
  InventoryTransferTestHooks preparedHooks;
  preparedHooks.copyFile = [](const filesystem::path&, const filesystem::path&, string& injectedError) {
    injectedError = "injected staging copy failure";
    return false;
  };
  preparedHooks.removeAll = [](const filesystem::path& path, string& injectedError) {
    if (path.filename().u8string().find(".restore-staging-") != string::npos) {
      injectedError = "injected staging cleanup failure";
      return false;
    }
    error_code removeError;
    filesystem::remove_all(path, removeError);
    if (removeError) {
      injectedError = removeError.message();
      return false;
    }
    return true;
  };
  assert(!restoreInventatoryBackup(bundle, preparedTarget, preparedSettings, error, &preparedHooks));
  InventoryStore preparedStillProtected;
  assert(preparedStillProtected.load(preparedTarget / "inventory.db"));
  assert(preparedStillProtected.items().front().id == "prepared-protected");
  assert(recoverInventatoryRestore(preparedTarget, preparedSettings, error));
  filesystem::remove_all(preparedTarget, cleanupError);
  filesystem::remove(preparedSettings, cleanupError);

  // Online backup captures the last committed WAL state, not an open writer's transaction.
  const auto liveBundle = testTempRoot() / "inventatory-transfer-live-bundle";
  filesystem::remove_all(liveBundle, cleanupError);
  SqliteConnection liveConnection;
  assert(openDatabase(source / "inventory.db", liveConnection));
  assert(execSql(liveConnection, "PRAGMA journal_mode=WAL"));
  assert(execSql(liveConnection, "BEGIN IMMEDIATE"));
  assert(execSql(liveConnection, "UPDATE inventatory_items SET quantity=999 WHERE id='transfer-item'"));
  assert(createInventatoryBackup(source, settingsPath, liveBundle, "1.0.0", error));
  InventoryStore liveSnapshot;
  assert(liveSnapshot.load(liveBundle / "inventory.db"));
  assert(liveSnapshot.items().front().quantity == 13);
  assert(execSql(liveConnection, "ROLLBACK"));
  filesystem::remove_all(liveBundle, cleanupError);

  filesystem::remove_all(source, cleanupError);
  filesystem::remove_all(bundle, cleanupError);
  filesystem::remove_all(restoreTarget, cleanupError);
  filesystem::remove(settingsPath, cleanupError);
  filesystem::remove(targetSettingsPath, cleanupError);
  filesystem::remove(csv, cleanupError);
}

void testBackupEmptyWorkspaceAndInvalidSources() {
  const auto root = testTempRoot();
  const auto emptySource = root / "inventatory-transfer-empty-source";
  const auto emptyBundle = root / "inventatory-transfer-empty-bundle";
  const auto noSchemaSource = root / "inventatory-transfer-no-schema-source";
  const auto noSchemaBundle = root / "inventatory-transfer-no-schema-bundle";
  const auto invalidBundle = root / "inventatory-transfer-invalid-bundle";
  const auto foreignBundle = root / "inventatory-transfer-foreign-bundle";
  const auto malformedBundle = root / "inventatory-transfer-malformed-bundle";
  const auto missingBundle = root / "inventatory-transfer-missing-bundle";
  const auto unicodeSource = root / filesystem::u8path("inventatory-transfer-źródło");
  const auto unicodeBundle = root / filesystem::u8path("inventatory-transfer-kopia-保存");
  const auto emptySettingsPath = root / "inventatory-transfer-empty-settings.conf";
  const auto noSchemaSettingsPath = root / "inventatory-transfer-no-schema-settings.conf";
  const auto unicodeSettingsPath = root / filesystem::u8path("inventatory-transfer-ustawienia-保存.conf");
  error_code cleanupError;
  const vector<filesystem::path> cleanupPaths = {emptySource,       emptyBundle,       noSchemaSource,
                                                 noSchemaBundle,     invalidBundle,     foreignBundle,
                                                 malformedBundle,    missingBundle,     unicodeSource,
                                                 unicodeBundle,      emptySettingsPath, noSchemaSettingsPath,
                                                 unicodeSettingsPath};
  for (const auto& path : cleanupPaths) filesystem::remove_all(path, cleanupError);
  filesystem::create_directories(emptySource);
  InventoryStore emptyStore;
  assert(emptyStore.save(emptySource / "inventory.db"));
  AppSettings emptySettings;
  emptySettings.dataDirectory = emptySource;
  emptySettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(emptySettingsPath, emptySettings));
  string error;
  const auto nestedDestination = emptySource / "unsafe-backup";
  assert(!createInventatoryBackup(emptySource, emptySettingsPath, nestedDestination, "1.0.0", error));
  assert(createInventatoryBackup(emptySource, emptySettingsPath, emptyBundle, "1.0.0", error));
  assert(validateInventatoryBackup(emptyBundle, error));
  assert(!restoreInventatoryBackup(emptyBundle, emptyBundle, emptySettingsPath, error));

  // A SQLite file without the Inventatory schema is refused, and the source is not modified.
  filesystem::create_directories(noSchemaSource);
  {
    SqliteConnection noSchemaConnection;
    assert(openDatabase(noSchemaSource / "inventory.db", noSchemaConnection));
    assert(execSql(noSchemaConnection, "CREATE TABLE foreign_table(value TEXT)"));
  }
  AppSettings noSchemaSettings;
  noSchemaSettings.dataDirectory = noSchemaSource;
  noSchemaSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(noSchemaSettingsPath, noSchemaSettings));
  ifstream noSchemaBefore(noSchemaSource / "inventory.db", ios::binary);
  const string noSchemaBytesBefore((istreambuf_iterator<char>(noSchemaBefore)), istreambuf_iterator<char>());
  assert(!createInventatoryBackup(noSchemaSource, noSchemaSettingsPath, noSchemaBundle, "1.0.0", error));
  ifstream noSchemaAfter(noSchemaSource / "inventory.db", ios::binary);
  const string noSchemaBytesAfter((istreambuf_iterator<char>(noSchemaAfter)), istreambuf_iterator<char>());
  assert(noSchemaBytesBefore == noSchemaBytesAfter);
  assert(!filesystem::exists(noSchemaBundle));

  const auto rewriteInventoryManifest = [](const filesystem::path& bundle, uintmax_t size, const string& hash) {
    ifstream input(bundle / "manifest.tsv", ios::binary);
    const string original((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
    const string prefix = "file\tinventory.db\t";
    const auto start = original.find(prefix);
    if (start == string::npos) return false;
    const auto end = original.find('\n', start);
    const string replacement = prefix + to_string(size) + '\t' + hash;
    string rewritten = original.substr(0, start) + replacement;
    if (end != string::npos) rewritten += original.substr(end);
    ofstream output(bundle / "manifest.tsv", ios::binary | ios::trunc);
    output << rewritten;
    output.close();
    return static_cast<bool>(output);
  };
  const string emptyHash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  const string foreignHash = "656771905e1ef731f65cd0a0d9fb061238380a1a012e6abdf846ecc7d2ea36fd";
  filesystem::copy(emptyBundle, invalidBundle, filesystem::copy_options::recursive, cleanupError);
  assert(!cleanupError);
  ofstream zeroDatabase(invalidBundle / "inventory.db", ios::binary | ios::trunc);
  zeroDatabase.close();
  assert(rewriteInventoryManifest(invalidBundle, 0, emptyHash));
  ifstream zeroBefore(invalidBundle / "inventory.db", ios::binary);
  const string zeroBytesBefore((istreambuf_iterator<char>(zeroBefore)), istreambuf_iterator<char>());
  assert(!validateInventatoryBackup(invalidBundle, error));
  ifstream zeroAfter(invalidBundle / "inventory.db", ios::binary);
  const string zeroBytesAfter((istreambuf_iterator<char>(zeroAfter)), istreambuf_iterator<char>());
  assert(zeroBytesBefore == zeroBytesAfter);

  filesystem::copy(emptyBundle, foreignBundle, filesystem::copy_options::recursive, cleanupError);
  assert(!cleanupError);
  ofstream foreignDatabase(foreignBundle / "inventory.db", ios::binary | ios::trunc);
  foreignDatabase << "foreign";
  foreignDatabase.close();
  assert(rewriteInventoryManifest(foreignBundle, 7, foreignHash));
  ifstream foreignBefore(foreignBundle / "inventory.db", ios::binary);
  const string foreignBytesBefore((istreambuf_iterator<char>(foreignBefore)), istreambuf_iterator<char>());
  assert(!validateInventatoryBackup(foreignBundle, error));
  ifstream foreignAfter(foreignBundle / "inventory.db", ios::binary);
  const string foreignBytesAfter((istreambuf_iterator<char>(foreignAfter)), istreambuf_iterator<char>());
  assert(foreignBytesBefore == foreignBytesAfter);

  filesystem::copy(emptyBundle, malformedBundle, filesystem::copy_options::recursive, cleanupError);
  assert(!cleanupError);
  ifstream manifestInput(malformedBundle / "manifest.tsv", ios::binary);
  const string validManifest((istreambuf_iterator<char>(manifestInput)), istreambuf_iterator<char>());
  const vector<string> badRows = {"inventatory_backup_format\t1\n", "application_version\t1.0.0\n",
                                  "file\tactivity.tsv\tnot-a-size\t" + string(64, '0') + "\n",
                                  "file\tinventory.db\t0\tbad\n", "file\tinventory.db\t0\t" + emptyHash + "\n"};
  for (const auto& badRow : badRows) {
    ofstream output(malformedBundle / "manifest.tsv", ios::binary | ios::trunc);
    output << validManifest << badRow;
    output.close();
    assert(!validateInventatoryBackup(malformedBundle, error));
  }
  ofstream restoreManifest(malformedBundle / "manifest.tsv", ios::binary | ios::trunc);
  restoreManifest << validManifest;
  restoreManifest.close();
  string uppercaseManifest = validManifest;
  size_t lineStart = 0;
  while (lineStart < uppercaseManifest.size()) {
    const auto lineEnd = uppercaseManifest.find('\n', lineStart);
    const auto end = lineEnd == string::npos ? uppercaseManifest.size() : lineEnd;
    if (uppercaseManifest.compare(lineStart, 5, "file\t") == 0) {
      const auto hashStart = uppercaseManifest.rfind('\t', end == 0 ? 0 : end - 1);
      if (hashStart != string::npos && hashStart >= lineStart) {
        transform(uppercaseManifest.begin() + static_cast<ptrdiff_t>(hashStart + 1),
                  uppercaseManifest.begin() + static_cast<ptrdiff_t>(end), uppercaseManifest.begin() +
                  static_cast<ptrdiff_t>(hashStart + 1),
                  [](unsigned char ch) { return static_cast<char>(toupper(ch)); });
      }
    }
    if (lineEnd == string::npos) break;
    lineStart = lineEnd + 1;
  }
  ofstream uppercaseOutput(malformedBundle / "manifest.tsv", ios::binary | ios::trunc);
  uppercaseOutput << uppercaseManifest;
  uppercaseOutput.close();
  assert(validateInventatoryBackup(malformedBundle, error));
  ofstream restoreManifestAgain(malformedBundle / "manifest.tsv", ios::binary | ios::trunc);
  restoreManifestAgain << validManifest;
  restoreManifestAgain.close();
  filesystem::copy(emptyBundle, missingBundle, filesystem::copy_options::recursive, cleanupError);
  assert(!cleanupError);
  filesystem::remove(missingBundle / "settings.conf", cleanupError);
  assert(!validateInventatoryBackup(missingBundle, error));

  ofstream secret(emptySource / "inventatory_scanner.conf", ios::binary);
  secret << "token=must-not-leak";
  secret.close();
  const auto secretBundle = root / "inventatory-transfer-secret-bundle";
  filesystem::remove_all(secretBundle, cleanupError);
  assert(createInventatoryBackup(emptySource, emptySettingsPath, secretBundle, "1.0.0", error));
  assert(!filesystem::exists(secretBundle / "inventatory_scanner.conf"));
  InventoryTransferTestHooks copyFailureHooks;
  copyFailureHooks.copyFile = [](const filesystem::path&, const filesystem::path&, string& injectedError) {
    injectedError = "injected copy failure";
    return false;
  };
  const auto failedBundle = root / "inventatory-transfer-failed-bundle";
  filesystem::remove_all(failedBundle, cleanupError);
  ofstream optionalFile(emptySource / "activity.tsv", ios::binary);
  optionalFile << "activity";
  optionalFile.close();
  assert(!createInventatoryBackup(emptySource, emptySettingsPath, failedBundle, "1.0.0", error,
                                  &copyFailureHooks));
  assert(!filesystem::exists(failedBundle));

  filesystem::create_directories(unicodeSource);
  InventoryStore unicodeStore;
  assert(unicodeStore.save(unicodeSource / "inventory.db"));
  AppSettings unicodeSettings;
  unicodeSettings.dataDirectory = unicodeSource;
  unicodeSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(unicodeSettingsPath, unicodeSettings));
  assert(createInventatoryBackup(unicodeSource, unicodeSettingsPath, unicodeBundle, "1.0.0", error));
  assert(validateInventatoryBackup(unicodeBundle, error));

  for (const auto& path : cleanupPaths) filesystem::remove_all(path, cleanupError);
  filesystem::remove_all(secretBundle, cleanupError);
  filesystem::remove_all(failedBundle, cleanupError);
}

void testBackupBundleEnumerationFailure() {
  namespace transferDetail = inventatory::inventory_transfer_detail;
  const auto root = testTempRoot() / ("inventatory-transfer-enumerate-test-" + to_string(getpid()));
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  filesystem::create_directories(root);
  const vector<transferDetail::BackupEntry> noEntries;
  string error;
  // A bundle folder that does not exist cannot be scanned, so validation must not pass.
  assert(!transferDetail::validateEntries(root / "missing-bundle", noEntries, error));
  assert(error.rfind("Unable to enumerate backup bundle", 0) == 0);
  // A regular file is not a folder and fails the same way.
  const auto notFolder = root / "not-a-folder";
  {
    ofstream output(notFolder, ios::binary);
    output << "data";
  }
  error.clear();
  assert(!transferDetail::validateEntries(notFolder, noEntries, error));
  assert(error.rfind("Unable to enumerate backup bundle", 0) == 0);
  filesystem::remove_all(root, cleanupError);
}

void testDeviceEventInboxRecovery() {
  const auto path = testTempRoot() / "inventatory-device-event-recovery-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore store;
  InventoryItem item;
  item.id = "event-recovery-item";
  item.machineCode = "0007";
  item.partName = "Recovery part";
  item.quantity = 1;
  store.items().push_back(item);
  assert(store.save(path));

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "recovery-sync";
  request.deviceId = "r1-recovery";
  request.firmwareVersion = "0.1.0";
  request.mode = "ready";
  request.rssi = -40;
  request.queueDepth = 1;
  request.events = {{"recovery-event", "inventory.adjust", "9999", 1, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));
  const auto pending = loadPendingDeviceSyncEvents(path);
  assert(pending.size() == 1);
  assert(pending.front().deviceId == "r1-recovery");

  DeviceSyncResult failed;
  failed.resultId = "recovery-event-result";
  failed.eventId = "recovery-event";
  failed.status = "failed";
  failed.code = "unknown_item";
  failed.message = "Unknown machine code";
  assert(completeDeviceSyncEvent(store, path, failed));
  const auto failedRecords = loadDeviceSyncEventRecords(path);
  assert(failedRecords.size() == 1);
  assert(failedRecords.front().resultStatus == "failed");

  size_t retried = 0;
  assert(retryFailedDeviceSyncEvents(path, retried));
  assert(retried == 1);
  assert(loadPendingDeviceSyncEvents(path).size() == 1);
  assert(completeDeviceSyncEvent(store, path, failed));
  size_t discarded = 0;
  assert(discardFailedDeviceSyncEvents(path, discarded));
  assert(discarded == 1);
  assert(loadDeviceSyncEventRecords(path).empty());
  filesystem::remove(path, cleanupError);
}

void testOpenDatabaseCreatesParentDirectories() {
  error_code cleanupError;
  const auto tempDir = testTempRoot() / ("inventatory-test-createdir-" + to_string(time(nullptr)));
  filesystem::remove_all(tempDir, cleanupError);
  const auto dbPath = tempDir / "nested" / "subfolder" / "inventory.db";
  assert(!filesystem::exists(dbPath.parent_path()));

  {
    SqliteConnection connection;
    assert(openDatabase(dbPath, connection));
    assert(connection.db != nullptr);
    assert(filesystem::is_directory(dbPath.parent_path()));
    assert(filesystem::is_regular_file(dbPath));
    assert(ensureInventoryDatabaseSchema(connection));
  }

  InventoryStore current;
  assert(ensureInventoryCommitHistory(dbPath, current));
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(dbPath, commits));
  assert(commits.size() == 1);
  assert(commits.front().message == "Initial inventory");

  filesystem::remove_all(tempDir, cleanupError);
}

void testInstanceStopSteps() {
  // The shared ask-wait-force sequence, driven by fakes so it runs on every platform.
  {
    int asks = 0;
    const InstanceStopSteps none{[] { return false; }, [&asks] { return ++asks > 0; }, [] { return false; }};
    assert(stopInstance(none, 100, 100) == BackgroundStopResult::NotRunning);
    assert(asks == 0);
  }
  {
    bool running = true;
    bool forced = false;
    const InstanceStopSteps polite{[&running] { return running; }, [&running] { running = false; return true; },
                                   [&forced] { forced = true; return true; }};
    assert(stopInstance(polite, 1000, 100) == BackgroundStopResult::Stopped);
    assert(!forced);
  }
  {
    bool running = true;
    const InstanceStopSteps stubborn{[&running] { return running; }, [] { return true; },
                                     [&running] { running = false; return true; }};
    assert(stopInstance(stubborn, 50, 100) == BackgroundStopResult::Forced);
  }
  {
    const InstanceStopSteps stuck{[] { return true; }, [] { return true; }, [] { return true; }};
    assert(stopInstance(stuck, 20, 20) == BackgroundStopResult::Failed);
    const InstanceStopSteps unkillable{[] { return true; }, [] { return true; }, [] { return false; }};
    assert(stopInstance(unkillable, 20, 20) == BackgroundStopResult::Failed);
  }
}

#ifndef _WIN32
void testOtherWindowTakeover() {
  // A second launch takes the workspace from a window that answers, and from one that does not.
  const auto runtimeRoot = testTempRoot() / ("inventatory-window-takeover-test-" + to_string(getpid()));
  filesystem::create_directories(runtimeRoot);
  filesystem::permissions(runtimeRoot, filesystem::perms::owner_all, filesystem::perm_options::replace);
  const ScopedEnvironment runtimeDirectory("XDG_RUNTIME_DIR", runtimeRoot.string());

  // A child owns the window lock. It exits 0 only when it quit because of a handover request.
  const auto spawnWindow = [](bool stubborn) {
    int ready[2]{};
    assert(pipe(ready) == 0);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
      close(ready[0]);
      BackgroundController window;
      if (!window.acquireSingleInstance(false)) _exit(2);
      atomic<bool> quit{false};
      if (!window.start(false, false, [&quit] { quit.store(true); })) _exit(3);
      if (stubborn) signal(SIGUSR1, SIG_IGN);
      const char go = 1;
      if (write(ready[1], &go, 1) != 1) _exit(4);
      close(ready[1]);
      for (int tick = 0; tick < 3000 && (stubborn || !quit.load()); ++tick) {
        this_thread::sleep_for(chrono::milliseconds(10));
      }
      const bool handedOver = window.handoverRequested();
      window.stop();
      _exit(handedOver ? 0 : 6);
    }
    close(ready[1]);
    char go = 0;
    assert(read(ready[0], &go, 1) == 1);
    close(ready[0]);
    return child;
  };

  {
    BackgroundController launcher;
    assert(launcher.stopInteractiveInstance(200, 200) == BackgroundStopResult::NotRunning);
  }
  {
    const pid_t child = spawnWindow(false);
    BackgroundController launcher;
    assert(!launcher.acquireSingleInstance(false));
    assert(launcher.stopInteractiveInstance(5000, 1000) == BackgroundStopResult::Stopped);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(launcher.acquireSingleInstance(false));
    launcher.stop();
  }
  {
    const pid_t child = spawnWindow(true);
    BackgroundController launcher;
    assert(launcher.stopInteractiveInstance(500, 2000) == BackgroundStopResult::Forced);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(launcher.acquireSingleInstance(false));
    launcher.stop();
  }
  error_code cleanupError;
  filesystem::remove_all(runtimeRoot, cleanupError);
}

void testHandoverRequestClosesWindow() {
  // Private runtime directory, so an open UI or service cannot hold these locks.
  const auto runtimeRoot = testTempRoot() / ("inventatory-signal-test-" + to_string(getpid()));
  filesystem::create_directories(runtimeRoot);
  filesystem::permissions(runtimeRoot, filesystem::perms::owner_all, filesystem::perm_options::replace);
  const ScopedEnvironment runtimeDirectory("XDG_RUNTIME_DIR", runtimeRoot.string());
  BackgroundController controller;
  assert(controller.acquireSingleInstance(false));
  atomic<bool> quit{false};  // Set by the controller's own thread.
  assert(controller.start(false, false, [&quit] { quit.store(true); }));
  assert(!controller.handoverRequested());
  assert(controller.requestInteractiveHandover());
  for (int tick = 0; tick < 500 && !quit.load(); ++tick) this_thread::sleep_for(chrono::milliseconds(10));
  assert(quit.load());
  assert(controller.handoverRequested());
  controller.stop();
  error_code signalCleanupError;
  filesystem::remove_all(runtimeRoot, signalCleanupError);
}

void testBackgroundServiceWaitsForWorkspace() {
  // A service started while a terminal owns the workspace waits, then takes it on release.
  const auto runtimeRoot = testTempRoot() / ("inventatory-wait-test-" + to_string(getpid()));
  filesystem::create_directories(runtimeRoot);
  filesystem::permissions(runtimeRoot, filesystem::perms::owner_all, filesystem::perm_options::replace);
  const ScopedEnvironment runtimeDirectory("XDG_RUNTIME_DIR", runtimeRoot.string());

  BackgroundController terminal;
  assert(terminal.acquireSingleInstance(false));
  thread releaser([&terminal] {
    this_thread::sleep_for(chrono::milliseconds(400));
    terminal.stop();
  });
  const auto waitBegan = chrono::steady_clock::now();
  BackgroundController service;
  service.waitForWorkspaceRelease();
  assert(chrono::steady_clock::now() - waitBegan >= chrono::milliseconds(300));
  releaser.join();
  assert(!service.interactiveInstanceRunning());
  assert(service.acquireSingleInstance(true));
  service.stop();
  error_code cleanupError;
  filesystem::remove_all(runtimeRoot, cleanupError);
}

void testBackgroundServiceTakeover() {
  // Background-service takeover, in a private runtime directory so no real service is touched.
  const auto runtimeRoot = testTempRoot() / ("inventatory-takeover-test-" + to_string(getpid()));
  filesystem::create_directories(runtimeRoot);
  filesystem::permissions(runtimeRoot, filesystem::perms::owner_all, filesystem::perm_options::replace);
  const ScopedEnvironment runtimeDirectory("XDG_RUNTIME_DIR", runtimeRoot.string());

  {
    BackgroundController none;
    assert(!none.backgroundServiceRunning());
    assert(none.stopBackgroundService(200, 200) == BackgroundStopResult::NotRunning);
  }

  // A child owns the background lock; a stubborn one ignores SIGTERM, like a stuck service.
  const auto spawnService = [&](bool stubborn) {
    int ready[2]{};
    assert(pipe(ready) == 0);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
      close(ready[0]);
      BackgroundController service;
      if (!service.acquireSingleInstance(true)) _exit(2);
      atomic<bool> quit{false};
      if (!service.start(true, true, [&quit] { quit.store(true); })) _exit(3);
      if (stubborn) signal(SIGTERM, SIG_IGN);
      const char go = 1;
      if (write(ready[1], &go, 1) != 1) _exit(4);
      close(ready[1]);
      for (int tick = 0; tick < 3000 && (stubborn || !quit.load()); ++tick) {
        this_thread::sleep_for(chrono::milliseconds(10));
      }
      service.stop();
      _exit(stubborn ? 5 : 0);
    }
    close(ready[1]);
    char go = 0;
    assert(read(ready[0], &go, 1) == 1);
    close(ready[0]);
    return child;
  };

  {
    const pid_t child = spawnService(false);
    BackgroundController launcher;
    assert(launcher.backgroundServiceRunning());
    assert(launcher.stopBackgroundService(5000, 1000) == BackgroundStopResult::Stopped);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(!launcher.backgroundServiceRunning());
  }
  {
    const pid_t child = spawnService(true);
    BackgroundController launcher;
    int reported = 0;
    assert(launcher.stopBackgroundService(1500, 2000, [&reported](int) { ++reported; }) ==
           BackgroundStopResult::Forced);
    assert(reported >= 1);  // the countdown callback fires while waiting; how often depends on timing
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(!launcher.backgroundServiceRunning());
  }
  {
    // A stale PID that belongs to some other program must never be signalled.
    const auto lockFile = runtimeRoot / "inventatory" / "background.lock";
    const int descriptor = open(lockFile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    assert(descriptor >= 0);
    assert(flock(descriptor, LOCK_EX | LOCK_NB) == 0);
    const pid_t sleeper = fork();
    assert(sleeper >= 0);
    if (sleeper == 0) {
      close(descriptor);
      execlp("sleep", "sleep", "30", static_cast<char*>(nullptr));
      _exit(127);
    }
    // Until it has exec'd, the child still is a copy of this test program.
    for (int tick = 0; tick < 200; ++tick) {
      error_code linkError;
      if (filesystem::read_symlink("/proc/" + to_string(sleeper) + "/exe", linkError).filename() != filesystem::read_symlink("/proc/self/exe").filename()) break;
      this_thread::sleep_for(chrono::milliseconds(10));
    }
    const auto text = to_string(sleeper) + "\n";
    assert(ftruncate(descriptor, 0) == 0 && write(descriptor, text.data(), text.size()) == static_cast<ssize_t>(text.size()));
    BackgroundController launcher;
    assert(launcher.backgroundServiceRunning());
    assert(!launcher.requestBackgroundServiceQuit());
    assert(!launcher.forceStopBackgroundService());
    assert(kill(sleeper, 0) == 0);
    kill(sleeper, SIGKILL);
    waitpid(sleeper, nullptr, 0);
    close(descriptor);
  }
  {
    // SIGHUP from a closed terminal must reach the quit callback, not kill the process first.
    BackgroundController controller;
    assert(controller.acquireSingleInstance(false));
    atomic<bool> quit{false};
    assert(controller.start(false, false, [&quit] { quit.store(true); }));
    assert(raise(SIGHUP) == 0);
    for (int tick = 0; tick < 100 && !quit.load(); ++tick) this_thread::sleep_for(chrono::milliseconds(10));
    assert(quit.load());
    controller.stop();
  }
  {
    // Turning background mode off keeps the running TUI's lock and shutdown handling until exit.
    const auto handlerOf = [](int signalNumber) {
      struct sigaction current{};
      assert(sigaction(signalNumber, nullptr, &current) == 0);
      return current.sa_handler;
    };
    // A second launch must find the running instance and be refused the workspace.
    // A forked child stands in for it, so no teardown resets our signal handlers.
    const auto secondLaunchBlocked = [] {
      const pid_t child = fork();
      assert(child >= 0);
      if (child == 0) {
        BackgroundController second;
        if (!second.interactiveInstanceRunning()) _exit(2);
        _exit(second.acquireSingleInstance(false) ? 1 : 0);
      }
      int status = 0;
      assert(waitpid(child, &status, 0) == child);
      return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    };
    const auto hangupBefore = handlerOf(SIGHUP);
    const auto terminateBefore = handlerOf(SIGTERM);
    const auto interruptBefore = handlerOf(SIGINT);

    BackgroundController controller;
    assert(controller.acquireSingleInstance(false));
    atomic<int> quits{0};
    assert(controller.start(true, false, [&quits] { ++quits; }));
    assert(controller.enabled());

    controller.disableBackgroundMode();
    assert(!controller.enabled());
    controller.disableBackgroundMode();  // idempotent
    assert(secondLaunchBlocked());
    assert(handlerOf(SIGHUP) != hangupBefore);
    assert(handlerOf(SIGTERM) != terminateBefore);
    assert(handlerOf(SIGINT) != interruptBefore);
    // The handover request and terminal-close/kill still reach the original callback.
    assert(controller.requestInteractiveHandover());
    for (int tick = 0; tick < 100 && quits.load() == 0; ++tick) this_thread::sleep_for(chrono::milliseconds(10));
    assert(quits.load() == 1);
    assert(raise(SIGHUP) == 0);
    for (int tick = 0; tick < 100 && quits.load() == 1; ++tick) this_thread::sleep_for(chrono::milliseconds(10));
    assert(quits.load() == 2);
    assert(raise(SIGTERM) == 0);
    for (int tick = 0; tick < 100 && quits.load() == 2; ++tick) this_thread::sleep_for(chrono::milliseconds(10));
    assert(quits.load() == 3);

    // Re-enabling in the same session keeps the lock and one signal thread.
    atomic<int> laterQuits{0};
    assert(controller.start(true, false, [&laterQuits] { ++laterQuits; }));
    assert(controller.enabled());
    assert(controller.requestInteractiveHandover());
    for (int tick = 0; tick < 100 && laterQuits.load() == 0; ++tick) this_thread::sleep_for(chrono::milliseconds(10));
    assert(laterQuits.load() == 1);
    assert(raise(SIGHUP) == 0);
    for (int tick = 0; tick < 100 && laterQuits.load() == 1; ++tick) this_thread::sleep_for(chrono::milliseconds(10));
    assert(laterQuits.load() == 2);
    assert(secondLaunchBlocked());

    // Process shutdown still releases everything exactly once.
    controller.stop();
    controller.stop();
    assert(!controller.enabled());
    assert(handlerOf(SIGHUP) == hangupBefore);
    assert(handlerOf(SIGTERM) == terminateBefore);
    assert(handlerOf(SIGINT) == interruptBefore);
    BackgroundController next;
    assert(!next.interactiveInstanceRunning());
    assert(next.acquireSingleInstance(false));
    next.stop();
  }

  error_code runtimeCleanupError;
  filesystem::remove_all(runtimeRoot, runtimeCleanupError);
}

void testSystemdUnitRegistration() {
  // The unit is rewritten and reloaded only on change, and keeps its registered executable.
  const auto root = testTempRoot() / ("inventatory-unit-test-" + to_string(getpid()));
  filesystem::create_directories(root / "bin");
  filesystem::create_directories(root / "config");
  const auto log = root / "systemctl.log";
  {
    ofstream shim(root / "bin" / "systemctl");
    shim << "#!/bin/sh\necho \"$*\" >> '" << log.string() << "'\nexit 0\n";
  }
  filesystem::permissions(root / "bin" / "systemctl", filesystem::perms::owner_all, filesystem::perm_options::replace);
  const ScopedEnvironment shimmedPath("PATH", (root / "bin").string() + ":" + (getenv("PATH") != nullptr ? getenv("PATH") : ""));
  const ScopedEnvironment configHome("XDG_CONFIG_HOME", (root / "config").string());

  const auto countLines = [&log](const string& needle) {
    ifstream stream(log);
    string line;
    int count = 0;
    while (getline(stream, line)) count += line.find(needle) != string::npos ? 1 : 0;
    return count;
  };
  string unitError;
  const auto unit = root / "config" / "systemd" / "user" / "inventatory-background.service";
  assert(!startBackgroundServiceUnit(unitError));  // not registered yet
  assert(setBackgroundStartupEnabled(true, unitError));
  assert(filesystem::is_regular_file(unit));
  assert(countLines("daemon-reload") == 1 && countLines("enable") == 1);
  struct stat first{}, second{};
  assert(stat(unit.c_str(), &first) == 0);
  assert(setBackgroundStartupEnabled(true, unitError));
  assert(stat(unit.c_str(), &second) == 0);
  assert(first.st_ino == second.st_ino);
  assert(countLines("daemon-reload") == 1 && countLines("--user enable") == 1);

  ifstream unitStream(unit);
  const string unitText((istreambuf_iterator<char>(unitStream)), istreambuf_iterator<char>());
  assert(unitText.find("After=network-online.target") == string::npos);
  assert(unitText.find("TimeoutStopSec=15") != string::npos);
  assert(unitText.find("--background") != string::npos);
  // A clean exit, such as SIGTERM from `pkill -x inventatory`, is never restarted on-failure.
  assert(unitText.find("\nRestart=always\n") != string::npos);
  assert(unitText.find("Restart=on-failure") == string::npos);
  assert(unitText.find("\nRestartSec=5\n") != string::npos);

  // An existing registration that still resolves keeps its executable.
  {
    ofstream other(root / "other-binary");
    other << "#!/bin/sh\n";
  }
  filesystem::permissions(root / "other-binary", filesystem::perms::owner_all, filesystem::perm_options::replace);
  {
    ofstream edited(unit, ios::trunc);
    edited << "[Service]\nExecStart=\"" << (root / "other-binary").string() << "\" --background\n";
  }
  assert(setBackgroundStartupEnabled(true, unitError));
  ifstream keptStream(unit);
  const string keptText((istreambuf_iterator<char>(keptStream)), istreambuf_iterator<char>());
  assert(keptText.find((root / "other-binary").string()) != string::npos);

  assert(startBackgroundServiceUnit(unitError));
  assert(countLines("start inventatory-background.service") == 1);

  error_code unitCleanupError;
  filesystem::remove_all(root, unitCleanupError);
}

#endif

// Each invalid snapshot is refused with its own message, so a corrupt commit is reported precisely.
void testSnapshotSemanticsRejectInvalidSnapshots() {
  const auto makeStore = [] {
    InventoryStore store;
    InventatoryRack rack;
    rack.id = "sem-rack";
    rack.code = "R7";
    rack.componentType = "Resistors";
    rack.rows = 2;
    rack.columns = 2;
    rack.createdAt = 1710000000;
    store.racks().push_back(rack);
    for (const char* id : {"sem-a", "sem-b"}) {
      InventoryItem item;
      item.id = id;
      item.partName = string("Part ") + id;
      item.category = "Resistors";
      item.quantity = 1;
      item.lastUpdated = 1710000000;
      store.items().push_back(item);
    }
    store.items()[0].rackId = "sem-rack";
    store.items()[0].rackSlot = "A1";
    ensureInventoryIdentifiers(store.items());
    return store;
  };
  const auto rejected = [](const InventoryStore& store, const string& expectedMessage) {
    string error;
    assert(!validateSnapshotSemantics(store, &error));
    assert(error.find(expectedMessage) != string::npos);
    assert(!validateSnapshotSemantics(store, nullptr));  // A null error sink is allowed.
  };

  string error;
  const auto valid = makeStore();
  assert(validateSnapshotSemantics(valid, &error));
  assert(error.empty());

  auto duplicateIds = makeStore();
  duplicateIds.items()[1].inventatoryId = duplicateIds.items()[0].inventatoryId;
  rejected(duplicateIds, "duplicate or invalid identifiers");

  auto badRackTime = makeStore();
  badRackTime.racks()[0].createdAt = -1;
  rejected(badRackTime, "invalid rack timestamp");

  auto badItemTime = makeStore();
  badItemTime.items()[1].lastUpdated = -1;
  rejected(badItemTime, "invalid item timestamp");
  auto badCreatedTime = makeStore();
  badCreatedTime.items()[1].createdAt = -1;
  rejected(badCreatedTime, "invalid item timestamp");

  auto rackWithoutSlot = makeStore();
  rackWithoutSlot.items()[0].rackSlot.clear();
  rejected(rackWithoutSlot, "partial rack assignment");
  auto slotWithoutRack = makeStore();
  slotWithoutRack.items()[1].rackSlot = "B2";
  rejected(slotWithoutRack, "partial rack assignment");

  auto missingRack = makeStore();
  missingRack.items()[0].rackId = "deleted-rack";
  rejected(missingRack, "invalid rack assignment");
  // The rack is 2 by 2, so only A1..B2 exist; a slot is a letter then a number.
  for (const char* slot : {"C1", "A3", "A0", "1A", "A", "AA", "A-1", "B99999999999999999999999"}) {
    auto outOfRange = makeStore();
    outOfRange.items()[0].rackSlot = slot;
    rejected(outOfRange, "invalid rack assignment");
  }

  auto sameSlotTwice = makeStore();
  sameSlotTwice.items()[1].rackId = "sem-rack";
  sameSlotTwice.items()[1].rackSlot = "A1";
  rejected(sameSlotTwice, "occupied rack slot twice");
  // Case and surrounding blanks do not make a different slot.
  sameSlotTwice.items()[1].rackSlot = " a1 ";
  rejected(sameSlotTwice, "occupied rack slot twice");
  // A different free slot, spelled loosely, is fine.
  sameSlotTwice.items()[1].rackSlot = " b2 ";
  assert(validateSnapshotSemantics(sameSlotTwice, &error));
}

// Lenient inch-mark recovery must fail loudly: a quote followed by text must not swallow the file.
void testCsvQuotedFieldRecovery() {
  string error;
  // The inch mark inside a quoted field is content; only the quote before the delimiter closes it.
  const auto inch = parseCsv("\"2.13\" ePaper\",x\n", ',', error);
  assert(error.empty());
  assert(inch.size() == 1 && inch[0].size() == 2);
  assert(inch[0][0] == "2.13\" ePaper" && inch[0][1] == "x");

  // A closing quote before CRLF, and one at the very end of the text, both close the field.
  const auto closed = parseCsv("\"a\"\r\n\"b\"", ',', error);
  assert(error.empty());
  assert(closed.size() == 2 && closed[0] == vector<string>{"a"} && closed[1] == vector<string>{"b"});

  // A quote followed by text runs the field to the end of the file: an error, with no partial rows.
  const auto swallowed = parseCsv("\"abc\"def,ghi\nnext,row\n", ',', error);
  assert(swallowed.empty());
  assert(error.find("unterminated quoted field") != string::npos);
}

// Spaces or tabs between a closing quote and the delimiter or line break are padding, not content.
void testCsvCellBudgetAndHeaderOnlyDetection() {
  string error;
  // 4,001 rows of 500 cells exceed the total cell budget even though every per-row limit holds.
  string wide;
  const string row = string(499, ',') + "\n";
  for (int line = 0; line < 4001; ++line) wide += row;
  assert(parseCsv(wide, ',', error).empty());
  assert(error.find("too many cells") != string::npos);
  // A file within the budget still parses.
  string narrow;
  for (int line = 0; line < 100; ++line) narrow += "a,b,c\n";
  assert(parseCsv(narrow, ',', error).size() == 100 && error.empty());
  // maxRows stops after the header, so a huge body is never scanned.
  const auto header = parseCsv("Designator,Footprint,Quantity\n" + wide, ',', error, 1);
  assert(header.size() == 1 && header.front().size() == 3 && error.empty());
  assert(detectCsvFormat("Designator,Footprint,Quantity,Value\nR1,R_0603,1,10k\n" + wide) == CsvFormat::KicadBom);
}

void testCsvClosingQuotePadding() {
  string error;
  const auto spaced = parseCsv("\"abc\" ,x\n", ',', error);
  assert(error.empty());
  assert(spaced.size() == 1 && spaced[0] == (vector<string>{"abc", "x"}));

  const auto trailing = parseCsv("\"abc\"  \nnext,row\n", ',', error);
  assert(error.empty());
  assert(trailing.size() == 2 && trailing[0] == vector<string>{"abc"});
  assert(trailing[1] == (vector<string>{"next", "row"}));

  const auto tabbed = parseCsv("\"abc\"\t;x\r\n", ';', error);
  assert(error.empty());
  assert(tabbed.size() == 1 && tabbed[0] == (vector<string>{"abc", "x"}));

  // When the tab is the delimiter it closes the cell itself and is not skipped as padding.
  const auto tabDelimited = parseCsv("\"abc\"\tx\n", '\t', error);
  assert(error.empty());
  assert(tabDelimited.size() == 1 && tabDelimited[0] == (vector<string>{"abc", "x"}));

  // An inch mark keeps its content even when spaces follow the closing quote.
  const auto inch = parseCsv("\"2.13\" ePaper\"  ,x\n", ',', error);
  assert(error.empty());
  assert(inch.size() == 1 && inch[0] == (vector<string>{"2.13\" ePaper", "x"}));
}

// Credential-backed groups skip themselves (and are counted) when the host has no unlocked keyring.
void testScannerCredentialResolutionOrSkip() {
  if (credentialStoreAvailable()) testScannerCredentialResolution();
  else skipMissingCredentialStore("scanner credential resolution");
}

// Each save replaces the history table; loading returns points oldest first, field for field.
void testInventoryHistoryPersistenceRoundTrip() {
  const auto database = testTempRoot() / "inventatory-history-persistence.db";
  error_code cleanupError;
  filesystem::remove(database, cleanupError);

  const auto samePoint = [](const InventoryHistoryPoint& left, const InventoryHistoryPoint& right) {
    return left.timestamp == right.timestamp && left.itemCount == right.itemCount &&
           left.totalUnits == right.totalUnits && left.lowStockCount == right.lowStockCount &&
           left.outOfStockCount == right.outOfStockCount && left.dataErrorCount == right.dataErrorCount;
  };

  vector<InventoryHistoryPoint> written;
  for (size_t index = 0; index < 3; ++index) {
    InventoryHistoryPoint point;
    point.timestamp = static_cast<time_t>(1710000000ULL + 3600ULL * index);
    point.itemCount = 10 + index;
    point.totalUnits = 100 + index;
    point.lowStockCount = 2 + index;
    point.outOfStockCount = 1 + index;
    point.dataErrorCount = index;
    written.push_back(point);
  }
  assert(saveInventoryHistory(database, written));

  vector<InventoryHistoryPoint> loaded;
  assert(loadInventoryHistory(database, loaded));
  assert(loaded.size() == written.size());
  for (size_t index = 0; index < written.size(); ++index) assert(samePoint(loaded[index], written[index]));

  // Saving the points in reverse order must still load them oldest first.
  const vector<InventoryHistoryPoint> reversed(written.rbegin(), written.rend());
  assert(saveInventoryHistory(database, reversed));
  assert(loadInventoryHistory(database, loaded));
  assert(loaded.size() == written.size());
  for (size_t index = 0; index < written.size(); ++index) assert(samePoint(loaded[index], written[index]));

  // A second save replaces the first; it does not append to it.
  vector<InventoryHistoryPoint> replacement(1, written.front());
  replacement.front().itemCount = 99;
  assert(saveInventoryHistory(database, replacement));
  assert(loadInventoryHistory(database, loaded));
  assert(loaded.size() == 1 && loaded.front().itemCount == 99);
  filesystem::remove(database, cleanupError);
}

// Builds a small workspace and writes a backup bundle from it.
bool createSmallBackupBundle(const filesystem::path& root, const filesystem::path& bundle, string& error) {
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  filesystem::create_directories(root / "source");
  InventoryStore store;
  InventoryItem item;
  item.id = "bundle-item";
  item.partName = "Bundle resistor";
  item.quantity = 4;
  store.items().push_back(item);
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  if (!store.save(root / "source" / "inventory.db")) return false;
  if (!ensureInventoryCommitHistory(root / "source" / "inventory.db", store)) return false;
  {
    ofstream activity(root / "source" / "activity.tsv", ios::binary);
    activity << "1710000000 \"test\" \"bundle marker\"\n";
  }
  AppSettings settings;
  settings.dataDirectory = root / "source";
  settings.completedOnboardingVersion = 1;
  if (!saveAppSettings(root / "settings.conf", settings)) return false;
  return createInventatoryBackup(root / "source", root / "settings.conf", bundle, "1.0.0", error);
}

// The manifest's SHA-256 digest must catch a same-size change, so this edits one letter only.
void testBackupBundleDetectsSameSizeCorruption() {
  const auto root = testTempRoot() / "inventatory-bundle-digest";
  const auto bundle = root / "bundle";
  string error;
  assert(createSmallBackupBundle(root, bundle, error));
  assert(validateInventatoryBackup(bundle, error));

  const auto activityPath = bundle / "activity.tsv";
  string original;
  {
    ifstream input(activityPath, ios::binary);
    original.assign(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
  }
  const auto marker = original.find("bundle marker");
  assert(marker != string::npos);
  string altered = original;
  altered[marker] = 'B';  // "bundle marker" becomes "Bundle marker": same length, different bytes
  assert(altered.size() == original.size() && altered != original);
  {
    ofstream output(activityPath, ios::binary | ios::trunc);
    output << altered;
  }
  error.clear();
  assert(!validateInventatoryBackup(bundle, error));
  assert(!error.empty());
  {
    ofstream output(activityPath, ios::binary | ios::trunc);
    output << original;
  }
  assert(validateInventatoryBackup(bundle, error));
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
}

// A bundle holds only documented files: no scanner pairing data, token or secret.
void testBackupBundleHoldsOnlyDocumentedFiles() {
  const auto root = testTempRoot() / "inventatory-bundle-contents";
  const auto bundle = root / "bundle";
  string error;
  assert(createSmallBackupBundle(root, bundle, error));

  const set<string> documented = {"manifest.tsv", "inventory.db", "activity.tsv", "printer.conf",
                                  "quick_labels.conf", "settings.conf"};
  size_t entries = 0;
  for (const auto& entry : filesystem::directory_iterator(bundle)) {
    ++entries;
    assert(documented.count(entry.path().filename().string()) == 1);
  }
  assert(entries >= 3);  // the manifest, the database and the settings are always written
  assert(!filesystem::exists(bundle / "inventatory_scanner.conf"));

  string settingsText;
  {
    ifstream input(bundle / "settings.conf", ios::binary);
    settingsText.assign(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
  }
  transform(settingsText.begin(), settingsText.end(), settingsText.begin(),
            [](unsigned char character) { return static_cast<char>(tolower(character)); });
  assert(settingsText.find("token") == string::npos);
  assert(settingsText.find("secret") == string::npos);
  assert(settingsText.find("password") == string::npos);
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
}

// An unparsable restore journal stops recovery before any file changes, and stays on disk.
void testCorruptRestoreJournalLeavesWorkspaceAlone() {
  const auto root = testTempRoot() / "inventatory-corrupt-journal";
  const auto workspace = root / "workspace";
  const auto settingsPath = root / "settings.conf";
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  filesystem::create_directories(workspace);
  InventoryStore store;
  InventoryItem item;
  item.id = "journal-item";
  item.partName = "Journal resistor";
  store.items().push_back(item);
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(workspace / "inventory.db"));
  const auto journalPath = inventatory::inventory_transfer_detail::restoreJournalPath(settingsPath);
  {
    ofstream journal(journalPath, ios::binary);
    journal << "this is not a restore journal\n";
  }

  string error;
  assert(!recoverInventatoryRestore(workspace, settingsPath, error));
  assert(!error.empty());
  assert(filesystem::exists(journalPath));
  InventoryStore reloaded;
  assert(reloaded.load(workspace / "inventory.db"));
  assert(reloaded.items().size() == 1 && reloaded.items().front().id == "journal-item");
  filesystem::remove_all(root, cleanupError);
}

// A failed atomic write keeps the prior file and leaves no temporary file behind.
void testWriteFileAtomicallyFailureKeepsPriorFile() {
  const auto root = testTempRoot() / "inventatory-atomic-failure";
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  filesystem::create_directories(root);
  const auto readWhole = [](const filesystem::path& path) {
    ifstream input(path, ios::binary);
    return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  };

  const auto destination = root / "settings.conf";
  assert(writeFileAtomically(destination, "previous\n"));

  // A regular file where a folder is needed makes the write impossible.
  const auto blocking = root / "blocking";
  {
    ofstream output(blocking, ios::binary);
    output << "not a folder";
  }
  string error;
  assert(!writeFileAtomically(blocking / "child.conf", "new\n", &error));
  assert(!error.empty());
  assert(readWhole(blocking) == "not a folder");

  // A folder cannot be replaced by a file, and the failed replace must leave no temp file.
  const auto folder = root / "folder";
  filesystem::create_directories(folder);
  error.clear();
  assert(!writeFileAtomically(folder, "new\n", &error));
  assert(!error.empty());
  assert(filesystem::is_directory(folder));

  assert(readWhole(destination) == "previous\n");
  size_t entries = 0;
  for (const auto& entry : filesystem::directory_iterator(root)) {
    (void)entry;
    ++entries;
  }
  assert(entries == 3);  // settings.conf, blocking and folder; no temporary file
  filesystem::remove_all(root, cleanupError);
}

// The main code of the DigiKey bag in the photo, with its 20Z padding, as the scanner forwards it.
void testVendorBagCodeRecognition() {
  const string gs(1, '\x1d');
  const string rs(1, '\x1e');
  const string eot(1, '\x04');
  const string photoBag = "[)>" + rs + "06" + gs + "P445-15749-1-ND" + gs + "1PMLZ2012M3R3HT000" + gs + "30P445-15749-1-ND" +
                          gs + "K" + gs + "1K92776734" + gs + "10K112974125" + gs + "9D2515" + gs + "1TU025C70321" + gs +
                          "11K1" + gs + "4LJP" + gs + "Q3" + gs + "11ZPICK" + gs + "12Z4328045" + gs + "13Z999999" + gs +
                          "20Z" + string(80, '0') + rs + eot;
  const auto digiKey = recognizeVendorBagCode(photoBag);
  assert(digiKey.has_value());
  assert(digiKey->provider == "digikey");
  assert(digiKey->providerProductNumber == "445-15749-1-ND");
  assert(digiKey->manufacturerPartNumber == "MLZ2012M3R3HT000");
  assert(digiKey->productUrl.empty());

  // The TME bag's large QR text.
  const auto tme = recognizeVendorBagCode(
      "QTY:5 PN:0ZCM0010FF2G PO:34115735/9 MFR:BELFUSE MPN:0ZCM0010FF2G CoO:TW RoHS https://www.tme.eu/details/0ZCM0010FF2G");
  assert(tme.has_value());
  assert(tme->provider == "tme");
  assert(tme->providerProductNumber == "0ZCM0010FF2G");
  // The firmware's event code for a TME label whose manufacturer part number carries a '*'.
  const auto tmeStar = recognizeVendorBagCode("PN:ZL262-40SG MPN:DS1023-1*40S21");
  assert(tmeStar.has_value());
  assert(tmeStar->provider == "tme");
  assert(tmeStar->providerProductNumber == "ZL262-40SG");
  assert(tmeStar->manufacturerPartNumber == "DS1023-1*40S21");
  assert(tme->manufacturerPartNumber == "0ZCM0010FF2G");
  assert(tme->productUrl == "https://www.tme.eu/details/0ZCM0010FF2G");

  // The Mouser bag in the photo: no -ND part number, a customer part number and the manufacturer.
  const string mouserPhoto = "[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P74279226101" + gs + "Q3" + gs +
                             "11K088863023" + gs + "4LTW" + gs + "1VWurth" + rs + eot;
  const auto mouser = recognizeVendorBagCode(mouserPhoto);
  assert(mouser.has_value());
  assert(mouser->provider == "mouser");
  assert(mouser->providerProductNumber.empty());
  assert(mouser->manufacturerPartNumber == "74279226101");
  assert(mouser->manufacturer == "Wurth");
  // Without the line and invoice fields it is not a Mouser bag; without a part number there is nothing to look up.
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "P74279226101" + gs + "Q3" + gs + "1VWurth" + rs + eot)
              .has_value());
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P74279226101" + gs + "Q3" +
                                 rs + eot)
              .has_value());
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P" + gs + "11K088863023" +
                                 gs + "1VWurth" + rs + eot)
              .has_value());
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P<b>" + gs +
                                 "11K088863023" + gs + "1VWurth" + rs + eot)
              .has_value());
  // A DigiKey bag keeps its vendor even when it also carries an 11K field.
  assert(recognizeVendorBagCode(photoBag)->provider == "digikey");

  // Not a main code: no envelope on the TME bottom matrix, machine codes, part numbers or URLs.
  for (const char* other : {"P0ZCM0010FF2G1P0ZCM0010FF2GQ54LTWK34115735/9", "0002", "Inventatory:R-0002",
                            "311-10.0KHRCT-ND", "MLZ2012M3R3HT000",
                            "https://www.digikey.com/en/products/detail/yageo/RC0603FR-0710KL/729604", ""}) {
    assert(!recognizeVendorBagCode(other).has_value());
  }
  // The P field must be a DigiKey number ending in -ND, read as a whole field: "30P" is not "P".
  assert(!recognizeVendorBagCode(digiKeyBagCode("445-15749-1", "MLZ2012M3R3HT000")).has_value());
  assert(!recognizeVendorBagCode(digiKeyBagCode("", "MLZ2012M3R3HT000")).has_value());
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "30P445-15749-1-ND" + gs + "1PMLZ2012M3R3HT000" + rs + eot)
              .has_value());
  // A manufacturer part number with characters a bag does not print is refused.
  assert(!recognizeVendorBagCode(digiKeyBagCode("445-15749-1-ND", "ML<script>")).has_value());
  // The envelope keeps its separators: a scanner profile that drops them is not recognised.
  assert(!recognizeVendorBagCode("[)>06P445-15749-1-ND1PMLZ2012M3R3HT000").has_value());
  // A code past the device limit is refused.
  assert(!recognizeVendorBagCode(string(kMaximumVendorBagCodeBytes + 1, 'A')).has_value());

  // An item's origin is its recorded vendor; older items fall back to their DigiKey number.
  InventoryItem tmeItem;
  tmeItem.vendorMetadata.provider = "TME";
  assert(originProvider(tmeItem) == "tme");
  InventoryItem legacy;
  legacy.digikeyPartNumber = "445-15749-1-ND";
  assert(originProvider(legacy) == "digikey");
  InventoryItem unbound;
  unbound.sku = "MLZ2012M3R3HT000";
  assert(originProvider(unbound).empty());
}

// A vendor key names its vendor regardless of case or spaces; unknown keys name none.
void testVendorDisplayNames() {
  assert(vendorDisplayName(kVendorProviderDigiKey) == "DigiKey");
  assert(vendorDisplayName(kVendorProviderTme) == "TME");
  assert(vendorDisplayName(kVendorProviderMouser) == "Mouser");
  assert(vendorDisplayName("digikey") == "DigiKey");
  assert(vendorDisplayName("tme") == "TME");
  assert(vendorDisplayName("mouser") == "Mouser");
  assert(vendorDisplayName(" TME ") == "TME");
  assert(vendorDisplayName("DigiKey") == "DigiKey");
  assert(vendorDisplayName("").empty());
  assert(vendorDisplayName("   ").empty());
  assert(vendorDisplayName("lcsc").empty());

  // The History filter keeps its vendor labels.
  using history_page_detail::HistorySourceFilter;
  assert(history_page_detail::historySourceFilterLabel(HistorySourceFilter::DigiKey) == "DigiKey");
  assert(history_page_detail::historySourceFilterLabel(HistorySourceFilter::Tme) == "TME");
  assert(history_page_detail::historySourceFilterLabel(HistorySourceFilter::Mouser) == "Mouser");
}

// A scanned bag creates a part whose origin is the bag's vendor; refresh uses that vendor only.
void testBagScanRecordsOrigin() {
  InventoryStore store;
  const auto code = digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000");
  const auto created = resolveScanCode(store, code);
  assert(created.matched && created.created);
  const auto* item = store.findById(created.itemId);
  assert(item != nullptr);
  assert(originProvider(*item) == "digikey");
  assert(item->vendorMetadata.provider == "digikey");
  assert(item->vendorMetadata.providerProductNumber == "445-15749-1-ND");
  assert(item->vendorMetadata.manufacturerPartNumber == "MLZ2012M3R3HT000");
  assert(item->digikeyPartNumber == "445-15749-1-ND");
  assert(item->partName == "Scanned DigiKey Item");
  assert(app_actions::digiKeyRefreshLookup(*item) == "445-15749-1-ND");
  assert(app_actions::tmeRefreshIdentifier(*item).value.empty());

  // The same bag again matches the part it created.
  const auto again = resolveScanCode(store, code);
  assert(again.matched && !again.created && again.itemId == created.itemId);
  assert(store.items().size() == 1);

  // A TME bag of another part creates a TME part, which refresh looks up at TME and not at DigiKey.
  const auto tme = resolveScanCode(store, "QTY:5 PN:0ZCM0010FF2G MPN:0ZCM0010FF2G https://www.tme.eu/details/0ZCM0010FF2G");
  assert(tme.matched && tme.created);
  const auto* tmePart = store.findById(tme.itemId);
  assert(tmePart != nullptr);
  assert(originProvider(*tmePart) == "tme");
  assert(app_actions::digiKeyRefreshLookup(*tmePart).empty());
  assert(app_actions::tmeRefreshIdentifier(*tmePart).value == "0ZCM0010FF2G");

  // A TME label of a DigiKey part already holding that symbol matches the part, not a duplicate.
  InventoryStore withSymbol;
  const auto digiKeyPart = resolveScanCode(withSymbol, code);
  auto* holder = withSymbol.findById(digiKeyPart.itemId);
  assert(holder != nullptr);
  assert(app_actions::setTmeSymbol(*holder, "0ZCM0010FF2G"));
  const auto matched = resolveScanCode(withSymbol, "QTY:5 PN:0ZCM0010FF2G MPN:0ZCM0010FF2G https://www.tme.eu/details/0ZCM0010FF2G");
  assert(matched.matched && !matched.created && matched.itemId == digiKeyPart.itemId);
  assert(withSymbol.items().size() == 1);
  assert(originProvider(*holder) == "digikey");
}

// The device sends a bag's full main code; control characters travel as JSON escapes.
void testDeviceEventIdConflictIsRefused() {
  // An event id reused for a different scan must not be acknowledged; a retransmission is fine.
  const auto path = testTempRoot() / "inventatory-device-event-conflict-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore store;
  ensureInventoryIdentifiers(store.items());
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));

  const string tmeCode = "PN:ZL262-40SG MPN:DS1023-1*40S21";
  DeviceSyncRequest first;
  first.protocolVersion = 1;
  first.requestId = "conflict-1";
  first.deviceId = "device-a";
  first.events = {{"conflict-event-1", "inventory.receive", tmeCode, 5, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, first, response, error));
  assert(response.acceptedEventIds.size() == 1);

  response = {};
  assert(acceptDeviceSyncEvents(path, first, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 1);

  // The same id with another scan is refused, and the stored scan is left as it was.
  DeviceSyncRequest clash = first;
  clash.requestId = "conflict-2";
  clash.events = {{"conflict-event-1", "inventory.receive", "PN:ZL262-40SG MPN:OTHER", 5, ""}};
  response = {};
  assert(!acceptDeviceSyncEvents(path, clash, response, error));
  assert(error == "Device event id is already used by a different scan");
  assert(response.acceptedEventIds.empty());
  const auto pending = loadPendingDeviceSyncEvents(path, 8);
  assert(pending.size() == 1);
  assert(pending.front().code == tmeCode);
  assert(pending.front().value == 5);

  // A clash behind a new scan in one request: the new scan is accepted, the clash left out.
  DeviceSyncRequest mixed = first;
  mixed.requestId = "conflict-3";
  mixed.events = {{"conflict-event-2", "inventory.receive", "0002", 1, ""},
                  {"conflict-event-1", "inventory.receive", "PN:ZL262-40SG MPN:OTHER", 5, ""}};
  response = {};
  assert(acceptDeviceSyncEvents(path, mixed, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(response.acceptedEventIds.front() == "conflict-event-2");
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 2);

  // The same id from another device is a different scan too.
  DeviceSyncRequest otherDevice = first;
  otherDevice.requestId = "conflict-4";
  otherDevice.deviceId = "device-b";
  response = {};
  assert(!acceptDeviceSyncEvents(path, otherDevice, response, error));
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 2);
  filesystem::remove(path, cleanupError);
}

void testDeviceSyncEventCarriesBagCode() {
  const auto escapeControls = [](const string& code) {
    string escaped;
    for (const char character : code) {
      if (static_cast<unsigned char>(character) < 0x20) {
        char buffer[8];
        snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned int>(static_cast<unsigned char>(character)));
        escaped += buffer;
      } else {
        escaped += character;
      }
    }
    return escaped;
  };
  const auto bagBody = [&](const string& code) {
    return R"({"protocolVersion":1,"requestId":"sync-2","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"capabilities":["lcd.128x64"],"events":[{"eventId":"r1-a-90","type":"inventory.receive","code":")" +
           escapeControls(code) + R"(","value":1}],"resultAcks":["r1-a-89-result"]})";
  };

  DeviceSyncRequest request;
  string error;
  const auto bag = digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000");
  assert(parseDeviceSyncRequestJson(bagBody(bag), request, error));
  assert(request.events.size() == 1);
  assert(request.events.front().code == bag);
  assert(recognizeVendorBagCode(request.events.front().code).has_value());

  // A code past the limit is still refused.
  DeviceSyncRequest oversized;
  assert(!parseDeviceSyncRequestJson(bagBody(string(kMaximumVendorBagCodeBytes + 1, 'A')), oversized, error));
}

// Mouser fixtures: all data is synthetic. The field names follow Mouser's v1 search response;
// a live response confirms them.
constexpr const char* kSyntheticMouserKey = "synthetic0000mouser0000value";

// Parses a response with one synthetic part; the fields are comma-prefixed JSON.
MouserProductDetails parseSyntheticMouserPart(const string& fields) {
  vector<MouserProductDetails> products;
  string error;
  const string body =
      R"({"Errors":[],"SearchResults":{"NumberOfResult":1,"Parts":[{"MouserPartNumber":"999-SYN-0001")" + fields +
      "}]}}";
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 1);
  return products.front();
}

void testMouserResponseParsing() {
  const string body =
      R"({"Errors":[],"SearchResults":{"NumberOfResult":2,"Parts":[)"
      R"({"MouserPartNumber":"999-SYN-RES-0001","ManufacturerPartNumber":"SYN-RES-0001",)"
      R"("Manufacturer":"Synthetic Parts Co","Description":"Synthetic thick film resistor",)"
      R"("Category":"Synthetic Resistors","DataSheetUrl":"https://example.invalid/syn-res-0001.pdf",)"
      R"("ProductDetailUrl":"https://example.invalid/999-SYN-RES-0001",)"
      R"("AvailabilityInStock":"12,345","Availability":"12,345 In Stock",)"
      R"("PriceBreaks":[{"Quantity":10,"Price":"$0.05","Currency":"USD"},)"
      R"({"Quantity":1,"Price":"$0.10","Currency":"USD"}],)"
      R"("ProductAttributes":[{"AttributeName":"Resistance","AttributeValue":"10 kOhms"},)"
      R"({"AttributeName":"package / case","AttributeValue":" 0603 (1608 metric) "},)"
      R"({"AttributeName":"","AttributeValue":"no name"}],"LifecycleStatus":null,"IsDiscontinued":"false"},)"
      R"({"MouserPartNumber":"999-SYN-CAP-0002","ManufacturerPartNumber":"SYN-CAP-0002",)"
      R"("Manufacturer":"Example Components",)"
      R"("PriceBreaks":[{"Quantity":"100","Price":"0.02 EUR","Currency":"EUR"},{"Quantity":0,"Price":"0.01"},)"
      R"({"Quantity":5,"Price":""}]}]}})";
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 2);

  const auto& resistor = products[0];
  assert(resistor.vendorMetadata.provider == kVendorProviderMouser);
  assert(resistor.vendorMetadata.providerProductNumber == "999-SYN-RES-0001");
  assert(resistor.vendorMetadata.manufacturerPartNumber == "SYN-RES-0001");
  assert(resistor.manufacturerName == "Synthetic Parts Co");
  assert(resistor.productDescription == "Synthetic thick film resistor");
  assert(resistor.vendorMetadata.title == "Synthetic thick film resistor");
  assert(resistor.categoryName == "Synthetic Resistors");
  assert(resistor.vendorMetadata.categoryPath == vector<string>{"Synthetic Resistors"});
  assert(resistor.datasheetUrl == "https://example.invalid/syn-res-0001.pdf");
  assert(resistor.productUrl == "https://example.invalid/999-SYN-RES-0001");
  assert(resistor.vendorMetadata.productUrl == resistor.productUrl);
  assert(resistor.vendorMetadata.locale.empty());
  // The stock is digits only; the price is the smallest quantity break, as Mouser sent it.
  assert(resistor.quantityAvailable == "12345");
  assert(resistor.unitPrice == "$0.10 USD");
  // Attributes pass through trimmed; an unnamed one is dropped, and the package is read by name.
  assert(resistor.packageName == "0603 (1608 metric)");
  assert(resistor.parameters.size() == 2);
  assert(resistor.parameters[0].name == "Resistance" && resistor.parameters[0].value == "10 kOhms");
  assert(resistor.parameters[1].name == "package / case" && resistor.parameters[1].value == "0603 (1608 metric)");
  assert(resistor.vendorMetadata.parameters.size() == 2);
  assert(resistor.orderable && resistor.productStatus.empty());

  // Breaks with no quantity or price are skipped. A currency in the price is not repeated,
  // and a first break above one piece says where it starts.
  const auto& capacitor = products[1];
  assert(capacitor.vendorMetadata.providerProductNumber == "999-SYN-CAP-0002");
  assert(capacitor.manufacturerName == "Example Components");
  assert(capacitor.unitPrice == "0.02 EUR from 100 pcs");
  assert(capacitor.quantityAvailable.empty());
  assert(capacitor.packageName.empty() && capacitor.parameters.empty());
  assert(capacitor.vendorMetadata.categoryPath.empty());
}

// One part of a live v1 keyword search (2026-10-23, mouser.pl account), trimmed of image and compliance blocks. It
// keeps the shapes the synthetic fixtures above only assume: a null LifecycleStatus, repeated Packaging attributes,
// a localized price text with its own currency sign, and an object-valued weight.
void testMouserLiveResponseShape() {
  const string body = R"MOUSER({"Errors":[],"SearchResults":{"NumberOfResult":1,"Parts":[{"Availability":"3100087 In Stock","DataSheetUrl":"https://www.mouser.com/catalog/specsheets/YAGEO_PYu_RC_Group_51_RoHS_L_12.pdf","Description":"Thick Film Resistors - SMD General Purpose Chip Resistor 0603, 10kOhms, 1%, 1/10W","FactoryStock":"0","Category":"Thick Film Resistors - SMD","LeadTime":"98 Days","LifecycleStatus":null,"Manufacturer":"YAGEO","ManufacturerPartNumber":"RC0603FR-0710KL","Min":"1","Mult":"1","MouserPartNumber":"603-RC0603FR-0710KL","ProductAttributes":[{"AttributeName":"Packaging","AttributeValue":"Reel"},{"AttributeName":"Packaging","AttributeValue":"Cut Tape"},{"AttributeName":"Packaging","AttributeValue":"MouseReel","AttributeCost":"A MouseReel fee will be added and calculated in your basket."},{"AttributeName":"Standard Pack Qty","AttributeValue":"5000"}],"PriceBreaks":[{"Quantity":1,"Price":"0,378 zł","Currency":"PLN"},{"Quantity":10,"Price":"0,053 zł","Currency":"PLN"},{"Quantity":5000,"Price":"0,013 zł","Currency":"PLN"}],"ProductDetailUrl":"https://www.mouser.pl/en/ProductDetail/YAGEO/RC0603FR-0710KL?qs=grNVn54RoB%252B3GtjbJj3wJQ%3D%3D","Reeling":true,"UnitWeightKg":{"UnitWeight":2e-06},"AvailabilityInStock":"3100087","AvailabilityOnOrder":[{"Quantity":5699106,"Date":"2026-11-25T00:00:00"}],"SurchargeMessages":null}]}})MOUSER";
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 1);

  const auto& part = products.front();
  assert(part.vendorMetadata.provider == kVendorProviderMouser);
  assert(part.vendorMetadata.providerProductNumber == "603-RC0603FR-0710KL");
  assert(part.vendorMetadata.manufacturerPartNumber == "RC0603FR-0710KL");
  assert(part.manufacturerName == "YAGEO");
  assert(part.categoryName == "Thick Film Resistors - SMD");
  assert(part.quantityAvailable == "3100087");
  assert(part.unitPrice.rfind("0,378 zł", 0) == 0);
  assert(part.datasheetUrl == "https://www.mouser.com/catalog/specsheets/YAGEO_PYu_RC_Group_51_RoHS_L_12.pdf");
  assert(part.productUrl.rfind("https://www.mouser.pl/en/ProductDetail/YAGEO/RC0603FR-0710KL?qs=", 0) == 0);
  assert(part.orderable && part.productStatus.empty());
  assert(part.parameters.size() == 4);
}

// Mouser gives this Würth bead packaging attributes only; the impedance and frequency come from the description.
void testMouserFerriteParametersFromDescription() {
  const string body = R"MOUSER({"Errors":[],"SearchResults":{"Parts":[{"Description":"Ferrite Beads WE-MPSB Ferrite 100MHz 100Ohm AECQ2","Category":"Ferrite Beads","Manufacturer":"Wurth Elektronik","ManufacturerPartNumber":"74279226101","MouserPartNumber":"710-74279226101","ProductAttributes":[{"AttributeName":"Packaging","AttributeValue":"Reel"},{"AttributeName":"Standard Pack Qty","AttributeValue":"2500"}]},{"Description":"Ferrite Beads 600 Ohms @ 100 MHz 0603","Category":"Ferrite Beads","ManufacturerPartNumber":"BLM18AG601SN1D","MouserPartNumber":"81-BLM18AG601SN1D"},{"Description":"Fixed Inductors 100MHz 100Ohm","Category":"Fixed Inductors","ManufacturerPartNumber":"X1","MouserPartNumber":"1-X1"}]}})MOUSER";
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 3);
  const auto value = [](const MouserProductDetails& part, const string& name) {
    for (const auto& parameter : part.parameters) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(value(products[0], "Impedance") == "100 Ohm");
  assert(value(products[0], "Frequency") == "100 MHz");
  assert(products[0].vendorMetadata.parameters.size() == products[0].parameters.size());
  assert(value(products[1], "Impedance") == "600 Ohms");
  assert(value(products[1], "Frequency") == "100 MHz");
  // Only ferrite beads are read this way.
  assert(products[2].parameters.empty());

  // The scanned placeholder merges the record, and the label then carries both values.
  InventoryItem scanned;
  scanned.id = "scanned-mouser-bead";
  scanned.partName = "Scanned Mouser Item";
  scanned.manufacturer = "Wurth";
  scanned.category = "Unsorted";
  scanned.quantity = 3;
  scanned.sku = "74279226101";
  assert(app_actions::mergeMouserMetadata(scanned, products[0]));
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  const auto plan = service.buildLabelPlan(scanned);
  assert(plan.categoryHeader == "Ferrite Bead");
  assert(plan.mainValue == "74279226101");
  assert(plan.parameters.size() == 2);
  assert(plan.parameters[0].caption == "IMPEDANCE" && plan.parameters[0].value == "100Ω");
  assert(plan.parameters[1].caption == "FREQUENCY" && plan.parameters[1].value == "100MHz");
}

BomLine syntheticBomLine(const string& designation, const string& footprint, int quantity = 1);

// The parameters Mouser's description gives, by label.
string mouserDescribed(const string& category, const string& description, const string& label) {
  for (const auto& parameter : mouserDescriptionParameters(category, description)) {
    if (parameter.name == label) return parameter.value;
  }
  return {};
}

// Mouser sends packaging as its only attribute, so the matcher's values come from the description. These are
// descriptions as Mouser printed them in live answers (2026-10-27), and the shapes around them.
void testMouserDescriptionParameters() {
  const string resistors = "Thick Film Resistors - SMD";
  assert(mouserDescribed(resistors, "Thick Film Resistors - SMD 10K   OHM   1%", "Resistance") == "10 kOhms");
  assert(mouserDescribed(resistors, "Thick Film Resistors - SMD 10K   OHM   1%", "Tolerance") == "\xC2\xB1" "1%");
  assert(mouserDescribed(resistors, "Thick Film Resistors - SMD 10K   OHM   1%", "Package / Case").empty());
  assert(mouserDescribed(resistors, "General Purpose Chip Resistor 0603, 10kOhms, 1%, 1/10W", "Package / Case") == "0603");
  assert(mouserDescribed(resistors, "General Purpose Chip Resistor 0603, 10kOhms, 1%, 1/10W", "Resistance") == "10 kOhms");
  assert(mouserDescribed(resistors, "Thin Film Resistors - SMD MCT 0603-25 0.1% PW 10K", "Resistance") == "10 kOhms");
  assert(mouserDescribed(resistors, "Thin Film Resistors - SMD MCT 0603-25 0.1% PW 10K", "Package / Case") == "0603");
  assert(mouserDescribed(resistors, "Resistor 4R7 5% 0805", "Resistance") == "4.7 Ohms");
  assert(mouserDescribed(resistors, "Resistor 4K7 5% 0805", "Resistance") == "4.7 kOhms");
  assert(mouserDescribed("Current Sense Resistors - SMD", "Current Sense Resistors 5 mOhm 1% 2512", "Resistance") == "5 mOhms");
  assert(mouserDescribed(resistors, "Resistor 1M OHM 1% 0402", "Resistance") == "1 MOhms");
  // Two different values: the text is about something else too, so nothing is read.
  assert(mouserDescribed(resistors, "Resistor 10K OHM 1% 22K", "Resistance").empty());
  // A pack of two sizes names no size.
  assert(mouserDescribed(resistors, "Resistor 10K OHM 0603 0805", "Package / Case").empty());
  // Networks, thermistors and other categories are not read as chip resistors.
  assert(mouserDescriptionParameters("Resistor Networks & Arrays", "Resistor Networks 10K OHM 0603").empty());
  assert(mouserDescriptionParameters("NTC (Negative Temperature Coefficient) Thermistors", "NTC 10K OHM 0603").empty());
  assert(mouserDescriptionParameters("Headers & Wire Housings", "Headers 2X5 POS HDR 10K").empty());
  assert(mouserDescriptionParameters(resistors, "").empty());

  const string ceramics = "Multilayer Ceramic Capacitors MLCC - SMD/SMT";
  // 100KPF is 100 000 pF, which is 100 nF.
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 100KPF 50V 10%", "Capacitance") == "100 nF");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 100KPF 50V 10%", "Voltage - Rated") == "50V");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 100KPF 50V 10%", "Package / Case").empty());
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 50V 0.1uF X7R 0603 10%", "Capacitance") == "100 nF");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 50V 0.1uF X7R 0603 10%", "Temperature Coefficient") == "X7R");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 50V 0.1uF X7R 0603 10%", "Package / Case") == "0603");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT .1UF 50V 5% 0603", "Capacitance") == "100 nF");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 10uF 6.3V X5R 0805", "Capacitance") == "10 \xC2\xB5" "F");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 10uF 6.3V X5R 0805", "Voltage - Rated") == "6.3V");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 22pF 50V C0G 0402", "Capacitance") == "22 pF");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 22pF 50V NP0 0402", "Temperature Coefficient") == "NP0");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 22pF 50V 100V 0402", "Voltage - Rated").empty());
  // Electrolytics are not read: their descriptions do not name the can.
  assert(mouserDescriptionParameters("Aluminum Electrolytic Capacitors - Radial Leaded", "Aluminum Electrolytic 100uF 25V").empty());

  assert(mouserDescribed("Power Inductors - SMD", "Power Inductors - SMD 10uH 20% SMD 1210 AEC-Q200", "Inductance") == "10 \xC2\xB5" "H");
  assert(mouserDescribed("Power Inductors - SMD", "Power Inductors - SMD 10uH 20% SMD 1210 AEC-Q200", "Package / Case") == "1210");
  assert(mouserDescribed("RF Inductors - SMD", "RF Inductors - SMD 100nH 5%", "Inductance") == "100 nH");
  // A bead is read by its own rule, not as an inductor.
  assert(mouserDescriptionParameters("Ferrite Beads", "Ferrite Beads 10uH").empty());

  assert(mouserDescribed("Single Colour LEDs", "Single Colour LEDs RED 630nm LED 0603 Surface Mount", "Color") == "Red");
  assert(mouserDescribed("Single Colour LEDs", "Single Colour LEDs RED 630nm LED 0603 Surface Mount", "Package / Case") == "0603");
  assert(mouserDescribed("Single Colour LEDs", "LEDs RED/GREEN 0603", "Color").empty());
  assert(mouserDescriptionParameters("LED Drivers", "LED Drivers RED 0603").empty());

  assert(mouserDescribed("Crystals", "Crystals Xtal 3215 2-SMD 0.032768MHz Tol  20ppm", "Frequency") == "32.768 kHz");
  assert(mouserDescribed("Crystals", "Crystals Xtal 3215 2-SMD 0.032768MHz Tol  20ppm", "Size / Dimension") == "3.20mm x 1.50mm");
  assert(mouserDescribed("Crystals", "Crystals 8 MHz 18pF HC-49", "Frequency") == "8 MHz");
  assert(mouserDescribed("Crystals", "Crystals 8 MHz 18pF HC-49", "Package / Case") == "HC-49");
  assert(mouserDescriptionParameters("Crystal Oscillators", "Oscillators 8 MHz").empty());

  assert(mouserDescribed("Surface Mount Fuses", "Fuse 500mA 63V 0603", "Current Rating (Amps)") == "500 mA");
  assert(mouserDescribed("Surface Mount Fuses", "Fuse 1.5A 32V 1206", "Current Rating (Amps)") == "1.5 A");
  assert(mouserDescriptionParameters("Fuse Holders", "Fuse Holders 5A").empty());
}

vector<MouserProductDetails> readMouserFixture(const string& name) {
  const auto path = filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / ("mouser-live-" + name + ".json");
  ifstream input(path, ios::binary);
  assert(input.good());
  const string body((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(!products.empty());
  return products;
}

vector<VendorCandidate> mouserCandidates(const string& name) {
  vector<VendorCandidate> candidates;
  for (const auto& product : readMouserFixture(name)) candidates.push_back(mouserCandidate(product));
  return candidates;
}

// The picker on real Mouser answers. A part that "fits" must say so in its own description: the value and the
// chip size the line asks for. A part whose text leaves one out is listed, but under the "might not match" heading.
void testMouserPickerOnLiveAnswers() {
  const auto resistors = mouserCandidates("resistor-10k-0603");
  const auto resistorLine = syntheticBomLine("10K", "R_0603_1608Metric");
  const auto ranked = rankBomPickerCandidates(resistorLine, 10, resistors);
  assert(!ranked.entries.empty());
  size_t fitting = 0;
  for (const auto& entry : ranked.entries) {
    if (!entry.fits) continue;
    ++fitting;
    // "10K OHM", "10 kOhms" and "10 kOhm" all name the value; the size is written out in every one.
    string text = toUpper(entry.candidate.description);
    text.erase(remove(text.begin(), text.end(), ' '), text.end());
    assert(text.find("10K") != string::npos && text.find("0603") != string::npos);
    assert(containsInsensitive(entry.candidate.category, "resistors"));
  }
  assert(fitting > 0);
  // Fitting parts come before the others, so Best is a fitting part.
  assert(ranked.entries.front().fits);
  for (const auto& candidate : resistors) {
    if (candidate.category.find("Thermistor") != string::npos) assert(!bomPickerFits(resistorLine, candidate));
  }

  const auto capacitors = mouserCandidates("capacitor-100nf-0603");
  const auto capacitorLine = syntheticBomLine("100nF", "C_0603_1608Metric");
  size_t capacitorsFitting = 0;
  for (const auto& candidate : capacitors) {
    if (!bomPickerFits(capacitorLine, candidate)) continue;
    ++capacitorsFitting;
    const auto text = toUpper(candidate.description);
    assert(text.find("0603") != string::npos);
    assert(text.find("100KPF") != string::npos || text.find("0.1UF") != string::npos || text.find(".1UF") != string::npos ||
           text.find("100NF") != string::npos || text.find("0.10UF") != string::npos);
  }
  assert(capacitorsFitting > 0);

  // Headers carry no description-readable value: nothing is verified, so no part is called Best.
  const auto headers = mouserCandidates("header-2x5");
  for (const auto& candidate : headers) assert(!bomPickerFits(syntheticBomLine("Conn_02x05", "PinHeader_2x05_P2.54mm_Vertical"), candidate));

  // A part number the line names fits by its number, whatever the text says.
  const auto inductors = mouserCandidates("inductor-10uh");
  size_t inductorsFitting = 0;
  for (const auto& candidate : inductors) {
    if (bomPickerFits(syntheticBomLine("10uH", "L_1210_3225Metric"), candidate)) {
      ++inductorsFitting;
      assert(containsInsensitive(candidate.description, "1210") && containsInsensitive(candidate.description, "10uH"));
    }
  }
  assert(inductorsFitting > 0);

  // An LED line fits by its chip size, as at DigiKey: the description must name the size.
  const auto leds = mouserCandidates("led-red-0603");
  size_t ledsFitting = 0;
  for (const auto& candidate : leds) {
    if (!bomPickerFits(syntheticBomLine("LED", "LED_0603_1608Metric"), candidate)) continue;
    ++ledsFitting;
    assert(containsInsensitive(candidate.description, "0603"));
  }
  assert(ledsFitting > 0);
  // A colour the line names is a parameter of the part, read from the description.
  for (const auto& candidate : leds) {
    if (vendorParameter(candidate, "Color") == "Red") assert(containsInsensitive(candidate.description, "RED"));
  }

  // A crystal fits by its frequency and its size code.
  const auto crystals = mouserCandidates("crystal-32khz-3215");
  size_t crystalsFitting = 0;
  for (const auto& candidate : crystals) {
    if (!bomPickerFits(syntheticBomLine("32.768kHz", "Crystal_SMD_3215-2Pin_3.2x1.5mm"), candidate)) continue;
    ++crystalsFitting;
    assert(containsInsensitive(candidate.description, "3215"));
  }
  assert(crystalsFitting > 0);
}

// Mouser answers "InvalidCharacters" (HTTP 400) to a search with µ in it, and DigiKey's wording of a value has one.
void testMouserSearchWords() {
  assert(mouserSearchWords("10 \xC2\xB5" "F 0805 (2012 Metric)") == "10 uF 0805 (2012 Metric)");
  assert(mouserSearchWords("4.7 \xCE\xBC" "H 1210") == "4.7 uH 1210");
  assert(mouserSearchWords("100 \xCE\xA9 0603") == "100 ohm 0603");
  assert(mouserSearchWords("  plain 0603  ") == "plain 0603");
  // A character with no ASCII form is dropped, and the gap it leaves is closed.
  assert(mouserSearchWords("a \xE2\x82\xAC b") == "a b");
  assert(mouserSearchWords("\xE2\x82\xAC").empty());
  // A cut-off sequence is dropped, never read past the end.
  assert(mouserSearchWords("abc\xE2\x82") == "abc");
  // The wording the picker sends for a 10 uF capacitor reads the same after the change.
  const auto queries = bomPickerQueries(syntheticBomLine("10uF", "C_0805_2012Metric"), "");
  assert(!queries.empty());
  for (const auto& query : queries) {
    for (const unsigned char character : mouserSearchWords(query)) assert(character < 0x80);
  }
}

void testMouserCandidateMapping() {
  MouserProductDetails product;
  product.vendorMetadata.provider = kVendorProviderMouser;
  product.vendorMetadata.providerProductNumber = "603-RC0603FR-0710KL";
  product.vendorMetadata.manufacturerPartNumber = "RC0603FR-0710KL";
  product.manufacturerName = "YAGEO";
  product.categoryName = "Thick Film Resistors - SMD";
  product.productDescription = "Thick Film Resistors - SMD 10kOhms 1% 0603";
  product.quantityAvailable = "5000";
  product.productStatus = "New at Mouser";
  product.productUrl = "https://www.mouser.com/ProductDetail/YAGEO/RC0603FR-0710KL";
  auto candidate = mouserCandidate(product);
  assert(candidate.manufacturerPartNumber == "RC0603FR-0710KL" && candidate.manufacturer == "YAGEO");
  // A new part is in full production; it is not ranked below an active one.
  assert(candidate.status == "Active" && !candidate.discontinued && !candidateEndOfLife(candidate));
  assert(candidate.stock.value_or(0) == 5000);
  assert(vendorParameter(candidate, "Resistance") == "10 kOhms" && vendorParameter(candidate, "Package / Case") == "0603");
  assert(candidate.productUrl == product.productUrl);

  // An attribute Mouser sent wins over the description.
  product.parameters = {{"Package / Case", "0805"}};
  candidate = mouserCandidate(product);
  assert(vendorParameter(candidate, "Package / Case") == "0805");

  product.productStatus = "Obsolete";
  assert(candidateEndOfLife(mouserCandidate(product)));
  product.orderable = false;
  assert(mouserCandidate(product).discontinued);
  product.productUrl = "https://example.org/phish";
  assert(mouserCandidate(product).productUrl.empty());

  assert(bomPickerSearchable(kVendorProviderMouser) && bomPickerSearchable(kVendorProviderDigiKey) &&
         bomPickerSearchable(kVendorProviderTme) && !bomPickerSearchable("farnell"));
  assert(!bomPickerStoreNote(kVendorProviderMouser).empty());
  assert(bomPickerStoreNote(kVendorProviderDigiKey).empty() && bomPickerStoreNote(kVendorProviderTme).empty());
}

// Spelled-out captions are the point of the standard names, so each must print whole in a tile.
void testLabelCaptionsFitWhole() {
  for (const auto& [shortForm, text] : label_printer_detail::standardParameterCaptions()) {
    const auto fitted = label_printer_detail::fitFont0Text(text, label_printer_detail::kLabelTileWidth, {12, 11, 10});
    if (fitted.text != text) std::cerr << "CAPTION CUT " << shortForm << " -> " << text << "\n";
    assert(fitted.text == text);
  }
  assert(label_printer_detail::standardParameterCaption("Z") == "IMPEDANCE");
  assert(label_printer_detail::standardParameterCaption("UNLISTED") == "UNLISTED");
}

// Shaped like a live part-number answer for a Polish account: localized price text in PLN,
// counts as strings. Part numbers and amounts are synthetic.
void testMouserOfferParsing() {
  const string body =
      R"({"Errors":[],"SearchResults":{"NumberOfResult":5,"Parts":[)"
      R"({"MouserPartNumber":"999-SYN-CAP-0100","ManufacturerPartNumber":"SYN-CAP-0100","Manufacturer":"Synthetic Parts Co",)"
      R"("ProductDetailUrl":"https://www.mouser.pl/en/ProductDetail/Synthetic/SYN-CAP-0100?qs=synthetic",)"
      R"("Min":"1","Mult":"1","Reeling":true,"AvailabilityInStock":"7812462","Availability":"7812462 In Stock",)"
      R"("LifecycleStatus":null,"PriceBreaks":[{"Quantity":10,"Price":"0,114 zł","Currency":"PLN"},)"
      R"({"Quantity":1,"Price":"0,453 zł","Currency":"PLN"},{"Quantity":10000,"Price":"0,026 zł","Currency":"PLN"}]},)"
      R"({"MouserPartNumber":"999-SYN-OPA-0200","ManufacturerPartNumber":"SYN-OPA-0200","Manufacturer":"Other Maker",)"
      R"("Min":"2,500","Mult":"2,500","AvailabilityInStock":null,"LifecycleStatus":"Not Recommended for New Designs",)"
      R"("PriceBreaks":[]},)"
      R"({"MouserPartNumber":"999-SYN-OPA-0300","Min":"2,500","Mult":"2,500",)"
      R"("PriceBreaks":[{"Quantity":2500,"Price":"1.234,50 zł","Currency":"PLN"}]},)"
      R"({"MouserPartNumber":"999-SYN-MIX-0400","PriceBreaks":[{"Quantity":1,"Price":"0,50 zł","Currency":"PLN"},)"
      R"({"Quantity":10,"Price":"€0.10","Currency":"EUR"}]},)"
      R"({"MouserPartNumber":"999-SYN-BAD-0500","PriceBreaks":[{"Quantity":1,"Price":"0,50 zł","Currency":"PLN"},)"
      R"({"Quantity":10,"Price":"Call","Currency":"PLN"}]},)"
      R"({"MouserPartNumber":"999-SYN-UNC-0600","PriceBreaks":[{"Quantity":1,"Price":"$1,234","Currency":"USD"}]},)"
      R"({"MouserPartNumber":"999-SYN-HNT-0700","PriceBreaks":[{"Quantity":1,"Price":"1,234 z\u0142","Currency":"PLN"},)"
      R"({"Quantity":10,"Price":"0,986 z\u0142","Currency":"PLN"}]}]}})";
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 7);

  // Every break is kept, sorted, in the currency Mouser named.
  const auto& capacitor = products[0];
  assert(capacitor.offer.has_value());
  const auto& offer = *capacitor.offer;
  assert(offer.provider == kVendorProviderMouser && offer.sku == "999-SYN-CAP-0100");
  assert(offer.manufacturer == "Synthetic Parts Co" && offer.manufacturerPartNumber == "SYN-CAP-0100");
  assert(offer.productUrl == capacitor.productUrl);
  assert(offer.currency == "PLN");
  assert(offer.breaks.size() == 3);
  assert(offer.breaks[0].quantity == 1 && offer.breaks[0].unitMicros == 453000);
  assert(offer.breaks[1].quantity == 10 && offer.breaks[1].unitMicros == 114000);
  assert(offer.breaks[2].quantity == 10000 && offer.breaks[2].unitMicros == 26000);
  assert(offer.stock == 7812462ULL && offer.minimumOrder == 1 && offer.multiple == 1);
  assert(offer.orderable && offer.fetchedAt == 0);

  // No price breaks: no offer, though the record is still listed.
  assert(!products[1].offer.has_value());
  // Grouped counts are read; unknown stock stays unknown.
  const auto& reel = products[2].offer;
  assert(reel.has_value() && reel->minimumOrder == 2500 && reel->multiple == 2500);
  assert(reel->breaks.front().unitMicros == 1234500000);
  assert(!reel->stock.has_value());
  // Two currencies, or one unreadable price, drop the whole offer.
  assert(!products[3].offer.has_value());
  assert(!products[4].offer.has_value());
  // A list whose only price could be 1,234 or 1.234 is dropped, never guessed.
  assert(!products[5].offer.has_value());
  // A clear price in the same list settles it: "0,986" makes the comma the decimal point.
  const auto& hinted = products[6].offer;
  assert(hinted.has_value() && hinted->breaks[0].unitMicros == 1234000 && hinted->breaks[1].unitMicros == 986000);
}

void testMouserEmptyPartsIsSuccess() {
  vector<MouserProductDetails> products(1);
  string error = "unchanged";
  assert(parseMouserSearchResponse(R"({"Errors":[],"SearchResults":{"NumberOfResult":0,"Parts":[]}})", products,
                                   &error));
  assert(products.empty());
  assert(error == "unchanged");
  // Absent lists are absent data, not an error.
  assert(parseMouserSearchResponse(R"({"Errors":null,"SearchResults":null})", products, &error));
  assert(products.empty());
  assert(parseMouserSearchResponse("{}", products, &error));
  assert(products.empty());
  // A record without either part number cannot be matched and is left out.
  assert(parseMouserSearchResponse(R"({"SearchResults":{"Parts":[{"Description":"Synthetic part"},"text"]}})", products,
                                   &error));
  assert(products.empty());
  assert(error == "unchanged");
}

void testMouserErrorsListFails() {
  vector<MouserProductDetails> products;
  string error;
  // The client redacts the key from the message; this test does the same.
  const string key = kSyntheticMouserKey;
  const string echoed = R"({"Errors":[{"Id":0,"Code":"Invalid","Message":"Request refused for )" + key +
                        R"(","PropertyName":""}],"SearchResults":null})";
  assert(!parseMouserSearchResponse(echoed, products, &error));
  assert(error.rfind("Mouser: Request refused for", 0) == 0);
  const auto shown = redactMouserKey(error, key);
  assert(shown.find(key) == string::npos);
  assert(shown == "Mouser: Request refused for [key]");
  assert(shown.find("DigiKey") == string::npos);

  // A key error reads as a rejected key, a limit error as the limit; neither echoes the key.
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Code":"Invalid","Message":"The API key )" + key +
                                        R"( is not valid."}]})",
                                    products, &error));
  assert(error == "Mouser rejected the API key");
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", products,
                                    &error));
  assert(error == "Mouser request limit reached; try again later");
  // The request's keyword field is not the key.
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Keyword is required"}]})", products, &error));
  assert(error == "Mouser: Keyword is required");

  // Errors fail the response even when it also lists parts.
  assert(!parseMouserSearchResponse(
      R"({"Errors":[{"Message":"Synthetic failure"}],"SearchResults":{"Parts":[{"MouserPartNumber":"999-SYN-0001"}]}})",
      products, &error));
  assert(products.empty());
  assert(error == "Mouser: Synthetic failure");
  // An entry without a message still fails.
  assert(!parseMouserSearchResponse(R"({"Errors":[{}]})", products, &error));
  assert(error == "Mouser returned an error");
}

void testMouserNonObjectBodyFails() {
  vector<MouserProductDetails> products(1);
  string error;
  for (const char* body : {"<html>Service unavailable</html>", "[1,2]", R"([{"MouserPartNumber":"999-SYN-0001"}])",
                           R"("text")", "", "{\"Errors\":"}) {
    error.clear();
    assert(!parseMouserSearchResponse(body, products, &error));
    assert(products.empty());
    assert(error == "Unable to parse the Mouser response");
  }
}

void testMouserStockForms() {
  // AvailabilityInStock may be a JSON number or a string, with or without thousands separators.
  assert(parseSyntheticMouserPart(R"(,"AvailabilityInStock":1234)").quantityAvailable == "1234");
  assert(parseSyntheticMouserPart(R"(,"AvailabilityInStock":"1234")").quantityAvailable == "1234");
  assert(parseSyntheticMouserPart(R"(,"AvailabilityInStock":"1,234")").quantityAvailable == "1234");
  // Without it, the count is the leading number of Availability.
  assert(parseSyntheticMouserPart(R"(,"Availability":"1,234 In Stock")").quantityAvailable == "1234");
  assert(parseSyntheticMouserPart(R"(,"AvailabilityInStock":null,"Availability":"7 In Stock")").quantityAvailable ==
         "7");
  // Text that holds no count leaves the stock unknown.
  assert(parseSyntheticMouserPart(R"(,"Availability":"On Order")").quantityAvailable.empty());
  assert(parseSyntheticMouserPart(R"(,"Availability":"12.5k Available")").quantityAvailable.empty());
  assert(parseSyntheticMouserPart("").quantityAvailable.empty());
}

void testMouserOrderableStatus() {
  const auto discontinued = parseSyntheticMouserPart(R"(,"IsDiscontinued":"true")");
  assert(!discontinued.orderable);
  assert(discontinued.productStatus == "Discontinued");
  assert(!parseSyntheticMouserPart(R"(,"IsDiscontinued":"TRUE")").orderable);
  assert(!parseSyntheticMouserPart(R"(,"IsDiscontinued":true)").orderable);

  // The maker stopped making it, but Mouser still sells the stock: orderable, with the status kept.
  const auto obsolete = parseSyntheticMouserPart(R"(,"LifecycleStatus":"Obsolete")");
  assert(obsolete.orderable);
  assert(obsolete.productStatus == "Obsolete");

  const auto active = parseSyntheticMouserPart(R"(,"LifecycleStatus":"New Product","IsDiscontinued":"false")");
  assert(active.orderable);
  assert(active.productStatus == "New Product");
  const auto plain = parseSyntheticMouserPart(R"(,"ManufacturerPartNumber":"SYN-0001")");
  assert(plain.orderable);
  assert(plain.productStatus.empty());
}

void testMouserPartNumberMatching() {
  MouserProductDetails product;
  product.vendorMetadata.manufacturerPartNumber = "SYN-MCU-0103C8";
  product.vendorMetadata.providerProductNumber = "999-SYN-MCU-0103C8";
  // Letter case and punctuation are ignored.
  assert(mouserPartNumberMatches("syn-mcu-0103c8", product));
  assert(mouserPartNumberMatches("SYNMCU0103C8", product));
  assert(mouserPartNumberMatches(" syn mcu/0103c8 ", product));
  // The Mouser part number matches as well.
  assert(mouserPartNumberMatches("999-SYN-MCU-0103C8", product));
  assert(mouserPartNumberMatches("999synmcu0103c8", product));
  // Containment is not a match.
  assert(!mouserPartNumberMatches("SYN-MCU-0103", product));
  assert(!mouserPartNumberMatches("SYN-MCU-0103C8X", product));
  assert(!mouserPartNumberMatches("", product));
  assert(!mouserPartNumberMatches("--", product));
  MouserProductDetails empty;
  assert(!mouserPartNumberMatches("SYN-MCU-0103C8", empty));
}

void testMouserCandidateChoice() {
  MouserProductDetails first;
  first.vendorMetadata.manufacturerPartNumber = "SYN-0001";
  first.vendorMetadata.providerProductNumber = "999-SYN-0001";
  first.manufacturerName = "Synthetic Parts Co";
  MouserProductDetails second = first;
  second.vendorMetadata.providerProductNumber = "998-SYN-0001";
  second.manufacturerName = "Example Components";

  // One candidate is the answer.
  assert(chooseMouserCandidate({first}, "SYN-0001", "") == 0);
  assert(chooseMouserCandidate({first}, "SYN-0001", "synthetic parts co") == 0);
  // Two are told apart by the manufacturer, in any letter case.
  const vector<MouserProductDetails> both = {first, second};
  assert(chooseMouserCandidate(both, "SYN-0001", "EXAMPLE COMPONENTS") == 1);
  assert(chooseMouserCandidate(both, "SYN-0001", " Synthetic Parts Co ") == 0);
  // Without a manufacturer, or with one that keeps none or both, no product is chosen.
  assert(chooseMouserCandidate(both, "SYN-0001", "") == both.size());
  assert(chooseMouserCandidate(both, "SYN-0001", "Another Maker") == both.size());
  const vector<MouserProductDetails> sameMaker = {first, first};
  assert(chooseMouserCandidate(sameMaker, "SYN-0001", "Synthetic Parts Co") == sameMaker.size());
  assert(chooseMouserCandidate({}, "SYN-0001", "") == 0);
}

void testMouserKeyRedaction() {
  const string key = kSyntheticMouserKey;
  assert(redactMouserKey("start " + key + " middle " + key + key + " end", key) ==
         "start [key] middle [key][key] end");
  assert(redactMouserKey("no secret here", key) == "no secret here");
  assert(redactMouserKey("Mouser request failed (HTTP 500)", key) == "Mouser request failed (HTTP 500)");
  // An empty key redacts nothing, and a key that reads like the marker still ends.
  assert(redactMouserKey("text", "") == "text");
  assert(redactMouserKey("a [key] b", "[key]") == "a [key] b");
}

void testVendorRateLimitCountsAndWarns() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  // Mouser: 1000 per day. Requests spread over the day never reach the per-minute limit.
  for (int i = 0; i < 799; ++i) limits.recordRequest(Vendor::Mouser, start + i * 60);
  assert(limits.takeNotices().empty());
  limits.recordRequest(Vendor::Mouser, start + 799 * 60);  // 80%
  auto notices = limits.takeNotices();
  assert(notices.size() == 1);
  assert(!notices[0].limitReached);
  assert(notices[0].text.find("800 of 1000") != string::npos);
  // One warning per crossing, not one per request.
  limits.recordRequest(Vendor::Mouser, start + 800 * 60);
  assert(limits.takeNotices().empty());
  const auto now = start + 801 * 60;
  const auto snapshot = limits.snapshot(Vendor::Mouser, now);
  assert(snapshot.availableAt == 0);
  assert(snapshot.windows.size() == 2);
  assert(snapshot.windows[1].used == 801);
  assert(snapshot.windows[1].warn && !snapshot.windows[1].full);
  limits.reset();
}

void testVendorRateLimitFullWindowSaysWhenItEnds() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  for (int i = 0; i < 30; ++i) limits.recordRequest(Vendor::Mouser, start + i);
  // 30 calls inside a minute: wait until the oldest one is a minute old.
  assert(limits.waitSeconds(Vendor::Mouser, start + 30) == 30);
  assert(limits.waitSeconds(Vendor::Mouser, start + 59) == 1);
  assert(limits.waitSeconds(Vendor::Mouser, start + 60) == 0);
  const auto snapshot = limits.snapshot(Vendor::Mouser, start + 30);
  assert(snapshot.windows[0].full);
  assert(snapshot.availableAt == start + 60);
  const auto message = limits.limitMessage(Vendor::Mouser, start + 30);
  assert(message.rfind("Mouser request limit reached", 0) == 0);
  assert(message.find("(30 per minute)") != string::npos);
  assert(message.find("available again at") != string::npos);
  assert(mouserLimitReached(message));
  assert(isVendorLimitMessage(message));
  limits.reset();
  // With nothing known, the old wording stays.
  assert(limits.limitMessage(Vendor::Mouser, start) == "Mouser request limit reached; try again later");
}

void testVendorRateLimitServerAnswerBlocks() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  // DigiKey says the daily limit is used up and gives the wait in seconds.
  limits.recordLimitReached(Vendor::DigiKey, start, 3 * 3600);
  assert(limits.waitSeconds(Vendor::DigiKey, start + 10) == 3 * 3600 - 10);
  auto notices = limits.takeNotices();
  assert(notices.size() == 1 && notices[0].limitReached);
  assert(notices[0].text.find("available again at") != string::npos);
  // The same block is announced once.
  limits.recordLimitReached(Vendor::DigiKey, start, 3 * 3600);
  assert(limits.takeNotices().empty());
  // A short burst limit is waited out, so it does not raise a message.
  limits.recordLimitReached(Vendor::Mouser, start, 5);
  assert(limits.waitSeconds(Vendor::Mouser, start) == 5);
  assert(limits.takeNotices().empty());
  // Other vendors are unaffected.
  assert(limits.waitSeconds(Vendor::Tme, start) == 0);
  limits.reset();
}

void testVendorRateLimitServerQuotaRaisesCount() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  // This copy sent 3 requests; DigiKey reports that 900 of 1000 are used (other apps share the key).
  for (int i = 0; i < 3; ++i) limits.recordRequest(Vendor::DigiKey, start + i);
  limits.recordServerQuota(Vendor::DigiKey, start + 3, 1000, 100);
  const auto snapshot = limits.snapshot(Vendor::DigiKey, start + 4);
  assert(snapshot.windows[1].used == 900);
  assert(snapshot.windows[1].warn);
  limits.reset();
}

void testVendorRateLimitWithoutPublishedLimit() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  for (int i = 0; i < 500; ++i) limits.recordRequest(Vendor::Tme, start + i);
  assert(limits.waitSeconds(Vendor::Tme, start + 500) == 0);
  const auto snapshot = limits.snapshot(Vendor::Tme, start + 500);
  assert(snapshot.windows.empty() && snapshot.requestsLastDay == 500);
  assert(VendorRateLimits::usageLine(snapshot).find("500 requests") != string::npos);
  assert(limits.takeNotices().empty());
  // A 429 from TME still blocks and is reported.
  limits.recordLimitReached(Vendor::Tme, start + 500, std::nullopt);
  assert(limits.waitSeconds(Vendor::Tme, start + 500) == 60);
  limits.reset();
}

void testVendorRateLimitPersistence() {
  TestTempRoot root;
  const auto file = root.path() / "vendor-usage.conf";
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  limits.setStoragePath(file);
  const auto now = static_cast<std::int64_t>(std::time(nullptr));
  limits.recordRequest(Vendor::Mouser, now - 100);
  limits.recordRequest(Vendor::Mouser, now - 50);
  limits.recordLimitReached(Vendor::DigiKey, now, 4 * 3600);
  assert(filesystem::exists(file));
  assert(limits.takeNotices().size() == 1);
  // A new session reads the counts and the block back; the block is not announced again.
  limits.setStoragePath(file);
  assert(limits.snapshot(Vendor::Mouser, now).windows[1].used == 2);
  assert(limits.waitSeconds(Vendor::DigiKey, now) > 3 * 3600);
  assert(limits.takeNotices().empty());
  // A damaged file is ignored.
  {
    ofstream out(file, ios::trunc);
    out << "garbage\nmouser requests 1 2 3\n";
  }
  limits.setStoragePath(file);
  assert(limits.snapshot(Vendor::Mouser, now).requestsLastDay == 0);
  limits.reset();
}

void testVendorOfferDecimalAndFormat() {
  assert(parseDecimalMicros("0.0144") == 14400);
  assert(parseDecimalMicros("12") == 12 * kMicrosPerUnit);
  assert(parseDecimalMicros("10000") == kMaximumUnitMicros);
  // The seventh decimal rounds the sixth half up.
  assert(parseDecimalMicros("0.0000005") == 1);
  assert(parseDecimalMicros("0.00000049") == 0);
  for (const char* bad : {"", ".5", "1.", "1e3", "-1", "1,5", " 1", "10000.000001", "1234567890123"}) {
    assert(!parseDecimalMicros(bad).has_value());
  }
  assert(formatMicros(14400) == "0.0144");
  assert(formatMicros(1220000) == "1.22");
  assert(formatMicros(5 * kMicrosPerUnit) == "5.00");
  assert(formatMicros(0) == "0.00");
  // Display prices: four decimals, six below 0.01, rounded half up.
  assert(formatPriceMicros(1816016) == "1.816");
  assert(formatPriceMicros(2570000) == "2.57");
  assert(formatPriceMicros(179050) == "0.1791");
  assert(formatPriceMicros(8520) == "0.00852");
  assert(formatPriceMicros(4600) == "0.0046");
  assert(isCurrencyCode("EUR") && !isCurrencyCode("eur") && !isCurrencyCode("EURO") && !isCurrencyCode(""));
}

void testVendorOfferPriceText() {
  // As Mouser printed them in a live response, in USD, PLN and EUR.
  assert(parsePriceTextMicros("$0.10") == 100000);
  assert(parsePriceTextMicros("0,453 z\xC5\x82") == 453000);
  assert(parsePriceTextMicros("0.02 EUR") == 20000);
  assert(parsePriceTextMicros("\xE2\x82\xAC" "0,09") == 90000);
  // Both separators: the last is the decimal point.
  assert(parsePriceTextMicros("1.234,56 \xE2\x82\xAC") == 1234560000);
  assert(parsePriceTextMicros("$1,234.56") == 1234560000);
  // A no-break space groups thousands.
  assert(parsePriceTextMicros("1\xC2\xA0" "234,50 z\xC5\x82") == 1234500000);
  // One separator used several times groups thousands; past the unit price limit is refused.
  assert(parsePriceTextMicros("1,234,567") == std::nullopt);
  // One separator with three digits after it is unclear: refused without a hint, read with one.
  assert(!parsePriceTextMicros("9.999").has_value());
  assert(!parsePriceTextMicros("$1,234").has_value());
  assert(parsePriceTextMicros("9.999", '.') == 9999000);
  assert(parsePriceTextMicros("1,234 z\xC5\x82", ',') == 1234000);
  assert(parsePriceTextMicros("$1,234", '.') == 1234000000);
  // A hint that contradicts the number refuses it.
  assert(!parsePriceTextMicros("1.234,56", '.').has_value());
  assert(!parsePriceTextMicros("0,5", '.').has_value());
  // The hint comes from a price that leaves no doubt.
  assert(priceDecimalPoint("0,453 z\xC5\x82") == ',');
  assert(priceDecimalPoint("$0.10") == '.');
  assert(priceDecimalPoint("1.234,56 \xE2\x82\xAC") == ',');
  assert(priceDecimalPoint("1,234,567") == '.');
  assert(priceDecimalPoint("$1,234") == 0 && priceDecimalPoint("12") == 0 && priceDecimalPoint("call") == 0);
  for (const char* bad : {"", "zl", "-$1.00", "+1", ".5", "1,2,3", "1.234.5", "1,234.5,6", "1 2,5", "1x2"}) {
    assert(!parsePriceTextMicros(bad).has_value());
  }
}

void testVendorOfferLinks() {
  // Links as the vendors sent them in live answers.
  assert(vendorLinkAllowed("digikey", "https://www.digikey.de/en/products/detail/murata-electronics/GRM155R71C104KA88D/675947"));
  assert(vendorLinkAllowed("digikey", "https://www.digikey.com/en/products/detail/x/y/1"));
  assert(vendorLinkAllowed("digikey", "https://www.digikey.co.uk/en/products/detail/x/y/1"));
  assert(vendorLinkAllowed("mouser", "https://www.mouser.pl/en/ProductDetail/Murata-Electronics/GRM155R71C104KA88D?qs=8YPuuxuUzMJKePo9sU3A2g%3D%3D"));
  assert(vendorLinkAllowed("tme", "https://www.tme.eu/details/LM358DR"));
  // Another vendor's site, a look-alike host, a user name, a port, plain http or odd characters.
  for (const auto& [provider, url] : vector<pair<string, string>>{
           {"digikey", "https://www.mouser.com/ProductDetail/x"},
           {"digikey", "https://digikey.example.com/x"},
           {"digikey", "https://www.digikey.de.example.org/x"},
           {"digikey", "https://evil.com/www.digikey.de/x"},
           {"mouser", "https://user@www.mouser.pl/x"},
           {"mouser", "https://www.mouser.pl:8443/x"},
           {"mouser", "http://www.mouser.pl/x"},
           {"tme", "https://www.tme.com/details/x"},
           {"tme", "https://www.tme.eu/details/x\x1b]8;;"},
           {"tme", "https://www.tme.eu/details/a b"},
           {"tme", "https://WWW.TME.EU/details/x"},
           {"other", "https://www.tme.eu/details/x"},
           {"digikey", ""}}) {
    assert(!vendorLinkAllowed(provider, url));
  }
}

void testVendorOfferNetFromGross() {
  // TME sends gross prices with the VAT rate: 0.2202 EUR at 23 percent.
  assert(netFromGrossMicros(220200, "23.0") == 179024);
  assert(netFromGrossMicros(220200, "23") == 179024);
  assert(netFromGrossMicros(220200, "0") == 220200);
  assert(!netFromGrossMicros(220200, "101").has_value());
  assert(!netFromGrossMicros(220200, "-5").has_value());
  assert(!netFromGrossMicros(220200, "").has_value());
  assert(!netFromGrossMicros(-1, "23").has_value());
}

VendorOffer cutTapeOffer() {
  // DigiKey 490-3261-1-ND as the DE site priced it in EUR.
  VendorOffer offer;
  offer.provider = "digikey";
  offer.sku = "490-3261-1-ND";
  offer.currency = "EUR";
  offer.breaks = {{1, 90000}, {10, 22000}, {50, 14400}, {100, 12200}, {500, 8520}};
  return offer;
}

void testChooseBestOffer() {
  const std::time_t now = 1792750000;
  auto base = cutTapeOffer();
  base.fetchedAt = now;
  base.stock = 5000;
  auto cheap = base;  // Another vendor: cheaper per piece, but only 20 in stock
  cheap.provider = "tme";
  cheap.sku = "RES-0603";
  cheap.breaks = {{1, 50000}, {100, 9000}};
  cheap.stock = 20;
  auto other = base;  // Priced in another currency: never compared
  other.provider = "mouser";
  other.currency = "PLN";
  other.breaks = {{1, 1000}};
  auto notSold = base;
  notSold.provider = "mouser";
  notSold.orderable = false;
  notSold.breaks = {{1, 1000}};

  // 100 pieces: the cheaper vendor lacks the stock, so the one that can deliver wins.
  auto choice = chooseBestOffer({cheap, base, other, notSold}, 100, "EUR", now);
  assert(choice.has_value() && choice->offer.provider == "digikey" && choice->enoughStock && !choice->oldPrice);
  assert(choice->cost.orderQuantity == 100 && choice->cost.totalMicros == 100 * 12200);

  // With enough stock on both, the lower total wins.
  cheap.stock = 1000;
  choice = chooseBestOffer({base, cheap}, 100, "EUR", now);
  assert(choice.has_value() && choice->offer.provider == "tme" && choice->cost.totalMicros == 100 * 9000);

  // An obsolete offer is still sold, but it comes after the offers the maker still makes, however cheap it is.
  auto obsoleteCheap = base;
  obsoleteCheap.provider = "mouser";
  obsoleteCheap.sku = "OBS-0603";
  obsoleteCheap.lifecycle = "Obsolete";
  obsoleteCheap.breaks = {{1, 1000}};
  choice = chooseBestOffer({base, cheap, obsoleteCheap}, 100, "EUR", now);
  assert(choice.has_value() && choice->offer.sku == cheap.sku && !offerIsObsolete(choice->offer));
  assert(!choice->cheaperElsewhere);  // The cheaper obsolete offer is not offered as a saving.
  choice = chooseBestOffer({obsoleteCheap}, 100, "EUR", now);
  assert(choice.has_value() && choice->offer.sku == "OBS-0603" && choice->cost.totalMicros == 100 * 1000);

  // Only vendors that cannot supply the quantity: still the cheapest, flagged as low on stock.
  cheap.stock = 20;
  base.stock = 30;
  choice = chooseBestOffer({base, cheap}, 100, "EUR", now);
  assert(choice.has_value() && !choice->enoughStock && choice->offer.provider == "tme");

  // An old price is still chosen, but flagged.
  base.fetchedAt = now - kOfferFreshSeconds - 1;
  choice = chooseBestOffer({base}, 1, "EUR", now);
  assert(choice.has_value() && choice->oldPrice);

  // Another currency or nothing orderable gives no choice; with no shared currency set, any currency counts.
  assert(!chooseBestOffer({other, notSold}, 1, "EUR", now).has_value());
  assert(chooseBestOffer({other}, 1, "", now).has_value());
  assert(!chooseBestOffer({base}, 0, "EUR", now).has_value());
  assert(!chooseBestOffer({}, 5, "EUR", now).has_value());
}

void testChooseBestOfferPrefersVendor() {
  const std::time_t now = 1792750000;
  auto digikey = cutTapeOffer();
  digikey.fetchedAt = now;
  digikey.stock = 5000;
  auto tme = digikey;
  tme.provider = "tme";
  tme.sku = "RES-0603";
  tme.breaks = {{1, 50000}, {100, 9000}};
  tme.productUrl = "https://www.tme.eu/details/RES-0603";

  // The preferred vendor wins even when the other is cheaper, and the saving is reported.
  auto choice = chooseBestOffer({tme, digikey}, 100, "EUR", now, "digikey");
  assert(choice.has_value() && choice->offer.provider == "digikey" && !choice->notPreferred);
  assert(choice->cheaperElsewhere && choice->cheaperOffer.provider == "tme");
  assert(choice->cheaperCost.totalMicros == 100 * 9000 && choice->cost.totalMicros == 100 * 12200);

  // Without a preference the cheapest wins and nothing is cheaper.
  choice = chooseBestOffer({tme, digikey}, 100, "EUR", now);
  assert(choice.has_value() && choice->offer.provider == "tme" && !choice->cheaperElsewhere && !choice->notPreferred);

  // A preferred vendor without enough stock gives way, and the fallback is flagged.
  digikey.stock = 10;
  choice = chooseBestOffer({tme, digikey}, 100, "EUR", now, "digikey");
  assert(choice.has_value() && choice->offer.provider == "tme" && choice->notPreferred);

  // A cheaper offer that is out of stock is no saving.
  digikey.stock = 5000;
  tme.stock = 5;
  choice = chooseBestOffer({tme, digikey}, 100, "EUR", now, "digikey");
  assert(choice.has_value() && choice->offer.provider == "digikey" && !choice->cheaperElsewhere);

  // TME opens its search for the number; other vendors keep their own page.
  assert(vendorPurchaseUrl(tme) == "https://www.tme.eu/en/katalog/?search=RES-0603");
  tme.sku = "A B/1";
  assert(vendorPurchaseUrl(tme) == "https://www.tme.eu/en/katalog/?search=A%20B%2F1");
  digikey.productUrl = "https://www.digikey.de/x";
  assert(vendorPurchaseUrl(digikey) == "https://www.digikey.de/x");
  // DigiKey's search for a part number, used when DigiKey stored no page. Spaces, slashes and non-ASCII bytes are
  // escaped, so the number stays one search term.
  assert(digiKeySearchUrl("8300029995B") == "https://www.digikey.com/en/products/result?keywords=8300029995B");
  assert(digiKeySearchUrl("R 10/k&x") == "https://www.digikey.com/en/products/result?keywords=R%2010%2Fk%26x");
  assert(digiKeySearchUrl("W\xC3\xBC" "rth") == "https://www.digikey.com/en/products/result?keywords=W%C3%BCrth");
  assert(digiKeySearchUrl("").empty());

  // The project's choice lives beside its suggestions.
  map<string, string> enrichment;
  assert(bomPreferredVendor(enrichment).empty() && bomPreferredProvider(enrichment).empty());
  enrichment[kBomPreferredVendorKey] = "any";
  assert(bomPreferredVendor(enrichment) == "any" && bomPreferredProvider(enrichment).empty());
  enrichment[kBomPreferredVendorKey] = "mouser";
  assert(bomPreferredProvider(enrichment) == "mouser");
}

// A searched product for the BOM matcher tests: one cut-tape offer at `unitPrice` EUR.
VendorCandidate syntheticCandidate(const string& mpn, const string& maker, vector<Parameter> parameters,
                                   uint64_t stock, double unitPrice) {
  VendorCandidate candidate;
  candidate.manufacturer = maker;
  candidate.manufacturerPartNumber = mpn;
  candidate.status = "Active";
  candidate.parameters = move(parameters);
  candidate.stock = stock;
  VendorOffer offer;
  offer.provider = kVendorProviderDigiKey;
  offer.sku = mpn + "-CT-ND";
  offer.currency = "EUR";
  offer.packaging = "Cut Tape (CT)";
  offer.stock = stock;
  offer.breaks = {{1, static_cast<int64_t>(unitPrice * 1000000 + 0.5)}};
  candidate.offers.push_back(offer);
  return candidate;
}

BomLine syntheticBomLine(const string& designation, const string& footprint, int quantity) {
  BomLine line;
  line.designation = designation;
  line.footprint = footprint;
  line.quantityPerBoard = quantity;
  return line;
}

void testLabelSpecificParameterNamesWin() {
  using inventatory::label_printer_detail::shortParameterLabel;
  // Each name contains a general word whose rule must not claim it first.
  assert(shortParameterLabel("Load Capacitance") == "CL");
  assert(shortParameterLabel("Peak Pulse Power") == "Ppp");
  assert(shortParameterLabel("Temperature Coefficient") == "Tempco");
  assert(shortParameterLabel("Clock Frequency") == "Clk");
  assert(shortParameterLabel("Capacitance") == "C");
  assert(shortParameterLabel("Power (Watts)") == "Pwr");
  assert(shortParameterLabel("Operating Temperature") == "Temp");
  assert(shortParameterLabel("Frequency") == "F");
}

void testBomFootprintHugeCountsDoNotThrow() {
  // A footprint name with an absurd pin or position count must not throw out of the matcher.
  for (const string footprint : {"Package_SO:SOIC-99999999999_3.9x4.9mm", "SOP65P640X120-99999999999N",
                                 "PinHeader_1x99999999999_P2.54mm_Vertical"}) {
    (void)bomPartSpec(syntheticBomLine("LM358", footprint));
    (void)bomPickerQuery(syntheticBomLine("LM358", footprint));
  }
}

void testBomPartSpecReading() {
  auto spec = bomPartSpec(syntheticBomLine("10K", "R_0603_1608Metric"));
  assert(spec.kind == BomPartKind::Resistor && spec.chipCode == "0603" && spec.value && fabs(*spec.value - 10000) < 1e-9);
  assert(spec.partNumbers.empty());
  // RKM notation: R280 is 0.28 ohm, unlike 280R.
  spec = bomPartSpec(syntheticBomLine("R280", "R_0603_1608Metric"));
  assert(spec.kind == BomPartKind::Resistor && fabs(*spec.value - 0.28) < 1e-12);
  spec = bomPartSpec(syntheticBomLine("100nF/50V X7R", "C_0603_1608Metric"));
  assert(spec.kind == BomPartKind::Capacitor && fabs(*spec.value - 1e-7) < 1e-15);
  assert(spec.voltage == 50.0 && spec.dielectric == "X7R");
  spec = bomPartSpec(syntheticBomLine("100uF", "CP_Radial_D5.0mm_P2.50mm"));
  assert(spec.kind == BomPartKind::Electrolytic && spec.diameterMm == 5.0 && fabs(*spec.value - 1e-4) < 1e-12);
  spec = bomPartSpec(syntheticBomLine("32.768KHz", "Crystal_AT310_D3.0mm_L10.0mm_Horizontal"));
  assert(spec.kind == BomPartKind::Crystal && spec.diameterMm == 3.0 && fabs(*spec.value - 32768) < 1e-6);
  spec = bomPartSpec(syntheticBomLine("8MHz", "Crystal_SMD_3225-4Pin_3.2x2.5mm"));
  assert(spec.kind == BomPartKind::Crystal && spec.crystalCode == "3225" && spec.crystalSize == "3.20mm x 2.50mm");
  spec = bomPartSpec(syntheticBomLine("0.5A", "Fuse_1206_3216Metric"));
  assert(spec.kind == BomPartKind::Fuse && spec.value == 0.5 && spec.chipCode == "1206");
  spec = bomPartSpec(syntheticBomLine("LED", "LED_0603_1608Metric_Pad1.05x0.95mm_HandSolder"));
  assert(spec.kind == BomPartKind::Led && spec.colour.empty() && spec.partNumbers.empty());
  assert(bomPartSpec(syntheticBomLine("LED Red", "LED_0603_1608Metric")).colour == "red");
  // Part numbers hide in footprints; package and IPC names are not part numbers.
  spec = bomPartSpec(syntheticBomLine("RGBW_Strip", "JST_PH_B3B-PH-K_1x03_P2.00mm_Vertical"));
  assert(spec.kind == BomPartKind::PartNumber && spec.partNumbers == vector<string>{"B3B-PH-K"});
  spec = bomPartSpec(syntheticBomLine("GP1A57HRJ00F", "XDCR_GP1A57HRJ00F"));
  assert(spec.partNumbers == vector<string>{"GP1A57HRJ00F"});
  spec = bomPartSpec(syntheticBomLine("DRV8461SPWP", "SOP65P640X120-29N"));
  assert(spec.partNumbers == vector<string>{"DRV8461SPWP"} && spec.icFamily == "TSSOP" && spec.icPins == 28);
  spec = bomPartSpec(syntheticBomLine("BQ32000", "SOIC-8_3.9x4.9mm_P1.27mm"));
  assert(spec.partNumbers == vector<string>{"BQ32000"} && spec.icFamily == "SOIC" && spec.icPins == 8);
  spec = bomPartSpec(syntheticBomLine("USB_B_Micro", "USB_Micro-B_Molex-105017-0001"));
  assert(spec.partNumbers == vector<string>{"105017-0001"});
  spec = bomPartSpec(syntheticBomLine("RST", "SW_Push_SPST_NO_Alps_SKRK"));
  assert(spec.kind == BomPartKind::PartNumber && spec.seriesCode == "SKRK" && spec.partNumbers.empty());
  spec = bomPartSpec(syntheticBomLine("4.7uH", "CDMC6D28NP-4R7MC"));
  assert(spec.kind == BomPartKind::PartNumber && spec.partNumbers == vector<string>{"CDMC6D28NP-4R7MC"});
  assert(bomPartSpec(syntheticBomLine("MPB", "SW_PUSH_6mm_H5mm")).kind == BomPartKind::Generic);
  spec = bomPartSpec(syntheticBomLine("Conn_01x04", "PinHeader_1x04_P2.54mm_Vertical"));
  assert(spec.kind == BomPartKind::Generic && spec.positions == 4 && spec.pitchMm == 2.54);
  // An MPN column wins over everything else.
  auto easyEda = syntheticBomLine("100nF", "C_0402_1005Metric");
  easyEda.manufacturerPartNumber = "CL05B104KO5NNNC";
  spec = bomPartSpec(easyEda);
  assert(spec.kind == BomPartKind::PartNumber && spec.partNumbers.front() == "CL05B104KO5NNNC");
}

void testVendorQuantityAndStandardValues() {
  assert(parseVendorQuantity("10 kOhms", "Ohm") == 10000.0);
  assert(fabs(*parseVendorQuantity("280 mOhms", "Ohm") - 0.28) < 1e-12);
  assert(parseVendorQuantity("0 Ohms", "Ohm") == 0.0);
  assert(parseVendorQuantity("1 MOhms", "Ohm") == 1e6);
  assert(fabs(*parseVendorQuantity("100 \xC2\xB5" "F", "F") - 1e-4) < 1e-15);
  assert(fabs(*parseVendorQuantity("10000 pF", "F") - 1e-8) < 1e-18);
  assert(fabs(*parseVendorQuantity("32.768 kHz", "Hz") - 32768) < 1e-9);
  assert(parseVendorQuantity("500 mA", "A") == 0.5);
  assert(parseVendorQuantity("16V", "V") == 16.0);
  assert(!parseVendorQuantity("-", "V").has_value());
  assert(!parseVendorQuantity("10 kOhms", "F").has_value());
  // Values outside the series move to the nearest standard one; standard values stay.
  assert(nearestStandardValue(19000, BomPartKind::Resistor) == 19100.0);
  assert(nearestStandardValue(42000, BomPartKind::Resistor) == 42200.0);
  assert(nearestStandardValue(500000, BomPartKind::Resistor) == 499000.0);
  assert(!nearestStandardValue(5100, BomPartKind::Resistor).has_value());
  assert(!nearestStandardValue(0.28, BomPartKind::Resistor).has_value());
  assert(!nearestStandardValue(19100, BomPartKind::Resistor).has_value());
  assert(!nearestStandardValue(20e-12, BomPartKind::Capacitor).has_value());
  assert(!nearestStandardValue(1e-8, BomPartKind::Capacitor).has_value());
}

void testBomVendorMatchByValue() {
  const auto resistor = [](const string& mpn, const string& value, const string& package, uint64_t stock, double price,
                           const string& tolerance = "\xC2\xB1" "1%") {
    return syntheticCandidate(mpn, "Synthetic", {{"Resistance", value}, {"Package / Case", package}, {"Tolerance", tolerance}},
                              stock, price);
  };
  // The fuzzy search answers 19K with 619k and 6.19k; only the parameters decide.
  vector<string> asked;
  const BomVendorSearch fuzzy = [&](const string& words) -> optional<vector<VendorCandidate>> {
    asked.push_back(words);
    return vector<VendorCandidate>{
        resistor("R-619K", "619 kOhms", "0603 (1608 Metric)", 5000, 0.01),
        resistor("R-6K19", "6.19 kOhms", "0603 (1608 Metric)", 5000, 0.01),
        resistor("R-19K1-0201", "19.1 kOhms", "0201 (0603 Metric)", 5000, 0.01),
        resistor("R-19K1-NONE", "19.1 kOhms", "0603 (1608 Metric)", 0, 0.01),
        resistor("R-19K1", "19.1 kOhms", "0603 (1608 Metric)", 5000, 0.09),
    };
  };
  auto answer = matchBomLineAtVendor(syntheticBomLine("19k", "R_0603_1608Metric"), 10, fuzzy);
  assert(answer.outcome == BomLookupOutcome::Found && answer.part->manufacturerPartNumber == "R-19K1");
  assert(answer.verified && answer.check && answer.note.find("19.1k (+0.5%)") != string::npos);
  assert(answer.requests == 3 && asked.front() == "19K 0603" && asked[1] == "RES 19K OHM 0603" && asked[2] == "19.1K 0603");

  // 1% beats 5% when both are in stock; then the cheaper order.
  const BomVendorSearch tenK = [&](const string&) -> optional<vector<VendorCandidate>> {
    return vector<VendorCandidate>{resistor("R-10K-5", "10 kOhms", "0603 (1608 Metric)", 9000, 0.01, "\xC2\xB1" "5%"),
                                   resistor("R-10K-1B", "10 kOhms", "0603 (1608 Metric)", 9000, 0.05),
                                   resistor("R-10K-1A", "10 kOhms", "0603 (1608 Metric)", 9000, 0.02)};
  };
  answer = matchBomLineAtVendor(syntheticBomLine("10K", "R_0603_1608Metric"), 10, tenK);
  assert(answer.part->manufacturerPartNumber == "R-10K-1A" && !answer.check && answer.requests == 1);

  // KiCad 0603 is imperial: DigiKey's "0201 (0603 Metric)" is another part.
  const BomVendorSearch metricOnly = [&](const string&) -> optional<vector<VendorCandidate>> {
    return vector<VendorCandidate>{resistor("R-10K-0201", "10 kOhms", "0201 (0603 Metric)", 9000, 0.01)};
  };
  answer = matchBomLineAtVendor(syntheticBomLine("10K", "R_0603_1608Metric"), 10, metricOnly);
  assert(answer.outcome == BomLookupOutcome::NoMatch && !answer.part.has_value() && answer.requests == 2);

  // A failed request leaves the line for a later try.
  const BomVendorSearch broken = [](const string&) -> optional<vector<VendorCandidate>> { return nullopt; };
  answer = matchBomLineAtVendor(syntheticBomLine("10K", "R_0603_1608Metric"), 10, broken);
  assert(answer.outcome == BomLookupOutcome::Failed && answer.requests == 1);

  // A radial can without a voltage in the BOM is flagged with the voltage chosen.
  const BomVendorSearch cans = [&](const string&) -> optional<vector<VendorCandidate>> {
    return vector<VendorCandidate>{
        syntheticCandidate("CAN-SMD", "Synthetic", {{"Capacitance", "100 \xC2\xB5" "F"}, {"Package / Case", "Radial, Can - SMD"},
                                                    {"Size / Dimension", "0.197\" Dia (5.00mm)"}, {"Voltage - Rated", "25 V"}}, 900, 0.01),
        syntheticCandidate("CAN-6V3", "Synthetic", {{"Capacitance", "100 \xC2\xB5" "F"}, {"Package / Case", "Radial, Can"},
                                                    {"Size / Dimension", "0.197\" Dia (5.00mm)"}, {"Voltage - Rated", "6.3 V"}}, 900, 0.05),
        syntheticCandidate("CAN-25V", "Synthetic", {{"Capacitance", "100 \xC2\xB5" "F"}, {"Package / Case", "Radial, Can"},
                                                    {"Size / Dimension", "0.197\" Dia (5.00mm)"}, {"Voltage - Rated", "25 V"}}, 900, 0.20)};
  };
  answer = matchBomLineAtVendor(syntheticBomLine("100uF", "CP_Radial_D5.0mm_P2.50mm"), 2, cans);
  assert(answer.part->manufacturerPartNumber == "CAN-25V" && answer.check && answer.note.find("25 V") != string::npos);

  // Many parts fit a header or a colourless LED: nothing is searched and the user picks.
  answer = matchBomLineAtVendor(syntheticBomLine("MPB", "SW_PUSH_6mm_H5mm"), 1, broken);
  assert(answer.outcome == BomLookupOutcome::NoMatch && answer.needsChoice && answer.requests == 0);
  answer = matchBomLineAtVendor(syntheticBomLine("LED", "LED_0603_1608Metric"), 1, broken);
  assert(answer.outcome == BomLookupOutcome::NoMatch && answer.needsChoice && answer.requests == 0);
}

void testBomVendorMatchByPartNumber() {
  const auto part = [](const string& mpn, const string& maker, const string& package, uint64_t stock, double price) {
    return syntheticCandidate(mpn, maker, {{"Package / Case", package}}, stock, price);
  };
  vector<VendorCandidate> products;
  const BomVendorSearch search = [&](const string&) -> optional<vector<VendorCandidate>> { return products; };

  // The ordering suffix is accepted, and the BOM line names no reel code.
  products = {part("AP63203WU-7", "Diodes", "SOT-23-6 Thin, TSOT-23-6", 3000, 0.78)};
  auto answer = matchBomLineAtVendor(syntheticBomLine("AP63203WU", "TSOT-23-6"), 1, search);
  assert(answer.outcome == BomLookupOutcome::Found && answer.part->manufacturerPartNumber == "AP63203WU-7");
  assert(answer.verified && !answer.check);

  // The footprint's package decides between the TSSOP and the SOIC part.
  products = {part("74HC595PW", "Nexperia", "16-TSSOP (0.173\", 4.40mm Width)", 9000, 0.10),
              part("74HC595D", "Nexperia", "16-SOIC (0.154\", 3.90mm Width)", 9000, 0.25)};
  answer = matchBomLineAtVendor(syntheticBomLine("74HC595", "SOIC-16_3.9x9.9mm_P1.27mm"), 1, search);
  assert(answer.part->manufacturerPartNumber == "74HC595D" && !answer.check);

  // A glued letter can be another part (PCF8574A has another address): the shortest code wins.
  products = {part("PCF8574ADWR", "TI", "16-SOIC (0.295\", 7.50mm Width)", 9000, 1.00),
              part("PCF8574DWR", "TI", "16-SOIC (0.295\", 7.50mm Width)", 9000, 1.40)};
  answer = matchBomLineAtVendor(syntheticBomLine("PCF8574", "SOIC-16W_7.5x10.3mm_P1.27mm"), 1, search);
  assert(answer.part->manufacturerPartNumber == "PCF8574DWR");

  // The maker sells several options of the number: one is chosen and the line is flagged.
  products = {part("ESP32-S3-WROOM-1-N8", "Espressif", "SMD Module", 900, 5.20),
              part("ESP32-S3-WROOM-1-N4", "Espressif", "SMD Module", 900, 4.57),
              part("ESP32-S3-WROOM-1U-N4", "Espressif", "SMD Module", 900, 4.00)};
  answer = matchBomLineAtVendor(syntheticBomLine("ESP32-S3-WROOM-1", "ESP32-S3-WROOM-1"), 1, search);
  assert(answer.part->manufacturerPartNumber == "ESP32-S3-WROOM-1-N4");
  assert(answer.check && answer.note.find("variants: N4, N8") != string::npos);
  // Plating and reel codes are the same part, so they are no options to choose from.
  products = {part("B3B-PH-K-S", "JST", "-", 9000, 0.14), part("B3B-PH-K", "JST", "-", 9000, 0.18)};
  answer = matchBomLineAtVendor(syntheticBomLine("RGBW_Strip", "JST_PH_B3B-PH-K_1x03_P2.00mm_Vertical"), 1, search);
  assert(answer.part->manufacturerPartNumber == "B3B-PH-K" && !answer.check);

  // Only another package exists: no part, and the note says why.
  products = {part("TPS26601RHFT", "TI", "24-VFQFN Exposed Pad", 2000, 3.00)};
  answer = matchBomLineAtVendor(syntheticBomLine("TPS26601PWP", "HTSSOP-16-1EP_4.4x5mm_P0.65mm"), 1, search);
  assert(answer.outcome == BomLookupOutcome::NoMatch && answer.note.find("not sold as 16-HTSSOP") != string::npos);

  // Microchip's tape code inside the number still reads as the same part.
  products = {part("MCP1700T-3302E/TT", "Microchip", "TO-236-3, SC-59, SOT-23-3", 3000, 0.30)};
  answer = matchBomLineAtVendor(syntheticBomLine("MCP1700-3302E", "SOT-23"), 1, search);
  assert(answer.outcome == BomLookupOutcome::Found && answer.part->manufacturerPartNumber == "MCP1700T-3302E/TT");

  // A series code from the footprint: any variant fits, and the user is told one was chosen.
  products = {part("SKRKAHE020", "Alps", "-", 3000, 0.40), part("SKRKAEE020", "Alps", "-", 9000, 0.36)};
  answer = matchBomLineAtVendor(syntheticBomLine("RST", "SW_Push_SPST_NO_Alps_SKRK"), 2, search);
  assert(answer.part->manufacturerPartNumber == "SKRKAEE020" && answer.check);

  // The picker lists fitting parts first.
  products = {part("74HC595PW", "Nexperia", "16-TSSOP (0.173\", 4.40mm Width)", 9000, 0.10),
              part("74HC595D", "Nexperia", "16-SOIC (0.154\", 3.90mm Width)", 9000, 0.25)};
  const auto picker = rankBomPickerCandidates(syntheticBomLine("74HC595", "SOIC-16_3.9x9.9mm_P1.27mm"), 1, products);
  assert(picker.entries.size() == 2 && picker.entries[0].fits &&
         picker.entries[0].candidate.manufacturerPartNumber == "74HC595D" && !picker.entries[1].fits);
  assert(bomPickerQuery(syntheticBomLine("Conn_01x04", "PinHeader_1x04_P2.54mm_Vertical")) == "CONN HEADER VERT 4POS 2.54MM");
  assert(bomPickerQuery(syntheticBomLine("LED", "LED_0603_1608Metric")) == "LED 0603");
}

void testDecimalCommaValues() {
  ValueKind kind = ValueKind::None;
  const auto parsed = [&kind](const char* text) { return parseElectricalValue(text, kind); };
  // "0,33uF" is 0.33 uF (330 nF), not 33 uF; "4,7k" is 4.7 kOhm.
  const auto thirtyThree = parsed("0,33uF");
  assert(thirtyThree.has_value() && kind == ValueKind::Capacitance && fabs(*thirtyThree - 0.33e-6) < 1e-15);
  const auto spaced = parsed("0,33 uF");
  assert(spaced.has_value() && fabs(*spaced - 0.33e-6) < 1e-15);
  const auto fourK7 = parsed("4,7k");
  assert(fourK7.has_value() && kind == ValueKind::Resistance && fabs(*fourK7 - 4700.0) < 1e-9);
  const auto noLeadingDigit = parsed(",33uF");
  assert(noLeadingDigit.has_value() && fabs(*noLeadingDigit - 0.33e-6) < 1e-15);
  // A comma that groups thousands stays a group, with or without a unit after it.
  const auto tenThousand = parsed("10,000");
  assert(tenThousand.has_value() && fabs(*tenThousand - 10000.0) < 1e-9);
  const auto pico = parsed("1,000pF");
  assert(pico.has_value() && kind == ValueKind::Capacitance && fabs(*pico - 1e-9) < 1e-21);
  const auto millions = parsed("4,700,000");
  assert(millions.has_value() && fabs(*millions - 4.7e6) < 1e-3);
  // Other commas are refused, and a dot still works.
  assert(!parsed("1,2,3").has_value());
  assert(!parsed("4,").has_value());
  const auto dotted = parsed("0.033uF");
  assert(dotted.has_value() && fabs(*dotted - 0.033e-6) < 1e-15);
}

void testBomPickerTypedWords() {
  const auto cap = syntheticBomLine("330nF", "C_0603_1608Metric");
  // The value is found among the typed words; the other words are not part of it.
  const auto typed = bomPickerTypedValue(cap, "0,33 uF 0603 (1608 Metric)");
  assert(typed.has_value() && fabs(*typed - 0.33e-6) < 1e-15);
  assert(bomPickerReading(cap, "0,33 uF 0603 (1608 Metric)") == "330nF");
  assert(!bomPickerTypedValue(cap, "0603 (1608 Metric)").has_value());
  // A non-breaking space looks like a space on screen and separates the words the same way.
  assert(bomPickerReading(cap, "0,33\xC2\xA0"
                               "uF 0603") == "330nF");

  // The typed words narrow each query where they are not already there, so the typed metric size joins the
  // second query. The plain value query keeps its place as the fallback.
  const auto plain = bomPickerQueries(cap, "0,33 uF 0603 (1608 Metric)");
  assert(plain == vector<string>({"0.33 \xC2\xB5"
                                  "F 0603 (1608 Metric)",
                                  "CAP CER 0.33UF 0603 (1608 Metric)",
                                  "CAP CER 0.33UF 0603"}));

  // Words the user adds narrow every query. The plain value queries still follow as the fallback.
  const auto narrow = bomPickerQueries(cap, "0,33uF X7R 16V");
  assert(narrow.size() == 4);
  assert(narrow[0] == "0.33 \xC2\xB5"
                      "F 0603 (1608 Metric) X7R 16V");
  assert(narrow[2] == plain[0] && narrow[3] == "CAP CER 0.33UF 0603");
}

void testBomFootprintLibraryPrefix() {
  // KiCad writes the footprint with its library in front: "Capacitor_SMD:C_0603_1608Metric". The library name must
  // not hide the part kind, the package or the IC family.
  const auto cap = syntheticBomLine("330nF", "Capacitor_SMD:C_0603_1608Metric");
  assert(bomPartSpec(cap).kind == BomPartKind::Capacitor && bomPartSpec(cap).chipCode == "0603");
  assert(packageFromFootprint("Capacitor_SMD:C_0603_1608Metric") == "0603");
  assert(bomPickerReading(cap, "0,33 uF 0603 (1608 Metric)") == "330nF");
  assert(bomPickerQueries(cap, "0,33 uF 0603 (1608 Metric)") ==
         bomPickerQueries(syntheticBomLine("330nF", "C_0603_1608Metric"), "0,33 uF 0603 (1608 Metric)"));

  const auto resistor = syntheticBomLine("10k", "Resistor_SMD:R_0603_1608Metric");
  assert(bomPartSpec(resistor).kind == BomPartKind::Resistor && bomPartSpec(resistor).value.has_value());

  const auto ic = syntheticBomLine("STM32F030", "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm");
  assert(bomPartSpec(ic).icFamily == "SOIC" && bomPartSpec(ic).icPins == 8);
}

void testBomPickerCommaDecimalLocale() {
  // The app sets the user's locale, which may write 0,33 with a comma. Search text must still carry a dot.
  const char* candidates[] = {"pl_PL.UTF-8", "pl_PL.utf8", "de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8"};
  const string previous = setlocale(LC_ALL, nullptr);
  bool commaLocale = false;
  for (const char* name : candidates) {
    if (setlocale(LC_ALL, name) != nullptr && localeconv()->decimal_point[0] == ',') {
      commaLocale = true;
      break;
    }
  }
  if (!commaLocale) {
    setlocale(LC_ALL, previous.c_str());
    skipOrFailMissingLocale("testBomPickerCommaDecimalLocale");
    cout << "No comma-decimal locale installed; skipping locale regression test\n";
    return;
  }

  const auto cap = syntheticBomLine("330nF", "C_0603_1608Metric");
  assert(bomPickerReading(cap, "0,33 uF 0603 (1608 Metric)") == "330nF");
  assert(bomPickerQueries(cap, "0,33 uF 0603 (1608 Metric)").front() == "0.33 \xC2\xB5"
                                                                     "F 0603 (1608 Metric)");
  const auto crystal = syntheticBomLine("8MHz", "Crystal_SMD_3225-4Pin_3.2x2.5mm");
  assert(bomPartSpec(crystal).crystalSize == "3.20mm x 2.50mm");
  setlocale(LC_ALL, previous.c_str());
}

void testVendorTextAscii() {
  // Letters with marks keep their base letter, as the picker reads them.
  assert(foldToAscii("W\xC3\xBCrth Elektronik") == "Wurth Elektronik");
  assert(foldToAscii("\xC5\x81\xC3\xB3" "d\xC5\xBA") == "Lodz");                   // Łódź
  assert(foldToAscii("Stra\xC3\x9F"
                     "e") == "Strasse");                                         // Straße
  assert(foldToAscii("\xC3\x85ngstr\xC3\xB6m") == "Angstrom");                  // Ångström
  assert(foldToAscii("\xC4\x8C" "esk\xC3\xA1") == "Ceska");                        // Česká
  assert(foldToAscii("\xC5\x9E" "al\xC4\xB1") == "Sali");                          // Şalı
  assert(foldToAscii("Caf\xC3\xA9") == "Cafe");                                 // Café
  // Units and symbols keep their ASCII reading; no other character is guessed.
  assert(foldToAscii("100 \xC2\xB5"
                     "F") == "100 uF");
  assert(foldToAscii("\xC2\xB1" "1%") == "+/-1%");
  assert(foldToAscii("\xCE\xA9 \xE2\x84\xA6") == "Ohm Ohm");
  assert(foldToAscii("\xE4\xB8\xAD") == "?");                                   // a CJK character
  assert(foldToAscii("\xC3") == "?");                                           // truncated UTF-8
}

void testBomPickerSearchWords() {
  // Resistor notation reads as written: R280 is 0.28 ohm, 280R is 280 ohm and 4k7 is 4.7 kohm.
  const auto line = syntheticBomLine("280R", "R_0603_1608Metric");
  const auto typed = bomPickerTypedValue(line, "R280");
  assert(typed.has_value() && fabs(*typed - 0.28) < 1e-9);
  assert(bomPickerTypedValue(line, "280R").has_value() && fabs(*bomPickerTypedValue(line, "280R") - 280) < 1e-9);
  assert(!bomPickerTypedValue(line, "pin header").has_value());
  assert(bomPickerReading(line, "R280") == "0.28 ohm" && bomPickerReading(line, "4k7") == "4.7 kohm");
  assert(bomPickerReading(line, "").empty() && bomPickerReading(line, "pin header").empty());

  // A typed value is searched in the vendor's wording, as an automatic match searches it. With nothing
  // typed a value line has both of its searches; other words are searched as they are.
  assert(bomPickerQueries(line, "R280") == vector<string>({"R280 0603", "RES 0.28 OHM 0603"}));
  assert(bomPickerQueries(line, "") == vector<string>({"280R 0603", "RES 280 OHM 0603"}));
  assert(bomPickerQueries(line, "CONN HEADER") == vector<string>({"CONN HEADER"}));
  assert(bomPickerQueries(syntheticBomLine("Conn_01x04", "PinHeader_1x04_P2.54mm_Vertical"), "pin header 2x5") ==
         vector<string>({"pin header 2x5"}));

  // The picker lists only what can be bought now, fitting parts first. A part out of stock is left out and
  // counted, even when it fits (a 400 euro batch that is unavailable is not a choice).
  const auto listed = [](const char* mpn, const char* resistance, uint64_t stock, double price) {
    return syntheticCandidate(mpn, "Vendor", {{"Resistance", resistance}, {"Package / Case", "0603 (1608 Metric)"}}, stock, price);
  };
  const vector<VendorCandidate> products = {
      listed("UNAVAILABLE-280", "280 Ohms", 0, 400.0),
      listed("NOT-IN-STOCK-10K", "10 kOhms", 0, 0.50),
      listed("IN-STOCK-1K", "1 kOhms", 2000, 0.10),
      listed("IN-STOCK-280", "280 Ohms", 5000, 0.05),
  };
  assert(bomPickerFits(line, products[0]) && bomPickerFits(line, products[3]) && !bomPickerFits(line, products[2]));
  // The 1k part is of another value, so beside a 280 ohm part that fits it is left out and counted.
  const auto ranking = rankBomPickerCandidates(line, 1, products);
  assert(ranking.entries.size() == 1 && ranking.leftOut == 2 && ranking.otherValue == 1);
  assert(ranking.entries[0].candidate.manufacturerPartNumber == "IN-STOCK-280" && ranking.entries[0].fits);
  assert(bomPickerSummary("DigiKey", 1, 2, 1) ==
         "DigiKey has 1 part in stock at a normal price. 2 left out: out of stock or not at a normal price. "
         "1 part of another value left out.");
  // With nothing that fits, the other value stays, under the "might not match" heading: the search may have asked for it.
  const auto onlyOther = rankBomPickerCandidates(line, 1, {products[2]});
  assert(onlyOther.entries.size() == 1 && !onlyOther.entries[0].fits && onlyOther.otherValue == 0);
}

void testOrderableOffer() {
  // A 12000-piece reel at 0.215 euro, for two capacitors, is 2580 euro: refused even with the stock for it.
  VendorOffer reel;
  reel.currency = "EUR";
  reel.breaks = {{12000, 215000}};
  reel.minimumOrder = 12000;
  reel.stock = 50000;
  assert(!orderableOffer(reel, 2).has_value());
  // A pack of 100 at 0.01 euro is one euro for two parts: fine, and the order is the pack.
  VendorOffer pack;
  pack.currency = "EUR";
  pack.breaks = {{1, 10000}};
  pack.minimumOrder = 100;
  pack.stock = 5000;
  const auto packOrder = orderableOffer(pack, 2);
  assert(packOrder.has_value() && packOrder->orderQuantity == 100);
  // One part costing 25 euro is fine when one is needed: the line asks for a single expensive part.
  VendorOffer chip;
  chip.currency = "EUR";
  chip.breaks = {{1, 25000000}};
  chip.stock = 3;
  assert(orderableOffer(chip, 1).has_value());
  // Out of stock, stock short of the order, unknown stock and not sold are all refused.
  VendorOffer none = chip;
  none.stock = 0;
  assert(!orderableOffer(none, 1).has_value());
  VendorOffer short_ = pack;
  short_.stock = 50;
  assert(!orderableOffer(short_, 2).has_value());
  VendorOffer unknown = chip;
  unknown.stock.reset();
  assert(!orderableOffer(unknown, 1).has_value());
  VendorOffer closed = chip;
  closed.orderable = false;
  assert(!orderableOffer(closed, 1).has_value());
  // An obsolete part is still sold while stock lasts: only the stock and price rules apply to it.
  VendorOffer obsolete = chip;
  obsolete.lifecycle = "Obsolete";
  assert(offerIsObsolete(obsolete) && orderableOffer(obsolete, 1).has_value());
  obsolete.stock = 0;
  assert(!orderableOffer(obsolete, 1).has_value());
  VendorOffer upper = chip;
  upper.lifecycle = "OBSOLETE";
  assert(offerIsObsolete(upper) && !offerIsObsolete(chip));
  VendorOffer notNew = chip;
  notNew.lifecycle = "Not For New Designs";
  assert(!offerIsObsolete(notNew) && orderableOffer(notNew, 1).has_value());
}

// The part a DigiKey search reported as not at a normal price: obsolete at DigiKey, with its cut tape in stock at
// 0.83 euro for one piece. The reel is 461 euro for one piece, so the cut tape is the order that is listed.
void testBomPickerObsoleteInStock() {
  const auto line = syntheticBomLine("4.7uH", "L_1210");
  VendorCandidate part;
  part.manufacturer = "Sumida America Components Inc.";
  part.manufacturerPartNumber = "CDMC6D28NP-4R7MC";
  part.status = "Obsolete";
  part.stock = 29860;
  VendorOffer cut;
  cut.provider = kVendorProviderDigiKey;
  cut.sku = "308-1571-1-ND";
  cut.currency = "EUR";
  cut.packaging = "Cut Tape (CT)";
  cut.lifecycle = "Obsolete";
  cut.stock = 29860;
  cut.breaks = {{1, 830000}, {10, 682000}};
  VendorOffer reel = cut;
  reel.sku = "308-1571-2-ND";
  reel.packaging = "Tape & Reel (TR)";
  reel.stock = 29000;
  reel.minimumOrder = 1000;
  reel.multiple = 1000;
  reel.breaks = {{1000, 461560}};
  part.offers = {reel, cut};
  const auto ranking = rankBomPickerCandidates(line, 1, {part});
  assert(ranking.entries.size() == 1 && ranking.leftOut == 0);
  assert(ranking.entries[0].candidate.manufacturerPartNumber == "CDMC6D28NP-4R7MC");
  // It stays listed and orderable, marked End of life: the picker never recommends it as Best.
  assert(candidateEndOfLife(part) && vendorCandidateCost(part, 1).has_value());
  auto active = part;
  active.status = "Active";
  assert(!candidateEndOfLife(active));
  // Without the cut tape, the reel alone is out of proportion for one piece: the part is left out.
  part.offers = {reel};
  const auto reelOnly = rankBomPickerCandidates(line, 1, {part});
  assert(reelOnly.entries.empty() && reelOnly.leftOut == 1);
}

void testBomPickerSummaryWords() {
  assert(bomPickerSummary("TME", 0, 0) == "TME has nothing for these words. Press / to change them.");
  assert(bomPickerSummary("TME", 0, 4) ==
         "TME found 4 parts, but none is in stock at a normal price. Press / to try other words.");
  assert(bomPickerSummary("TME", 1, 0) == "TME has 1 part in stock at a normal price.");
  assert(bomPickerSummary("DigiKey", 6, 4) ==
         "DigiKey has 6 parts in stock at a normal price. 4 left out: out of stock or not at a normal price.");
  assert(bomPickerContext("TME", 2) == "TME, need 2 pieces. Only parts in stock at a normal price are listed.");
  assert(bomPickerSearchable(kVendorProviderDigiKey) && bomPickerSearchable(kVendorProviderTme));
  assert(bomPickerSearchable(kVendorProviderMouser) && !bomPickerSearchable("farnell"));
}

void testBomMatchSkipsUnavailableParts() {
  // Only an out-of-stock part answers the search: the line has no match, so no unavailable part is suggested.
  const auto line = syntheticBomLine("280R", "R_0603_1608Metric");
  const auto search = [](const string& keywords) {
    (void)keywords;
    return optional<vector<VendorCandidate>>(
        vector<VendorCandidate>{syntheticCandidate("ONLY-OUT", "Vendor", {{"Resistance", "280 Ohms"}, {"Package / Case", "0603 (1608 Metric)"}}, 0, 0.05)});
  };
  assert(matchBomLineAtVendor(line, 2, search).outcome == BomLookupOutcome::NoMatch);
  const auto stocked = [](const string& keywords) {
    (void)keywords;
    return optional<vector<VendorCandidate>>(
        vector<VendorCandidate>{syntheticCandidate("ONLY-IN", "Vendor", {{"Resistance", "280 Ohms"}, {"Package / Case", "0603 (1608 Metric)"}}, 100, 0.05)});
  };
  const auto answer = matchBomLineAtVendor(line, 2, stocked);
  assert(answer.outcome == BomLookupOutcome::Found && answer.part.has_value());
  assert(answer.part->manufacturerPartNumber == "ONLY-IN");
}

void testTmeCandidateNotSold() {
  // TME lists a product it cannot sell, with no offer until the stock and price lookup is read.
  TmeProductDetails product;
  product.vendorMetadata.manufacturerPartNumber = "B41858G8107M000";
  product.manufacturerName = "EPCOS";
  product.orderable = false;
  assert(tmeCandidate(product).discontinued && tmeCandidate(product).offers.empty());
  product.orderable = true;
  assert(!vendorCandidateCost(tmeCandidate(product), 1).has_value());
  VendorOffer offer;
  offer.provider = kVendorProviderTme;
  offer.currency = "EUR";
  offer.breaks = {{1, 100000}};
  offer.stock = 10;
  product.offer = offer;
  const auto candidate = tmeCandidate(product);
  assert(candidate.manufacturerPartNumber == "B41858G8107M000" && !candidate.discontinued);
  assert(vendorCandidateCost(candidate, 1).has_value() && !vendorCandidateCost(candidate, 11).has_value());
}

void testBomProjectProgress() {
  // Each line has one state, and the project page counts where the stocked parts are.
  InventoryStore store;
  store.racks().push_back({"rack-1", "R1", "Resistors", 5, 5, 0});
  const auto item = [](const string& id, const string& name, const string& value, const string& package) {
    InventoryItem part;
    part.id = id;
    part.partName = name;
    part.category = value.back() == 'F' ? "Capacitors" : "Resistors";
    part.quantity = 100;
    part.parameters = {{value.back() == 'F' ? "Capacitance" : "Resistance", value}, {"Package", package}};
    part.rackAssignment = RackAssignmentMode::Manual;
    return part;
  };
  auto racked = item("p-10k", "10k resistor 0603", "10k", "0603");
  racked.rackId = "rack-1";
  racked.rackSlot = "A1";
  auto drawer = item("p-100n", "100nF capacitor 0603", "100nF", "0603");
  drawer.location = "Drawer 4";
  const auto loose = item("p-1k", "1k resistor 0603", "1k", "0603");
  const auto first = item("p-4k7-a", "4.7k resistor 0603 1%", "4.7k", "0603");
  const auto second = item("p-4k7-b", "4.7k resistor 0603 5%", "4.7k", "0603");
  InventoryItem header;
  header.id = "p-header";
  header.partName = "Received part";
  header.quantity = 10;
  header.location = "Drawer 4";
  store.items() = {racked, drawer, loose, first, second, header};

  const auto line = [](const string& value, const string& footprint) {
    BomLine bomLine;
    bomLine.designators = {"X1"};
    bomLine.designation = value;
    bomLine.footprint = footprint;
    bomLine.quantityPerBoard = 1;
    return bomLine;
  };
  KicadBomFile bom;
  bom.ok = true;
  bom.lines = {line("10k", "R_0603_1608Metric"), line("100nF", "C_0603_1608Metric"), line("1k", "R_0603_1608Metric"),
               line("4.7k", "R_0603_1608Metric"), line("22uF", "C_0805_2012Metric"), line("2-pin header", "PinHeader_1x02")};
  map<string, string> confirmations;
  map<string, string> enrichment;
  auto analysis = analyzeBom(bom, store.items(), 1, confirmations);
  auto progress = bomProjectProgress(analysis, enrichment, store);
  assert(progress.lines == 6 && progress.inStock == 3 && progress.inRacks == 1 && progress.otherPlaces == 1);
  assert(progress.noLocation == 1 && progress.places == vector<string>{"Drawer 4"});
  assert(progress.noLocationParts == vector<string>{"1k 0603"});
  assert(progress.toConfirm == 1 && progress.toChoose == 2 && progress.chosen == 0 && progress.ordered == 0);
  assert(bomOverviewSummary(progress, 2) == "2 boards. 3 of 6 parts are in stock. 3 are not yet.");

  // A chosen part, then an order for it.
  const auto capacitorKey = bomLineKey(bom.lines[4]);
  BomEnrichmentFlags flags;
  flags.chosen = true;
  enrichment[capacitorKey] = *bomEnrichmentEntry(BomLookupOutcome::Found, "CL21A226MAQNNNE", flags, kVendorProviderTme);
  progress = bomProjectProgress(analysis, enrichment, store);
  assert(progress.toChoose == 1 && progress.chosen == 1);
  auto steps = bomProjectSteps(progress, "1.20 EUR", "TME");
  assert(steps.size() == 4 && steps[0].count == "1 to do" && steps[0].open);
  assert(steps[1].sentence == "2 parts are not in stock. 1 chosen at TME." && steps[1].count == "1 to do");
  assert(steps[2].sentence == "1 part chosen, about 1.20 EUR at TME." && steps[3].count == "-" && !steps[3].open);
  const BomOrder order{kVendorProviderTme, "CL21A226MAQNNNE", 10, 1700000000};
  assert(decodeBomOrder(encodeBomOrder(order))->quantity == 10 && !decodeBomOrder("tme\x1fpart\x1fx\x1f" "1").has_value());
  enrichment[bomOrderKey(capacitorKey)] = encodeBomOrder(order);
  progress = bomProjectProgress(analysis, enrichment, store);
  assert(progress.chosen == 0 && progress.ordered == 1);
  steps = bomProjectSteps(progress, "", "");
  assert(steps[2].count == "-" && steps[3].sentence == "1 part ordered, not received yet." && steps[3].open);

  // "None of these" sends the line to buying. A part confirmed for a line counts though the matcher would not list it.
  confirmations[bomLineKey(bom.lines[3])] = kBomNotInStock;
  confirmations[bomLineKey(bom.lines[5])] = encodeBomConfirmation({"p-header", bomItemFingerprint(header)});
  analysis = analyzeBom(bom, store.items(), 1, confirmations);
  progress = bomProjectProgress(analysis, enrichment, store);
  assert(progress.toConfirm == 0 && progress.inStock == 4 && progress.otherPlaces == 2 && progress.toChoose == 1);
  assert(bomQuantityToBuy(analysis.matches[3]) == 1);
  header.partName = "Renamed part";
  store.items().back() = header;
  analysis = analyzeBom(bom, store.items(), 1, confirmations);
  assert(bomProjectProgress(analysis, enrichment, store).inStock == 3);
  progress.inStock = progress.lines;
  assert(bomOverviewSummary(progress, 1) == "1 board. All 6 parts are in stock.");
}

void testBomEnrichmentFlags() {
  BomEnrichmentFlags flags;
  flags.verified = true;
  flags.check = true;
  flags.note = "variants: N4, N8\x1e";
  const auto stored = bomEnrichmentEntry(BomLookupOutcome::Found, " ESP32-S3-WROOM-1-N4 ", flags, kVendorProviderDigiKey);
  assert(stored.has_value() && bomEnrichmentPart(*stored) == "ESP32-S3-WROOM-1-N4");
  assert(bomEnrichmentVerified(*stored) && bomEnrichmentProvider(*stored) == kVendorProviderDigiKey);
  const auto read = bomEnrichmentFlags(*stored);
  assert(read.verified && read.check && !read.chosen && read.note == "variants: N4, N8");
  assert(bomSuggestionCheckText(*stored) == "check: variants: N4, N8");
  // A TME suggestion keeps its supplier behind the flags.
  flags = {};
  flags.chosen = true;
  const auto tme = bomEnrichmentEntry(BomLookupOutcome::Found, "0ZCM0010FF2G", flags, kVendorProviderTme).value();
  assert(bomEnrichmentProvider(tme) == kVendorProviderTme && bomEnrichmentChosen(tme));
  assert(bomSuggestionCheckText(tme) == "chosen by you");
  // No part: the note says why, and a line many parts fit waits for the user's pick.
  flags = {};
  flags.note = "not sold as 16-HTSSOP at DigiKey";
  const auto missing = bomEnrichmentEntry(BomLookupOutcome::NoMatch, "", flags, "").value();
  assert(bomEnrichmentPart(missing).empty() && bomEnrichmentProvider(missing).empty() && !bomEnrichmentNeedsChoice(missing));
  assert(bomSuggestionCheckText(missing) == "not sold as 16-HTSSOP at DigiKey");
  flags = {};
  flags.needsChoice = true;
  const auto pick = bomEnrichmentEntry(BomLookupOutcome::NoMatch, "", flags, "").value();
  assert(pick == kBomEnrichmentNeedsChoice && bomEnrichmentNeedsChoice(pick) && bomEnrichmentPart(pick).empty());
  assert(bomSuggestionCheckText(pick) == "pick a part");
  assert(!bomEnrichmentEntry(BomLookupOutcome::Failed, "X", flags, "").has_value());
  // Values written before the flags read as they did.
  assert(bomSuggestionCheckText("verified\x1eSYN-1") == "verified" && !bomEnrichmentFlags("verified\x1eSYN-1").check);
  assert(bomSuggestionCheckText("SYN-1") == "check before ordering");
  // A pick in one project is offered to the others with the same line.
  vector<BomProject> projects(2);
  projects[0].id = "a";
  projects[1].id = "b";
  projects[0].enrichment["led|led0603"] = tme;
  projects[1].enrichment["led|led0603"] = "SYN-2";
  assert(bomChosenElsewhere(projects, "b", "led|led0603") == tme);
  assert(bomChosenElsewhere(projects, "a", "led|led0603").empty());
  assert(bomChosenElsewhere(projects, "b", "other").empty());
}

// Shaped like a v4 keyword search answer: products repeat in ExactMatches, marketplace listings have no offers.
void testDigiKeySearchProducts() {
  using namespace digikey_detail;
  const string product =
      R"j({"Description":{"ProductDescription":"RES 19.1K OHM 1% 1/10W 0603"},"Manufacturer":{"Id":1,"Name":"Synthetic"},)j"
      R"j("ManufacturerProductNumber":"SYN-19K1","ProductStatus":{"Status":"Active"},"QuantityAvailable":5560,)j"
      R"j("Category":{"Name":"Resistors"},"Parameters":[{"ParameterText":"Resistance","ValueText":"19.1 kOhms"},)j"
      R"j({"ParameterText":"Package / Case","ValueText":"0603 (1608 Metric)"}],"ProductVariations":[)j"
      R"j({"DigiKeyProductNumber":"SYN-19K1-CT-ND","PackageType":{"Name":"Cut Tape (CT)"},)j"
      R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.09}],"MarketPlace":false,)j"
      R"j("QuantityAvailableforPackageType":5560,"MinimumOrderQuantity":1,"StandardPackage":1}]})j";
  const string market =
      R"j({"Manufacturer":{"Name":"Reseller"},"ManufacturerProductNumber":"SYN-19K1-M","ProductStatus":{"Status":"Active"},)j"
      R"j("ProductVariations":[{"DigiKeyProductNumber":"M-ND","PackageType":{"Name":"Bulk"},)j"
      R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.01}],"MarketPlace":true}]})j";
  string error;
  const auto root = parseJson(R"j({"SearchLocaleUsed":{"Currency":"EUR"},"ExactMatches":[)j" + product +
                                  R"j(],"Products":[)j" + product + "," + market + "]}",
                              &error);
  assert(root.has_value());
  const auto products = parseSearchProducts(*root);
  assert(products.size() == 2);
  const auto candidate = digiKeyCandidate(products[0]);
  assert(candidate.manufacturerPartNumber == "SYN-19K1" && candidate.stock == 5560ULL);
  assert(vendorParameter(candidate, "Resistance") == "19.1 kOhms" && candidate.offers.size() == 1);
  assert(candidate.offers[0].currency == "EUR" && candidate.offers[0].sku == "SYN-19K1-CT-ND");
  assert(vendorCandidateCost(candidate, 10)->totalMicros == 900000);
  // Another seller's listing has no offer, so matching never prefers it.
  assert(digiKeyCandidate(products[1]).offers.empty() && !vendorCandidateCost(digiKeyCandidate(products[1]), 1));
}

void testBomShortageCsvWithOffers() {
  KicadBomFile bom;
  bom.ok = true;
  BomLine line;
  line.designation = "10k";
  line.footprint = "R_0603_1608Metric";
  line.designators = {"R1"};
  line.quantityPerBoard = 7;
  bom.lines.push_back(line);
  BomLine covered = line;
  covered.designation = "1k";
  covered.designators = {"R2"};
  bom.lines.push_back(covered);
  InventoryItem stocked;
  stocked.id = "stocked-1k";
  stocked.partName = "RES 1K OHM 0603";
  stocked.category = "Resistors";
  stocked.quantity = 10;
  stocked.parameters = {{"Resistance", "1 kOhms"}, {"Package / Case", "0603 (1608 Metric)"}};
  const auto analysis = analyzeBom(bom, {stocked}, 1, {});

  auto offer = cutTapeOffer();
  offer.productUrl = "https://www.digikey.de/en/products/detail/x/490-3261-1-ND";
  uint64_t asked = 0;
  const BomPurchaseFinder finder = [&](const BomLine& wanted, const BomMatch&, uint64_t toBuy) -> optional<PurchaseChoice> {
    if (wanted.designation != "10k") return nullopt;
    asked = toBuy;
    PurchaseChoice choice;
    choice.offer = offer;
    choice.cost = offerCost(offer, toBuy);
    return choice;
  };
  const auto csv = buildBomShortageCsv(analysis, {}, finder);
  assert(csv.rows == 1 && csv.pricedRows == 1 && asked == 7);
  assert(csv.text.find("Suggestion check,Vendor,Vendor part number,Order quantity,Unit price,Order total,Currency,Link,Cheaper elsewhere\r\n") !=
         string::npos);
  // 7 pieces at the quantity-1 break of 0.09 each.
  assert(csv.text.find(",\"DigiKey\",\"490-3261-1-ND\",7,0.09,0.63,\"EUR\",\"https://www.digikey.de/en/products/detail/x/490-3261-1-ND\",\"\"\r\n") !=
         string::npos);
  assert(csv.totalMicros == 7 * 90000 && csv.purchaseCurrency == "EUR");

  // A line without an offer keeps empty cells in the same columns.
  const auto none = buildBomShortageCsv(analysis, {}, [](const BomLine&, const BomMatch&, uint64_t) { return optional<PurchaseChoice>(); });
  assert(none.pricedRows == 0 && none.text.find(",\"\",\"\",\"\",,,,,,,,\r\n") != string::npos);
}

void testVendorOfferPriceBreaksAndFreshness() {
  vector<PriceBreak> breaks = {{100, 12200}, {0, 5}, {1, 90000}, {10, 0}, {100, 99}, {10, 22000}};
  assert(normalizePriceBreaks(breaks));
  assert(breaks.size() == 3);
  assert(breaks[0].quantity == 1 && breaks[1].quantity == 10 && breaks[2].quantity == 100);
  assert(breaks[2].unitMicros == 12200);
  vector<PriceBreak> none = {{0, 1}, {5, 0}};
  assert(!normalizePriceBreaks(none) && none.empty());

  VendorOffer offer = cutTapeOffer();
  const std::time_t now = 1792750000;
  offer.fetchedAt = now - kOfferFreshSeconds;
  assert(offerIsFresh(offer, now));
  offer.fetchedAt = now - kOfferFreshSeconds - 1;
  assert(!offerIsFresh(offer, now));
  offer.fetchedAt = now + 60;
  assert(!offerIsFresh(offer, now));
  offer.fetchedAt = 0;
  assert(!offerIsFresh(offer, now));
}

void testVendorOfferCost() {
  const auto offer = cutTapeOffer();
  // 90 pieces fall in the 50 break.
  const auto ninety = offerCost(offer, 90);
  assert(ninety.priced && ninety.orderQuantity == 90 && ninety.extra == 0);
  assert(ninety.unitMicros == 14400 && ninety.totalMicros == 1296000);
  // 100 pieces cost less than 90; that is offered, not chosen.
  const auto larger = cheaperLargerOrder(offer, 90);
  assert(larger.has_value() && larger->orderQuantity == 100 && larger->extra == 10);
  assert(larger->totalMicros == 1220000);
  assert(!cheaperLargerOrder(offer, 100).has_value());
  assert(!offerCost(offer, 0).priced);

  // A reel: the minimum order and the multiple raise the order; the reeling fee is added once.
  VendorOffer reel;
  reel.breaks = {{2500, 105800}};
  reel.minimumOrder = 2500;
  reel.multiple = 2500;
  const auto one = offerCost(reel, 1);
  assert(one.priced && one.orderQuantity == 2500 && one.extra == 2499);
  assert(offerCost(reel, 2501).orderQuantity == 5000);
  reel.reelingFeeMicros = 5500000;
  assert(offerCost(reel, 1).totalMicros == 2500 * 105800 + 5500000);

  // No break at or below the order: not priced.
  VendorOffer fromTen;
  fromTen.breaks = {{10, 1000}};
  assert(!offerCost(fromTen, 5).priced);
  assert(!offerCost(fromTen, kMaximumOrderQuantity + 1).priced);
}

void testVendorOfferDescribe() {
  const std::time_t now = 1792750000;
  auto offer = cutTapeOffer();
  offer.packaging = "Cut Tape (CT)";
  offer.stock = 1200;
  offer.fetchedAt = now - 60;
  auto line = describeOffer(offer, "EUR", now);
  assert(line.sku == "490-3261-1-ND" && line.price == "0.09 EUR" && line.facts == "1200 in stock, Cut Tape");
  assert(line.status == OfferStatus::None && line.statusWord.empty());

  // A reel starts at its first break; the fee and a non-ASCII mark are handled.
  VendorOffer reel = offer;
  reel.breaks = {{10000, 4600}};
  reel.packaging = "Digi-Reel\xC2\xAE";
  reel.stock.reset();
  reel.reelingFeeMicros = 5500000;
  line = describeOffer(reel, "EUR", now);
  assert(line.price == "0.0046 EUR");
  assert(line.facts == "stock unknown, Digi-Reel, from 10000 pcs, reel fee 5.50 EUR");
  // A minimum order above the first break is where buying starts.
  reel.breaks = {{1, 4600}};
  reel.minimumOrder = 2500;
  assert(describeOffer(reel, "EUR", now).facts == "stock unknown, Digi-Reel, from 2500 pcs, reel fee 5.50 EUR");
  // Mouser and TME send no packaging: the line still has the part number, and the facts no gap.
  VendorOffer tme;
  tme.provider = "tme";
  tme.sku = "SYN-OPA-0200";
  tme.currency = "PLN";
  tme.breaks = {{2, 1816016}};
  tme.stock = 7916;
  line = describeOffer(tme, "PLN", now);
  assert(line.sku == "SYN-OPA-0200" && line.price == "1.816 PLN" && line.facts == "7916 in stock, from 2 pcs");

  // Not sold outranks another currency, which outranks an old price.
  offer.fetchedAt = now - kOfferFreshSeconds - 1;
  assert(describeOffer(offer, "EUR", now).statusWord == "Old price");
  assert(describeOffer(offer, "PLN", now).statusWord == "Other currency");
  // With no shared currency chosen, nothing is another currency.
  assert(describeOffer(offer, "", now).status == OfferStatus::OldPrice);
  // An obsolete part is End of life: it outranks an old price, and another currency outranks it.
  offer.lifecycle = "Obsolete";
  assert(lifecycleIsObsolete("OBSOLETE") && !lifecycleIsObsolete("Not For New Designs") && !lifecycleIsObsolete(""));
  assert(describeOffer(offer, "EUR", now).status == OfferStatus::EndOfLife);
  assert(describeOffer(offer, "EUR", now).statusWord == "End of life");
  assert(describeOffer(offer, "", now).status == OfferStatus::EndOfLife);
  assert(describeOffer(offer, "PLN", now).status == OfferStatus::OtherCurrency);
  offer.orderable = false;
  assert(describeOffer(offer, "PLN", now).status == OfferStatus::NotSold);
  assert(describeOffer(offer, "PLN", now).statusWord == "Not sold");
}

void testVendorOfferStoreRoundTrip() {
  const auto directory = testTempRoot() / "inventatory-vendor-offer-store";
  error_code cleanupError;
  filesystem::remove_all(directory, cleanupError);
  const auto path = vendorOfferDatabasePath(directory);
  assert(path.filename() == "vendor-offers.db");

  // No file yet: no offers, and no error.
  vector<VendorOffer> loaded;
  string error;
  assert(loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error) && loaded.empty());

  auto cut = cutTapeOffer();
  cut.stock = 1200;
  cut.productUrl = "https://www.digikey.de/en/products/detail/synthetic/SYN-CAP-0100/1";
  cut.packaging = "Cut Tape (CT)";
  cut.lifecycle = "Active";
  cut.fetchedAt = 1792750000;
  VendorOffer reel = cut;
  reel.sku = "SYN-0100-6-ND";
  reel.stock.reset();
  reel.reelingFeeMicros = 5500000;
  reel.minimumOrder = 1;
  reel.multiple = 1;
  reel.orderable = false;
  assert(saveVendorOffers(path, "digikey", "SYN-0100-1-ND", {cut, reel}, &error));
  assert(loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error));
  assert(loaded.size() == 2);
  assert(loaded[0].sku == "490-3261-1-ND" && loaded[0].currency == "EUR" && loaded[0].stock == 1200ULL);
  assert(loaded[0].breaks.size() == 5 && loaded[0].breaks[2].quantity == 50 && loaded[0].breaks[2].unitMicros == 14400);
  assert(loaded[0].productUrl == cut.productUrl && loaded[0].packaging == "Cut Tape (CT)");
  assert(loaded[0].lifecycle == "Active" && loaded[0].orderable && loaded[0].fetchedAt == 1792750000);
  assert(!loaded[0].reelingFeeMicros.has_value());
  assert(loaded[1].sku == "SYN-0100-6-ND" && !loaded[1].stock.has_value());
  assert(loaded[1].reelingFeeMicros == 5500000 && !loaded[1].orderable);
  // Another lookup or vendor sees nothing of these.
  assert(loadVendorOffers(path, "mouser", "SYN-0100-1-ND", loaded, &error) && loaded.empty());

  // A refresh replaces the offers of that lookup only.
  cut.breaks = {{1, 80000}};
  assert(saveVendorOffers(path, "digikey", "SYN-0100-1-ND", {cut}, &error));
  assert(loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error));
  assert(loaded.size() == 1 && loaded[0].breaks.size() == 1 && loaded[0].breaks[0].unitMicros == 80000);

  // An incomplete offer fails the save and leaves the saved ones as they were.
  VendorOffer incomplete = cut;
  incomplete.currency = "euro";
  assert(!saveVendorOffers(path, "digikey", "SYN-0100-1-ND", {incomplete}, &error));
  assert(loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error) && loaded.size() == 1);
  assert(!saveVendorOffers(path, "", "SYN-0100-1-ND", {cut}, &error));

  // A file from a newer release is refused, not overwritten.
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "PRAGMA user_version = 2"));
  }
  assert(!loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error));
  assert(error.find("newer") != string::npos);
  assert(!saveVendorOffers(path, "digikey", "SYN-0100-1-ND", {cut}, &error));
  filesystem::remove_all(directory, cleanupError);
}

void testMouserConfigValidity() {
  assert(!MouserConfig{}.valid());
  assert(!MouserConfig{"synthetic key"}.valid());
  assert(!MouserConfig{"synthetic\tkey"}.valid());
  assert(!MouserConfig{" synthetic"}.valid());
  assert(!MouserConfig{string("synthetic\x01key")}.valid());
  assert(!MouserConfig{string("synthetic\x7fkey")}.valid());
  assert(MouserConfig{kSyntheticMouserKey}.valid());
  assert(MouserConfig{string(256, 'a')}.valid());
  assert(!MouserConfig{string(257, 'a')}.valid());
}

// The guards that answer before any request: these calls make no network traffic.
void testMouserLookupGuardsMakeNoRequest() {
  MouserApiClient client(MouserConfig{kSyntheticMouserKey});
  MouserLookupOutcome outcome = MouserLookupOutcome::Found;
  string error;
  // A part number shorter than 2 bytes or longer than 100 cannot be asked for.
  for (const string& partNumber : {string("A"), string("  B  "), string(), string(101, 'A')}) {
    outcome = MouserLookupOutcome::Found;
    assert(!client.lookupByPartNumber(partNumber, outcome, &error).has_value());
    assert(outcome == MouserLookupOutcome::NoMatch);
  }
  // Without a valid key nothing is sent, and the message names Mouser only.
  MouserApiClient unconfigured(MouserConfig{});
  assert(!unconfigured.lookupByPartNumber("SYN-0001", outcome, &error).has_value());
  assert(outcome == MouserLookupOutcome::Failed);
  assert(error.find("Mouser") != string::npos && error.find("DigiKey") == string::npos);
  error.clear();
  assert(!unconfigured.testConnection(&error));
  assert(error.find("Mouser") != string::npos && error.find("DigiKey") == string::npos);
}

// One synthetic Mouser product, as a lookup returns it. Every value is made up.
MouserProductDetails syntheticMouserProduct() {
  MouserProductDetails details;
  details.vendorMetadata.provider = kVendorProviderMouser;
  details.vendorMetadata.providerProductNumber = "999-SYN-OPA-0001";
  details.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0001";
  details.vendorMetadata.title = "Synthetic dual amplifier";
  details.vendorMetadata.categoryPath = {"Synthetic Amplifiers"};
  details.vendorMetadata.productUrl = "https://example.invalid/mouser/999-SYN-OPA-0001";
  details.manufacturerName = "Synthetic Parts Co";
  details.productDescription = "Synthetic dual amplifier";
  details.categoryName = "Synthetic Amplifiers";
  details.parameters = {{"Package / Case", "SOIC-8"}, {"Number of Channels", "2 Channel"}};
  details.packageName = "SOIC-8";
  details.datasheetUrl = "https://example.invalid/mouser/syn-opa-0001.pdf";
  details.productUrl = details.vendorMetadata.productUrl;
  details.quantityAvailable = "1234";
  details.unitPrice = "$0.42";
  return details;
}

void testMouserMergeKeepsSelectedIdentity() {
  const auto mouser = syntheticMouserProduct();

  // An empty item takes Mouser as its selected source and is filled from the record.
  InventoryItem item;
  assert(app_actions::mergeMouserMetadata(item, mouser));
  assert(item.vendorMetadata.provider == "mouser");
  assert(item.vendorMetadata.providerProductNumber == "999-SYN-OPA-0001");
  assert(item.vendorMetadata.manufacturerPartNumber == "SYN-OPA-0001");
  assert(item.vendorMetadata.productUrl == "https://example.invalid/mouser/999-SYN-OPA-0001");
  assert(item.partName == "Synthetic dual amplifier");
  assert(item.manufacturer == "Synthetic Parts Co");
  assert(item.category == "Synthetic Amplifiers");
  assert(item.sku == "SYN-OPA-0001");
  assert(item.datasheetUrl == "https://example.invalid/mouser/syn-opa-0001.pdf");
  assert(item.productUrl == "https://example.invalid/mouser/999-SYN-OPA-0001");
  assert(item.syncStatus == "synced");
  assert(item.vendorSources.empty());
  const auto parameterValue = [&](const string& name) {
    for (const auto& parameter : item.parameters) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(parameterValue("Number of Channels") == "2 Channel");
  assert(parameterValue("Quantity Available") == "1234");
  assert(parameterValue("Unit Price") == "$0.42");
  assert(originProvider(item) == "mouser");
  // The same product again changes nothing.
  assert(!app_actions::mergeMouserMetadata(item, mouser));

  // An item bound to DigiKey keeps DigiKey as its selected source and keeps Mouser beside it.
  InventoryItem digiKeyItem;
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "SYN-0001-ND";
  assert(app_actions::mergeMouserMetadata(digiKeyItem, mouser));
  assert(digiKeyItem.vendorMetadata.provider == "digikey");
  assert(digiKeyItem.vendorMetadata.providerProductNumber == "SYN-0001-ND");
  assert(digiKeyItem.vendorSources.size() == 1);
  assert(digiKeyItem.vendorSources.front().provider == "mouser");
  assert(digiKeyItem.vendorSources.front().providerProductNumber == "999-SYN-OPA-0001");
  assert(!app_actions::mergeMouserMetadata(digiKeyItem, mouser));

  // A record without a Mouser part number is neither applied nor stored.
  MouserProductDetails unnamed;
  unnamed.vendorMetadata.provider = kVendorProviderMouser;
  unnamed.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0001";
  InventoryItem empty;
  assert(!app_actions::mergeMouserMetadata(empty, unnamed));
  assert(empty.vendorMetadata.provider.empty());
  assert(!app_actions::mergeMouserMetadata(digiKeyItem, unnamed));
  assert(digiKeyItem.vendorSources.size() == 1);
}

void testMouserRecordConflictGuard() {
  const auto mouser = syntheticMouserProduct();
  InventoryItem stored;
  stored.vendorMetadata.provider = "mouser";
  stored.vendorMetadata.manufacturerPartNumber = "syn opa/0001";
  // The same number, written with another letter case and punctuation, agrees.
  assert(app_actions::mouserRecordConflict(stored, mouser).empty());
  // Another number is a different part.
  stored.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0002";
  assert(app_actions::mouserRecordConflict(stored, mouser) == "manufacturer part number");
  // Nothing to compare on either side is no conflict.
  InventoryItem blank;
  assert(app_actions::mouserRecordConflict(blank, mouser).empty());
  MouserProductDetails withoutNumber = mouser;
  withoutNumber.vendorMetadata.manufacturerPartNumber.clear();
  assert(app_actions::mouserRecordConflict(stored, withoutNumber).empty());
}

void testMouserPartNumberOf() {
  // From a part that came from Mouser.
  InventoryItem mouserItem;
  mouserItem.vendorMetadata.provider = "Mouser";
  mouserItem.vendorMetadata.providerProductNumber = " 999-SYN-0001 ";
  mouserItem.vendorMetadata.productUrl = "https://example.invalid/mouser/999-SYN-0001";
  assert(mouserPartNumberOf(mouserItem) == "999-SYN-0001");
  assert(mouserProductUrlOf(mouserItem) == "https://example.invalid/mouser/999-SYN-0001");

  // From a Mouser record kept beside a DigiKey part.
  InventoryItem digiKeyItem;
  digiKeyItem.digikeyPartNumber = "SYN-0001-ND";
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "SYN-0001-ND";
  digiKeyItem.vendorMetadata.productUrl = "https://example.invalid/digikey/SYN-0001-ND";
  assert(mouserPartNumberOf(digiKeyItem).empty());
  assert(mouserProductUrlOf(digiKeyItem).empty());
  VendorProductMetadata mouserRecord;
  mouserRecord.provider = "mouser";
  mouserRecord.providerProductNumber = "999-SYN-0002";
  mouserRecord.productUrl = "https://example.invalid/mouser/999-SYN-0002";
  digiKeyItem.vendorSources.push_back(mouserRecord);
  assert(mouserPartNumberOf(digiKeyItem) == "999-SYN-0002");
  assert(mouserProductUrlOf(digiKeyItem) == "https://example.invalid/mouser/999-SYN-0002");

  // Empty for a part with no Mouser record.
  InventoryItem tmeItem;
  tmeItem.vendorMetadata.provider = "tme";
  tmeItem.vendorMetadata.providerProductNumber = "SYN-TME-0001";
  assert(mouserPartNumberOf(tmeItem).empty());
  InventoryItem unbound;
  unbound.sku = "SYN-0001";
  assert(mouserPartNumberOf(unbound).empty());
  InventoryItem noNumber;
  noNumber.vendorMetadata.provider = "mouser";
  assert(mouserPartNumberOf(noNumber).empty());

  // Completeness counts a Mouser part number the same way as a DigiKey number or a TME symbol.
  InventoryItem bare;
  bare.partName = "Part";
  bare.manufacturer = "Maker";
  bare.category = "Category";
  bare.datasheetUrl = "https://example.invalid/sheet.pdf";
  bare.productUrl = "https://example.invalid/part";
  bare.vendorMetadata.provider = "mouser";
  assert(bare.hasMissingMetadata());
  bare.vendorMetadata.providerProductNumber = "999-SYN-0001";
  assert(!bare.hasMissingMetadata());

  // mouser: finds a part by Mouser part number, as source or as a record beside another.
  mouserItem.id = "mouser-bound";
  mouserItem.partName = "Amplifier";
  mouserItem.quantity = 1;
  digiKeyItem.id = "digikey-bound";
  digiKeyItem.partName = "Capacitor";
  digiKeyItem.quantity = 1;
  tmeItem.id = "tme-bound";
  tmeItem.partName = "Fuse";
  tmeItem.quantity = 1;
  const vector<InventoryItem> items = {mouserItem, digiKeyItem, tmeItem};
  const vector<InventatoryRack> racks;
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, racks, 5)) ids.push_back(items[index].id);
    return ids;
  };
  assert((idsFor("mouser:999-SYN-0001") == vector<string>{"mouser-bound"}));
  assert((idsFor("mouser:999-SYN-0002") == vector<string>{"digikey-bound"}));
  assert((idsFor("mouser:SYN-TME-0001") == vector<string>{}));
}

// A part is refreshed only from its own vendor: a Mouser part never from DigiKey or TME.
void testMouserRefreshUsesOriginOnly() {
  InventoryItem mouserItem;
  mouserItem.sku = "SYN-OPA-0001";
  mouserItem.vendorMetadata.provider = "mouser";
  mouserItem.vendorMetadata.providerProductNumber = "999-SYN-OPA-0001";
  mouserItem.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0001";
  assert(app_actions::mouserRefreshLookup(mouserItem) == "999-SYN-OPA-0001");
  assert(app_actions::digiKeyRefreshLookup(mouserItem).empty());
  assert(app_actions::tmeRefreshIdentifier(mouserItem).value.empty());

  // A Mouser part without its number is searched by manufacturer part number, then by SKU.
  InventoryItem byPartNumber;
  byPartNumber.vendorMetadata.provider = "mouser";
  byPartNumber.vendorMetadata.manufacturerPartNumber = " SYN-OPA-0001 ";
  assert(app_actions::mouserRefreshLookup(byPartNumber) == "SYN-OPA-0001");
  InventoryItem bySku;
  bySku.sku = " SYN-OPA-0001 ";
  bySku.vendorMetadata.provider = "mouser";
  assert(app_actions::mouserRefreshLookup(bySku) == "SYN-OPA-0001");

  // A DigiKey part with a Mouser record beside it is refreshed from DigiKey only.
  InventoryItem digiKeyItem;
  digiKeyItem.digikeyPartNumber = "SYN-0001-ND";
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "SYN-0001-ND";
  VendorProductMetadata mouserRecord;
  mouserRecord.provider = "mouser";
  mouserRecord.providerProductNumber = "999-SYN-0001";
  digiKeyItem.vendorSources.push_back(mouserRecord);
  assert(app_actions::mouserRefreshLookup(digiKeyItem).empty());
  assert(app_actions::digiKeyRefreshLookup(digiKeyItem) == "SYN-0001-ND");

  // A TME part, and a part with no recorded origin, are not looked up at Mouser.
  InventoryItem tmeItem;
  tmeItem.vendorMetadata.provider = "tme";
  tmeItem.vendorMetadata.providerProductNumber = "SYN-TME-0001";
  tmeItem.vendorSources.push_back(mouserRecord);
  assert(app_actions::mouserRefreshLookup(tmeItem).empty());
  InventoryItem unbound;
  unbound.sku = "SYN-OPA-0001";
  assert(app_actions::mouserRefreshLookup(unbound).empty());
}

// History names Mouser commits and filters them apart from the other vendors.
void testMouserHistoryFilter() {
  using history_page_detail::HistorySourceFilter;
  InventoryCommit tme;
  tme.id = "tme-id";
  tme.source = "tme";
  tme.message = "TME refresh batch";
  InventoryCommit mouser;
  mouser.id = "mouser-id";
  mouser.source = "mouser";
  mouser.message = "Mouser refresh batch";
  const vector<InventoryCommit> commits = {tme, mouser};
  assert(history_page_detail::historyCommitType(mouser) == "MOUSER");
  assert((history_page_detail::filteredHistoryIndices(commits, {}, HistorySourceFilter::Mouser) ==
          vector<size_t>{1}));
  assert((history_page_detail::filteredHistoryIndices(commits, {}, HistorySourceFilter::Tme) == vector<size_t>{0}));
}

// A Mouser commit without a message gets the Mouser wording, and the record survives a reload.
void testMouserCommitIsRecorded() {
  const auto path = testTempRoot() / "inventatory-mouser-commit-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore store;
  InventoryItem item;
  item.id = "mouser-commit-item";
  item.partName = "Synthetic part";
  item.quantity = 2;
  item.lastUpdated = 1710000000;
  item.createdAt = 1710000000;
  store.items().push_back(item);
  assert(ensureInventoryCommitHistory(path, store));
  assert(store.save(path));

  InventoryStore refreshed = store;
  assert(app_actions::mergeMouserMetadata(refreshed.items().front(), syntheticMouserProduct()));
  InventoryCommitDraft draft;
  draft.source = "mouser";
  InventoryCommit committed;
  assert(refreshed.saveWithCommit(path, store, draft, {}, nullptr, &committed));
  assert(committed.message.rfind("Applied Mouser enrichment", 0) == 0);
  assert(committed.changedItemCount == 1);

  InventoryStore reloaded;
  assert(reloaded.load(path));
  assert(reloaded.items().size() == 1);
  assert(reloaded.items().front().vendorMetadata.provider == "mouser");
  assert(mouserPartNumberOf(reloaded.items().front()) == "999-SYN-OPA-0001");
  filesystem::remove(path, cleanupError);
}

// A reached request limit is distinct from other Mouser failures; a BOM run stops only then.
void testMouserLimitReachedWording() {
  vector<MouserProductDetails> products;
  string error;
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", products,
                                    &error));
  assert(mouserLimitReached(error));
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Code":"TooManyRequests","Message":"Daily quota used"}]})",
                                    products, &error));
  assert(mouserLimitReached(error));

  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"The API key is not valid."}]})", products, &error));
  assert(!mouserLimitReached(error));
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Synthetic failure"}]})", products, &error));
  assert(!mouserLimitReached(error));
  assert(!parseMouserSearchResponse("<html>Service unavailable</html>", products, &error));
  assert(!mouserLimitReached(error));
  assert(!mouserLimitReached("Unable to reach Mouser"));
  assert(!mouserLimitReached("Mouser has no product with part number 999-SYN-OPA-0001"));
  assert(!mouserLimitReached(""));
}

// A record without a Mouser part number never matches: nothing can be merged or ordered from it.
void testMouserKeepMatchesNeedMouserNumber() {
  const auto orderable = syntheticMouserProduct();
  auto noMouserNumber = orderable;
  noMouserNumber.vendorMetadata.providerProductNumber.clear();
  auto other = orderable;
  other.vendorMetadata.providerProductNumber = "999-SYN-OPA-0002";
  other.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0002";

  // Matches the manufacturer part number in any case; a record without a Mouser number is dropped.
  auto kept = keepMouserMatches({orderable, noMouserNumber, other}, "syn-opa-0001");
  assert(kept.size() == 1);
  assert(kept.front().vendorMetadata.providerProductNumber == "999-SYN-OPA-0001");
  // The part number may also be the Mouser part number.
  kept = keepMouserMatches({noMouserNumber, orderable, other}, "999-SYN-OPA-0002");
  assert(kept.size() == 1);
  assert(kept.front().vendorMetadata.manufacturerPartNumber == "SYN-OPA-0002");
  // Two records that match and have a Mouser number are both kept, in their order.
  auto twin = orderable;
  twin.vendorMetadata.providerProductNumber = "998-SYN-OPA-0001";
  kept = keepMouserMatches({orderable, noMouserNumber, twin}, "SYN-OPA-0001");
  assert(kept.size() == 2);
  assert(kept.front().vendorMetadata.providerProductNumber == "999-SYN-OPA-0001");
  assert(kept.back().vendorMetadata.providerProductNumber == "998-SYN-OPA-0001");
  // Nothing is kept if the only match has no Mouser number, or the list or part number is empty.
  assert(keepMouserMatches({noMouserNumber, other}, "SYN-OPA-0001").empty());
  assert(keepMouserMatches({}, "SYN-OPA-0001").empty());
  assert(keepMouserMatches({orderable}, "").empty());
  assert(keepMouserMatches({orderable}, "SYN-OPA-000").empty());

  // Parsed records: an absent or placeholder Mouser number leaves the record out.
  vector<MouserProductDetails> parsed;
  string error;
  assert(parseMouserSearchResponse(
      R"({"Errors":[],"SearchResults":{"Parts":[{"MouserPartNumber":"N/A","ManufacturerPartNumber":"SYN-OPA-0003"},)"
      R"({"ManufacturerPartNumber":"SYN-OPA-0003","Manufacturer":"Synthetic Parts Co"}]}})",
      parsed, &error));
  assert(parsed.size() == 2);
  assert(keepMouserMatches(parsed, "SYN-OPA-0003").empty());
}

// A rejected key is distinct from other Mouser failures; a refresh stops asking only then.
void testMouserKeyRejectedWording() {
  vector<MouserProductDetails> products;
  string error;
  // An Errors entry about the key reads as a rejected key, and not as the limit.
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"The API key is not valid."}]})", products, &error));
  assert(mouserKeyRejected(error));
  assert(!mouserLimitReached(error));
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Code":"Invalid","Message":"Invalid unique identifier."}]})",
                                    products, &error));
  assert(mouserKeyRejected(error));
  // HTTP 401 and 403 read as a rejected key, with their status.
  for (const uint32_t status : {401U, 403U}) {
    error.clear();
    assert(!mouserKeyAccepted(status, "", &error));
    assert(mouserKeyRejected(error));
    assert(error == "Mouser rejected the API key (HTTP " + to_string(status) + ")");
  }
  assert(mouserKeyRejected("Mouser rejected the API key"));
  assert(mouserKeyRejected("Mouser rejected the API key (HTTP 403)"));

  // The limit, other Errors entries, an unreadable body and failed requests are not a rejected key.
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", products,
                                    &error));
  assert(!mouserKeyRejected(error));
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Synthetic failure"}]})", products, &error));
  assert(!mouserKeyRejected(error));
  assert(!parseMouserSearchResponse("<html>Service unavailable</html>", products, &error));
  assert(!mouserKeyRejected(error));
  assert(!mouserKeyRejected("Mouser request failed (HTTP 500)"));
  assert(!mouserKeyRejected("Mouser request limit reached; try again later"));
  assert(!mouserKeyRejected("Unable to reach Mouser"));
  assert(!mouserKeyRejected("Mouser has no product with part number 999-SYN-OPA-0001"));
  assert(!mouserKeyRejected(""));
  // The wording must open the text: a message that only mentions it is not a rejected key.
  assert(!mouserKeyRejected("Request failed after Mouser rejected the API key"));
  assert(!mouserKeyRejected("mouser rejected the api key"));
}

// The key test passes only on a checked answer: a 2xx JSON object without Errors, or HTTP 429.
void testMouserKeyAcceptedChecksTheAnswer() {
  string error;
  // A search answer without Errors passes, with results, without results or as a bare object.
  assert(mouserKeyAccepted(200, R"({"Errors":[],"SearchResults":{"NumberOfResult":0,"Parts":[]}})", &error));
  assert(mouserKeyAccepted(200, R"({"Errors":[],"SearchResults":{"Parts":[{"MouserPartNumber":"999-SYN-0001"}]}})",
                           &error));
  assert(mouserKeyAccepted(200, "{}", &error));
  assert(mouserKeyAccepted(200, R"({"Errors":null,"SearchResults":null})", &error));
  assert(error.empty());
  // A reached limit shows the key was accepted, whatever the body holds.
  assert(mouserKeyAccepted(429, "", &error));
  assert(mouserKeyAccepted(429, "<html>Too many requests</html>", &error));
  assert(mouserKeyAccepted(429, R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", &error));
  assert(error.empty());

  // A server error is not a pass, with or without a JSON body, and its message is the status.
  for (const uint32_t status : {500U, 502U, 503U}) {
    for (const char* body : {"", "<html>Service unavailable</html>", R"({"Errors":[],"SearchResults":{"Parts":[]}})"}) {
      error.clear();
      assert(!mouserKeyAccepted(status, body, &error));
      assert(error == "Mouser request failed (HTTP " + to_string(status) + ")");
    }
  }
  // A client error other than 401, 403 and 429 is not a pass either.
  for (const uint32_t status : {400U, 404U, 408U}) {
    error.clear();
    assert(!mouserKeyAccepted(status, "{}", &error));
    assert(error == "Mouser request failed (HTTP " + to_string(status) + ")");
  }
  // A redirect or informational status is no answer, even with a clean JSON body.
  for (const uint32_t status : {100U, 301U, 302U, 307U}) {
    error.clear();
    assert(!mouserKeyAccepted(status, "{}", &error));
    assert(error == "Mouser request failed (HTTP " + to_string(status) + ")");
  }

  // A 2xx answer that is not a JSON object is not a pass.
  for (const char* body : {"<html>Service unavailable</html>", "[1,2]", R"("text")", "", "{\"Errors\":"}) {
    error.clear();
    assert(!mouserKeyAccepted(200, body, &error));
    assert(error == "Unable to parse the Mouser response");
  }
  assert(!mouserKeyAccepted(204, "", &error));
  // A 2xx answer with an Errors entry is not a pass; a key entry reads as a rejected key.
  assert(!mouserKeyAccepted(200, R"({"Errors":[{"Message":"Synthetic failure"}],"SearchResults":{"Parts":[]}})",
                            &error));
  assert(error == "Mouser: Synthetic failure");
  assert(!mouserKeyAccepted(200, R"({"Errors":[{"Message":"The API key is not valid."}]})", &error));
  assert(mouserKeyRejected(error));
  assert(!mouserKeyAccepted(200, R"({"Errors":[{}]})", &error));
  assert(error == "Mouser returned an error");

  // A rejected key fails with the rejected-key wording, with or without a body.
  assert(!mouserKeyAccepted(401, "", &error));
  assert(error == "Mouser rejected the API key (HTTP 401)");
  assert(!mouserKeyAccepted(403, R"({"Errors":[{"Message":"The API key is not valid."}]})", &error));
  assert(error == "Mouser rejected the API key (HTTP 403)");
  // A limit can come with a failing status; its Errors entry names the limit, not the key.
  assert(!mouserKeyAccepted(403, R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", &error));
  assert(mouserLimitReached(error) && !mouserKeyRejected(error));
  assert(!mouserKeyAccepted(401, R"({"Errors":[{"Message":"Maximum calls per day exceeded"}]})", &error));
  assert(mouserLimitReached(error) && !mouserKeyRejected(error));
  assert(!mouserKeyAccepted(403, R"({"Errors":[{"Message":"The API key is not valid."}]})", &error));
  assert(mouserKeyRejected(error) && !mouserLimitReached(error));
  // Errors about the key on a failing status read as a rejected key.
  assert(!mouserKeyAccepted(400, R"({"Errors":[{"Message":"The API key is not valid."}]})", &error));
  assert(mouserKeyRejected(error));

  // No message names another vendor or carries the key, once redacted as testConnection does.
  const string key = kSyntheticMouserKey;
  assert(!mouserKeyAccepted(200, R"({"Errors":[{"Message":"Request refused for )" + key + R"("}]})", &error));
  const auto shown = redactMouserKey(error, key);
  assert(shown == "Mouser: Request refused for [key]");
  assert(shown.find("DigiKey") == string::npos);
  // A caller that wants no message can pass none.
  assert(!mouserKeyAccepted(500, "", nullptr));
  assert(mouserKeyAccepted(200, "{}", nullptr));
}

// Mouser suggestions carry their own marker; DigiKey and TME storage is unchanged.
void testBomMouserSuggestionStorage() {
  // The stored forms are a compatibility contract: DigiKey parts are bare; TME and Mouser parts
  // carry their supplier marker after the verification marker.
  assert(bomEnrichmentEntry(BomLookupOutcome::Found, "SYN-0001-ND") == string("SYN-0001-ND"));
  assert(bomEnrichmentEntry(BomLookupOutcome::Found, "SYN-0001-ND", true) == string("verified\x1eSYN-0001-ND"));
  assert(bomEnrichmentEntry(BomLookupOutcome::Found, "SYN-TME-0001", false, true) == string("tme\x1eSYN-TME-0001"));
  assert(bomEnrichmentEntry(BomLookupOutcome::Found, "SYN-TME-0001", true, true) ==
         string("verified\x1etme\x1eSYN-TME-0001"));
  const auto mouserEntry =
      bomEnrichmentEntry(BomLookupOutcome::Found, " 999-SYN-OPA-0001 ", false, false, true).value();
  const auto verifiedMouserEntry =
      bomEnrichmentEntry(BomLookupOutcome::Found, "999-SYN-OPA-0001", true, false, true).value();
  assert(mouserEntry == string("mouser\x1e" "999-SYN-OPA-0001"));
  assert(verifiedMouserEntry == string("verified\x1emouser\x1e" "999-SYN-OPA-0001"));
  // A Mouser answer with no part is stored as the plain marker, and a failure is never stored.
  assert(bomEnrichmentEntry(BomLookupOutcome::NoMatch, "", false, false, true) == string(kBomEnrichmentNoMatch));
  assert(bomEnrichmentEntry(BomLookupOutcome::Found, " ", true, false, true) == string(kBomEnrichmentNoMatch));
  assert(!bomEnrichmentEntry(BomLookupOutcome::Failed, "999-SYN-OPA-0001", true, false, true).has_value());
  // The Mouser marker is not the start of any other marker, and none of them is the start of it.
  for (const char* other : {kBomEnrichmentTme, kBomEnrichmentVerified, kBomEnrichmentNoMatch}) {
    assert(string(other).rfind(kBomEnrichmentMouser, 0) != 0);
    assert(string(kBomEnrichmentMouser).rfind(other, 0) != 0);
  }

  // The stored suggestion reads back as its part number, with its verification and its supplier.
  assert(bomEnrichmentPart(mouserEntry) == "999-SYN-OPA-0001");
  assert(bomEnrichmentPart(verifiedMouserEntry) == "999-SYN-OPA-0001");
  assert(!bomEnrichmentVerified(mouserEntry));
  assert(bomEnrichmentVerified(verifiedMouserEntry));
  assert(bomEnrichmentExportText(mouserEntry) == "999-SYN-OPA-0001");
  assert(bomEnrichmentExportText(verifiedMouserEntry) == "999-SYN-OPA-0001");
  assert(bomEnrichmentCached({{"line", mouserEntry}}, "line"));
  assert(bomEnrichmentPart(kBomEnrichmentMouser).empty());

  assert(bomEnrichmentSupplier(mouserEntry) == "Mouser");
  assert(bomEnrichmentSupplier(verifiedMouserEntry) == "Mouser");
  assert(bomEnrichmentSupplier("tme\x1eSYN-TME-0001") == "TME");
  assert(bomEnrichmentSupplier("verified\x1etme\x1eSYN-TME-0001") == "TME");
  assert(bomEnrichmentSupplier("SYN-0001-ND") == "DigiKey");
  assert(bomEnrichmentSupplier("verified\x1eSYN-0001-ND") == "DigiKey");
  assert(bomEnrichmentSupplier("").empty());
  assert(bomEnrichmentSupplier("-").empty());
  assert(bomEnrichmentSupplier(kBomEnrichmentNoMatch).empty());
  assert(bomEnrichmentSupplier(kBomEnrichmentMouser).empty());  // a marker alone names no part

  // Each supplier's entry survives a save and a reload unchanged.
  const auto path = testTempRoot() / "inventatory-bom-mouser-suggestion-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  BomProject project;
  project.id = "bom-mouser";
  project.name = "Synthetic Mouser project";
  project.createdAt = 1710000000;
  project.lastOpened = 1710000100;
  project.bomText = kicadBom;
  project.enrichment = {{"digikey", "verified\x1eSYN-0001-ND"},
                        {"tme", "tme\x1eSYN-TME-0001"},
                        {"mouser", verifiedMouserEntry},
                        {"mouser-check", mouserEntry},
                        {"none", kBomEnrichmentNoMatch}};
  assert(saveBomProjects(path, {project}));
  vector<BomProject> loaded;
  assert(loadBomProjects(path, loaded));
  assert(loaded.size() == 1);
  assert(loaded.front().enrichment == project.enrichment);
  assert(bomEnrichmentSupplier(loaded.front().enrichment.at("mouser")) == "Mouser");
  assert(bomEnrichmentSupplier(loaded.front().enrichment.at("tme")) == "TME");
  assert(bomEnrichmentSupplier(loaded.front().enrichment.at("digikey")) == "DigiKey");
  filesystem::remove(path, cleanupError);

  // The shopping list names Mouser beside the part, and the markers never reach it.
  const auto shortageBom = bomTestFile({bomTestLine("SYN-OPA-0001", "SOIC-8_3.9x4.9mm_P1.27mm", 2)});
  const auto shortage = analyzeBom(shortageBom, {}, 1, {});
  map<string, string> enrichment = {{bomLineKey(shortageBom.lines[0]), verifiedMouserEntry}};
  const auto verifiedCsv = buildBomShortageCsv(shortage, enrichment);
  assert(verifiedCsv.rows == 1);
  assert(verifiedCsv.text.find("\"999-SYN-OPA-0001\",\"Mouser\",\"verified\"\r\n") != string::npos);
  assert(verifiedCsv.text.find(kBomEnrichmentMouser) == string::npos);
  enrichment[bomLineKey(shortageBom.lines[0])] = mouserEntry;
  assert(buildBomShortageCsv(shortage, enrichment).text.find(
             "\"999-SYN-OPA-0001\",\"Mouser\",\"check before ordering\"\r\n") != string::npos);
}

// A Mouser part number matches the stock part that carries it, never a same-text DigiKey part.
void testBomMouserLineMatching() {
  InventoryItem mouserItem;
  mouserItem.id = "opa-mouser";
  mouserItem.partName = "Synthetic dual amplifier";
  mouserItem.quantity = 10;
  mouserItem.vendorMetadata.provider = kVendorProviderMouser;
  mouserItem.vendorMetadata.providerProductNumber = "999-SYN-OPA-0001";
  InventoryItem digiKeyItem;
  digiKeyItem.id = "opa-digikey";
  digiKeyItem.partName = "Synthetic dual amplifier";
  digiKeyItem.quantity = 10;
  digiKeyItem.digikeyPartNumber = "999-SYN-OPA-0001";
  digiKeyItem.vendorMetadata.provider = kVendorProviderDigiKey;
  digiKeyItem.vendorMetadata.providerProductNumber = "999-SYN-OPA-0001";

  const auto mouserLine = bomTestLine("Dual amplifier", "SOIC-8_3.9x4.9mm_P1.27mm", 1, "Mouser", "999-SYN-OPA-0001");
  const auto matched = analyzeBom(bomTestFile({mouserLine}), {digiKeyItem, mouserItem}, 1, {}).matches.front();
  assert(matched.confirmed && matched.chosenItemId() == "opa-mouser");
  assert(matched.candidates.size() == 1 && matched.candidates.front().identity);

  // The DigiKey part alone is not the part the line names.
  const auto digiKeyOnly = analyzeBom(bomTestFile({mouserLine}), {digiKeyItem}, 1, {}).matches.front();
  assert(digiKeyOnly.candidates.empty() && !digiKeyOnly.confirmed);

  // A DigiKey line with the same text matches the DigiKey part, never the Mouser part.
  const auto digiKeyLine = bomTestLine("Dual amplifier", "SOIC-8_3.9x4.9mm_P1.27mm", 1, "DigiKey", "999-SYN-OPA-0001");
  const auto digiKeyMatch = analyzeBom(bomTestFile({digiKeyLine}), {mouserItem, digiKeyItem}, 1, {}).matches.front();
  assert(digiKeyMatch.confirmed && digiKeyMatch.chosenItemId() == "opa-digikey");
  assert(digiKeyMatch.candidates.size() == 1);
  assert(analyzeBom(bomTestFile({digiKeyLine}), {mouserItem}, 1, {}).matches.front().candidates.empty());

  // A Mouser record kept beside a DigiKey source counts as well, as a TME record does.
  InventoryItem beside;
  beside.id = "opa-beside";
  beside.partName = "Synthetic dual amplifier";
  beside.quantity = 4;
  beside.digikeyPartNumber = "SYN-OPA-0001-ND";
  beside.vendorMetadata.provider = kVendorProviderDigiKey;
  beside.vendorMetadata.providerProductNumber = "SYN-OPA-0001-ND";
  VendorProductMetadata mouserRecord;
  mouserRecord.provider = kVendorProviderMouser;
  mouserRecord.providerProductNumber = "999-SYN-OPA-0001";
  beside.vendorSources = {mouserRecord};
  const auto besideMatch = analyzeBom(bomTestFile({mouserLine}), {digiKeyItem, beside}, 1, {}).matches.front();
  assert(besideMatch.confirmed && besideMatch.chosenItemId() == "opa-beside");
}

// Mouser is asked by the line's part number, and its record is suggested only if it can sell it.
void testBomMouserSuggestionChoice() {
  // The query: the Mouser number on a Mouser line, else the manufacturer part number, else a
  // designation that looks like a part number. Value-only or other-supplier lines are not sent.
  assert(bomMouserQuery(bomTestLine("Dual amplifier", "SOIC-8", 1, "Mouser", " 999-SYN-OPA-0001 ", "SYN-OPA-0001")) ==
         "999-SYN-OPA-0001");
  assert(bomMouserQuery(bomTestLine("Dual amplifier", "SOIC-8", 1, "LCSC", "C99999", "SYN-OPA-0001")) ==
         "SYN-OPA-0001");
  assert(bomMouserQuery(bomTestLine("Dual amplifier", "SOIC-8", 1, "DigiKey", "SYN-OPA-0001-ND")).empty());
  assert(bomMouserQuery(bomTestLine("SYN-OPA-0001", "SOIC-8", 1)) == "SYN-OPA-0001");
  assert(bomMouserQuery(bomTestLine("100nF", "C0402", 4)).empty());
  assert(bomMouserQuery(bomTestLine("100nF", "C0402", 4, "LCSC", "C60474")).empty());

  // A part that fits the line is chosen and verified, by manufacturer or Mouser part number.
  const auto product = syntheticMouserProduct();
  const auto mpnLine = bomTestLine("Dual amplifier", "SOIC-8_3.9x4.9mm_P1.27mm", 1, "", "", "SYN-OPA-0001");
  auto chosen = bomMouserSuggestion(mpnLine, product);
  assert(chosen.outcome == BomLookupOutcome::Found);
  assert(chosen.suggestion == "999-SYN-OPA-0001" && chosen.verified);
  const auto mouserLine = bomTestLine("Dual amplifier", "SOIC-8_3.9x4.9mm_P1.27mm", 1, "Mouser", "999-SYN-OPA-0001");
  chosen = bomMouserSuggestion(mouserLine, product);
  assert(chosen.outcome == BomLookupOutcome::Found && chosen.verified);

  // A line with no part number is verified by value and package, as stock is.
  MouserProductDetails capacitor = product;
  capacitor.vendorMetadata.providerProductNumber = "999-SYN-CAP-0001";
  capacitor.vendorMetadata.manufacturerPartNumber = "SYN-CAP-0001";
  capacitor.productDescription = "Synthetic capacitor 100nF 0402";
  capacitor.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0402 (1005 Metric)"}};
  capacitor.packageName = "0402 (1005 Metric)";
  chosen = bomMouserSuggestion(bomTestLine("100nF", "C0402", 4), capacitor);
  assert(chosen.outcome == BomLookupOutcome::Found && chosen.suggestion == "999-SYN-CAP-0001" && chosen.verified);
  chosen = bomMouserSuggestion(bomTestLine("100nF", "C0603", 4), capacitor);
  assert(chosen.outcome == BomLookupOutcome::Found && !chosen.verified);

  // A part that does not fit the line is offered only to be checked before ordering.
  chosen = bomMouserSuggestion(bomTestLine("Dual amplifier", "SOIC-8_3.9x4.9mm_P1.27mm", 1, "", "", "SYN-OPA-0002"),
                               product);
  assert(chosen.outcome == BomLookupOutcome::Found && chosen.suggestion == "999-SYN-OPA-0001" && !chosen.verified);

  // A discontinued part is never chosen, however well it fits.
  auto discontinued = product;
  discontinued.orderable = false;
  discontinued.productStatus = "Obsolete";
  chosen = bomMouserSuggestion(mpnLine, discontinued);
  assert(chosen.outcome == BomLookupOutcome::NoMatch && chosen.suggestion.empty() && !chosen.verified);
  assert(bomEnrichmentEntry(chosen.outcome, chosen.suggestion, chosen.verified, false, true) ==
         string(kBomEnrichmentNoMatch));
  vector<MouserProductDetails> parsed;
  string error;
  assert(parseMouserSearchResponse(
      R"({"Errors":[],"SearchResults":{"Parts":[{"MouserPartNumber":"999-SYN-OPA-0002",)"
      R"("ManufacturerPartNumber":"SYN-OPA-0002","IsDiscontinued":"true"}]}})",
      parsed, &error));
  assert(parsed.size() == 1 && !parsed.front().orderable);
  assert(bomMouserSuggestion(bomTestLine("SYN-OPA-0002", "SOIC-8", 1), parsed.front()).outcome ==
         BomLookupOutcome::NoMatch);

  // A record without a Mouser part number has nothing to order.
  auto unnamed = product;
  unnamed.vendorMetadata.providerProductNumber.clear();
  chosen = bomMouserSuggestion(mpnLine, unnamed);
  assert(chosen.outcome == BomLookupOutcome::NoMatch && chosen.suggestion.empty());
}

void testSupplierRefreshRun() {
  struct FakeClient {
    int calls = 0;
  };
  struct FakeResult {
    string itemId;
    WorkspaceGeneration workspaceGeneration = 0;
    string value;
  };
  SupplierRefresh<FakeClient, string, FakeResult> run;
  assert(!run.running() && !run.takeResult());

  // Without a client nothing starts and the queue is kept.
  run.queue.emplace_back("item-1", "a");
  assert(!run.startNext([](FakeClient&, const string&, FakeResult&) {}));
  assert(run.running() && run.queue.size() == 1);

  // A lookup runs on the worker with the run's workspace and returns its item id.
  run.client = make_unique<FakeClient>();
  run.generation = 7;
  run.queue.emplace_back("item-2", "b");
  assert(run.startNext([](FakeClient& client, const string& request, FakeResult& result) {
    ++client.calls;
    result.value = request + "!";
  }));
  assert(run.running() && run.queue.size() == 1);
  run.future.wait();
  const auto result = run.takeResult();
  assert(result && result->itemId == "item-1" && result->workspaceGeneration == 7 && result->value == "a!");
  assert(run.client->calls == 1 && !run.takeResult());

  // stop() waits for a running lookup, then clears the whole run.
  assert(run.startNext(
      [](FakeClient&, const string&, FakeResult&) { this_thread::sleep_for(chrono::milliseconds(20)); }));
  run.total = 4;
  run.completed = 1;
  run.succeeded = 1;
  run.notFound = 1;
  run.ambiguous = 2;
  run.errors = 3;
  run.changed = true;
  run.lastError = "lookup failed";
  assert(catalogueRefreshCounts(run) == "1 updated, 1 not found, 2 ambiguous, 3 errors");
  run.stop();
  assert(!run.running() && !run.future.valid() && run.client == nullptr && run.queue.empty());
  assert(run.total == 0 && run.completed == 0 && run.succeeded == 0 && run.notFound == 0 && run.ambiguous == 0 &&
         run.errors == 0 && !run.changed && run.generation == 0 && run.lastError.empty());
}


// A package from tools/sign_firmware.py in the firmware repository, signed with a throwaway P-256 key
// that was deleted after signing. Only its public key appears here.
constexpr char kScanFirmwareTestPublicKeyHex[] =
    "045c889fa6801904a1d87aa95ccd35c62e476054f348fe36a577122b1635a8e72cbd8852087d31b7174163d456b98b5c09ee769429cbb8d86576b2dba7c2a780c1";
constexpr char kScanFirmwareTestPackageHex[] =
    "49564f540100000190672e78dd33152a496e76656e7461746f72792d5363616e"
    "6e65722d5231000000000000000000007761766573686172652d657370333273"
    "332d6e616e6f00000000000000000000302e322e300000000000000000000000"
    "00000000000000000000000000000000010000007800000065419ae48dad4871"
    "c6fa28039045c1f176811e3d9fccf14d6ef53d8b48149c950000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "10c848207a226bea090193b5c3c65cdfa357755839dc3b600e8ff82777b50b5d"
    "1c84481ef8aeb744bec8416f204aee2b926e5764575f4ee76b77abc94bbe362e"
    "e900000000000000495646574944313b76657273696f6e3d302e322e303b7072"
    "6f647563743d496e76656e7461746f72792d5363616e6e65722d52313b686172"
    "64776172653d7761766573686172652d657370333273332d6e616e6f3b636f75"
    "6e7465723d313b00000102030405060708090a0b0c0d0e0f";

string bytesFromHex(const string& hex) {
  string bytes;
  for (size_t i = 0; i + 1U < hex.size(); i += 2U) {
    bytes.push_back(static_cast<char>(stoi(hex.substr(i, 2U), nullptr, 16)));
  }
  return bytes;
}

vector<ScanFirmwareKey> scanFirmwareTestKeys() {
  ScanFirmwareKey key;
  assert(scanFirmwareKeyFromHex(kScanFirmwareTestPublicKeyHex, key));
  return {key};
}

ScanFirmwarePackage parsedScanFirmwareTestPackage() {
  ScanFirmwarePackage parsed;
  string error;
  const auto package = bytesFromHex(kScanFirmwareTestPackageHex);
  assert(parseScanFirmwarePackage(package, scanFirmwareTestKeys(), parsed, error));
  return parsed;
}

void testScanFirmwarePackageChecks() {
  const auto trusted = scanFirmwareTestKeys();
  assert(trusted.size() == 1U);
  assert(trusted[0].id == "90672e78dd33152a");
  assert(trusted[0].publicKey.size() == 65U);
  ScanFirmwareKey malformed;
  assert(!scanFirmwareKeyFromHex("04", malformed));

  const auto package = bytesFromHex(kScanFirmwareTestPackageHex);
  assert(package.size() == 440U);
  const auto parsed = parsedScanFirmwareTestPackage();
  assert(parsed.version == "0.2.0");
  assert(parsed.securityCounter == 1U);
  assert(parsed.keyId == trusted[0].id);
  assert(parsed.header.size() == kScanFirmwarePackageHeaderSize);
  assert(parsed.image.size() == 120U);
  assert(parsed.imageSha256 == scanFirmwareHex(scanFirmwareSha256(parsed.image)));

  // Each altered copy must be refused with a reason. Header and image bytes are covered by the
  // signature or the signed image hash; the reserved byte and magic are checked before the signature.
  const auto refuses = [](const string& candidate, const vector<ScanFirmwareKey>& keys) {
    ScanFirmwarePackage rejected;
    string reason;
    return !parseScanFirmwarePackage(candidate, keys, rejected, reason) && !reason.empty();
  };
  const auto flipped = [&package](size_t offset) {
    auto copy = package;
    copy[offset] = static_cast<char>(copy[offset] ^ 0x01);
    return copy;
  };
  assert(refuses(package, {}));  // No trusted key yet.
  auto otherId = trusted[0];
  otherId.id = "0000000000000000";
  assert(refuses(package, {otherId}));
  auto otherKey = trusted[0];
  otherKey.publicKey[10] = static_cast<char>(otherKey.publicKey[10] ^ 0x01);
  assert(refuses(package, {otherKey}));
  assert(refuses(flipped(0U), trusted));    // Magic.
  assert(refuses(flipped(4U), trusted));    // Format.
  assert(refuses(flipped(80U), trusted));   // Version text, inside the signed header.
  assert(refuses(flipped(120U), trusted));  // Signed image hash.
  assert(refuses(flipped(200U), trusted));  // Reserved bytes.
  assert(refuses(flipped(300U), trusted));  // Signature.
  assert(refuses(flipped(400U), trusted));  // Image byte, so the hash no longer matches.
  assert(refuses(package.substr(0, package.size() - 1U), trusted));
  assert(refuses(package.substr(0, kScanFirmwarePackageHeaderSize), trusted));

  // The same bytes load from disk, and a missing file is refused.
  const auto directory = testTempRoot() / "inventatory-firmware-load-test";
  error_code cleanupError;
  filesystem::remove_all(directory, cleanupError);
  filesystem::create_directories(directory);
  const auto path = directory / "firmware.ota";
  {
    ofstream out(path, ios::binary);
    out.write(package.data(), static_cast<streamsize>(package.size()));
  }
  ScanFirmwarePackage loaded;
  string error;
  assert(loadScanFirmwarePackage(path, trusted, loaded, error));
  assert(loaded.imageSha256 == parsed.imageSha256);
  assert(!loadScanFirmwarePackage(directory / "missing.ota", trusted, loaded, error));
  filesystem::remove_all(directory, cleanupError);
}

void testScanFirmwareTransferProgress() {
  const auto parsed = parsedScanFirmwareTestPackage();
  ScanFirmwareCourier courier;
  auto transfer = courier.transfer();
  assert(transfer.version.empty() && transfer.imageBytes == 0 && transfer.sentBytes == 0);
  assert(!transfer.lastChunkAt);

  courier.setPackage(parsed);
  transfer = courier.transfer();
  assert(transfer.version == "0.2.0" && transfer.imageBytes == parsed.image.size() && transfer.sentBytes == 0);
  assert(!transfer.lastChunkAt);

  string body;
  ScanFirmwareChunkRequest chunk{parsed.imageSha256, 0, 16};
  assert(courier.chunk(chunk, body) == 200);
  assert(courier.transfer().sentBytes == 16 && courier.transfer().lastChunkAt);
  chunk = {parsed.imageSha256, 103, 17};
  assert(courier.chunk(chunk, body) == 200);
  assert(courier.transfer().sentBytes == parsed.image.size());
  chunk = {parsed.imageSha256, 0, 16};  // A retried chunk does not move the mark back.
  assert(courier.chunk(chunk, body) == 200);
  assert(courier.transfer().sentBytes == parsed.image.size());
  chunk = {parsed.imageSha256, 103, 18};  // A refused range is not progress.
  assert(courier.chunk(chunk, body) == 416);
  assert(courier.transfer().sentBytes == parsed.image.size());

  courier.recordStatus({parsed.imageSha256, "installing", "", ""});
  assert(courier.transfer().status.state == "installing");

  courier.setPackage(parsed);  // A new offer starts with no progress and no scanner report.
  transfer = courier.transfer();
  assert(transfer.sentBytes == 0 && !transfer.lastChunkAt && transfer.status.state.empty());

  courier.clear();
  assert(courier.transfer().version.empty());
}

void testScanFirmwareOutcomeText() {
  assert(scanFirmwareReasonText("battery_low") == "battery too low");
  assert(scanFirmwareReasonText("bad_signature") == "bad signature");
  assert(scanFirmwareReasonText("").empty());
  assert(scanFirmwareOutcomeText("installed", "0.2.0", "") == "Scanner installed firmware 0.2.0");
  assert(scanFirmwareOutcomeText("declined", "0.2.0", "") == "Scanner declined firmware 0.2.0");
  assert(scanFirmwareOutcomeText("failed", "0.2.0", "battery_low") ==
         "Scanner could not install firmware 0.2.0: battery too low");
  assert(scanFirmwareOutcomeText("failed", "0.2.0", "") == "Scanner could not install firmware 0.2.0");
  assert(scanFirmwareOutcomeText("installing", "0.2.0", "").empty());
}

void testTransferProgressRowRenders() {
  assert(formatBytes(1522032) == "1.5 MB");
  assert(formatBytes(640U * 1024U) == "640 KB");
  const UiTransferProgress row{"Sending firmware 0.2.0 to the scanner:", true, 42, 100, "42 B of 100 B"};
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(1));
  ftxui::Render(screen, uiTransferProgressRow(row));
  // ToString keeps the colour codes, so the bar and the percentage are checked as separate pieces.
  const auto text = screen.ToString();
  assert(text.find("Sending firmware 0.2.0 to the scanner:") != string::npos);
  assert(text.find("[####------]") != string::npos);
  assert(text.find("42%") != string::npos);
  assert(text.find("42 B of 100 B") != string::npos);

  // The longest line, a stalled transfer, still fits 100 columns in full.
  const UiTransferProgress stalled{"Sending firmware 0.2.0 to the scanner:", true, 655360, 1522032,
                                   "640 KB of 1.5 MB, no request for 45 s"};
  auto stalledScreen = ftxui::Screen::Create(ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(1));
  ftxui::Render(stalledScreen, uiTransferProgressRow(stalled));
  assert(stalledScreen.ToString().find("no request for 45 s") != string::npos);
}

void testScanFirmwareCourierAnswers() {
  const auto parsed = parsedScanFirmwareTestPackage();
  ScanFirmwareCourier courier;
  string body;
  ScanFirmwareOfferRequest request{kScanFirmwareProduct, kScanFirmwareHardware, "0.1.0", 1};
  assert(courier.offer(request, body) == 200);
  assert(body == R"({"available":false})");
  assert(!courier.offersTo("0.1.0"));

  courier.setPackage(parsed);
  assert(courier.packageVersion() == "0.2.0");
  assert(courier.offersTo("0.1.0"));
  assert(!courier.offersTo("0.2.0"));  // Same version: nothing waits.
  assert(!courier.offersTo("0.3.0"));  // Newer scanner: nothing waits.

  assert(courier.offer(request, body) == 200);
  assert(body == scanFirmwareOfferJson(scanFirmwareHex(parsed.header)));
  assert(body.rfind(R"({"available":true,"package":")", 0) == 0);
  request.version = "0.2.0";
  assert(courier.offer(request, body) == 200 && body == R"({"available":false})");
  request.version = "0.1.0";
  request.product = "Inventatory-Scanner-R2";
  assert(courier.offer(request, body) == 200 && body == R"({"available":false})");
  request.product = kScanFirmwareProduct;
  request.securityCounter = 2;  // The scanner's minimum is above this package's counter.
  assert(courier.offer(request, body) == 200 && body == R"({"available":false})");

  ScanFirmwareChunkRequest chunk{parsed.imageSha256, 0, 16};
  assert(courier.chunk(chunk, body) == 200);
  assert(body == parsed.image.substr(0, 16));
  chunk = {parsed.imageSha256, 103, 17};
  assert(courier.chunk(chunk, body) == 200);
  assert(body == parsed.image.substr(103));
  chunk = {parsed.imageSha256, 103, 18};
  assert(courier.chunk(chunk, body) == 416 && body == R"({"error":"bad_range"})");
  chunk = {parsed.imageSha256, 0, 0};
  assert(courier.chunk(chunk, body) == 416);
  chunk = {parsed.imageSha256, 0, kScanFirmwareChunkLimit + 1U};
  assert(courier.chunk(chunk, body) == 416);
  chunk = {string(64U, '0'), 0, 16};
  assert(courier.chunk(chunk, body) == 404 && body == R"({"error":"no_offer"})");

  ScanFirmwareStatusReport report{parsed.imageSha256, "installed", "", ""};
  courier.recordStatus(report);
  assert(courier.lastStatus().state == "installed");

  courier.clear();
  assert(courier.packageVersion().empty());
  assert(!courier.offersTo("0.1.0"));
  chunk = {parsed.imageSha256, 0, 16};
  assert(courier.chunk(chunk, body) == 404);
}

void testScanFirmwareRequestJson() {
  ScanFirmwareOfferRequest offer;
  string error;
  assert(parseScanFirmwareOfferJson(
      R"({"product":"Inventatory-Scanner-R1","hardware":"waveshare-esp32s3-nano","version":"0.1.0","securityCounter":1,"keyIds":["90672e78dd33152a"]})",
      offer, error));
  assert(offer.product == kScanFirmwareProduct && offer.version == "0.1.0" && offer.securityCounter == 1U);
  assert(!parseScanFirmwareOfferJson(R"({"product":"Inventatory-Scanner-R1"})", offer, error));

  ScanFirmwareChunkRequest chunk;
  assert(parseScanFirmwareChunkJson(R"({"imageSha256":"00","offset":8192,"length":8192})", chunk, error));
  assert(chunk.offset == 8192U && chunk.length == 8192U);
  assert(!parseScanFirmwareChunkJson(R"({"imageSha256":"00","offset":-1,"length":1})", chunk, error));

  ScanFirmwareStatusReport report;
  assert(parseScanFirmwareStatusJson(
      R"({"imageSha256":"00","state":"failed","error":"OTA-01","reason":"bad_signature"})", report, error));
  assert(report.state == "failed" && report.error == "OTA-01" && report.reason == "bad_signature");
  assert(!parseScanFirmwareStatusJson(R"({"state":"failed"})", report, error));

  // The sync answer carries the hint only when an offer waits.
  DeviceSyncResponse sync;
  sync.requestId = "offer-check";
  assert(deviceSyncResponseJson(sync).find("firmwareOffer") == string::npos);
  sync.firmwareOffer = true;
  assert(deviceSyncResponseJson(sync).find("\"firmwareOffer\":true") != string::npos);
}

// The firmware route authenticates like the sync route, and each answer carries a MAC for its exact body.
void testScanFirmwareRoutesAuthenticated() {
  const auto stateDirectory = testTempRoot() / "inventatory-firmware-route-test";
  error_code cleanupError;
  filesystem::remove_all(stateDirectory, cleanupError);
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const string deviceId = "r1-firmware";
  const auto parsed = parsedScanFirmwareTestPackage();
  ScanFirmwareCourier courier;
  courier.setPackage(parsed);
  LocalHttpServer server;
  server.setFirmwareCourier(&courier);
  server.setDeviceCredentials(deviceId, token, stateDirectory / "replay.state");
  assert(server.start(freeScannerTestPort(), [](const DeviceSyncRequest&, DeviceSyncResponse&, string&) {
    return false;
  }));
  const auto port = server.port();

  const auto signedRequest = [&](uint64_t counter, const string& route, const string& body) {
    const auto path = "/api/v1/device/firmware/" + route;
    ostringstream request;
    request << "POST " << path << " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n";
    request << "Content-Length: " << body.size() << "\r\n";
    request << "X-Inventatory-Protocol: " << kInventatoryScanTransportProtocolVersion << "\r\n";
    request << "X-Inventatory-Device: " << deviceId << "\r\n";
    request << "X-Inventatory-Counter: " << counter << "\r\n";
    request << "X-Inventatory-Mac: " << deviceRequestMac(token, "POST", path, deviceId, counter, body) << "\r\n\r\n";
    request << body;
    return request.str();
  };
  const auto bodyOf = [](const string& response) { return response.substr(response.find("\r\n\r\n") + 4U); };
  const string offerBody =
      R"({"product":"Inventatory-Scanner-R1","hardware":"waveshare-esp32s3-nano","version":"0.1.0","securityCounter":1,"keyIds":["90672e78dd33152a"]})";

  // Unsigned: refused before the courier is asked.
  const auto unsignedOffer = sendLocalHttpRequest(
      port, "POST /api/v1/device/firmware/offer HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: " +
                to_string(offerBody.size()) + "\r\n\r\n" + offerBody);
  assert(unsignedOffer.rfind("HTTP/1.1 401 Unauthorized", 0) == 0);

  // Signed offer: the package header comes back with a MAC over its body.
  const auto offer = sendLocalHttpRequest(port, signedRequest(1, "offer", offerBody));
  assert(offer.rfind("HTTP/1.1 200 OK", 0) == 0);
  const auto offerAnswer = bodyOf(offer);
  assert(offerAnswer == scanFirmwareOfferJson(scanFirmwareHex(parsed.header)));
  assert(offer.find("X-Inventatory-Mac: " + deviceResponseMac(token, 1, 200, offerAnswer)) != string::npos);

  // Signed chunk: raw image bytes, octet-stream, MAC over the raw bytes.
  const string chunkBody = R"({"imageSha256":")" + parsed.imageSha256 + R"(","offset":0,"length":16})";
  const auto chunk = sendLocalHttpRequest(port, signedRequest(2, "chunk", chunkBody));
  assert(chunk.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(chunk.find("Content-Type: application/octet-stream") != string::npos);
  const auto chunkAnswer = bodyOf(chunk);
  assert(chunkAnswer == parsed.image.substr(0, 16));
  assert(chunk.find("X-Inventatory-Mac: " + deviceResponseMac(token, 2, 200, chunkAnswer)) != string::npos);

  // A replayed counter is refused.
  assert(sendLocalHttpRequest(port, signedRequest(2, "chunk", chunkBody)).rfind("HTTP/1.1 409 Conflict", 0) == 0);

  // A chunk outside the image is refused with bad_range, and its counter is still spent.
  const string badRange = R"({"imageSha256":")" + parsed.imageSha256 + R"(","offset":103,"length":18})";
  assert(sendLocalHttpRequest(port, signedRequest(3, "chunk", badRange))
             .rfind("HTTP/1.1 416 Range Not Satisfiable", 0) == 0);

  // Status reports are recorded, and the answer is an empty object.
  const string statusBody = R"({"imageSha256":")" + parsed.imageSha256 +
                            R"(","state":"installing","error":"","reason":""})";
  const auto status = sendLocalHttpRequest(port, signedRequest(4, "status", statusBody));
  assert(status.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(bodyOf(status) == "{}");
  assert(courier.lastStatus().state == "installing");

  // An unknown firmware route is an authenticated 404.
  assert(sendLocalHttpRequest(port, signedRequest(5, "unknown", "{}")).rfind("HTTP/1.1 404 Not Found", 0) == 0);
  server.stop();
  filesystem::remove_all(stateDirectory, cleanupError);
}

struct TestCase {
  const char* area;
  const char* name;
  void (*run)();
};

const vector<TestCase>& registeredTests() {
  static const vector<TestCase> tests = {
    {"ui", "HistoryPagePresentationData", testHistoryPagePresentationData},
#ifndef _WIN32
    {"storage", "AtomicFileLinks", testAtomicFileLinks},
#endif
    {"ui", "HistoryPageLayoutData", testHistoryPageLayoutData},
#ifndef _WIN32
    {"transfer", "BackupAndRestoreThroughDataFolderLinks", testBackupAndRestoreThroughDataFolderLinks},
#endif
    {"ui", "PrimaryNavigationContract", testPrimaryNavigationContract},
    {"ui", "UiFocusTracking", testUiFocusTracking},
    {"ui", "SplitPartNameSeparatesTypeValueAndSpec", testSplitPartNameSeparatesTypeValueAndSpec},
    {"ui", "QuantityColorSeparatesOutLowAndHealthyStock", testQuantityColorSeparatesOutLowAndHealthyStock},
    {"ui", "HeaderClockYieldsToActionsControl", testHeaderClockYieldsToActionsControl},
    {"ui", "ActionSheetLayout", testActionSheetLayout},
    {"ui", "NumericPromptReplacesDefault", testNumericPromptReplacesDefault},
    {"ui", "TerminalSizeGate", testTerminalSizeGate},
    {"ui", "ConfirmGuard", testConfirmGuard},
    {"ui", "DeleteConfirmationLayout", testUiDeleteConfirmationLayout},
    {"ui", "Utf8AwareTextLayout", testUtf8AwareTextLayout},
#ifndef _WIN32
    {"transfer", "RestoreKeepsMachineSpecificSettings", testRestoreKeepsMachineSpecificSettings},
#endif
#ifndef _WIN32
    {"scanner", "LinuxMdnsRefusesNonPrivateInterfaces", testLinuxMdnsRefusesNonPrivateInterfaces},
    {"platform", "LinuxExecutablePathHasNoDeletedSuffix", testLinuxExecutablePathHasNoDeletedSuffix},
#endif
    {"ui", "UiMessagePresentation", testUiMessagePresentation},
#ifndef _WIN32
    {"platform", "BackgroundRuntimeDirectory", testBackgroundRuntimeDirectory},
#endif
    {"ui", "RackPageSlotGeometry", testRackPageSlotGeometry},
    {"ui", "SettingsCategoryEntries", testSettingsCategoryEntries},
#ifndef _WIN32
    {"platform", "LinuxControllerLockProbesNeverBlockAcquisition", testLinuxControllerLockProbesNeverBlockAcquisition},
#endif
    {"app", "WorkspaceGenerationAndQuickLabelCache", testWorkspaceGenerationAndQuickLabelCache},
    {"credentials", "CredentialPresenceWhenStoreUnavailable", testCredentialPresenceWhenStoreUnavailable},
    {"app", "OnboardingRequired", testOnboardingRequired},
    {"credentials", "CredentialStoreRoundTrip", testCredentialStoreRoundTrip},
    {"credentials", "WorkspaceScopedScannerCredentials", testWorkspaceScopedScannerCredentials},
    {"storage", "PinnedSqliteLibrary", testPinnedSqliteLibrary},
    // Must be registered here: an unregistered test never runs.
    {"inventory", "PhysicalValueParsing", testPhysicalValueParsing},
    {"inventory", "PhysicalValueMatching", testPhysicalValueMatching},
    {"inventory", "InductanceTextScanner", testInductanceTextScanner},
    {"label", "LabelTextScannersAreLinear", testLabelTextScannersAreLinear},
    {"import", "DigiKeyPackageSearchIsBounded", testDigiKeyPackageSearchIsBounded},
    {"inventory", "PhysicalValueSearchIntegration", testPhysicalValueSearchIntegration},
    {"inventory", "ClosestValueSearchStaysWithinFamilyAndBand", testClosestValueSearchStaysWithinFamilyAndBand},
    {"inventory", "PhysicalValueCommaDecimalLocale", testPhysicalValueCommaDecimalLocale},
    {"inventory", "DecimalParsingCommaLocale", testDecimalParsingCommaLocale},
#ifndef _WIN32
    {"inventory", "LabelValuesIdenticalInEveryLocale", testLabelValuesIdenticalInEveryLocale},
    {"inventory", "ProcessLocaleIsMachineFormatForEveryLanguage", testProcessLocaleIsMachineFormatForEveryLanguage},
#endif
    {"ui", "StockFilterState", testStockFilterState},
    {"history", "InventoryCommitHistory", testInventoryCommitHistory},
    {"history", "InventoryHistoryValidation", testInventoryHistoryValidation},
    {"history", "InventoryCommitSnapshotsStayValid", testInventoryCommitSnapshotsStayValid},
    {"history", "InventoryCommitDiffSeparatesAmbiguousValues", testInventoryCommitDiffSeparatesAmbiguousValues},
    {"history", "LatestUndoableInventoryCommit", testLatestUndoableInventoryCommit},
    {"history", "SnapshotSemanticsRejectInvalidSnapshots", testSnapshotSemanticsRejectInvalidSnapshots},
    {"import", "DigiKeyOversizedJsonStrings", testDigiKeyOversizedJsonStrings},
    {"import", "DigiKeyOfferParsing", testDigiKeyOfferParsing},
    {"import", "DigiKeyParsingRobustness", testDigiKeyParsingRobustness},
    {"storage", "SqliteSchemaValidation", testSqliteSchemaValidation},
    {"storage", "SqliteUpgradesLegacyDatabase", testSqliteUpgradesLegacyDatabase},
    {"storage", "SqliteRejectsIncompleteLegacyDatabase", testSqliteRejectsIncompleteLegacyDatabase},
    {"storage", "InventoryItemVendorSourcesRoundTrip", testInventoryItemVendorSourcesRoundTrip},
    {"import", "PackageGHardening", testPackageGHardening},
    {"scanner", "ScannerCommitCountsChangesFromStoredParent", testScannerCommitCountsChangesFromStoredParent},
    {"scanner", "ScannerEventWaitsForFailedSave", testScannerEventWaitsForFailedSave},
    {"scanner", "ScannerEventDiscardedEditKeepsScan", testScannerEventDiscardedEditKeepsScan},
    {"scanner", "ScannerRetryRunsWhenBackOffEnds", testScannerRetryRunsWhenBackOffEnds},
    {"scanner", "ScannerRetryDelayRestartsInNewWorkspace", testScannerRetryDelayRestartsInNewWorkspace},
    {"scanner", "ScannerReceiveResultsAndLookups", testScannerReceiveResultsAndLookups},
    {"history", "DefaultInventoryCommitMessage", testDefaultInventoryCommitMessage},
    {"inventory", "InventoryMerge", testInventoryMerge},
    {"platform", "EnvironmentValueLookup", testEnvironmentValueLookup},
    {"transfer", "PathComparisonHelpers", testPathComparisonHelpers},
#ifdef _WIN32
    {"platform", "WindowsMoveRetriesSharingViolation", testWindowsMoveRetriesSharingViolation},
    {"platform", "WindowsMoveGivesUpWhenDestinationStaysLocked", testWindowsMoveGivesUpWhenDestinationStaysLocked},
    {"platform", "WindowsEnvironmentValueIsUtf8", testWindowsEnvironmentValueIsUtf8},
#endif
    {"inventory", "ItemFilterQueries", testItemFilterQueries},
    {"inventory", "RackQueryMatchesWholeRackCode", testRackQueryMatchesWholeRackCode},
    {"inventory", "BareFreeTextRackTokenMatchesWholeRackCode", testBareFreeTextRackTokenMatchesWholeRackCode},
    {"inventory", "ParameterQueryMatchesValuesNotSubstrings", testParameterQueryMatchesValuesNotSubstrings},
#ifndef _WIN32
    {"platform", "LinuxChildProcessIsBounded", testLinuxChildProcessIsBounded},
#endif
#ifndef _WIN32
    {"platform", "SystemctlOutputStaysOffTheTerminal", testSystemctlOutputStaysOffTheTerminal},
#endif
    {"inventory", "LowStockClassification", testLowStockClassification},
    {"inventory", "ScanCodeResolution", testScanCodeResolution},
#ifndef _WIN32
    {"platform", "FailedUnitRegistrationRestoresPreviousUnit", testFailedUnitRegistrationRestoresPreviousUnit},
#endif
    {"inventory", "InventoryIdentifierAssignment", testInventoryIdentifierAssignment},
    {"inventory", "DuplicateMachineCodesAreReassigned", testDuplicateMachineCodesAreReassigned},
#ifndef _WIN32
    {"platform", "DesktopLauncherKeepsRegisteredExecutable", testDesktopLauncherKeepsRegisteredExecutable},
#endif
#ifndef _WIN32
    {"platform", "DesktopLauncherExecQuoting", testDesktopLauncherExecQuoting},
#endif
    {"inventory", "DuplicateInventatoryIdsGetFreshIds", testDuplicateInventatoryIdsGetFreshIds},
    {"inventory", "RackAssignmentAndSlots", testRackAssignmentAndSlots},
    {"inventory", "StorageFieldResolvesSlotsPlacesAndOrganizers", testStorageFieldResolvesSlotsPlacesAndOrganizers},
    {"inventory", "StorageGridFillsThenScrolls", testStorageGridFillsThenScrolls},
    {"inventory", "BulkRackAllocationStaysFast", testBulkRackAllocationStaysFast},
    {"inventory", "ScanPlaceholderStaysPendingForRacking", testScanPlaceholderStaysPendingForRacking},
    {"storage", "ItemSerializationRoundTrip", testItemSerializationRoundTrip},
    {"storage", "IncompleteRackLoadIsNotWrittenBack", testIncompleteRackLoadIsNotWrittenBack},
    {"storage", "MachineCodeSqliteRoundTrip", testMachineCodeSqliteRoundTrip},
    {"storage", "EmbeddedNulItemNameIsStoredIntact", testEmbeddedNulItemNameIsStoredIntact},
#ifndef _WIN32
    {"update", "UpdateDownloadFolderAndInstallDirectory", testUpdateDownloadFolderAndInstallDirectory},
#endif
#ifndef _WIN32
    {"printer", "CupsBackendRunsBoundedHelpers", testCupsBackendRunsBoundedHelpers},
#endif
    {"history", "MovementDiffBetweenStores", testMovementDiffBetweenStores},
    {"import", "DigiKeyCsvPolishHeaders", testDigiKeyCsvPolishHeaders},
    {"import", "DigiKeyCsvCategoriesFromWholeWords", testDigiKeyCsvCategoriesFromWholeWords},
    {"import", "DigiKeyCsvCommaDecimalPrices", testDigiKeyCsvCommaDecimalPrices},
    {"import", "DigiKeyCsvMergesDuplicateRows", testDigiKeyCsvMergesDuplicateRows},
    {"import", "DigiKeyCsvMergesRowsWithoutDigiKeyNumber", testDigiKeyCsvMergesRowsWithoutDigiKeyNumber},
    {"label", "CategoryHeadersAndPartDescriptors", testCategoryHeadersAndPartDescriptors},
    {"label", "CompactPartNameWrapping", testCompactPartNameWrapping},
    {"label", "PackageAndMosfetTiles", testPackageAndMosfetTiles},
    {"label", "LongHeaderKeepsPartName", testLongHeaderKeepsPartName},
    {"label", "DiodeParameterTiles", testDiodeParameterTiles},
    {"label", "CapacitorValueAndTiles", testCapacitorValueAndTiles},
    {"label", "Font0TruncationMatchesSearch", testFont0TruncationMatchesSearch},
    {"label", "DielectricNeverComesFromMountingType", testDielectricNeverComesFromMountingType},
    {"label", "DiscreteSemiconductorKinds", testDiscreteSemiconductorKinds},
    {"import", "DigiKeyCsvMissingManufacturerPartNumber", testDigiKeyCsvMissingManufacturerPartNumber},
    {"import", "DigiKeyCsvOverflowingQuantity", testDigiKeyCsvOverflowingQuantity},
    {"scanner", "DeviceQuantityDeltaClamping", testDeviceQuantityDeltaClamping},
    {"scanner", "ScanConfigSaveAndLoad", testScanConfigSaveAndLoad},
    {"printer", "PrinterConfigAtomicReplacement", testPrinterConfigAtomicReplacement},
    {"scanner", "HttpWorkspaceIsolationAndPortSelection", testHttpWorkspaceIsolationAndPortSelection},
    {"scanner", "DeviceQuantityAdjustmentsApplyOnce", testDeviceQuantityAdjustmentsApplyOnce},
    {"scanner", "DeviceSyncRequestParsing", testDeviceSyncRequestParsing},
    {"ui", "BoxContains", testBoxContains},
    {"printer", "PrinterQueueSelectionStaging", testPrinterQueueSelectionStaging},
    {"settings", "ParseIntegerInRange", testParseIntegerInRange},
    {"settings", "AppSettingsRoundTrip", testAppSettingsRoundTrip},
    {"settings", "DataPathSwitchRollsBackWhenSaveFails", testDataPathSwitchRollsBackWhenSaveFails},
    {"settings", "QuickLabelPresetPersistence", testQuickLabelPresetPersistence},
    {"settings", "AtomicAuxiliaryFiles", testAtomicAuxiliaryFiles},
    {"platform", "BackgroundStartupLauncherPath", testBackgroundStartupLauncherPath},
#ifndef _WIN32
    {"platform", "LinuxDesktopShortcuts", testLinuxDesktopShortcuts},
#endif
    {"platform", "ApplicationIconAsset", testApplicationIconAsset},
    {"settings", "UnsupportedSettingsSchemaIsRejected", testUnsupportedSettingsSchemaIsRejected},
    {"settings", "LegacySettingsAppearanceFallback", testLegacySettingsAppearanceFallback},
    {"settings", "LegacyWarningDangerColorsUpgrade", testLegacyWarningDangerColorsUpgradeToCurrentDefaults},
    {"settings", "InvalidLowStockThresholdIsRejected", testInvalidLowStockThresholdIsRejected},
    {"settings", "DigiKeySettingsFieldLimits", testDigiKeySettingsFieldLimits},
    {"settings", "SymbolStandardPersistence", testSymbolStandardPersistence},
    {"update", "UpdatePreviewPresentation", testUpdatePreviewPresentation},
    {"ui", "Utf8TextInputEditing", testUtf8TextInputEditing},
    {"printer", "CupsQueueLineParsing", testCupsQueueLineParsing},
    {"label", "ParameterLabelMatchingIgnoresNonAscii", testParameterLabelMatchingIgnoresNonAscii},
    {"label", "LabelSpecificParameterNamesWin", testLabelSpecificParameterNamesWin},
    {"update", "VersionComparison", testVersionComparison},
    {"update", "ReleaseMetadataParsing", testReleaseMetadataParsing},
    {"import", "CsvDelimiterSniffing", testCsvDelimiterSniffing},
    {"import", "CsvInchMarkInUnquotedField", testCsvInchMarkInUnquotedField},
    {"import", "CsvQuotedFieldRecovery", testCsvQuotedFieldRecovery},
    {"import", "CsvClosingQuotePadding", testCsvClosingQuotePadding},
    {"import", "CsvCellBudgetAndHeaderOnlyDetection", testCsvCellBudgetAndHeaderOnlyDetection},
    {"import", "DigiKeyCsvConflictLookup", testDigiKeyCsvConflictLookup},
    {"import", "DigiKeyMetadataMergeKeepsKnownFields", testDigiKeyMetadataMergeKeepsKnownFields},
    {"import", "DigiKeyMergeKeepsAnotherProviderIdentity", testDigiKeyMergeKeepsAnotherProviderIdentity},
    {"tme", "TmeEncodingPrimitives", testTmeEncodingPrimitives},
    {"tme", "TmeResponseParsing", testTmeResponseParsing},
    {"tme", "TmeHttpErrorIsNotAnAnswer", testTmeHttpErrorIsNotAnAnswer},
    {"tme", "TmeLookupIdentityRules", testTmeLookupIdentityRules},
    {"tme", "TmeMergeKeepsSelectedIdentity", testTmeMergeKeepsSelectedIdentity},
    {"tme", "TmeLabelScan", testTmeLabelScan},
    {"scan", "VendorBagCodeRecognition", testVendorBagCodeRecognition},
    {"inventory", "VendorDisplayNames", testVendorDisplayNames},
    {"inventory", "SupplierRefreshRun", testSupplierRefreshRun},
    {"scan", "BagScanRecordsOrigin", testBagScanRecordsOrigin},
    {"scan", "DeviceSyncEventCarriesBagCode", testDeviceSyncEventCarriesBagCode},
    {"scan", "DeviceEventIdConflictIsRefused", testDeviceEventIdConflictIsRefused},
    {"scan", "TmeDescriptionBecomesAReadableName", testTmeDescriptionBecomesAReadableName},
    {"scan", "DeviceItemNameFitsTheScanR1Screen", testDeviceItemNameFitsTheScanR1Screen},
    {"scan", "TmeScanEventCommitsAndLooksUp", testTmeScanEventCommitsAndLooksUp},
    {"tme", "TmeSourceChangeIsRecorded", testTmeSourceChangeIsRecorded},
    {"tme", "TmeItemsAutoPlaceInRacks", testTmeItemsAutoPlaceInRacks},
    {"tme", "TmeScannedPartLabelPlan", testTmeScannedPartLabelPlan},
    {"tme", "TmeDigiKeyLabelParity", testTmeDigiKeyLabelParity},
    {"ui", "StockElectricalFieldsForVendorParts", testStockElectricalFieldsForVendorParts},
    {"tme", "TmeVocabularyMapsKinds", testTmeVocabularyMapsKinds},
    {"tme", "TmeRecordConflictGuard", testTmeRecordConflictGuard},
    {"tme", "TmeRackAndHeaderIgnoreSpecifications", testTmeRackAndHeaderIgnoreSpecifications},
    {"label", "LabelsReadTmeValues", testLabelsReadTmeValues},
    {"label", "LabelHeaderUsesFullNameAndKeepsLogoGap", testLabelHeaderUsesFullNameAndKeepsLogoGap},
    {"label", "LabelTilesIgnoreRecordOrder", testLabelTilesIgnoreRecordOrder},
    {"label", "LabelTilesFollowConcepts", testLabelTilesFollowConcepts},
    {"label", "ParameterNamesStayApart", testParameterNamesStayApart},
    {"label", "PackageLineIsNeverClipped", testPackageLineIsNeverClipped},
    {"label", "UnitsManufacturersAndPackagesAgree", testUnitsManufacturersAndPackagesAgreeAcrossVendors},
    {"tme", "TmeSearchTokens", testTmeSearchTokens},
    {"tme", "TmeDetailParsing", testTmeDetailParsing},
    {"tme", "TmeOfferParsing", testTmeOfferParsing},
    {"tme", "TmeMergeFillsEnrichment", testTmeMergeFillsEnrichment},
    {"tme", "TmeSettingsPersistOptionalKeys", testTmeSettingsPersistOptionalKeys},
    {"settings", "SharedVendorCurrencyPersists", testSharedVendorCurrencyPersists},
    {"settings", "SharedVendorRegionAndEnabledPersist", testSharedVendorRegionAndEnabledPersist},
    {"mouser", "MouserResponseParsing", testMouserResponseParsing},
    {"mouser", "MouserLiveResponseShape", testMouserLiveResponseShape},
    {"mouser", "MouserDescriptionParameters", testMouserDescriptionParameters},
    {"mouser", "MouserPickerOnLiveAnswers", testMouserPickerOnLiveAnswers},
    {"mouser", "MouserSearchWords", testMouserSearchWords},
    {"mouser", "MouserCandidateMapping", testMouserCandidateMapping},
    {"mouser", "MouserFerriteParametersFromDescription", testMouserFerriteParametersFromDescription},
    {"label", "LabelCaptionsFitWhole", testLabelCaptionsFitWhole},
    {"mouser", "MouserOfferParsing", testMouserOfferParsing},
    {"mouser", "MouserEmptyPartsIsSuccess", testMouserEmptyPartsIsSuccess},
    {"mouser", "MouserErrorsListFails", testMouserErrorsListFails},
    {"mouser", "MouserNonObjectBodyFails", testMouserNonObjectBodyFails},
    {"mouser", "MouserStockForms", testMouserStockForms},
    {"mouser", "MouserOrderableStatus", testMouserOrderableStatus},
    {"mouser", "MouserPartNumberMatching", testMouserPartNumberMatching},
    {"mouser", "MouserCandidateChoice", testMouserCandidateChoice},
    {"mouser", "MouserKeyRedaction", testMouserKeyRedaction},
    {"vendor", "ChooseBestOffer", testChooseBestOffer},
    {"vendor", "ChooseBestOfferPrefersVendor", testChooseBestOfferPrefersVendor},
    {"vendor", "BomShortageCsvWithOffers", testBomShortageCsvWithOffers},
    {"vendor", "VendorRateLimitCountsAndWarns", testVendorRateLimitCountsAndWarns},
    {"vendor", "VendorRateLimitFullWindowSaysWhenItEnds", testVendorRateLimitFullWindowSaysWhenItEnds},
    {"vendor", "VendorRateLimitServerAnswerBlocks", testVendorRateLimitServerAnswerBlocks},
    {"vendor", "VendorRateLimitServerQuotaRaisesCount", testVendorRateLimitServerQuotaRaisesCount},
    {"vendor", "VendorRateLimitWithoutPublishedLimit", testVendorRateLimitWithoutPublishedLimit},
    {"vendor", "VendorRateLimitPersistence", testVendorRateLimitPersistence},
    {"vendor", "VendorOfferDecimalAndFormat", testVendorOfferDecimalAndFormat},
    {"vendor", "VendorOfferPriceText", testVendorOfferPriceText},
    {"vendor", "VendorOfferNetFromGross", testVendorOfferNetFromGross},
    {"vendor", "VendorOfferLinks", testVendorOfferLinks},
    {"vendor", "VendorOfferPriceBreaksAndFreshness", testVendorOfferPriceBreaksAndFreshness},
    {"vendor", "VendorOfferCost", testVendorOfferCost},
    {"vendor", "VendorOfferDescribe", testVendorOfferDescribe},
    {"vendor", "VendorOfferStoreRoundTrip", testVendorOfferStoreRoundTrip},
    {"mouser", "MouserConfigValidity", testMouserConfigValidity},
    {"mouser", "MouserLookupGuardsMakeNoRequest", testMouserLookupGuardsMakeNoRequest},
    {"mouser", "MouserMergeKeepsSelectedIdentity", testMouserMergeKeepsSelectedIdentity},
    {"mouser", "MouserRecordConflictGuard", testMouserRecordConflictGuard},
    {"mouser", "MouserPartNumberOf", testMouserPartNumberOf},
    {"mouser", "MouserRefreshUsesOriginOnly", testMouserRefreshUsesOriginOnly},
    {"mouser", "MouserHistoryFilter", testMouserHistoryFilter},
    {"mouser", "MouserCommitIsRecorded", testMouserCommitIsRecorded},
    {"mouser", "MouserLimitReachedWording", testMouserLimitReachedWording},
    {"mouser", "MouserKeepMatchesNeedMouserNumber", testMouserKeepMatchesNeedMouserNumber},
    {"mouser", "MouserKeyRejectedWording", testMouserKeyRejectedWording},
    {"mouser", "MouserKeyAcceptedChecksTheAnswer", testMouserKeyAcceptedChecksTheAnswer},
    {"import", "CsvEncodingValidation", testCsvEncodingValidation},
    {"import", "CsvFormatDetection", testCsvFormatDetection},
    {"bom", "KicadBomParsing", testKicadBomParsing},
    {"bom", "KicadBomQuantityAndDuplicateDesignators", testKicadBomQuantityAndDuplicateDesignators},
    {"bom", "KicadBomAnyLanguage", testKicadBomAnyLanguage},
    {"import", "DroppedPathParsing", testDroppedPathParsing},
    {"bom", "ElectricalValueParsing", testElectricalValueParsing},
    {"bom", "BomAnalysisHugeDescriptionAndTieBreak", testBomAnalysisHugeDescriptionAndTieBreak},
    {"bom", "PackageFromFootprint", testPackageFromFootprint},
    {"bom", "EasyEdaAndIpcPackageNames", testEasyEdaAndIpcPackageNames},
    {"bom", "MatchingPrefersValueAndPackage", testMatchingPrefersValueAndPackage},
    {"bom", "MatchingIgnoresPackageCodesAndPinCounts", testMatchingIgnoresPackageCodesAndPinCounts},
    {"bom", "KicadBomCharacterisation", testKicadBomCharacterisation},
    {"bom", "EasyEdaBomParsing", testEasyEdaBomParsing},
    {"bom", "EasyEdaBomRefusesAmbiguousRows", testEasyEdaBomRefusesAmbiguousRows},
    {"bom", "EasyEdaRowWithPartNumberKept", testEasyEdaRowWithPartNumberKept},
    {"bom", "EasyEdaProDialectDetectionAndParsing", testEasyEdaProDialectDetectionAndParsing},
    {"bom", "BomDialectDetection", testBomDialectDetection},
    {"bom", "BomIdentityMatching", testBomIdentityMatching},
    {"bom", "BomLcscPartNumberMatching", testBomLcscPartNumberMatching},
    {"bom", "BomConfirmationLifecycle", testBomConfirmationLifecycle},
    {"bom", "BomLineKeysSeparateEasyEdaParts", testBomLineKeysSeparateEasyEdaParts},
    {"bom", "AltiumDefaultFixtureParses", testAltiumDefaultFixtureParses},
    {"bom", "AltiumRealExportsParse", testAltiumRealExportsParse},
    {"bom", "AltiumReadsPartNumberParameters", testAltiumReadsPartNumberParameters},
    {"bom", "AltiumSkipsHeadingRows", testAltiumSkipsHeadingRows},
    {"bom", "ExcelWorkbookIsNamedNotMisread", testExcelWorkbookIsNamedNotMisread},
    {"bom", "AltiumSupplierFixtureFillsSupplierColumns", testAltiumSupplierFixtureFillsSupplierColumns},
    {"bom", "AltiumQuotedCellsKeepCommas", testAltiumQuotedCellsKeepCommas},
    {"bom", "AltiumRefusesAmbiguousRows", testAltiumRefusesAmbiguousRows},
    {"bom", "AltiumHeaderErrors", testAltiumHeaderErrors},
    {"bom", "AltiumEmptyCommentFallsBackPerRow", testAltiumEmptyCommentFallsBackPerRow},
    {"bom", "AltiumValueColumnStaysAltium", testAltiumValueColumnStaysAltium},
    {"bom", "BomRowLabelsCountBlankLines", testBomRowLabelsCountBlankLines},
    {"bom", "AltiumQuantityConflictIsKept", testAltiumQuantityConflictIsKept},
    {"bom", "AltiumDetectionKeepsOtherDialects", testAltiumDetectionKeepsOtherDialects},
    {"bom", "Altium365ExportReachesAltiumParser", testAltium365ExportReachesAltiumParser},
    {"bom", "AltiumBackslashQuotes", testAltiumBackslashQuotes},
    {"bom", "BomPickCommitsAndProblems", testBomPickCommitsAndProblems},
    {"bom", "BomUnconfirmedLinesAreNeverPicked", testBomUnconfirmedLinesAreNeverPicked},
    {"bom", "BomSuggestionVerification", testBomSuggestionVerification},
    {"bom", "PickPlanRoute", testBomPickPlanRoute},
    {"bom", "ProjectStorePersistence", testProjectStorePersistence},
    {"bom", "EnrichmentCacheRules", testEnrichmentCacheRules},
    {"bom", "BomMouserSuggestionStorage", testBomMouserSuggestionStorage},
    {"bom", "BomMouserLineMatching", testBomMouserLineMatching},
    {"bom", "BomMouserSuggestionChoice", testBomMouserSuggestionChoice},
    {"bom", "BomPartSpecReading", testBomPartSpecReading},
    {"bom", "BomFootprintHugeCountsDoNotThrow", testBomFootprintHugeCountsDoNotThrow},
    {"bom", "VendorQuantityAndStandardValues", testVendorQuantityAndStandardValues},
    {"bom", "BomVendorMatchByValue", testBomVendorMatchByValue},
    {"bom", "BomVendorMatchByPartNumber", testBomVendorMatchByPartNumber},
    {"bom", "BomPickerSearchWords", testBomPickerSearchWords},
    {"bom", "DecimalCommaValues", testDecimalCommaValues},
    {"bom", "BomPickerTypedWords", testBomPickerTypedWords},
    {"bom", "BomFootprintLibraryPrefix", testBomFootprintLibraryPrefix},
    {"bom", "BomPickerCommaDecimalLocale", testBomPickerCommaDecimalLocale},
    {"bom", "VendorTextAscii", testVendorTextAscii},
    {"bom", "OrderableOffer", testOrderableOffer},
    {"bom", "BomPickerObsoleteInStock", testBomPickerObsoleteInStock},
    {"bom", "BomPickerSummaryWords", testBomPickerSummaryWords},
    {"bom", "BomMatchSkipsUnavailableParts", testBomMatchSkipsUnavailableParts},
    {"bom", "TmeCandidateNotSold", testTmeCandidateNotSold},
    {"bom", "BomProjectProgress", testBomProjectProgress},
    {"bom", "BomEnrichmentFlags", testBomEnrichmentFlags},
    {"digikey", "DigiKeySearchProducts", testDigiKeySearchProducts},
    {"transfer", "BackupExportAndRestoreWorkflow", testBackupExportAndRestoreWorkflow},
    {"transfer", "BackupEmptyWorkspaceAndInvalidSources", testBackupEmptyWorkspaceAndInvalidSources},
    {"transfer", "BackupBundleEnumerationFailure", testBackupBundleEnumerationFailure},
    {"history", "InventoryHistoryPersistenceRoundTrip", testInventoryHistoryPersistenceRoundTrip},
    {"transfer", "BackupBundleDetectsSameSizeCorruption", testBackupBundleDetectsSameSizeCorruption},
    {"transfer", "BackupBundleHoldsOnlyDocumentedFiles", testBackupBundleHoldsOnlyDocumentedFiles},
    {"transfer", "CorruptRestoreJournalLeavesWorkspaceAlone", testCorruptRestoreJournalLeavesWorkspaceAlone},
    {"storage", "WriteFileAtomicallyFailureKeepsPriorFile", testWriteFileAtomicallyFailureKeepsPriorFile},
    {"storage", "DeviceEventInboxRecovery", testDeviceEventInboxRecovery},
    {"storage", "OpenDatabaseCreatesParentDirectories", testOpenDatabaseCreatesParentDirectories},
    {"platform", "InstanceStopSteps", testInstanceStopSteps},
#ifndef _WIN32
    {"platform", "HandoverRequestClosesWindow", testHandoverRequestClosesWindow},
    {"platform", "BackgroundServiceTakeover", testBackgroundServiceTakeover},
    {"platform", "OtherWindowTakeover", testOtherWindowTakeover},
    {"platform", "BackgroundServiceWaitsForWorkspace", testBackgroundServiceWaitsForWorkspace},
    {"platform", "SystemdUnitRegistration", testSystemdUnitRegistration},
#endif
    {"scanner", "ScannerHttpNegativeCases", testScannerHttpNegativeCases},
    {"scanner", "FirmwarePackageChecks", testScanFirmwarePackageChecks},
    {"scanner", "FirmwareCourierAnswers", testScanFirmwareCourierAnswers},
    {"scanner", "FirmwareTransferProgress", testScanFirmwareTransferProgress},
    {"scanner", "FirmwareOutcomeText", testScanFirmwareOutcomeText},
    {"ui", "TransferProgressRow", testTransferProgressRowRenders},
    {"scanner", "FirmwareRequestJson", testScanFirmwareRequestJson},
    {"scanner", "FirmwareRoutesAuthenticated", testScanFirmwareRoutesAuthenticated},
#ifndef _WIN32
    {"scanner", "ScannerServerSurvivesSignals", testScannerServerSurvivesSignals},
#endif
    {"scanner", "DeviceSyncRetryBackoff", testDeviceSyncRetryBackoff},
    {"scanner", "PendingDeviceEventsKeepArrivalOrder", testPendingDeviceEventsKeepArrivalOrder},
    {"settings", "SettingsBridgeNotice", testSettingsBridgeNotice},
    {"scanner", "ScannerCredentialResolution", testScannerCredentialResolutionOrSkip},
  };
  return tests;
}

string testLabel(const TestCase& test) { return string(test.area) + "/" + test.name; }

string lowerAscii(string text) {
  for (char& ch : text) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return text;
}

void printUsage(ostream& out, const char* program) {
  out << "Usage: " << program << " [--list] [--filter <substring>] [--help]\n"
      << "  --list              print every test as area/name and exit\n"
      << "  --filter <text>     run only tests whose area/name contains <text> (case-insensitive)\n"
      << "  --help              show this text\n"
      << "With no arguments every test runs, in the registered order.\n";
}

}  // namespace

int main(int argc, char** argv) {
  bool listOnly = false;
  bool reverseOrder = false;  // Hidden: runs the selection backwards to expose order dependence.
  string filter;
  for (int index = 1; index < argc; ++index) {
    const string argument = argv[index];
    if (argument == "--list") {
      listOnly = true;
    } else if (argument == "--reverse") {
      reverseOrder = true;
    } else if (argument == "--filter" && index + 1 < argc) {
      filter = argv[++index];
    } else if (argument.rfind("--filter=", 0) == 0) {
      filter = argument.substr(string("--filter=").size());
    } else if (argument == "--help" || argument == "-h") {
      printUsage(cout, argv[0]);
      return 0;
    } else {
      cerr << "Unknown or incomplete argument: " << argument << '\n';
      printUsage(cerr, argv[0]);
      return 2;
    }
  }

  const string needle = lowerAscii(filter);
  vector<const TestCase*> selected;
  for (const TestCase& test : registeredTests()) {
    if (needle.empty() || lowerAscii(testLabel(test)).find(needle) != string::npos) selected.push_back(&test);
  }
  if (listOnly) {
    for (const TestCase* test : selected) cout << testLabel(*test) << '\n';
    return 0;
  }
  if (selected.empty()) {
    cerr << "No test matches the filter \"" << filter << "\"; use --list to see the names\n";
    return 2;
  }
  if (reverseOrder) std::reverse(selected.begin(), selected.end());

#ifndef _WIN32
  // Point HOME and the XDG directories at the private temp root, so no test touches real ones.
  const auto isolatedHome = testTempRoot() / "home";
  const struct {
    const char* name;
    filesystem::path value;
  } isolatedEnvironment[] = {{"HOME", isolatedHome},
                             {"XDG_CONFIG_HOME", isolatedHome / ".config"},
                             {"XDG_DATA_HOME", isolatedHome / ".local" / "share"},
                             {"XDG_CACHE_HOME", isolatedHome / ".cache"}};
  for (const auto& variable : isolatedEnvironment) {
    filesystem::create_directories(variable.value);
    assert(setenv(variable.name, variable.value.c_str(), 1) == 0);
  }
#endif

  // The labels must outlive the loop: a failing assert reads the current one from any thread.
  vector<string> labels;
  labels.reserve(selected.size());
  for (const TestCase* test : selected) labels.push_back(testLabel(*test));
  for (size_t index = 0; index < selected.size(); ++index) {
    currentTestLabel().store(labels[index].c_str());
    cout << "[ RUN  ] " << labels[index] << endl;
    const auto began = chrono::steady_clock::now();
    selected[index]->run();
    const auto elapsed = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - began);
    cout << "[  OK  ] " << labels[index] << " (" << elapsed.count() << " ms)" << endl;
  }
  currentTestLabel().store("(finished)");

  if (skippedLocaleTests > 0) {
    cout << "Inventatory core tests passed, but " << skippedLocaleTests
         << " locale test(s) were SKIPPED: no comma-decimal locale is installed\n";
    return 77;  // CTest SKIP_RETURN_CODE
  }
  if (skippedCredentialTests > 0) {
    cout << "Inventatory core tests passed, but " << skippedCredentialTests
         << " credential test group(s) were SKIPPED: no unlocked Secret Service\n";
    return 77;  // CTest SKIP_RETURN_CODE
  }
  cout << "Inventatory core tests passed (" << selected.size() << " tests)\n";
  return 0;
}
