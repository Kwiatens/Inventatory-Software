// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What App does with scans, the pairing token and labels.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/StandIns.h"
#include "support/DatabaseCheck.h"
#include "support/DiskFaults.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/common/AppActionSupport.h"
#include "app/settings/AppSettings.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "label_printer/core/LabelPrinter.h"
#include "platform/security/CredentialStore.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <thread>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// A printer that is already chosen for this inventory.
void choosePrinter(const AppFolder& folder) {
  LabelPrinterService service;
  service.setConfiguredPrinter(kTestPrinterName);
  assert(service.saveConfig(folder.data() / "printer.conf"));
}

DeviceSyncEventRecord onlyScan(const AppFolder& folder) {
  const auto records = loadDeviceSyncEventRecords(folder.database());
  assert(records.size() == 1);
  return records.front();
}

// Scans

void testAScanAndTheUserBothCount() {
  AppFolder folder("scan");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  folder.scan("led", 3);
  assert(app.waitUntil([&] { return folder.count("led") == 8; }));
  app.take(1);
  assert(folder.count("led") == 7);
  assert(onlyScan(folder).state == "completed");
  databaseSummary(folder.database());
}

void testAScanWaitsForAnUnsavedChange() {
  AppFolder folder("scan-waits");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull, 1, DiskFaults::Then::Works);
    app.setCount(20);
    assert(faults.happened());
  }
  folder.scan("led", 3);
  app.tick();
  assert(folder.count("led") == 5);
  app.press("R");
  assert(app.waitUntil([&] { return folder.count("led") == 23; }));
}

InventatoryScanConfig scannerConfig(const AppFolder& folder) {
  InventatoryScanConfig stored;
  assert(loadInventatoryScanConfig(folder.data() / "inventatory_scanner.conf", stored));
  return stored;
}

// Sets up the scanner nearby and waits until the app says this about the result.
void pairNearbyScanner(AppDriver& app, const string& result) {
  bluetooth().nearby = {{0x123456789abcU, "Inventatory Scanner R1", -40}};
  app.openSetting("scanner");
  app.press(KeyType::Enter);
  app.press("Home Wi-Fi");
  app.press(KeyType::Enter);
  app.press("a password");
  app.press(KeyType::Enter);
  app.press("123456");
  app.press(KeyType::Enter, 3);  // the code, the scanner in the list, send
  assert(app.waitUntil([&] { return app.shows(result); }));
  assert(bluetooth().received.pairingCode == "123456");
}

// The scanner may still hold scans it made for another inventory: the user decides about them.
void testAScanAfterPairingIsHeld() {
  AppFolder folder("scan-held");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  keyring().secrets.clear();
  AppDriver app(folder);
  pairNearbyScanner(app, "The scanner is joining your Wi-Fi");
  assert(scannerConfig(folder).setupComplete);
  assert(keyring().secrets.size() == 1);
  assert(keyring().secrets.begin()->second == bluetooth().received.deviceToken);
  folder.scan("led", 3);
  app.tick();
  assert(folder.count("led") == 5);
  assert(deviceSyncEventHeld(onlyScan(folder)));
}

// Without a scanner there is no token to keep, so a keyring that refuses everything stays out of the way.
void testWithoutAScannerNothingGoesIntoTheKeyring() {
  AppFolder folder("no-scanner");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  keyring().secrets.clear();
  AppDriver app(folder);
  app.tick();
  assert(keyring().secrets.empty());
  assert(!app.shows("pairing token"));
}

// Many computers have no keyring at all. Somebody without a scanner does not need to know.
void testWithoutAScannerTheKeyringIsNotMentioned() {
  AppFolder folder("no-scanner-no-keyring");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  keyring().secrets.clear();
  keyring().locked = true;
  AppDriver app(folder);
  assert(!app.shows("keyring"));
  app.press("5");
  assert(!app.shows("keyring"));
}

// The scanner has the token, the computer could not store it. R finishes the pairing.
void testAPairingThatCouldNotBeStoredIsFinishedLater() {
  AppFolder folder("pairing-not-stored");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  keyring().secrets.clear();
  AppDriver app(folder);
  keyring().locked = true;
  pairNearbyScanner(app, "this computer couldn't save it");
  assert(!scannerConfig(folder).setupComplete);
  app.press("R");
  assert(!scannerConfig(folder).setupComplete);
  keyring().locked = false;
  app.press("R");
  assert(scannerConfig(folder).setupComplete);
  assert(keyring().secrets.begin()->second == bluetooth().received.deviceToken);
  folder.scan("led", 3);
  app.tick();
  assert(deviceSyncEventHeld(onlyScan(folder)));
}

