// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Shared pieces of the core test program: the always-on assert, cleanup on failure, the private
// temporary directory, the running test's name and the skip counters.
//
// Include this header FIRST in every test file. It undefines NDEBUG before any standard header,
// so assert() stays active in Release builds, and it replaces assert() with a version that runs
// the registered cleanups before exiting.
#pragma once

// CMake's Release config defines NDEBUG, which would compile every assert() out.
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cctype>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
// Windows: each test file includes <ws2tcpip.h> after its project headers, which set up
// windows.h themselves.

namespace inventatory_test {

// Running test's name for failure messages. Atomic because any thread may fail an assert.
inline std::atomic<const char*>& currentTestLabel() {
  static std::atomic<const char*> label{"(startup)"};
  return label;
}

// Runs an action on scope exit, or before a failing assert exits the process. Use it for
// state outside the temp root (for example credential-store entries) that would otherwise leak.
class TestCleanup final {
 public:
  explicit TestCleanup(std::function<void()> action) : action_(std::move(action)) {
    std::lock_guard<std::mutex> lock(registryMutex());
    registry().push_back(this);
  }
  ~TestCleanup() { run(); }
  TestCleanup(const TestCleanup&) = delete;
  TestCleanup& operator=(const TestCleanup&) = delete;

  static void runAllPending() {
    std::vector<TestCleanup*> pending;
    {
      std::lock_guard<std::mutex> lock(registryMutex());
      pending.assign(registry().rbegin(), registry().rend());
    }
    for (TestCleanup* cleanup : pending) cleanup->run();
  }

 private:
  static std::mutex& registryMutex() {
    static std::mutex instance;
    return instance;
  }
  static std::vector<TestCleanup*>& registry() {
    static std::vector<TestCleanup*> instance;
    return instance;
  }
  void run() {
    std::function<void()> action;
    {
      std::lock_guard<std::mutex> lock(registryMutex());
      action.swap(action_);
      auto& entries = registry();
      entries.erase(std::remove(entries.begin(), entries.end(), this), entries.end());
    }
    if (action) action();
  }

  std::function<void()> action_;
};

[[noreturn]] inline void testAssertionFailed(const char* expression, const char* file, int line) {
  std::cerr << "Assertion failed: " << expression << " at " << file << ":" << line << " (in test "
            << currentTestLabel().load() << ")\n";
  TestCleanup::runAllPending();
  std::exit(1);
}

// Fixtures live in a fresh random directory removed at exit, even after a failed assert.
// Concurrent runs cannot clobber each other, and a predictable name cannot be pre-created.
// Set INVENTATORY_KEEP_TEST_TEMP=1 to keep it when investigating.
class TestTempRoot final {
 public:
  TestTempRoot() {
    std::random_device entropy;
    for (int attempt = 0; attempt < 100; ++attempt) {
      std::ostringstream name;
      name << "inventatory-tests-" << std::hex << std::setfill('0') << std::setw(16)
           << ((static_cast<unsigned long long>(entropy()) << 32U) | entropy());
      std::error_code error;
      const auto candidate = std::filesystem::temp_directory_path(error) / name.str();
      if (error) break;
      if (std::filesystem::create_directory(candidate, error) && !error) {
        std::filesystem::permissions(candidate, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, error);
        path_ = candidate;
        break;
      }
    }
    if (path_.empty()) {
      std::cerr << "Cannot create a private temporary directory for the tests\n";
      std::exit(1);
    }
  }
  ~TestTempRoot() {
#ifndef _WIN32
    // A forked test child that exits normally must not delete the parent's fixtures.
    if (getpid() != ownerProcess_) return;
#endif
    if (const char* keep = std::getenv("INVENTATORY_KEEP_TEST_TEMP"); keep != nullptr && std::string(keep) == "1") {
      std::cerr << "Keeping test fixtures in " << path_.string() << '\n';
      return;
    }
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }
  TestTempRoot(const TestTempRoot&) = delete;
  TestTempRoot& operator=(const TestTempRoot&) = delete;

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
#ifndef _WIN32
  const pid_t ownerProcess_ = getpid();
#endif
};

inline const std::filesystem::path& testTempRoot() {
  static const TestTempRoot root;
  return root.path();
}

// Locale tests skipped without a comma-decimal locale; main() reports them as CTest status 77.
// Set INVENTATORY_REQUIRE_LOCALE_TESTS=1 (CI) to make a missing locale fail the run.
inline int skippedLocaleTests = 0;

inline void skipOrFailMissingLocale(const char* testName) {
  const char* require = std::getenv("INVENTATORY_REQUIRE_LOCALE_TESTS");
  if (require != nullptr && std::string(require) == "1") {
    std::cerr << "No comma-decimal locale installed but INVENTATORY_REQUIRE_LOCALE_TESTS=1: " << testName << '\n';
    std::exit(1);
  }
  ++skippedLocaleTests;
}

// Credential tests need an unlocked Secret Service: a desktop session, or dbus-run-session with
// an unlocked gnome-keyring. Without one they are skipped, not aborted, so later tests still run.
// Set INVENTATORY_REQUIRE_KEYRING_TESTS=1 (CI) to make that a failure.
inline int skippedCredentialTests = 0;

bool credentialStoreAvailable();  // TestSupport.cpp: needs the platform credential store.

inline void skipMissingCredentialStore(const char* testName) {
  const char* require = std::getenv("INVENTATORY_REQUIRE_KEYRING_TESTS");
  std::cerr << "SKIPPED (no usable credential store): " << testName << '\n';
  if (require != nullptr && std::string(require) == "1") {
    std::cerr << "INVENTATORY_REQUIRE_KEYRING_TESTS=1 but no unlocked Secret Service is available\n";
    std::exit(1);
  }
  ++skippedCredentialTests;
}

}  // namespace inventatory_test

// Always-on assert. It exits rather than throws: code under test catches exceptions from hooks
// and callbacks and would swallow the failure. Registered cleanups run first.
#undef assert
#define assert(expr)                                                                                                 \
  do {                                                                                                                \
    if (!(expr)) ::inventatory_test::testAssertionFailed(#expr, __FILE__, __LINE__);                                 \
  } while (false)
