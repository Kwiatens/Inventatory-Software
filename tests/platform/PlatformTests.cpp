// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The background service, desktop entries, child processes and the environment.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/FileFixtures.h"
#include "support/TestRegistry.h"

#include "app/settings/AppSettings.h"
#include "core/inventory/Inventory.h"
#include "core/storage/AtomicFile.h"
#include "platform/system/BackgroundController.h"
#include "platform/system/ChildProcess.h"
#include "platform/system/Console.h"
#include "platform/system/Environment.h"
#include "platform/system/InstanceStop.h"
#include "platform/system/StartupRegistration.h"

#ifdef _WIN32
#include <windows.h>
#endif

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

#ifndef _WIN32
bool processIsGone(pid_t process) {
  if (kill(process, 0) != 0) return errno == ESRCH;
  // An unreaped orphan shows as a zombie; it is dead all the same.
  ifstream stat("/proc/" + to_string(process) + "/stat");
  string line;
  getline(stat, line);
  const auto paren = line.rfind(')');
  return paren != string::npos && paren + 2U < line.size() && line[paren + 2U] == 'Z';
}

void testLinuxExecutablePathHasNoDeletedSuffix() {
  // A binary replaced on disk is reported by /proc as "<path> (deleted)".
  assert(stripDeletedExecutableSuffix("/home/u/.local/bin/inventatory (deleted)") == "/home/u/.local/bin/inventatory");
  assert(stripDeletedExecutableSuffix("/home/u/.local/bin/inventatory") == "/home/u/.local/bin/inventatory");
  assert(stripDeletedExecutableSuffix(" (deleted)") == " (deleted)");
  assert(stripDeletedExecutableSuffix("/opt/app (deleted)/bin") == "/opt/app (deleted)/bin");
  const auto executable = currentExecutablePath();
  assert(!executable.empty());
  assert(executable.is_absolute());
  assert(executable.string().find("(deleted)") == string::npos);
  error_code ignored;
  assert(filesystem::is_regular_file(executable, ignored));
}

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
  filesystem::permissions(userRun / to_string(geteuid()),
                          filesystem::perms::owner_all | filesystem::perms::group_read | filesystem::perms::group_exec,
                          filesystem::perm_options::replace);
  // In a folder like /tmp another user can put a link with our name on it.
  const auto fallbackPath = fallbackRoot / ("inventatory-" + to_string(geteuid()));
  filesystem::create_directory_symlink(xdg, fallbackPath);
  assert(backgroundRuntimeDirectory(nullopt, userRun, fallbackRoot).empty());
  filesystem::remove(fallbackPath);
  const auto fallback = backgroundRuntimeDirectory(nullopt, userRun, fallbackRoot);
  assert(fallback == fallbackRoot / ("inventatory-" + to_string(geteuid())));
  assert(filesystem::is_directory(fallback));
  filesystem::remove_all(root, ignored);
}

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