// A save that failed is tried again by the app itself. The keyring would ask for its password each time,
// and the app would wait for the answer.
void testTheAppDoesNotAskForThePasswordByItself() {
  AppFolder folder("retry-without-keyring");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  keyring().locked = true;
  pairNearbyScanner(app, "this computer couldn't save it");
  const int refused = keyring().refusedWrites;
  app.press(KeyType::Escape);
  app.press("1");
  {
    // The first write, not the new file before it: only then does SQLite say that the disk is full.
    const DiskFaults faults(DiskFaults::Kind::DiskFull, 2, DiskFaults::Then::Works);
    app.setCount(6);
    assert(faults.firstFailure().rfind("write", 0) == 0);
  }
  assert(folder.count("led") == 5);
  assert(app.waitUntil([&] { return folder.count("led") == 6; }));
  assert(keyring().refusedWrites == refused);
  app.press("R");
  assert(keyring().refusedWrites > refused);
}

// The computer could not store the token, and then the user opens another inventory. The token belongs to
// the first one.
void testAPairingThatIsNotStoredStaysWithItsInventory() {
  for (const bool unlockedAgain : {false, true}) {
    AppFolder folder(string("pairing-switch-") + (unlockedAgain ? "stored" : "dropped"));
    folder.save({mergeTestItem("led", "Red LED", 5)});
    const auto other = folder.root() / "other";
    filesystem::create_directories(other);
    assert(folder.load().save(other / "inventory.db"));
    keyring().secrets.clear();
    AppDriver app(folder);
    keyring().locked = true;
    pairNearbyScanner(app, "this computer couldn't save it");
    keyring().locked = !unlockedAgain;
    app.press(KeyType::Escape);
    desktop().pick = other;
    app.openSetting("folder");
    app.press("y");
    AppSettings settings;
    assert(loadAppSettings(appSettingsPath(), settings));
    assert(settings.dataDirectory == other);
    keyring().locked = false;
    app.press("R");
    assert(keyring().secrets.size() == (unlockedAgain ? 1 : 0));
    assert(scannerConfig(folder).setupComplete == unlockedAgain);
    if (unlockedAgain) {
      assert(CredentialStore::readForWorkspace(folder.data(), app_actions::kInventatoryScanTokenCredential) ==
             bluetooth().received.deviceToken);
    }
    app.press("1q");
    assert(app.closing());  // Nothing of the first inventory waits in the second one.
    assert(app.quit());
  }
}

// The user cancels the question for the password of the keyring. Pairing again would replace a pairing
// that still works, so the app must not send them there.
void testALockedKeyringIsNotAMissingPairing() {
  AppFolder folder("token-locked");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  InventatoryScanConfig config;
  config.setupComplete = true;
  config.deviceId = "device-a";
  assert(saveInventatoryScanConfig(folder.data() / "inventatory_scanner.conf", config));
  keyring().locked = true;
  AppDriver app(folder);
  assert(app.shows("keyring is locked"));
  app.openSetting("scanner");
  assert(app.shows("Keyring locked"));
  assert(!app.shows("Setting up the scanner"));
  assert(scannerConfig(folder).setupComplete);
  assert(scannerConfig(folder).deviceId == "device-a");
}

// The same when another setting starts the service for the scanner again.
void testALockedKeyringIsNamedAfterAChange() {
  AppFolder folder("token-locked-port");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  InventatoryScanConfig config;
  config.setupComplete = true;
  config.deviceId = "device-a";
  assert(saveInventatoryScanConfig(folder.data() / "inventatory_scanner.conf", config));
  keyring().locked = true;
  AppDriver app(folder);
  app.openSetting("port");
  for (int digit = 0; digit < 5; ++digit) app.press(KeyType::Backspace);
  app.press("8091");
  app.press(KeyType::Enter);
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  assert(settings.deviceServicePort == 8091);
  assert(app.shows("keyring is locked"));
  assert(!app.shows("after you pair it"));
}

