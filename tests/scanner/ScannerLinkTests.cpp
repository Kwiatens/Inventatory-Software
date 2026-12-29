// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The meeting point of the scanner server's threads and the main loop. The tests call it as the
// server does, without a network. HTTP itself is tested in ScannerTests.cpp.

#include "app/scanner/ScannerLink.h"
#include "core/inventory/Inventory.h"
#include "core/storage/InventorySqlite.h"
#include "support/TestRegistry.h"
#include "support/TestSupport.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// A workspace with one part, and a link to it.
struct LinkFixture {
  explicit LinkFixture(const string& name) {
    const auto folder = testTempRoot() / name;
    filesystem::create_directories(folder);
    paths = makeInventatoryDataPaths(folder);
    InventoryItem item;
    item.id = "part-a";
    item.partName = "Part A";
    item.quantity = 5;
    InventoryStore store;
    store.items().push_back(item);
    ensureInventoryIdentifiers(store.items());
    code = store.items().front().machineCode;
    assert(store.save(paths.inventory));
    assert(ensureInventoryCommitHistory(paths.inventory, store));
    open(1);
    link.setQuickLabels({"3V3", "GND"}, 4);
    link.setPrinter("Zebra");
  }
  void open(WorkspaceGeneration generation) {
    auto workspace = make_shared<WorkspaceContext>();
    workspace->paths = paths;
    workspace->generation = generation;
    link.openWorkspace(workspace);
  }
  DeviceSyncRequest contact(const string& requestId) const {
    DeviceSyncRequest request;
    request.protocolVersion = kInventatoryScanTransportProtocolVersion;
    request.requestId = requestId;
    request.deviceId = "r1";
    request.firmwareVersion = "0.2.5";
    request.rssi = -60;
    return request;
  }
  DeviceQuickLabelPrintResult print(const string& printId, int preset, uint32_t revision = 4,
                                    const string& deviceId = "r1") {
    auto request = contact("contact-" + printId);
    request.deviceId = deviceId;
    request.hasQuickLabelPrint = true;
    request.quickLabelPrint = {printId, preset, revision};
    DeviceSyncResponse response;
    string error;
    assert(link.handleSync(request, response, error));
    assert(response.hasQuickLabelPrintResult);
    return response.quickLabelPrintResult;
  }
  // Prints every label that waits in the queue, one after another, as the main loop would.
  vector<PrinterJob> printWaitingLabels(WorkspaceGeneration generation = 1) {
    vector<PrinterJob> printed;
    const auto deadline = chrono::steady_clock::now() + chrono::seconds(10);
    for (printer.startNext(generation); printer.running(); printer.startNext(generation)) {
      optional<PrinterJobResult> finished;
      while (!(finished = printer.takeFinished())) {
        assert(chrono::steady_clock::now() < deadline);
        this_thread::sleep_for(chrono::milliseconds(1));
      }
      printed.push_back(finished->job);
    }
    return printed;
  }

  InventatoryDataPaths paths;
  string code;
  PrinterJobs printer{[](const PrinterJob&) { return PrinterJobResult{}; }};
  ScanFirmwareCourier firmware;
  ScannerLink link{printer, firmware};
};