void testLinuxChildProcessIsBounded() {
  using namespace std::chrono;
  {
    const auto result = runChildProcess({"sh", "-c", "printf out; printf err >&2; exit 0"});
    assert(result.succeeded());
    assert(result.output == "out");  // stderr never reaches the output
  }
  {
    ChildProcessOptions options;
    options.mergeStderr = true;
    const auto result = runChildProcess({"sh", "-c", "printf out; printf err >&2; exit 3"}, options);
    assert(result.started);
    assert(!result.succeeded());
    assert(result.exitCode == 3);
    assert(result.output.find("out") != string::npos);
    assert(result.output.find("err") != string::npos);
  }
  {
    const auto result = runChildProcess({"inventatory-no-such-helper"});
    assert(!result.succeeded());
    assert(result.exitCode == 127);
  }
  {
    ChildProcessOptions options;
    options.hasInput = true;
    options.input = "label data";
    const auto result = runChildProcess({"cat"}, options);
    assert(result.succeeded());
    assert(result.output == "label data");
  }
  {
    // Input larger than the pipe is streamed while output is read, so no deadlock.
    ChildProcessOptions options;
    options.hasInput = true;
    options.input.assign(1U << 20U, 'x');
    options.maxOutputBytes = 2U << 20U;
    options.timeout = seconds(20);
    const auto result = runChildProcess({"cat"}, options);
    assert(result.succeeded());
    assert(result.output.size() == options.input.size());
  }
  {
    // A helper that quits without reading its input is reported, not killed by SIGPIPE.
    ChildProcessOptions options;
    options.hasInput = true;
    options.input.assign(1U << 20U, 'x');
    const auto result = runChildProcess({"true"}, options);
    assert(result.started);
    assert(result.inputFailed);
    assert(!result.succeeded());
  }
  {
    ChildProcessOptions options;
    options.maxOutputBytes = 1000;
    options.timeout = seconds(20);
    const auto begin = steady_clock::now();
    const auto result = runChildProcess({"yes"}, options);
    assert(result.outputTooLarge);
    assert(!result.succeeded());
    assert(result.output.size() == 1000U);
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
    const auto result = runChildProcess({"sh", "-c", "sleep 30 & echo $! > \"$1\"; wait", "sh", pidFile.string()},
                                        options);
    assert(result.timedOut);
    assert(!result.succeeded());
    assert(steady_clock::now() - begin < seconds(10));
    pid_t grandchild = 0;
    {
      ifstream stream(pidFile);
      long long value = 0;
      stream >> value;
      grandchild = static_cast<pid_t>(value);
    }
    assert(grandchild > 1);
    assert(waitFor([&] { return processIsGone(grandchild); }));
    filesystem::remove_all(root, ignored);
  }
  {
    // A helper that closes its output but keeps running is bounded too.
    ChildProcessOptions options;
    options.timeout = milliseconds(300);
    const auto begin = steady_clock::now();
    const auto result = runChildProcess({"sh", "-c", "exec >&- 2>&-; sleep 30"}, options);
    assert(result.timedOut);
    assert(steady_clock::now() - begin < seconds(10));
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
    writeTextFile(
        root / "bin" / "systemctl",
        "#!/bin/sh\necho \"$*\" >> '" + (root / "systemctl.log").string() +
            "'\n"
            "echo 'systemctl: noisy warning' >&2\n"
            "if [ -e '" +
            failEnable.string() +
            "' ]; then\n"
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
  assert(savedError >= 0);
  assert(capture >= 0);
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

void testDesktopLauncherKeepsRegisteredExecutable() {
  StartupTestEnvironment environment("launcher");
  const auto applications = environment.launcher();
  const auto desktopCopy = environment.desktopCopy();
  string shortcutError;
  assert(createDesktopShortcut(shortcutError));
  assert(filesystem::is_regular_file(applications));
  assert(filesystem::is_regular_file(desktopCopy));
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
  const string quoted =
      "Exec=\"" + (environment.root / "sp \\\\$dollar \\\\`tick\\\\` \\\\\\\\slash \\\\\"quote\\\\\" 100%%").string() +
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

  // The other program lets go while the move is being retried. On a busy computer it can let go too
  // late, after about half a second of retries, and then it is tried again.
  bool movedInTime = false;
  for (int attempt = 0; attempt < 20 && !movedInTime; ++attempt) {
    HANDLE held = CreateFileW(retryDestination.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    assert(held != INVALID_HANDLE_VALUE);
    thread releaser([held] {
      this_thread::sleep_for(chrono::milliseconds(120));
      CloseHandle(held);
    });
    movedInTime = moveFileReplacing(retrySource, retryDestination, moveError);
    releaser.join();
  }
  assert(movedInTime);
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
  HANDLE held = CreateFileW(lockedDestination.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                            nullptr);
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
  assert(*wide ==
         "\xC5\x81"
         "\xC3\xB3"
         "d"
         "\xC5\xBA");
  assert(_wputenv_s(L"INVENTATORY_TEST_ENVIRONMENT_WIDE", L"") == 0);
  assert(!environmentValue("INVENTATORY_TEST_ENVIRONMENT_WIDE").has_value());

  // A value longer than the initial lookup buffer is returned whole.
  const std::wstring longValue(700U, L'x');
  assert(_wputenv_s(L"INVENTATORY_TEST_ENVIRONMENT_LONG", longValue.c_str()) == 0);
  const auto longResult = environmentValue("INVENTATORY_TEST_ENVIRONMENT_LONG");
  assert(longResult.has_value());
  assert(*longResult == std::string(700U, 'x'));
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

void testBackgroundStartupLauncherPath() {
  const auto executablePath = L"C:\\Program Files\\Inventatory\\inventatory.exe";
  const auto launcherPath = buildBackgroundStartupLauncherPath(executablePath);
  assert(launcherPath == L"C:\\Program Files\\Inventatory\\inventatory-background.exe");
  assert(buildBackgroundStartupCommand(launcherPath) ==
         L"\"C:\\Program Files\\Inventatory\\inventatory-background.exe\" --background");
  assert(buildDesktopShortcutPath(L"C:\\Users\\user\\Desktop") == L"C:\\Users\\user\\Desktop\\Inventatory.lnk");
  assert(buildDesktopShortcutPath(L"C:\\Users\\user\\Desktop\\") == L"C:\\Users\\user\\Desktop\\Inventatory.lnk");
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
    const auto iconPath = testData / "icons" / "hicolor" / (to_string(size) + "x" + to_string(size)) / "apps" /
                          "inventatory.png";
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
    assert(reserved == 0);
    assert(type == 1);
    assert(count == 7);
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
    const InstanceStopSteps polite{[&running] { return running; },
                                   [&running] {
                                     running = false;
                                     return true;
                                   },
                                   [&forced] {
                                     forced = true;
                                     return true;
                                   }};
    assert(stopInstance(polite, 1000, 100) == BackgroundStopResult::Stopped);
    assert(!forced);
  }
  {
    bool running = true;
    const InstanceStopSteps stubborn{[&running] { return running; }, [] { return true; },
                                     [&running] {
                                       running = false;
                                       return true;
                                     }};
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
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 0);
    assert(launcher.acquireSingleInstance(false));
    launcher.stop();
  }
  {
    const pid_t child = spawnWindow(true);
    BackgroundController launcher;
    assert(launcher.stopInteractiveInstance(500, 2000) == BackgroundStopResult::Forced);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status));
    assert(WTERMSIG(status) == SIGKILL);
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
  assert(waitFor([&] { return quit.load(); }));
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
  atomic<bool> released{false};
  thread releaser([&] {
    this_thread::sleep_for(chrono::milliseconds(100));  // so a service that does not wait is here first
    released.store(true);
    terminal.stop();
  });
  BackgroundController service;
  service.waitForWorkspaceRelease();
  assert(released.load());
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
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 0);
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
    assert(WIFSIGNALED(status));
    assert(WTERMSIG(status) == SIGKILL);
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
    assert(waitFor([&] {
      error_code linkError;
      return filesystem::read_symlink("/proc/" + to_string(sleeper) + "/exe", linkError).filename() !=
             filesystem::read_symlink("/proc/self/exe").filename();
    }));
    const auto text = to_string(sleeper) + "\n";
    assert(ftruncate(descriptor, 0) == 0);
    assert(write(descriptor, text.data(), text.size()) == static_cast<ssize_t>(text.size()));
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
    assert(waitFor([&] { return quit.load(); }));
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
    assert(waitFor([&] { return quits.load() == 1; }));
    assert(raise(SIGHUP) == 0);
    assert(waitFor([&] { return quits.load() == 2; }));
    assert(raise(SIGTERM) == 0);
    assert(waitFor([&] { return quits.load() == 3; }));

    // Re-enabling in the same session keeps the lock and one signal thread.
    atomic<int> laterQuits{0};
    assert(controller.start(true, false, [&laterQuits] { ++laterQuits; }));
    assert(controller.enabled());
    assert(controller.requestInteractiveHandover());
    assert(waitFor([&] { return laterQuits.load() == 1; }));
    assert(raise(SIGHUP) == 0);
    assert(waitFor([&] { return laterQuits.load() == 2; }));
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

// A dialog that cannot reach the display ends at once with the same exit code as Cancel. The app must then
// ask for a typed path, not go on as if the user had cancelled.
void testFileDialogWithoutADisplay() {
  const auto root = testTempRoot() / ("inventatory-file-dialog-test-" + to_string(getpid()));
  const auto dialog = [&](const char* name, const string& body) {
    writeTextFile(root / "bin" / name, "#!/bin/sh\n" + body + "\n", true);
  };
  const ScopedEnvironment path("PATH",
                               (root / "bin").string() + ":" + (getenv("PATH") != nullptr ? getenv("PATH") : ""));
  const ScopedEnvironment display("DISPLAY", ":97");
  filesystem::path selected;
  dialog("zenity", "echo 'Failed to open display' >&2; exit 1");
  dialog("kdialog", "exit 134");
  assert(openFolderDialog(selected, "Folder") == PathDialogResult::Unavailable);
  dialog("kdialog", "echo /tmp");
  assert(openFolderDialog(selected, "Folder") == PathDialogResult::Chosen);
  assert(selected == "/tmp");
  dialog("zenity", "sleep 1.2; exit 1");
  assert(openFolderDialog(selected, "Folder") == PathDialogResult::Cancelled);
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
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
  const ScopedEnvironment shimmedPath("PATH", (root / "bin").string() + ":" +
                                                  (getenv("PATH") != nullptr ? getenv("PATH") : ""));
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
  assert(countLines("daemon-reload") == 1);
  assert(countLines("enable") == 1);
  struct stat first{}, second{};
  assert(stat(unit.c_str(), &first) == 0);
  assert(setBackgroundStartupEnabled(true, unitError));
  assert(stat(unit.c_str(), &second) == 0);
  assert(first.st_ino == second.st_ino);
  assert(countLines("daemon-reload") == 1);
  assert(countLines("--user enable") == 1);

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

}  // namespace

void inventatory_test::registerPlatformTests(TestList& tests) {
#ifndef _WIN32
  tests.add("platform", "LinuxExecutablePathHasNoDeletedSuffix", testLinuxExecutablePathHasNoDeletedSuffix);
  tests.add("platform", "BackgroundRuntimeDirectory", testBackgroundRuntimeDirectory);
  tests.add("platform", "LinuxControllerLockProbesNeverBlockAcquisition",
            testLinuxControllerLockProbesNeverBlockAcquisition);
#endif
  tests.add("platform", "EnvironmentValueLookup", testEnvironmentValueLookup);
#ifdef _WIN32
  tests.add("platform", "WindowsMoveRetriesSharingViolation", testWindowsMoveRetriesSharingViolation);
  tests.add("platform", "WindowsMoveGivesUpWhenDestinationStaysLocked",
            testWindowsMoveGivesUpWhenDestinationStaysLocked);
  tests.add("platform", "WindowsEnvironmentValueIsUtf8", testWindowsEnvironmentValueIsUtf8);
#endif
#ifndef _WIN32
  tests.add("platform", "LinuxChildProcessIsBounded", testLinuxChildProcessIsBounded);
  tests.add("platform", "SystemctlOutputStaysOffTheTerminal", testSystemctlOutputStaysOffTheTerminal);
  tests.add("platform", "FailedUnitRegistrationRestoresPreviousUnit", testFailedUnitRegistrationRestoresPreviousUnit);
  tests.add("platform", "DesktopLauncherKeepsRegisteredExecutable", testDesktopLauncherKeepsRegisteredExecutable);
  tests.add("platform", "DesktopLauncherExecQuoting", testDesktopLauncherExecQuoting);
#endif
  tests.add("platform", "BackgroundStartupLauncherPath", testBackgroundStartupLauncherPath);
#ifndef _WIN32
  tests.add("platform", "LinuxDesktopShortcuts", testLinuxDesktopShortcuts);
#endif
  tests.add("platform", "ApplicationIconAsset", testApplicationIconAsset);
  tests.add("platform", "InstanceStopSteps", testInstanceStopSteps);
#ifndef _WIN32
  tests.add("platform", "HandoverRequestClosesWindow", testHandoverRequestClosesWindow);
  tests.add("platform", "BackgroundServiceTakeover", testBackgroundServiceTakeover);
  tests.add("platform", "OtherWindowTakeover", testOtherWindowTakeover);
  tests.add("platform", "BackgroundServiceWaitsForWorkspace", testBackgroundServiceWaitsForWorkspace);
  tests.add("platform", "SystemdUnitRegistration", testSystemdUnitRegistration);
  tests.add("platform", "FileDialogWithoutADisplay", testFileDialogWithoutADisplay);
#endif
}