void testTheScannerServiceNeedsAStoredToken() {
  AppFolder folder("token-not-stored");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  InventatoryScanConfig config;
  config.setupComplete = true;
  config.deviceId = "device-a";
  assert(saveInventatoryScanConfig(folder.data() / "inventatory_scanner.conf", config));
  AppDriver app(folder);
  app.openSetting("scanner");
  keyring().locked = true;
  app.click("New token");  // which cannot be stored
  app.press("y");
  assert(app.shows("The scanner can't connect until its token is saved"));
}

// The scanner has reported once more, and the app has not looked at it yet.
void testAForgottenScannerIsNotPairedByItsLastReport() {
  AppFolder folder("forget-scanner");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.scannerReports(0);
  app.tick();
  assert(scannerConfig(folder).deviceId == "device-a");
  app.openSetting("scanner");
  app.click("Forget it");
  app.scannerReports(0);
  app.press("y");
  app.tick();
  assert(scannerConfig(folder).deviceId.empty());
  assert(!scannerConfig(folder).setupComplete);
}

// Labels

void testTheLabelOfARackSlotIsForThePartInIt() {
  AppFolder folder("label-rack");
  folder.save({mergeTestItem("a", "First fuse", 5), mergeTestItem("b", "Second fuse", 5)});
  choosePrinter(folder);
  const auto store = folder.load();
  assert(!store.findById("b")->rackSlot.empty());
  AppDriver app(folder);
  app.press("2");
  app.press(KeyType::Down);  // The slot of the second fuse. On the Stock page the first is selected.
  app.press("p");
  assert(app.waitUntil([] { return !printedLabels().empty(); }));
  assert(printedLabels().front().find(store.findById("b")->machineCode) != string::npos);
}

// Store credentials

// The settings file cannot be written, so the new keys must not stay in the keyring without it.
void testAFailedSettingsSavePutsTheOldKeysBack() {
  AppFolder folder("credentials-back");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  auto& secrets = keyring().secrets;
  secrets["digikey-client-secret"] = "old-digikey";
  secrets["tme-app-token"] = "old-tme-token";
  secrets["tme-app-secret"] = "old-tme-secret";
  secrets["mouser-api-key"] = "old-mouser";
  const auto before = secrets;
  AppDriver app(folder);
  filesystem::remove(appSettingsPath());
  filesystem::create_directories(appSettingsPath() / "in-the-way");
  const auto setUp = [&](const string& store, const vector<string>& fields) {
    app.openSetting(store);
    if (app.shows("Change the keys")) app.click("Change the keys");
    app.press(KeyType::Enter);  // "I have it"
    for (const auto& field : fields) {
      app.press(field);
      app.press(KeyType::Enter);
    }
    app.press(KeyType::Enter);
    assert(app.shows("couldn't be saved"));
    app.press(KeyType::Escape);
  };
  setUp("digikey", {"my-id", "new-digikey", "my-account"});
  setUp("tme", {"new-tme-token", "new-tme-secret"});
  setUp("mouser", {"new-mouser"});
  assert(secrets == before);
}

// The bag of a part that is not in stock. Its label is printed when DigiKey has told what it is, and by
// then the user has another part selected.
void testTheLabelOfAScannedBagIsForThatPart() {
  AppFolder folder("label-bag");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  choosePrinter(folder);
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.autoPrintScannedLabels = true;
  settings.digiKeyClientId = "my-id";
  assert(saveAppSettings(appSettingsPath(), settings));
  keyring().secrets["digikey-client-secret"] = "my-secret";
  web().answer = [](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return R"({"access_token":"token","expires_in":600})";
    return R"({"Product":{"Description":{"ProductDescription":"FUSE 1A 0603"},"Manufacturer":{"Name":"Maker"},
               "ManufacturerProductNumber":"FUSE-1A","ProductVariations":[]}})";
  };
  AppDriver app(folder);
  // The printer does one job at a time, and the app asks for its state when it starts.
  assert(app.waitUntil([&] {
    if (printedLabels().empty()) app.press("p");
    return app.shows("Printed label for");
  }));
  const auto before = printedLabels().size();
  folder.scanBag("FUSE-1A-ND", "FUSE-1A", 50);
  assert(app.waitUntil([&] { return printedLabels().size() > before; }));
  const auto store = folder.load();
  assert(store.items().size() == 2);
  const auto& scanned = store.items()[0].id == "led" ? store.items()[1] : store.items()[0];
  assert(scanned.quantity == 50);
  assert(printedLabels().size() == before + 1);
  assert(printedLabels().back().find(scanned.machineCode) != string::npos);
}