void testScannerLinkTakesScansAndContacts() {
  LinkFixture fixture("scanner-link-scans");
  auto& link = fixture.link;
  DeviceSyncResponse response;
  string error;

  auto request = fixture.contact("first");
  request.queueDepth = 3;
  request.events = {{"scan-1", "inventory.receive", fixture.code, 1, ""},
                    {"scan-2", "inventory.receive", fixture.code, 1, ""}};
  link.inboxHint().store(false);
  // The hint comes after the scan is stored. Before that the main loop would look, find nothing and
  // clear it.
  static atomic<bool>* hint = nullptr;
  static bool hintBeforeCommit = false;
  hint = &link.inboxHint();
  const auto exec = sqliteApi().exec;
  sqliteApi().exec = [](sqlite3* db, const char* sql, int (*callback)(void*, int, char**, char**), void* argument,
                        char** message) {
    if (string(sql) == "COMMIT") hintBeforeCommit = hintBeforeCommit || hint->load();
    return sqlite3_exec(db, sql, callback, argument, message);
  };
  const bool stored = link.handleSync(request, response, error);
  sqliteApi().exec = exec;
  assert(stored);
  assert(!hintBeforeCommit);
  assert(response.acceptedEventIds == vector<string>{"scan-1", "scan-2"});
  assert(loadPendingDeviceSyncEvents(fixture.paths.inventory, 8).size() == 2);  // stored before the reply
  assert(link.inboxHint().load());
  assert(link.takeScansArrived());
  assert(!link.takeScansArrived());
  assert(response.hasQuickLabels);
  assert(response.quickLabelRevision == 4);
  assert(response.quickLabelPresets.size() == 2);
  assert(!response.hasLookupResult);
  assert(!response.hasQuickLabelPrintResult);
  assert(!response.firmwareOffer);

  // The accepted scans no longer count as waiting on the scanner.
  auto contacts = link.takeContacts();
  assert(contacts.size() == 1);
  assert(contacts[0].workspaceGeneration == 1);
  assert(contacts[0].report.deviceId == "r1");
  assert(contacts[0].report.pendingEventCount == 1);
  assert(contacts[0].report.rssi == -60);
  assert(link.takeContacts().empty());

  // The scans cannot be stored: nothing is accepted, and the scanner keeps them.
  request = fixture.contact("second");
  request.queueDepth = 1;
  request.events = {{"scan-3", "inventory.receive", fixture.code, 1, ""}};
  response = {};
  sqliteApi().exec = [](sqlite3* db, const char* sql, int (*callback)(void*, int, char**, char**), void* argument,
                        char** message) {
    return string(sql) == "COMMIT" ? SQLITE_IOERR : sqlite3_exec(db, sql, callback, argument, message);
  };
  const bool accepted = link.handleSync(request, response, error);
  sqliteApi().exec = exec;
  assert(!accepted);
  assert(!error.empty());
  assert(!link.takeScansArrived());
  contacts = link.takeContacts();
  assert(contacts.size() == 1);
  assert(contacts[0].report.pendingEventCount == 1);

  // A lookup is answered from the database. A contact is marked with the folder it was meant for.
  fixture.open(2);
  request = fixture.contact("third");
  request.hasLookup = true;
  request.lookup = {"lookup-1", fixture.code};
  response = {};
  assert(link.handleSync(request, response, error));
  assert(response.hasLookupResult);
  contacts = link.takeContacts();
  assert(contacts.size() == 1);
  assert(contacts[0].workspaceGeneration == 2);

  // The main loop is busy: the oldest contacts go, the newest one is kept.
  for (int index = 0; index < 300; ++index) {
    request = fixture.contact("idle");
    request.queueDepth = index;
    assert(link.handleSync(request, response, error));
  }
  contacts = link.takeContacts();
  assert(contacts.size() == 256);
  assert(contacts.front().report.pendingEventCount == 44);
  assert(contacts.back().report.pendingEventCount == 299);
  assert(link.handleSync(fixture.contact("last"), response, error));
  link.dropContacts();
  assert(link.takeContacts().empty());

  // A newer firmware package is announced, an older one is not.
  ScanFirmwarePackage package;
  package.version = "0.3.0";
  fixture.firmware.setPackage(package);
  assert(link.handleSync(fixture.contact("update"), response, error));
  assert(response.firmwareOffer);
  package.version = "0.2.0";
  fixture.firmware.setPackage(package);
  assert(link.handleSync(fixture.contact("no-update"), response, error));
  assert(!response.firmwareOffer);
  link.dropContacts();

  link.openWorkspace(nullptr);
  assert(!link.handleSync(fixture.contact("closed"), response, error));
  assert(link.takeContacts().empty());
}

