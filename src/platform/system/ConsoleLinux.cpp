// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "platform/system/Console.h"
#include "core/text/AsciiText.h"

#include "platform/system/ChildProcess.h"
#include "platform/system/Environment.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <spawn.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace inventatory {
using namespace std;

namespace {

bool executableAvailable(const char* name) {
  const char* path = getenv("PATH");
  if (path == nullptr) return false;
  string search(path);
  size_t begin = 0;
  while (begin <= search.size()) {
    const auto end = search.find(':', begin);
    const auto directory = search.substr(begin, end == string::npos ? string::npos : end - begin);
    const auto candidate = (directory.empty() ? string(".") : directory) + "/" + name;
    if (access(candidate.c_str(), X_OK) == 0) return true;
    if (end == string::npos) break;
    begin = end + 1U;
  }
  return false;
}

// Closes inherited descriptors above stderr in a forked child before exec. Uses only async-signal-safe
// calls. The app's own descriptors are already close-on-exec; this covers library descriptors.
void closeInheritedDescriptors() {
#ifdef SYS_close_range
  if (syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
#endif
  for (int descriptor = 3; descriptor < 4096; ++descriptor) close(descriptor);
}

bool spawnDetached(const string& executable, const string& argument) {
  if (!executableAvailable(executable.c_str())) return false;
  const pid_t child = fork();
  if (child < 0) return false;
  if (child == 0) {
    const pid_t detached = fork();
    if (detached < 0) _exit(127);
    if (detached > 0) _exit(0);
    setsid();
    const int nullDevice = open("/dev/null", O_RDWR);
    if (nullDevice >= 0) {
      dup2(nullDevice, STDIN_FILENO);
      dup2(nullDevice, STDOUT_FILENO);
      dup2(nullDevice, STDERR_FILENO);
      if (nullDevice > STDERR_FILENO) close(nullDevice);
    }
    closeInheritedDescriptors();
    execlp(executable.c_str(), executable.c_str(), argument.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }
  int status = 0;
  while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool runClipboard(const char* executable, const vector<string>& arguments, const string& text) {
  int descriptors[2]{};
  // Close-on-exec, so a concurrent helper cannot hold the write end and block the reader's EOF.
  if (pipe2(descriptors, O_CLOEXEC) != 0) return false;
  const pid_t child = fork();
  if (child < 0) {
    close(descriptors[0]);
    close(descriptors[1]);
    return false;
  }
  if (child == 0) {
    close(descriptors[1]);
    if (dup2(descriptors[0], STDIN_FILENO) < 0) _exit(127);
    close(descriptors[0]);
    int nullDevice = open("/dev/null", O_WRONLY);
    if (nullDevice >= 0) {
      dup2(nullDevice, STDOUT_FILENO);
      dup2(nullDevice, STDERR_FILENO);
      close(nullDevice);
    }
    vector<char*> argv;
    argv.reserve(arguments.size() + 2U);
    argv.push_back(const_cast<char*>(executable));
    for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);
    execvp(executable, argv.data());
    _exit(127);
  }
  close(descriptors[0]);
  SigpipeGuard sigpipe;
  size_t offset = 0;
  while (offset < text.size()) {
    const auto count = write(descriptors[1], text.data() + offset, text.size() - offset);
    if (count < 0) {
      if (errno == EINTR) continue;
      close(descriptors[1]);
      waitpid(child, nullptr, 0);
      return false;
    }
    offset += static_cast<size_t>(count);
  }
  close(descriptors[1]);
  int status = 0;
  while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// Shows a file dialog and reads the chosen path from its stdout. zenity comes first, then kdialog;
// each command is the helper name and its arguments. Exit code 1 is the user's cancel, but zenity also
// gives it at once when it cannot reach the display. Nobody cancels a window that fast.
PathDialogResult runFileChooser(const vector<vector<string>>& commands, filesystem::path& selectedPath) {
  const auto set = [](const char* name) {
    const char* value = getenv(name);
    return value != nullptr && *value != '\0';
  };
  if (!set("DISPLAY") && !set("WAYLAND_DISPLAY")) return PathDialogResult::Unavailable;
  for (const auto& command : commands) {
    if (!executableAvailable(command.front().c_str())) continue;
    ChildProcessOptions options;
    // The dialog waits for the user, so the deadline is only a backstop.
    options.timeout = std::chrono::hours(24);
    options.maxOutputBytes = 32768U;
    const auto opened = std::chrono::steady_clock::now();
    auto result = runChildProcess(command, options);
    const bool shown = std::chrono::steady_clock::now() - opened >= std::chrono::seconds(1);
    if (result.started && result.exitCode == 1 && shown) return PathDialogResult::Cancelled;
    if (!result.succeeded()) continue;
    auto& output = result.output;
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
    if (output.empty()) return PathDialogResult::Cancelled;
    selectedPath = filesystem::u8path(output);
    return PathDialogResult::Chosen;
  }
  return PathDialogResult::Unavailable;
}

}  // namespace

void setConsoleTitle(const string& title) {
  string safeTitle;
  safeTitle.reserve(min<size_t>(title.size(), 256U));
  for (const unsigned char ch : title) {
    if (ch >= 0x20U && ch != 0x7fU && safeTitle.size() < 256U) safeTitle.push_back(static_cast<char>(ch));
  }
  fputs("\033]2;", stdout);
  fwrite(safeTitle.data(), 1U, safeTitle.size(), stdout);
  fputs("\007", stdout);
  fflush(stdout);
}

void requestTerminalAttention() {
  fputs("\a", stdout);
  fflush(stdout);
}

void discardTypedInput() {
  if (isatty(STDIN_FILENO) != 0) tcflush(STDIN_FILENO, TCIFLUSH);
}

void waitForAcknowledgement(int timeoutMs) {
  if (isatty(STDIN_FILENO) == 0) return;
  pollfd input{STDIN_FILENO, POLLIN, 0};
  int ready = 0;
  do {
    ready = poll(&input, 1, timeoutMs);
  } while (ready < 0 && errno == EINTR);
  if (ready > 0 && (input.revents & POLLIN) != 0) {
    char discard[256];
    if (read(STDIN_FILENO, discard, sizeof(discard)) < 0) return;
  }
}

void initializeConsoleWindow() { setConsoleTitle("Inventatory"); }

vector<string> buildTerminalCandidateArgs(const string& terminalBinary, const string& executable,
                                          const vector<string>& extraArgs) {
  // Each terminal's flags, up to the command to run.
  static const vector<vector<string>> kLaunchers = {
      {"konsole",
       "--separate",
       "--hide-menubar",
       "--hide-tabbar",
       "--hide-toolbars",
       "--desktopfile",
       "inventatory",
       "-qwindowtitle",
       "Inventatory",
       "-qwindowicon",
       "inventatory",
       "-p",
       "Icon=inventatory",
       "-p",
       "tabtitle=Inventatory",
       "-p",
       "LocalTabTitleFormat=%w",
       "-p",
       "RemoteTabTitleFormat=%w",
       "-p",
       "ShowTerminalSizeHint=false",
       "-p",
       "ScrollBarPosition=2",
       "-e"},
      {"gnome-terminal", "--hide-menubar", "--class=inventatory", "--title=Inventatory", "--"},
      {"ptyxis", "--standalone", "--app-id=inventatory", "--title=Inventatory", "--"},
      {"alacritty", "--class", "inventatory,inventatory", "--title", "Inventatory", "-e"},
      {"kitty", "--class", "inventatory", "-T", "Inventatory"},
      {"foot", "--app-id", "inventatory", "-T", "Inventatory"},
      {"wezterm", "start", "--class", "inventatory"},
      {"xterm", "+sb", "-class", "inventatory", "-title", "Inventatory", "-e"},
      {"xdg-terminal-exec", "--app-id=inventatory"},
  };
  vector<string> args = {"x-terminal-emulator", "-e"};
  for (const auto& launcher : kLaunchers) {
    if (launcher.front() == terminalBinary) args = launcher;
  }
  args.push_back(executable);
  args.insert(args.end(), extraArgs.begin(), extraArgs.end());
  return args;
}

bool ensureTerminalAttached(int argc, char* argv[]) {
  if (isatty(STDIN_FILENO) != 0) {
    return true;
  }

  string executable = currentExecutablePath().string();
  if (executable.empty() && argc > 0 && argv[0] != nullptr) {
    executable = argv[0];
  }
  if (executable.empty()) return false;

  vector<string> extraArgs;
  for (int i = 1; i < argc; ++i) {
    if (argv[i] != nullptr) extraArgs.emplace_back(argv[i]);
  }

  const char* desktopEnv = getenv("XDG_CURRENT_DESKTOP");
  const string desktopLower = toLower(desktopEnv ? desktopEnv : "");
  const bool prefersKde = desktopLower.find("kde") != string::npos || desktopLower.find("plasma") != string::npos;
  const bool prefersGnome = desktopLower.find("gnome") != string::npos || desktopLower.find("unity") != string::npos;

  struct TerminalCandidate {
    const char* binary;
    int priority;
  };

  vector<TerminalCandidate> candidates = {
      {"konsole", prefersKde ? 0 : 10},
      {"gnome-terminal", prefersGnome ? 0 : 11},
      {"ptyxis", prefersGnome ? 1 : 12},
      {"alacritty", 20},
      {"kitty", 21},
      {"foot", 22},
      {"wezterm", 23},
      {"xterm", 30},
      {"xdg-terminal-exec", 40},
      {"x-terminal-emulator", 50},
  };

  std::sort(candidates.begin(), candidates.end(),
            [](const TerminalCandidate& a, const TerminalCandidate& b) { return a.priority < b.priority; });

  for (const auto& candidate : candidates) {
    if (!executableAvailable(candidate.binary)) continue;
    const auto cmdArgs = buildTerminalCandidateArgs(candidate.binary, executable, extraArgs);
    vector<char*> execArgs;
    execArgs.reserve(cmdArgs.size() + 1U);
    for (const auto& arg : cmdArgs) {
      execArgs.push_back(const_cast<char*>(arg.c_str()));
    }
    execArgs.push_back(nullptr);
    execvp(execArgs[0], execArgs.data());
  }

  std::fprintf(stderr, "Inventatory needs a terminal. Open one and start it there.\n");
  return false;
}

bool openUrl(const string& url) { return openableUrl(url) && spawnDetached("xdg-open", url); }

bool copyToClipboard(const string& text) {
  // The only caller copies the Scan R1 pairing token, so request the "sensitive" clipboard hint where
  // wl-copy 2.2+ supports it. Older wl-copy is retried without it; xclip and xsel have no equivalent.
  if (executableAvailable("wl-copy") &&
      (runClipboard("wl-copy", {"--sensitive"}, text) || runClipboard("wl-copy", {}, text))) {
    return true;
  }
  if (executableAvailable("xclip") && runClipboard("xclip", {"-selection", "clipboard", "-in"}, text)) return true;
  return executableAvailable("xsel") && runClipboard("xsel", {"--clipboard", "--input"}, text);
}

PathDialogResult openCsvFileDialog(filesystem::path& selectedPath) {
  const string title = "Choose an order file or a parts list";
  return runFileChooser({{"zenity", "--file-selection", "--title=" + title,
                          "--file-filter=CSV and text files | *.csv *.tsv *.txt", "--file-filter=All files | *"},
                         {"kdialog", "--title", title, "--getopenfilename", homeDirectory().string(),
                          "CSV and text files (*.csv *.tsv *.txt);;All files (*)"}},
                        selectedPath);
}

PathDialogResult openFirmwareFileDialog(filesystem::path& selectedPath) {
  const string title = "Choose an update file for the scanner";
  return runFileChooser({{"zenity", "--file-selection", "--title=" + title, "--file-filter=Scan R1 firmware | *.ota",
                          "--file-filter=All files | *"},
                         {"kdialog", "--title", title, "--getopenfilename", homeDirectory().string(),
                          "Scan R1 firmware (*.ota);;All files (*)"}},
                        selectedPath);
}

PathDialogResult saveFileDialog(filesystem::path& selectedPath, const string& title, const string& filter,
                                const string& defaultExtension) {
  (void)filter;
  const string initial = selectedPath.empty()
                             ? (defaultExtension.empty() ? string() : "Inventatory." + defaultExtension)
                             : selectedPath.string();
  vector<string> zenity{"zenity", "--file-selection", "--save", "--confirm-overwrite", "--title=" + title};
  if (!initial.empty()) zenity.push_back("--filename=" + initial);
  const auto start = initial.empty()                             ? homeDirectory().string()
                     : filesystem::u8path(initial).is_absolute() ? initial
                                                                 : homeDirectory().string() + "/" + initial;
  const auto result = runFileChooser({zenity, {"kdialog", "--title", title, "--getsavefilename", start}}, selectedPath);
  if (result == PathDialogResult::Chosen && !defaultExtension.empty() && selectedPath.extension().empty()) {
    selectedPath += filesystem::u8path("." + defaultExtension);
  }
  return result;
}

PathDialogResult openFolderDialog(filesystem::path& selectedPath, const string& title) {
  // Without a folder, zenity opens on its recent files. The slash makes it open inside the home folder.
  return runFileChooser({{"zenity", "--file-selection", "--directory", "--title=" + title,
                          "--filename=" + (homeDirectory() / "").string()},
                         {"kdialog", "--title", title, "--getexistingdirectory", homeDirectory().string()}},
                        selectedPath);
}

vector<string> privateLocalAddresses() {
  vector<string> addresses;
  ifaddrs* interfaces = nullptr;
  if (getifaddrs(&interfaces) != 0) return addresses;
  for (auto* entry = interfaces; entry != nullptr; entry = entry->ifa_next) {
    if (entry->ifa_addr == nullptr || (entry->ifa_flags & IFF_UP) == 0 || (entry->ifa_flags & IFF_LOOPBACK) != 0 ||
        entry->ifa_addr->sa_family != AF_INET)
      continue;
    const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(entry->ifa_addr);
    const auto hostOrder = ntohl(ipv4->sin_addr.s_addr);
    const auto first = (hostOrder >> 24U) & 0xffU;
    const auto second = (hostOrder >> 16U) & 0xffU;
    const bool isPrivate = first == 10U || (first == 172U && second >= 16U && second <= 31U) ||
                           (first == 192U && second == 168U) || (first == 169U && second == 254U);
    if (!isPrivate) continue;
    char buffer[INET_ADDRSTRLEN]{};
    if (inet_ntop(AF_INET, &ipv4->sin_addr, buffer, sizeof(buffer)) == nullptr) continue;
    const string address(buffer);
    if (find(addresses.begin(), addresses.end(), address) == addresses.end()) addresses.push_back(address);
  }
  freeifaddrs(interfaces);
  return addresses;
}

bool controlModifierPressed() { return false; }

}  // namespace inventatory