// The three stores are set up but turned off. A bag of each of them still becomes a part.
void testABagOfAStoreThatIsOffIsNotLookedUp() {
  AppFolder folder("store-off");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  folder.setUpStores(false);
  AppDriver app(folder);
  const string gs(1, '\x1d');
  const string rs(1, '\x1e');
  folder.scanBag("FUSE-1A-ND", "FUSE-1A", 50);
  folder.scanCode("inventory.receive", "PN:ZL262-40SG MPN:DS1023", 5);
  folder.scanCode("inventory.receive",
                  "[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P74279226101" + gs + "Q3" + gs +
                      "11K088863023" + gs + "4LTW" + gs + "1VWurth" + rs + "\x04",
                  3);
  assert(app.waitUntil([&] { return folder.load().items().size() == 4; }));
  for (int tick = 0; tick < 50; ++tick) app.tick();
  assert(webRequests() == 0);
}

constexpr const char* kMouserResistor = R"({"Errors":[],"SearchResults":{"NumberOfResult":1,"Parts":[{
    "Description":"Thick Film Resistors - SMD Secret sales text 10K OHM 1% 0603","Category":"Thick Film Resistors - SMD",
    "Manufacturer":"Wurth","ManufacturerPartNumber":"74279226101","Min":"1","Mult":"1","MouserPartNumber":"710-74279226101",
    "PriceBreaks":[{"Quantity":1,"Price":"$7.7391","Currency":"USD"}],"AvailabilityInStock":"987654321",
    "ProductDetailUrl":"https://www.mouser.com/ProductDetail/710-74279226101"}]}})";

string wurthBagFromMouser() {
  const string gs(1, '\x1d');
  const string rs(1, '\x1e');
  return "[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P74279226101" + gs + "Q3" + gs + "11K088863023" +
         gs + "4LTW" + gs + "1VWurth" + rs + "\x04";
}

// Everything in the inventory folder, as bytes.
string filesOf(const AppFolder& folder) {
  string bytes;
  for (const auto& entry : filesystem::recursive_directory_iterator(folder.data())) {
    if (!entry.is_regular_file()) continue;
    ifstream file(entry.path(), ios::binary);
    bytes.append(istreambuf_iterator<char>(file), {});
  }
  return bytes;
}

// The price is for looking at now. On disk are the specs, the numbers and the link.
void testMousersPriceAndTextAreNotSaved() {
  AppFolder folder("mouser-saved");
  folder.save({});
  folder.setUpStores(true);
  web().answer = [](const string&, const string&) -> string { return kMouserResistor; };
  {
    AppDriver app(folder);
    folder.scanCode("inventory.receive", wurthBagFromMouser(), 3);
    assert(app.waitUntil([&] { return app.shows("10k"); }));
    app.press(KeyType::Enter);
    app.press(KeyType::Right);  // Buy
    assert(app.shows("7.7391 USD"));
    assert(app.quit());
  }
  const auto bytes = filesOf(folder);
  assert(bytes.find("710-74279226101") != string::npos);
  // Long numbers: a short one can be in a random id by chance.
  for (const char* secret : {"Secret sales text", "7.7391", "7739100", "987654321"}) {
    setTestNote(secret);
    assert(bytes.find(secret) == string::npos);
  }
  AppDriver app(folder);
  assert(app.shows("10k"));
  app.press(KeyType::Enter);
  app.press(KeyType::Right);
  assert(app.shows("Mouser"));
  assert(!app.shows("7.7391 USD"));
  // The value is known without the text.
  app.press("/10k");
  assert(app.shows("1 part"));
}