// One request prints one label, however often the scanner asks.
void testScannerLinkPrintsAQuickLabelOnce() {
  LinkFixture fixture("scanner-link-labels");
  auto& link = fixture.link;
  assert(fixture.print("stale", 1, 3).code == "stale_presets");
  assert(fixture.print("missing", 3).code == "missing_preset");
  assert(fixture.print("zero", 0).code == "missing_preset");

  // The scanner asks again until it hears the end. One label comes out.
  assert(fixture.print("a", 2).status == "pending");
  assert(fixture.print("a", 2).status == "pending");
  const auto first = fixture.printWaitingLabels();
  assert(first.size() == 1);
  assert(first[0].text == "GND");
  assert(first[0].printerName == "Zebra");
  assert(first[0].quickLabel);
  link.quickLabelEnded(*first[0].quickLabel, true, {});
  assert(fixture.print("a", 2).status == "completed");
  assert(fixture.printWaitingLabels().empty());

  // The same id for another label is a new request. The late result of the first one is ignored.
  assert(fixture.print("a", 1).status == "pending");
  link.quickLabelEnded(*first[0].quickLabel, true, {});
  assert(fixture.print("a", 1).status == "pending");
  const auto second = fixture.printWaitingLabels();
  assert(second.size() == 1);
  assert(second[0].text == "3V3");
  link.quickLabelEnded(*second[0].quickLabel, false, "Out of paper");
  const auto failed = fixture.print("a", 1);
  assert(failed.status == "failed");
  assert(failed.code == "printer_failed");
  assert(failed.message == "Out of paper");
  assert(fixture.printWaitingLabels().empty());
  // Another scanner with the same id is another request too.
  assert(fixture.print("a", 1, 4, "r2").status == "pending");
  assert(fixture.printWaitingLabels().size() == 1);

  // A folder change stops the printer: the label being printed and the one that waits both end. A
  // label that is done stays done.
  assert(fixture.print("done", 1).status == "pending");
  link.quickLabelEnded(*fixture.printWaitingLabels().at(0).quickLabel, true, {});
  assert(fixture.print("printing", 1).status == "pending");
  assert(fixture.print("waiting", 1).status == "pending");
  fixture.printer.stop();
  link.printingStopped("printing");
  assert(fixture.print("printing", 1).code == "cancelled");
  assert(fixture.print("waiting", 1).code == "workspace_changed");
  assert(fixture.print("done", 1).status == "completed");
  assert(fixture.printWaitingLabels().empty());

  // The next folder has other labels under the same numbers. The scanner did not hear the end of its
  // last requests and asks again: it hears it now, and nothing prints.
  fixture.open(2);
  link.setQuickLabels({"5V", "GND"}, 4);
  assert(fixture.print("done", 1).status == "completed");
  assert(fixture.print("waiting", 1).code == "workspace_changed");
  assert(fixture.printWaitingLabels(2).empty());
  // A new press prints there.
  assert(fixture.print("next", 1).status == "pending");
  const auto next = fixture.printWaitingLabels(2);
  assert(next.size() == 1);
  assert(next[0].text == "5V");
  link.quickLabelEnded(*next[0].quickLabel, true, {});
  link.setQuickLabels({"3V3", "GND"}, 4);

  // The last 64 results are kept. One that is still pending is never the one to go.
  assert(fixture.print("slow", 1).status == "pending");
  assert(fixture.print("oldest", 1, 3).status == "failed");
  for (int index = 0; index < 63; ++index) fixture.print("stale-" + to_string(index), 1, 3);
  link.setQuickLabels({"3V3", "GND"}, 3);
  assert(fixture.print("stale-0", 1, 3).code == "stale_presets");  // still the answer from before
  assert(fixture.print("slow", 1).status == "pending");
  assert(fixture.printWaitingLabels(2).size() == 1);
  assert(fixture.print("oldest", 1, 3).status == "pending");  // forgotten, so a new request
  link.setQuickLabels({"3V3", "GND"}, 4);
  fixture.printWaitingLabels(2);

  link.setPrinter(" ");
  assert(fixture.print("c", 1).code == "printer_unconfigured");
  link.setPrinter("Zebra");
  while (fixture.printer.add({})) {}
  assert(fixture.print("d", 1).code == "printer_queue_full");
  assert(fixture.print("d", 1).code == "printer_queue_full");
}

// What the main loop does while contacts arrive. Run it with ThreadSanitizer after a change to the
// link: this test only fails by itself if an answer is wrong or something hangs.
void testScannerLinkFromTwoSides() {
  LinkFixture fixture("scanner-link-threads");
  auto& link = fixture.link;
  atomic<bool> stop{false};
  vector<thread> server;
  for (int worker = 0; worker < 3; ++worker) {
    server.emplace_back([&, worker] {
      for (int index = 0; !stop; ++index) {
        const auto id = to_string(worker) + "-" + to_string(index);
        const auto result = fixture.print(id, 1 + index % 2, 4);
        assert(result.requestId == id);
      }
    });
  }
  for (int round = 0; round < 60; ++round) {
    link.setQuickLabels({"3V3", "GND", to_string(round)}, 4);
    link.setPrinter("Zebra " + to_string(round));
    link.takeContacts();
    link.takeScansArrived();
    fixture.printer.startNext(1);
    if (const auto finished = fixture.printer.takeFinished()) {
      if (finished->job.quickLabel) link.quickLabelEnded(*finished->job.quickLabel, true, {});
    }
    if (round % 20 == 19) {
      fixture.printer.stop();
      link.printingStopped({});
      fixture.open(1);
    }
    this_thread::sleep_for(chrono::milliseconds(1));
  }
  stop = true;
  for (auto& worker : server) worker.join();
}

}  // namespace

void inventatory_test::registerScannerLinkTests(TestList& tests) {
  tests.add("scanner", "ScannerLinkTakesScansAndContacts", testScannerLinkTakesScansAndContacts);
  tests.add("scanner", "ScannerLinkPrintsAQuickLabelOnce", testScannerLinkPrintsAQuickLabelOnce);
  tests.add("scanner", "ScannerLinkFromTwoSides", testScannerLinkFromTwoSides);
}
