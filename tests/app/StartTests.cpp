// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Starting and leaving the app.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/StandIns.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/labels/QuickLabelPrint.h"
#include "app/shell/AppBootstrap.h"
#include "app/workspace/WorkspaceContext.h"
#include "core/scanner/InventatoryScanProtocol.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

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
  QuickLabelPrintCacheIdentity labelIdentity;
  labelIdentity.request = {"request-1", 2, 3};
  labelIdentity.deviceId = "r1-a";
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
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelPayload));
}

void testOnboardingRequired() {
assert(onboardingRequired(false, false, 0));
assert(onboardingRequired(false, true, 0));
assert(!onboardingRequired(false, true, 1));
assert(!onboardingRequired(true, false, 0));
}

void testStartShowsTheInventory() {
  AppFolder folder("start");
  folder.save({mergeTestItem("r1", "Red LED", 5)});
  AppDriver app(folder);
  assert(app.shows("Red LED"));
  assert(app.quit());
  assert(folder.count("r1") == 5);
}

#ifndef _WIN32
// Older versions left these folders open to every user of the computer.
void testTheAppClosesItsOwnFolders() {
  using perms = filesystem::perms;
  AppFolder folder("close-folders");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto access = [](const filesystem::path& path) { return filesystem::status(path).permissions(); };
  // A folder that the user chose keeps the access they gave it.
  filesystem::permissions(folder.data(), perms(0755));
  filesystem::permissions(appSettingsDirectory(), perms(0755));
  { AppDriver app(folder); }
  assert(access(appSettingsDirectory()) == perms::owner_all);
  assert(access(folder.data()) == perms(0755));

  const auto own = documentsInventatoryPath();
  filesystem::create_directories(own.parent_path());
  filesystem::rename(folder.data(), own);
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.dataDirectory = own;
  assert(saveAppSettings(appSettingsPath(), settings));
  AppDriver app(folder);
  assert(app.shows("Red LED"));
  assert(access(own) == perms::owner_all);
}

// The setup says that the app asks GitHub for updates, and it waits for the next start: until then the user
// can turn it off. Not on Windows, where the test would really go online.
void testTheFirstStartStaysOffline() {
  AppFolder folder("first-start");
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.completedOnboardingVersion = 0;
  settings.updateChecksEnabled = true;
  assert(saveAppSettings(appSettingsPath(), settings));
  {
    AppDriver app(folder);
    assert(app.shows("asks GitHub if there is a new version"));
    app.press(KeyType::Escape);  // Ends the setup.
    app.press("6");
    app.press(KeyType::Right, 2);  // Updates
    assert(app.shows("not been checked yet"));
  }
  AppDriver app(folder);
  app.press("6");
  app.press(KeyType::Right, 2);
  assert(app.waitUntil([&] { return app.shows("update check failed"); }));
}

// Without internet the update check fails a moment after the start. The warning about the keyring is the
// only hint why the scanner does not connect.
void testAFailedUpdateCheckHidesNoWarning() {
  AppFolder folder("warning-stays");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.updateChecksEnabled = true;
  assert(saveAppSettings(appSettingsPath(), settings));
  InventatoryScanConfig config;
  config.setupComplete = true;
  config.deviceId = "device-a";
  assert(saveInventatoryScanConfig(folder.data() / "inventatory_scanner.conf", config));
  keyring().locked = true;
  AppDriver app(folder);
  app.press("6");
  app.press(KeyType::Right, 2);  // Updates
  assert(app.waitUntil([&] { return app.shows("update check failed"); }));
  assert(app.shows("keyring is locked"));
}
#endif

// Somebody who does not want to type the password now says no once, not once for every saved key.
void testALockedKeyringAsksOnce() {
  AppFolder folder("asks-once");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  folder.setUpStores(true);
  InventatoryScanConfig config;
  config.setupComplete = true;
  config.deviceId = "device-a";
  assert(saveInventatoryScanConfig(folder.data() / "inventatory_scanner.conf", config));
  keyring().locked = true;
  AppDriver app(folder);
  setTestNote(to_string(keyring().questions) + " questions");
  assert(keyring().questions == 1);
  // Changing the theme has nothing to do with the keys.
  app.press("6");
  app.press(KeyType::Right);  // Appearance
  app.press("ts");
  setTestNote(to_string(keyring().questions) + " questions after saving the settings");
  assert(app.shows("Settings saved"));
  assert(keyring().questions == 1);
  setTestNote("");
}

// The drive with the inventory comes back later. Somebody who said no to the keyring is not asked again for that.
void testAKeyringThatWasRefusedStaysQuiet() {
  AppFolder folder("asks-once-later");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  folder.setUpStores(true);
  InventatoryScanConfig config;
  config.setupComplete = true;
  config.deviceId = "device-a";
  assert(saveInventatoryScanConfig(folder.data() / "inventatory_scanner.conf", config));
  const auto unplugged = folder.root() / "unplugged";
  filesystem::rename(folder.data(), unplugged);
  keyring().locked = true;
  AppDriver app(folder);
  assert(keyring().questions == 1);
  filesystem::rename(unplugged, folder.data());
  assert(app.waitUntil([&] { return app.shows("Red LED"); }));
  app.press("616161");
  setTestNote(to_string(keyring().questions) + " questions");
  assert(keyring().questions == 1);
  setTestNote("");
}

}  // namespace

void inventatory_test::registerStartTests(TestList& tests) {
  tests.add("app", "WorkspaceGenerationAndQuickLabelCache", testWorkspaceGenerationAndQuickLabelCache);
  tests.add("app", "OnboardingRequired", testOnboardingRequired);
#ifndef _WIN32
  tests.add("app", "TheFirstStartStaysOffline", testTheFirstStartStaysOffline);
  tests.add("app", "AFailedUpdateCheckHidesNoWarning", testAFailedUpdateCheckHidesNoWarning);
  tests.add("app", "TheAppClosesItsOwnFolders", testTheAppClosesItsOwnFolders);
#endif
  tests.add("app", "StartShowsTheInventory", testStartShowsTheInventory);
  tests.add("app", "ALockedKeyringAsksOnce", testALockedKeyringAsksOnce);
  tests.add("app", "AKeyringThatWasRefusedStaysQuiet", testAKeyringThatWasRefusedStaysQuiet);
}