// The request is on its way when the user turns the store off. What comes back is not wanted any more.
void testAnAnswerAfterTheStoreIsOffIsDropped() {
  for (const bool mouser : {true, false}) {
    setTestNote(mouser ? "mouser" : "digikey");
    AppFolder folder(mouser ? "late-mouser" : "late-digikey");
    folder.save({});
    folder.setUpStores(true);
    const auto released = make_shared<atomic<bool>>(false);
    const auto asked = make_shared<atomic<bool>>(false);
    web().answer = [=](const string& url, const string&) -> string {
      if (url.find("/token") != string::npos) return R"({"access_token":"token","expires_in":600})";
      asked->store(true);
      while (!released->load()) this_thread::sleep_for(chrono::milliseconds(1));
      if (mouser) return kMouserResistor;
      return R"({"Product":{"Description":{"ProductDescription":"FUSE 1A 0603"},"Manufacturer":{"Name":"Maker"},
                 "ManufacturerProductNumber":"FUSE-1A","ProductVariations":[]}})";
    };
    AppDriver app(folder);
    folder.scanCode("inventory.receive", mouser ? wurthBagFromMouser() : digiKeyBagCode("FUSE-1A-ND", "FUSE-1A"), 3);
    assert(app.waitUntil([&] { return asked->load(); }));
    app.openSetting(mouser ? "mouser" : "digikey");
    app.click("Turn it off");
    released->store(true);
    for (int tick = 0; tick < 200; ++tick) {
      app.tick();
      this_thread::sleep_for(chrono::milliseconds(1));
    }
    const auto store = folder.load();
    assert(store.items().size() == 1);
    assert(store.items().front().quantity == 3);
    assert(store.items().front().partName.rfind("Scanned", 0) == 0);
    assert(store.items().front().parameters.empty());
  }
}

// Three bags wait for the answers of a store, and their labels too. The user turns the store off during the
// first answer.
string mouserBagCode(const string& number) {
  const string gs(1, '\x1d');
  const string rs(1, '\x1e');
  return "[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P" + number + gs + "Q3" + gs + "11K088863023" + gs +
         "4LTW" + gs + "1VWurth" + rs + "\x04";
}

struct WaitingStore {
  const char* name;
  bool AppSettings::* enabled;
  vector<string> bags;
  const char* first;  // names the first bag in a request
};

void testAStoreTurnedOffGetsNoMoreRequests() {
  const WaitingStore stores[] = {
      {"digikey",
       &AppSettings::digiKeyEnabled,
       {digiKeyBagCode("A-1-ND", "A-1-ND"), digiKeyBagCode("B-1-ND", "B-1-ND"), digiKeyBagCode("C-1-ND", "C-1-ND")},
       "A-1"},
      {"tme", &AppSettings::tmeEnabled, {"PN:A-1 MPN:MA1", "PN:B-1 MPN:MB1", "PN:C-1 MPN:MC1"}, "A-1"},
      {"mouser",
       &AppSettings::mouserEnabled,
       {mouserBagCode("74279226101"), mouserBagCode("74279226102"), mouserBagCode("74279226103")},
       "74279226101"},
  };
  for (const auto& store : stores) {
    setTestNote(store.name);
    AppFolder folder(string("store-turned-off-") + store.name);
    folder.save({mergeTestItem("led", "Red LED", 5)});
    folder.setUpStores(true);
    AppSettings settings;
    assert(loadAppSettings(appSettingsPath(), settings));
    settings.autoPrintScannedLabels = true;
    assert(saveAppSettings(appSettingsPath(), settings));
    // An answer may still be asked for after the test has ended, so it owns what it uses.
    const auto released = make_shared<atomic<bool>>(false);
    const auto first = make_shared<atomic<int>>(0);
    const auto later = make_shared<atomic<int>>(0);
    web().answer = [released, first, later, name = string(store.first)](const string& url,
                                                                        const string& body) -> string {
      if (url.find("/token") != string::npos) return R"({"access_token":"token","expires_in":600})";
      ((url + body).find(name) != string::npos ? first : later)->fetch_add(1);
      while (!released->load()) this_thread::sleep_for(chrono::milliseconds(1));
      return {};
    };
    AppDriver app(folder);
    for (const auto& bag : store.bags) folder.scanCode("inventory.receive", bag, 10);
    assert(app.waitUntil([&] { return folder.load().items().size() == 4 && first->load() == 1; }));
    app.openSetting(store.name);
    app.click("Turn it off");
    assert(loadAppSettings(appSettingsPath(), settings));
    assert(!(settings.*store.enabled));
    const auto skippedLabels = [&] {
      vector<ActivityEntry> entries;
      assert(loadActivities(folder.data() / "activity.tsv", entries));
      return count_if(entries.begin(), entries.end(), [](const ActivityEntry& entry) {
        return entry.message.find("No label printed") != string::npos;
      });
    };
    assert(skippedLabels() == 2);
    released->store(true);
    for (int tick = 0; tick < 200; ++tick) {
      app.tick();
      this_thread::sleep_for(chrono::milliseconds(1));
    }
    assert(later->load() == 0);
  }
  setTestNote("");
}

