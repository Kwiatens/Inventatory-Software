// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Finding printers and sending labels to them.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/FileFixtures.h"
#include "support/LabelFixtures.h"
#include "support/TestRegistry.h"

#include "App.h"
#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"
#include "label_printer/platform/CupsStatus.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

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
  assert(printers.size() == 1);
  assert(printers.front().name == "Zebra");
  assert(printers.front().isDefault);
  assert(printers.front().isReady);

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
  assert(!probe.ok);
  assert(probe.message == "lpstat: Invalid destination name in list \"Gone\".");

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
  assert(!backend->sendRawJob("Zebra", "Label 2", "^XA^XZ", &error));
  assert(!error.empty());
  lpScript("exit 0\n");
  error.clear();
  assert(!backend->sendRawJob("Zebra", "Label 3", zpl, &error));
  assert(!error.empty());
  filesystem::remove_all(root, ignored);
}
#endif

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

  assert(printerStatusWords(idle->status) == "idle");
  assert(printerStatusWords(disabled->status) == "paused");
  assert(printerStatusWords("Offline") == "offline");
  assert(!parseCupsQueueLine("system default destination: Zebra").has_value());
  assert(!parseCupsQueueLine("\treason unknown").has_value());
  assert(!parseCupsQueueLine("").has_value());
  assert(!parseCupsQueueLine("printer ").has_value());
  assert(!parseCupsQueueLine("printer Zebra").has_value());
}

}  // namespace

void inventatory_test::registerPrinterSetupTests(TestList& tests) {
#ifndef _WIN32
  tests.add("printer", "CupsBackendRunsBoundedHelpers", testCupsBackendRunsBoundedHelpers);
#endif
  tests.add("printer", "PrinterConfigAtomicReplacement", testPrinterConfigAtomicReplacement);
  tests.add("printer", "PrinterQueueSelectionStaging", testPrinterQueueSelectionStaging);
  tests.add("printer", "CupsQueueLineParsing", testCupsQueueLineParsing);
}