// The keyring locks itself while the app is open, and the user does not give the password. Three bags are one question.
void testBagsAskALockedKeyringOnce() {
  const vector<vector<string>> stores = {
      {digiKeyBagCode("A-1-ND", "A-1-ND"), digiKeyBagCode("B-1-ND", "B-1-ND"), digiKeyBagCode("C-1-ND", "C-1-ND")},
      {"PN:A-1 MPN:MA1", "PN:B-1 MPN:MB1", "PN:C-1 MPN:MC1"},
      {mouserBagCode("74279226101"), mouserBagCode("74279226102"), mouserBagCode("74279226103")},
  };
  for (const auto& bags : stores) {
    setTestNote(bags.front());
    AppFolder folder("bags-locked-keyring-" + to_string(&bags - stores.data()));
    folder.save({mergeTestItem("led", "Red LED", 5)});
    folder.setUpStores(true);
    AppDriver app(folder);
    keyring().locked = true;
    keyring().questions = 0;
    for (const auto& bag : bags) folder.scanCode("inventory.receive", bag, 10);
    assert(app.waitUntil([&] { return folder.load().items().size() == 4 && app.shows("the keyring is locked"); }));
    for (int tick = 0; tick < 100; ++tick) {
      app.tick();
      this_thread::sleep_for(chrono::milliseconds(1));
    }
    assert(keyring().questions == 1);
    keyring().locked = false;
  }
  setTestNote("");
}

// The user never set up TME. A locked keyring is not the reason then.
void testABagOfAStoreWithoutKeysDoesNotBlameTheKeyring() {
  AppFolder folder("bag-no-keys");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.tmeEnabled = true;
  assert(saveAppSettings(appSettingsPath(), settings));
  keyring().locked = true;
  AppDriver app(folder);
  folder.scanCode("inventory.receive", "PN:A-1 MPN:MA1", 10);
  assert(app.waitUntil([&] { return folder.load().items().size() == 2; }));
  assert(app.shows("TME wasn't asked because it isn't connected"));
}

// Scans from before a new token or a restore. The user decides about each of them.
vector<string> heldScans(const AppFolder& folder) {
  vector<string> held;
  for (const auto& record : loadDeviceSyncEventRecords(folder.database())) {
    if (deviceSyncEventHeld(record)) held.push_back(record.event.eventId);
  }
  sort(held.begin(), held.end());
  return held;
}

// Three parts at 5 pieces each, and an older scan of +1 for every one of them: scan-1, scan-2, scan-3.
struct HeldScansCase {
  explicit HeldScansCase(const string& name) : folder(name) {
    folder.save({mergeTestItem("a", "A part", 5), mergeTestItem("b", "B part", 5), mergeTestItem("c", "C part", 5)});
    assert(holdDeviceScansForReview(folder.database()));
    app.emplace(folder);
    for (const char* part : {"a", "b", "c"}) folder.scan(part, 1);
    app->press("5");
    app->tick();
    assert(heldScans(folder).size() == 3);
  }
  string counts() const {
    string text;
    for (const char* part : {"a", "b", "c"}) text += to_string(*folder.count(part)) + " ";
    return text;
  }
  // Longer than a scan needs to get into the stock.
  void settle() {
    for (int tick = 0; tick < 20; ++tick) app->tick();
  }

  AppFolder folder;
  optional<AppDriver> app;
};

void testAnOlderScanIsAppliedAlone() {
  HeldScansCase scans("held-apply");
  scans.app->openSetting("B part");
  scans.app->click("Count it");
  scans.settle();
  assert(scans.counts() == "5 6 5 ");
  assert(heldScans(scans.folder) == vector<string>({"scan-1", "scan-3"}));
}

// The scan is gone from the list after the first Enter, and the second one may not count all the others.
void testASecondEnterCountsNoOtherScan() {
  HeldScansCase scans("held-enter");
  // Without a search, because a search would hide the other scans.
  scans.app->click("of B part");
  if (!scans.app->shows("Count it")) scans.app->press(KeyType::Enter);
  scans.app->press(KeyType::Enter, 2);
  scans.settle();
  assert(scans.counts() == "5 6 5 ");
  assert(heldScans(scans.folder).size() == 2);
}

void testAnOlderScanIsDroppedAloneAndAsksFirst() {
  HeldScansCase scans("held-drop");
  scans.app->openSetting("B part");
  scans.app->click("Drop it");
  scans.app->press(KeyType::Enter, 2);  // Not a yes.
  assert(heldScans(scans.folder).size() == 3);
  scans.app->press("y");
  assert(heldScans(scans.folder) == vector<string>({"scan-1", "scan-3"}));
  scans.settle();
  assert(scans.counts() == "5 5 5 ");
}

// The first scan leaves the list while the cursor is on the second one.
void testTheCursorStaysOnItsOlderScan() {
  HeldScansCase scans("held-cursor");
  scans.app->openSetting("B part");
  size_t changed = 0;
  assert(decideHeldDeviceScans(scans.folder.database(), HeldScanDecision::Apply, "scan-1", changed));
  assert(scans.app->waitUntil([&] { return scans.counts() == "6 5 5 "; }));
  scans.app->click("Count it");
  scans.settle();
  assert(scans.counts() == "6 6 5 ");
}

// A scan arrives between the question and the answer. The user has not seen it, so they are asked again.
void testDroppingAllOlderScansCoversOnlyWhatWasShown() {
  HeldScansCase scans("held-drop-all");
  scans.app->openSetting("older scans");
  scans.app->click("Drop all");
  scans.folder.scan("a", 1);
  scans.app->press("y");
  assert(heldScans(scans.folder).size() == 4);
  scans.app->press("y");
  assert(heldScans(scans.folder).empty());
}

// The label of this scan belongs to no part, so it failed.
void testFailedScansAreDroppedAfterAYes() {
  AppFolder folder("discard-failed");
  folder.save({mergeTestItem("led", "Red LED", 5), mergeTestItem("gone", "Gone", 5)});
  folder.scan("gone", 1);
  auto store = folder.load();
  store.items().erase(
      find_if(store.items().begin(), store.items().end(), [](const auto& item) { return item.id == "gone"; }));
  assert(store.save(folder.database()));
  const auto failed = [&] {
    const auto records = loadDeviceSyncEventRecords(folder.database());
    return count_if(records.begin(), records.end(), deviceSyncEventFailed);
  };
  AppDriver app(folder);
  assert(app.waitUntil([&] { return failed() == 1; }));
  app.openSetting("couldn't be saved");
  assert(app.shows(", not in your stock"));
  app.click("Drop them");
  assert(failed() == 1);
  app.press("y");
  assert(failed() == 0);

  // Another one fails while the question is open, and nobody has seen that one yet.
  folder.scanCode("inventory.adjust", "unknown-1", 1);
  assert(app.waitUntil([&] { return failed() == 1; }));
  app.click("Drop them");
  folder.scanCode("inventory.adjust", "unknown-2", 1);
  assert(app.waitUntil([&] { return failed() == 2; }));
  app.press("y");
  assert(failed() == 2);
  app.press("y");
  assert(failed() == 0);
}

// Two scans are still on the scanner. They belong to this inventory, so the first yes only says so.
void testScansOnTheScannerWarnBeforeAFolderChange() {
  AppFolder folder("switch-scanner");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = folder.root() / "other";
  filesystem::create_directories(other);
  filesystem::copy_file(folder.database(), other / "inventory.db");
  AppDriver app(folder);
  app.scannerReports(2);
  app.tick();
  desktop().pick = other;
  app.openSetting("folder");
  app.press("y");
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  assert(settings.dataDirectory == folder.data());
  assert(app.shows("2 scans are not in your stock yet"));
}

// The second bag is scanned while the label of the first one is still being printed.
void testTwoScannedBagsGetTwoLabels() {
  AppFolder folder("label-two-bags");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  choosePrinter(folder);
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.autoPrintScannedLabels = true;
  settings.digiKeyClientId = "my-id";
  assert(saveAppSettings(appSettingsPath(), settings));
  keyring().secrets["digikey-client-secret"] = "my-secret";
  web().answer = [](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return R"({"access_token":"token","expires_in":600})";
    const auto number = url.find("FUSE-1A") != string::npos ? string("FUSE-1A") : string("FUSE-2A");
    return R"({"Product":{"Description":{"ProductDescription":")" + number + R"( 0603"},"Manufacturer":{"Name":"Maker"},
               "ManufacturerProductNumber":")" +
           number + R"(","ProductVariations":[]}})";
  };
  AppDriver app(folder);
  // The first job of the app is the state of the printer, and it is still running here.
  folder.scanBag("FUSE-1A-ND", "FUSE-1A", 50);
  folder.scanBag("FUSE-2A-ND", "FUSE-2A", 50);
  assert(app.waitUntil([&] { return printedLabels().size() == 2; }));
  assert(!app.shows("still busy"));
}

}  // namespace

void inventatory_test::registerAppScanTests(TestList& tests) {
  tests.add("app", "AScanAndTheUserBothCount", testAScanAndTheUserBothCount);
  tests.add("app", "AScanWaitsForAnUnsavedChange", testAScanWaitsForAnUnsavedChange);
  tests.add("app", "AScanAfterPairingIsHeld", testAScanAfterPairingIsHeld);
  tests.add("app", "WithoutAScannerNothingGoesIntoTheKeyring", testWithoutAScannerNothingGoesIntoTheKeyring);
  tests.add("app", "WithoutAScannerTheKeyringIsNotMentioned", testWithoutAScannerTheKeyringIsNotMentioned);
  tests.add("app", "APairingThatCouldNotBeStoredIsFinishedLater", testAPairingThatCouldNotBeStoredIsFinishedLater);
  tests.add("app", "TheScannerServiceNeedsAStoredToken", testTheScannerServiceNeedsAStoredToken);
  tests.add("app", "AForgottenScannerIsNotPairedByItsLastReport", testAForgottenScannerIsNotPairedByItsLastReport);
  tests.add("app", "TheLabelOfARackSlotIsForThePartInIt", testTheLabelOfARackSlotIsForThePartInIt);
  tests.add("app", "AFailedSettingsSavePutsTheOldKeysBack", testAFailedSettingsSavePutsTheOldKeysBack);
  tests.add("app", "TheLabelOfAScannedBagIsForThatPart", testTheLabelOfAScannedBagIsForThatPart);
  tests.add("app", "ABagOfAStoreThatIsOffIsNotLookedUp", testABagOfAStoreThatIsOffIsNotLookedUp);
  tests.add("app", "TheAppDoesNotAskForThePasswordByItself", testTheAppDoesNotAskForThePasswordByItself);
  tests.add("app", "APairingThatIsNotStoredStaysWithItsInventory", testAPairingThatIsNotStoredStaysWithItsInventory);
  tests.add("app", "ALockedKeyringIsNotAMissingPairing", testALockedKeyringIsNotAMissingPairing);
  tests.add("app", "ALockedKeyringIsNamedAfterAChange", testALockedKeyringIsNamedAfterAChange);
  tests.add("app", "ABagOfAStoreWithoutKeysDoesNotBlameTheKeyring", testABagOfAStoreWithoutKeysDoesNotBlameTheKeyring);
  tests.add("app", "BagsAskALockedKeyringOnce", testBagsAskALockedKeyringOnce);
  tests.add("app", "AStoreTurnedOffGetsNoMoreRequests", testAStoreTurnedOffGetsNoMoreRequests);
  tests.add("app", "AnOlderScanIsAppliedAlone", testAnOlderScanIsAppliedAlone);
  tests.add("app", "ASecondEnterCountsNoOtherScan", testASecondEnterCountsNoOtherScan);
  tests.add("app", "AnOlderScanIsDroppedAloneAndAsksFirst", testAnOlderScanIsDroppedAloneAndAsksFirst);
  tests.add("app", "TheCursorStaysOnItsOlderScan", testTheCursorStaysOnItsOlderScan);
  tests.add("app", "DroppingAllOlderScansCoversOnlyWhatWasShown", testDroppingAllOlderScansCoversOnlyWhatWasShown);
  tests.add("app", "FailedScansAreDroppedAfterAYes", testFailedScansAreDroppedAfterAYes);
  tests.add("app", "MousersPriceAndTextAreNotSaved", testMousersPriceAndTextAreNotSaved);
  tests.add("app", "AnAnswerAfterTheStoreIsOffIsDropped", testAnAnswerAfterTheStoreIsOffIsDropped);
  tests.add("app", "ScansOnTheScannerWarnBeforeAFolderChange", testScansOnTheScannerWarnBeforeAFolderChange);
  tests.add("app", "TwoScannedBagsGetTwoLabels", testTwoScannedBagsGetTwoLabels);
}
