// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The pages: what they change in the stock, and that all of it can be undone.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/ProjectFixtures.h"
#include "app/StandIns.h"
#include "support/DiskFaults.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

string placeOf(const AppFolder& folder, const string& id) {
  const auto store = folder.load();
  return rackLocation(*store.findById(id), store.racks());
}

void testTakesAndUndoes() {
  AppFolder folder("look-take");
  folder.save({resistor("r10", "10k", 41), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.press("/10k");
  app.press(KeyType::Enter);
  app.press("t5");
  assert(app.shows("41 to 36"));
  assert(folder.count("r10") == 41);
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 36);
  assert(folder.count("r22") == 9);
  assert(app.shows("Took 5 of 10k"));
  app.press("u");
  assert(folder.count("r10") == 41);
}

void testNeverTakesMoreThanThereIs() {
  AppFolder folder("look-take-more");
  folder.save({resistor("r10", "10k", 4)});
  AppDriver app(folder);
  app.press("t9");
  assert(app.shows("There are only 4"));
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 4);
  app.press(KeyType::Escape);
  app.press("t4");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 0);
  app.press("t");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 0);
}

// The scanner adds three while the user is typing how many they have counted, or how many they take.
void testKeepsAScanThatComesInBetween() {
  AppFolder folder("look-scan");
  folder.save({resistor("r10", "10k", 5)});
  AppDriver app(folder);
  app.press("a");
  folder.scan("r10", 3);
  assert(app.waitUntil([&] { return folder.count("r10") == 8; }));
  app.press("7");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 10);
  app.press("t");
  folder.scan("r10", 3);
  assert(app.waitUntil([&] { return folder.count("r10") == 13; }));
  app.press("2");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 11);
}

// "u undo" is still on the screen when a scan comes in, and that scan is not what the user wants to undo.
void testUndoAsksWhenSomethingElseCameLast() {
  AppFolder folder("look-undo-scan");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("t5");
  app.press(KeyType::Enter);
  folder.scan("r10", 3);
  assert(app.waitUntil([&] { return folder.count("r10") == 18; }));
  app.press("u");
  assert(folder.count("r10") == 18);
  app.press("u");
  assert(folder.count("r10") == 15);
}

void testMovesAndSwaps() {
  AppFolder folder("look-move");
  folder.save({resistor("r10", "10k", 5), resistor("r22", "22k", 5)});
  AppDriver app(folder);
  const auto first = placeOf(folder, "r10");
  const auto second = placeOf(folder, "r22");
  assert(!first.empty() && !second.empty() && first != second);
  app.press("/10k");
  app.press(KeyType::Enter);
  app.press("m");
  // To the last slot of the rack, which is free.
  app.press(KeyType::Right, 4);
  app.press(KeyType::Down, 4);
  app.press(KeyType::Enter);
  assert(placeOf(folder, "r10") == "R1-E5");
  assert(folder.count("r10") == 5);
  app.press("u");
  assert(placeOf(folder, "r10") == first);

  // The other one is in the slot, so the two change places.
  app.press("m");
  app.press(KeyType::Left, 4);
  app.press(KeyType::Up, 4);
  const auto across = [](const string& place) { return place[place.size() - 2] - 'A'; };
  const auto down = [](const string& place) { return place.back() - '1'; };
  app.press(KeyType::Right, across(second));
  app.press(KeyType::Down, down(second));
  app.press(KeyType::Enter);
  assert(placeOf(folder, "r10") == second);
  assert(placeOf(folder, "r22") == first);
  app.press("u");
  assert(placeOf(folder, "r10") == first);
  assert(placeOf(folder, "r22") == second);
}

void testMoveCanBeCancelled() {
  AppFolder folder("look-move-cancel");
  folder.save({resistor("r10", "10k", 5)});
  AppDriver app(folder);
  const auto before = placeOf(folder, "r10");
  app.press("m");
  app.press(KeyType::Right, 2);
  app.press(KeyType::Escape);
  assert(placeOf(folder, "r10") == before);
  assert(app.shows("Set count"));
}

void testFindsValues() {
  AppFolder folder("look-search");
  auto transistor = mergeTestItem("q1", "TRANS PNP 40V", 9);
  transistor.category = "Transistors";
  transistor.parameters = {{"Current - Collector Cutoff (Max)", "100nA"}};
  // Both words of "22 ohm" are somewhere in here, and "100p" is in "100PPM".
  auto big = capacitor("c470", "0.47 µF", 5);
  big.notes = "0603";
  big.parameters.push_back({"ESR", "220 mOhm"});
  big.parameters.push_back({"Temperature Coefficient", "100PPM"});
  auto resistor = mergeTestItem("r22", "RES 22 OHM 1% 0603", 5);
  resistor.category = "Resistors";
  resistor.parameters = {{"Resistance", "22 Ohms"}};
  folder.save({capacitor("c100", "0.1 µF", 5), big, resistor, transistor});
  AppDriver app(folder);
  app.press("/100n");
  assert(app.shows("1 part"));
  assert(app.shows("Close to it"));
  assert(!app.shows("PNP"));
  app.press(KeyType::Escape);
  app.press("/330n");
  assert(app.shows("You have no 330 nF."));
  assert(app.shows("0.47 µF"));
  app.press(KeyType::Escape);
  for (const auto* typed : {"/22 ohm", "/22 ohm 0603"}) {
    app.press(typed);
    assert(app.shows("1 part"));
    assert(!app.shows("0.47 µF"));
    app.press(KeyType::Escape);
  }
  app.press(KeyType::Escape);
  app.press("/100p");
  assert(app.shows("You have no 100 pF."));
}

void testCollectsAProject() {
  AppFolder folder("look-collect");
  folder.save({resistor("r10", "10k", 20), capacitor("c100", "0.1 µF", 10)});
  Project project;
  project.confirm(folder, "10K", "r10");
  project.confirm(folder, "100nF", "c100");
  project.save(folder);
  AppDriver app(folder);
  app.press("3c");
  assert(app.shows("Collecting for psu"));
  // The page numbers do nothing here, so the walk is not lost.
  app.press("1");
  assert(app.shows("Collecting for psu"));
  for (int stop = 0; stop < 5 && !app.shows("out of your stock?"); ++stop) app.press(KeyType::Enter);
  assert(app.shows("Take these 5 pieces"));
  assert(folder.count("r10") == 20);
  // Enter was the key for every rack before this, so it doesn't answer the question.
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 20);
  app.press("y");
  assert(folder.count("r10") == 17);
  assert(folder.count("c100") == 8);
  app.press("u");
  assert(folder.count("r10") == 20);
  assert(folder.count("c100") == 10);
}

void testCollectingCanEndWithoutTaking() {
  AppFolder folder("look-collect-no");
  folder.save({resistor("r10", "10k", 20)});
  Project project;
  project.confirm(folder, "10K", "r10");
  project.save(folder);
  AppDriver app(folder);
  app.press("3c");
  app.press(KeyType::Enter);
  app.press("x");
  assert(folder.count("r10") == 20);
  app.press("c");
  app.press(KeyType::Enter);
  app.press("-y");
  assert(folder.count("r10") == 18);
}

void testAnswersAProject() {
  AppFolder folder("look-confirm");
  // Two parts fit, so the project asks which one it is.
  folder.save({resistor("r10", "10k", 20), resistor("r11", "10k", 7)});
  Project project;
  project.save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  assert(app.shows("To confirm"));
  assert(app.shows("see another one"));
  assert(app.shows("1 of 2"));
  app.press(KeyType::Right);
  assert(app.shows("2 of 2"));
  app.press(KeyType::Enter);
  assert(!app.shows("To confirm"));
  const auto saved = projectsOnDisk(folder).front();
  assert(saved.overrides.count(lineKey("10K")) == 1);
}

// The board asks for 100nF. The user has one that the app would never offer for it.
void testUsesAPartThatTheUserHas() {
  AppFolder folder("look-have-it");
  folder.save({mergeTestItem("odd", "Odd bag", 30)});
  Project().save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  assert(app.shows("I have this one"));
  app.press("i");
  assert(app.shows("Which of your parts is the 100nF"));
  assert(app.shows("Odd bag"));
  app.press("1");  // text here, not the first page
  assert(app.shows("Which of your parts"));
  app.press(KeyType::Backspace);
  app.press(KeyType::Enter);
  assert(app.shows("is used for 100nF"));
  assert(projectsOnDisk(folder).front().overrides.count(lineKey("100nF")) == 1);
  assert(folder.count("odd") == 30);

  // And back again, in the list of all lines.
  app.action("See every line");
  assert(app.shows("take your answer back"));
  app.press("x");
  assert(projectsOnDisk(folder).front().overrides.count(lineKey("100nF")) == 0);
}

// A no is for the part on screen, and the next one is asked about.
void testANoToOnePartOffersTheNext() {
  AppFolder folder("look-refuse");
  folder.save({resistor("r10", "10k", 20), resistor("r11", "10k", 7)});
  Project project;
  project.save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  app.press("x");
  assert(app.shows("Here's another part that could fit"));
  assert(app.shows("you said no to a similar part"));
  app.press("x");
  assert(app.shows("is a part to buy now"));
  const auto answer = projectsOnDisk(folder).front().overrides.at(lineKey("10K"));
  assert(answer.find("r10") != string::npos && answer.find("r11") != string::npos);
}

void testALineToConfirmNamesTheVoltageWithItsUnit() {
  AppFolder folder("look-confirm-volts");
  auto cap = mergeTestItem("cap", "CAP CER 10UF 25V X5R 0805", 30);
  cap.category = "Capacitors";
  cap.parameters = {{"Capacitance", "10 µF"},
                    {"Voltage - Rated", "25V"},
                    {"Temperature Coefficient", "X5R"},
                    {"Package / Case", "0805"}};
  folder.save({cap});
  Project project;
  project.saved.bomText = "Reference,Value,Footprint,Quantity\nC1,10uF 25V X7R,C_0805_2012Metric,1\n";
  project.save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  assert(app.shows("10 µF 25V 0805"));
  assert(app.shows("The design says part should be X7R and this one is X5R"));
}

// Its reason needs two rows, and the buttons stay below both.
void testALineWithoutAVoltageSaysItAll() {
  AppFolder folder("look-confirm-no-volts");
  auto cap = mergeTestItem("cap", "CAP CER 100NF X7R 0603", 30);
  cap.category = "Capacitors";
  cap.parameters = {{"Capacitance", "0.1 µF"}, {"Package / Case", "0603"}};
  folder.save({cap});
  Project project;
  project.saved.bomText = "Reference,Value,Footprint,Quantity\nC1,100nF 25V,C_0603_1608Metric,1\n";
  project.save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  assert(app.shows("The design says part should be 25V rated, but this one doesn't have that"));
  assert(app.shows("parameter. Please verify"));
  assert(app.shows("Use it"));
}

// "I have this one" with a part that is rated too low is refused, with the reason.
void testAnOwnPartWithALowerVoltageIsRefused() {
  AppFolder folder("look-have-low");
  auto low = mergeTestItem("odd", "Odd bag", 30);
  low.parameters = {{"Voltage - Rated", "10V"}};
  folder.save({low});
  Project project;
  project.saved.bomText = "Reference,Value,Footprint,Quantity\nC1,100nF 25V,C_0603_1608Metric,1\n";
  project.save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  app.press("i");
  app.press(KeyType::Enter);
  assert(app.shows("The design says part should be 25V rated, but this one is 10V"));
  assert(projectsOnDisk(folder).front().overrides.empty());
}

void testChoosesAPartToBuy() {
  AppFolder folder("look-choose");
  folder.save({mergeTestItem("led", "Red LED", 5), resistor("r10", "10k", 20)});
  Project().save(folder);
  setUpDigiKey();
  web().answer = [](const string& url, const string&) -> string {
    return url.find("oauth2/token") != string::npos ? kDigiKeyToken : capacitorsAtDigiKey({"CAP-A", "CAP-B"});
  };
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  for (int step = 0; step < 4 && !app.shows("Choosing 100nF"); ++step) app.press(KeyType::Enter);
  assert(app.waitUntil([&] { return app.shows("CAP-A") && app.shows("CAP-B"); }));
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  const auto saved = projectsOnDisk(folder).front();
  assert(saved.enrichment.at(lineKey("100nF")).find("CAP-B") != string::npos);
  assert(app.shows("o  order"));
  app.press("o");
  assert(app.shows("Order for psu"));
  app.press("x");
  assert(projectsOnDisk(folder).front().enrichment.count(lineKey("100nF")) == 0);
}

// "I ordered them" was a mistake: x takes one back, and the part is chosen again.
void testAnOrderCanBeTakenBack() {
  AppFolder folder("look-order-back");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "10K", "RES-10K", 10);
  project.order("10K", "RES-10K", 10);
  project.save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  app.press("r");
  app.press("x");
  assert(app.shows("You didn't order 10K?"));
  app.press("x");
  assert(orderOnDisk(folder, "10K").has_value());
  app.press("xy");
  assert(app.shows("is back in the parts to order"));
  assert(!orderOnDisk(folder, "10K").has_value());
  assert(projectsOnDisk(folder).front().enrichment.count(lineKey("10K")) == 1);
}

// Collecting the same project again says when its parts were taken out. 3 leads back to the list.
void testASecondCollectSaysWhenTheFirstWas() {
  AppFolder folder("look-collect-twice");
  folder.save({resistor("r10", "10k", 20)});
  Project project;
  project.confirm(folder, "10K", "r10");
  project.save(folder);
  AppDriver app(folder);
  walkToTheEndOfTheBuild(app);
  assert(!app.shows("already"));
  app.press("y");
  assert(folder.count("r10") == 17);
  walkToTheEndOfTheBuild(app);
  assert(app.shows("You already collected this board today."));
  app.press("x");
  assert(folder.count("r10") == 17);
  assert(!app.shows("add a project"));
  app.press("3");
  assert(app.shows("add a project"));
}

void testOrdersAndReceives() {
  AppFolder folder("look-order-receive");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "10K", "RES-10K", 10);
  project.choose(folder, "100nF", "CAP-100N");
  project.save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  app.press("o");
  assert(app.shows("Order for psu"));
  app.press("fx");
  assert(!orderOnDisk(folder, "10K").has_value());
  app.press("fy");
  assert(orderOnDisk(folder, "10K") == optional<uint64_t>(10));

  app.press("r");
  assert(app.shows("On the way for psu"));
  app.press(KeyType::Enter);
  app.press("4");  // a number here, not the fourth page
  app.press(KeyType::Enter);
  assert(app.shows("Received 4 pieces"));
  assert(!orderOnDisk(folder, "100nF").has_value());
  assert(orderOnDisk(folder, "10K").has_value());
  app.press("f");
  assert(app.shows("into your stock?"));
  const auto before = folder.load().items().size();
  app.press(KeyType::Enter);  // no answer to a question about the stock
  assert(folder.load().items().size() == before);
  app.press("y");
  assert(!orderOnDisk(folder, "10K").has_value());
  assert(folder.load().items().size() == before + 1);
  app.press("u");
  assert(folder.load().items().size() == before);
}

AppSettings settingsOnDisk() {
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  return settings;
}

// Every change counts at once, so there is nothing to save or to drop when the user leaves.
void testOpensSettingsLikeAPage() {
  AppFolder folder("look-settings-page");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  assert(app.shows("5 Settings"));
  app.press("5");
  assert(app.shows("Search a setting"));
  app.press("2");
  assert(!app.shows("Search a setting"));
  assert(app.shows("5 Settings"));
  app.press("5");
  assert(app.shows("Search a setting"));
}

void testChangesSettings() {
  AppFolder folder("look-settings");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  const auto before = settingsOnDisk();
  app.press(",");
  assert(app.shows("Theme"));
  app.press(KeyType::Enter);
  assert(settingsOnDisk().appearance.theme != before.appearance.theme);
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  app.press("0");
  app.press(KeyType::Enter);
  assert(app.shows("A number from 1"));
  assert(settingsOnDisk().lowStockThreshold == before.lowStockThreshold);
  app.press(KeyType::Backspace);
  app.press("12");
  app.press(KeyType::Enter);
  assert(settingsOnDisk().lowStockThreshold == 12);
  app.press("/country");
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  app.press("pl");
  app.press(KeyType::Enter);
  assert(settingsOnDisk().tmeCountry == "PL");
  app.press("1");
  assert(app.shows("10k"));
}

void testKeepsQuickLabels() {
  AppFolder folder("look-quick-labels");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press(",/add a label");
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  app.press("Bench 4");
  app.press(KeyType::Enter);
  vector<string> labels;
  uint32_t revision = 0;
  assert(loadQuickLabels(quickLabelsPath(folder.data()), labels, revision));
  assert(!labels.empty() && labels.back() == "Bench 4");
}

// Nobody has used the app on this computer before.
void testStartsForTheFirstTime() {
  AppFolder folder("look-first-start");
  AppSettings settings = settingsOnDisk();
  settings.completedOnboardingVersion = 0;
  assert(saveAppSettings(appSettingsPath(), settings));
  AppDriver app(folder);
  assert(app.shows("Welcome to Inventatory"));
  app.press(KeyType::Enter);
  assert(app.shows("Where should your inventory be kept?"));
  app.press(KeyType::Enter);
  assert(app.shows("Which currency"));
  app.press("u");
  assert(settingsOnDisk().tmeCurrency == "USD");
  assert(app.shows("keep running"));
  app.press("x");
  assert(app.shows("Do you have the Inventatory scanner?"));
  app.press("x");
  assert(settingsOnDisk().completedOnboardingVersion == 1);
  assert(!settingsOnDisk().backgroundServiceEnabled);
  assert(app.shows("Add your first part"));
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  assert(app.shows("New part"));
}

void testConnectsAStore() {
  AppFolder folder("look-connect");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press(",/tme");
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  assert(app.shows("You need a key from TME"));
  app.press(KeyType::Enter);
  app.press("token-1234");
  assert(!app.shows("token-1234"));
  app.press(KeyType::Enter);
  app.press("secret-5678");
  app.press(KeyType::Enter);
  assert(app.shows("Connect TME with this?"));
  app.press(KeyType::Enter);
  assert(app.shows("Connected"));
  assert(settingsOnDisk().tmeEnabled);
}

// "Connected" would be a guess while the keyring doesn't answer.
void testAStoreWhoseKeyCannotBeRead() {
  AppFolder folder("look-no-keyring");
  folder.save({resistor("r10", "10k", 20)});
  keyring().missing = true;
  AppDriver app(folder);
  app.openSetting("tme");
  assert(!app.shows("Connected"));
  assert(app.shows("Can't read the key"));
  assert(app.shows("is locked or isn't running"));
}

void testAStoreAfterTheKeyringWasUnlocked() {
  AppFolder folder("look-unlocked");
  folder.save({resistor("r10", "10k", 20)});
  folder.setUpStores(true);
  for (const char* store : {"digikey", "tme", "mouser"}) {
    for (const char* button : {"Test it", "Show the keys"}) {
      setTestNote(string(store) + ", " + button);
      keyring().locked = true;
      AppDriver app(folder);
      app.openSetting(store);
      assert(app.shows("Can't read the key"));
      keyring().locked = false;
      app.click(button);
      if (app.shows("Everybody who sees")) app.press("y");
      assert(!app.shows("Can't read the key"));
      assert(app.shows("Connected"));
    }
  }
  setTestNote("");
}

// The buttons move when the first printer is chosen, and the finger is still on Enter.
void testAPrinterStaysChosen() {
  AppFolder folder("look-two-printers");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  desktop().printers = {"Brother", "Zebra"};
  app.openSetting("label printer");
  app.click("Look again");
  assert(app.waitUntil([&] { return app.shows("Use Zebra"); }));
  app.click("Use Zebra");
  assert(app.shows("Using Zebra"));
  app.press(KeyType::Enter, 2);
  assert(settingsOnDisk().printerQueue == "Zebra");
}

void testGoesBackInHistory() {
  AppFolder folder("look-history");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("t5");
  app.press(KeyType::Enter);
  app.press("t3");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 12);
  app.press("4");
  assert(app.shows("20 to 12"));
  app.press(KeyType::Enter);
  app.press(KeyType::Down);
  assert(app.shows("go back to 15"));
  app.press("b");
  assert(folder.count("r10") == 15);
  // The last row is the count before the first change.
  app.press(KeyType::Enter);
  app.press(KeyType::Down, 9);
  app.press("b");
  assert(folder.count("r10") == 20);
}

void testTakesBackAMove() {
  AppFolder folder("look-history-move");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  const auto before = placeOf(folder, "r10");
  app.press("m");
  app.press(KeyType::Right, 4);
  app.press(KeyType::Down, 4);
  app.press(KeyType::Enter);
  assert(placeOf(folder, "r10") == "R1-E5");
  app.press("4");
  assert(app.shows("Moved 10k"));
  app.press("b");
  assert(placeOf(folder, "r10") == "R1-E5");
  app.press("b");
  assert(placeOf(folder, "r10") == before);
  assert(app.shows("Took back: Moved 10k"));
  app.press("u");
  assert(placeOf(folder, "r10") == "R1-E5");
}

void testAddsToAPartItKnows() {
  AppFolder folder("look-add");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("nrc-r10");
  assert(app.shows("You already have this one"));
  app.press(KeyType::Enter);
  app.press("15");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 35);
}

const Parameter* parameterOf(const InventoryItem& item, const string& name) {
  for (const auto& parameter : item.parameters) {
    if (parameter.name == name) return &parameter;
  }
  return nullptr;
}

const InventoryItem* partNamed(const InventoryStore& store, const string& name) {
  for (const auto& item : store.items()) {
    if (item.partName == name) return &item;
  }
  return nullptr;
}

// Selects what is in the field and types something else.
void retype(AppDriver& app, const string& text) {
  app.press(KeyType::CtrlBackspace, 12);
  app.press(text);
}

// The scanner adds three while the form is open. The form saves the maker and nothing else.
void testFormKeepsAScan() {
  AppFolder folder("look-form-scan");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  const auto place = placeOf(folder, "r10");
  app.press("e");
  assert(app.shows("Editing 10k"));
  assert(app.shows("Nothing changed yet"));
  // Name, Kind, Value, Package, Tolerance, Power, Maker.
  app.press(KeyType::Tab, 6);
  retype(app, "YAGEO");
  assert(app.shows("1 changed, not saved"));
  folder.scan("r10", 3);
  assert(app.waitUntil([&] { return folder.count("r10") == 23; }));
  app.press(KeyType::Enter);
  auto store = folder.load();
  const auto* saved = store.findById("r10");
  assert(saved->manufacturer == "YAGEO");
  assert(saved->quantity == 23);
  assert(saved->partName == "RES 10k OHM 1% 1/10W 0603");
  assert(placeOf(folder, "r10") == place);
  assert(app.shows("Saved 10k"));
  app.press("4");
  assert(app.shows("Edited 10k"));
}

void testFormAsksBeforeItDropsWork() {
  AppFolder folder("look-form-leave");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("e");
  app.press(KeyType::Escape);
  assert(!app.shows("Editing 10k"));

  app.press("e");
  retype(app, "Mine");
  app.press(KeyType::Escape);
  assert(app.shows("Save the change?"));
  app.press(KeyType::Escape);
  assert(app.shows("Editing 10k") && !app.shows("Save the change?"));
  // Another page would end the form too.
  app.click("Racks");
  assert(app.shows("Save the change?"));
  app.press("x");
  assert(!app.shows("Editing 10k"));
  assert(folder.load().findById("r10")->partName == "RES 10k OHM 1% 1/10W 0603");

  app.press("e");
  retype(app, "Mine");
  app.press(KeyType::Escape);
  app.press(KeyType::Enter);
  assert(folder.load().findById("r10")->partName == "Mine");
}

void testFormKeepsAWrongNumberInItsField() {
  AppFolder folder("look-form-wrong");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("e");
  for (int step = 0; step < 12 && !app.shows("Yellow at this count"); ++step) app.press(KeyType::Tab);
  assert(app.shows("Yellow at this count"));
  app.press("many");
  app.press(KeyType::Tab);
  assert(app.shows("Only digits"));
  app.press(KeyType::Enter);
  assert(app.shows("Editing 10k"));
  retype(app, "5");
  app.press(KeyType::Enter);
  assert(folder.load().findById("r10")->reorderThreshold == 5);
}

void testAddsANewPartByHand() {
  AppFolder folder("look-form-new");
  folder.save({resistor("r10", "10k", 20), capacitor("c100", "0.1 µF", 10)});
  AppDriver app(folder);
  app.press("/330n");
  app.press(KeyType::Enter);
  assert(app.shows("New part"));
  app.press("Capa");
  app.press(KeyType::Down);
  // Enter wants to add it, and the count is what is missing.
  app.press(KeyType::Enter);
  assert(app.shows("How many do you have?"));
  assert(folder.load().items().size() == 2);
  app.press("20");
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.items().size() == 3);
  const auto* added = partNamed(store, "330 nF");
  assert(added != nullptr);
  assert(added->category == "Capacitors");
  assert(added->quantity == 20);
  assert(parameterOf(*added, "Capacitance") != nullptr && parameterOf(*added, "Capacitance")->value == "330 nF");
  app.press("u");
  assert(folder.load().items().size() == 2);
}

void testReadsTheNameOfANewPart() {
  AppFolder folder("look-form-name");
  auto known = resistor("r10", "10k", 291);
  known.parameters = {{"Resistance", "10 kOhms"},
                      {"Package / Case", "0603 (1608 Metric)"},
                      {"Tolerance", "±1%"},
                      {"Power (Watts)", "0.1W, 1/10W"}};
  folder.save({capacitor("c100", "0.1 µF", 10), known});
  AppDriver app(folder);
  app.press("n");
  app.press("res 10k 5% 0603");
  app.press(KeyType::Enter);
  assert(!app.shows("You have one like it"));
  app.press(KeyType::Escape);
  app.press("x");
  app.press(KeyType::Escape);
  app.press("n");
  app.press("res 10k 1% 0603");
  app.press(KeyType::Enter);
  assert(app.shows("You have one like it: 291 pieces"));
  app.press("20");
  app.press(KeyType::Enter);
  const auto store = folder.load();
  const auto* added = partNamed(store, "res 10k 1% 0603");
  assert(added != nullptr);
  assert(added->category == "Resistors");
  assert(added->quantity == 20);
  assert(added->vendorMetadata.manufacturerPartNumber.empty());
  assert(parameterOf(*added, "Resistance") != nullptr && parameterOf(*added, "Resistance")->value == "10k");
  assert(parameterOf(*added, "Package / Case") != nullptr && parameterOf(*added, "Package / Case")->value == "0603");
  assert(parameterOf(*added, "Tolerance") != nullptr && parameterOf(*added, "Tolerance")->value == "1%");
}

// "Cabinet" is new, so the form asks if it has slots, and then the part goes into the first one.
// The addresses are inside every released app, and the website has to keep answering them.
void testTheHelpButtonsOpenTheirPages() {
  AppFolder folder("help-buttons");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.openSetting("printer");
  app.click("Help");
  assert(desktop().openedPages.back() == "https://inventatory.kwiatens.com/help/printer");
  app.press(KeyType::Escape);
  app.openSetting("digikey");
  app.press("h");
  assert(desktop().openedPages.back() == "https://inventatory.kwiatens.com/help/vendors");
}

void testMakesAnOrganizerFromTheForm() {
  AppFolder folder("look-form-organizer");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("/M3 screw");
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  assert(app.shows("New part"));
  app.press(KeyType::Tab);
  app.press("100");
  app.press(KeyType::Tab);
  app.press("Cabinet");
  app.press(KeyType::Tab);
  assert(app.shows("Slots"));
  app.press("99x99");
  app.press(KeyType::Enter);
  assert(app.shows("up to 10x10"));
  retype(app, "4x6");
  app.press(KeyType::Enter);
  const auto store = folder.load();
  const auto* added = partNamed(store, "M3 screw");
  assert(added != nullptr && added->quantity == 100);
  assert(rackLocation(*added, store.racks()) == "Cabinet-A1");
}

void testFormRefusesATakenSlot() {
  AppFolder folder("look-form-taken");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  const auto taken = placeOf(folder, "r10");
  app.press("/M3 screw");
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  app.press(KeyType::Tab);
  app.press("7");
  app.press(KeyType::Tab);
  app.press(taken);
  app.press(KeyType::Enter);
  assert(app.shows("already holds another part"));
  assert(folder.load().items().size() == 1);
  assert(placeOf(folder, "r10") == taken);
}

// Three parts next to each other in rack 1. One is counted lower, one as expected and one not at all.
void testCountsARack() {
  AppFolder folder("look-count");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9), resistor("r47", "47k", 5)});
  AppDriver app(folder);
  app.press("2");
  app.action("Count what is in");
  assert(app.shows("Counting Rack 1"));
  assert(app.shows("0 of 3 counted"));
  app.press("18");
  assert(app.shows("2 less"));
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  assert(app.shows("2 of 3 counted"));
  assert(folder.count("r10") == 20 && folder.count("r22") == 9 && folder.count("r47") == 5);
  app.press("f");
  assert(app.shows("20 to 18"));
  assert(app.shows("1 part isn't counted and won't change"));
  assert(folder.count("r10") == 20);
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 18 && folder.count("r22") == 9 && folder.count("r47") == 5);
  app.press("u");
  assert(folder.count("r10") == 20);
}

// All free slots are lit while a part moves, and the cursor is on one of them.
void testTheCursorIsSeenOnALitSlot() {
  AppFolder folder("look-lit-cursor");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  for (int theme = 0; theme < 2; ++theme) {
    app.openSetting("theme");
    app.press("2");
    app.press("m");
    app.press(KeyType::Right);
    assert(app.shows("Free slot"));
    const auto contrast = app.contrastOf("▌");
    setTestNote("contrast " + to_string(contrast));
    assert(contrast > 2.0);
    app.press(KeyType::Escape);
  }
  setTestNote("");
}

// Counts are the work of an hour, so Esc, another page and one press of q all keep them.
void testKeepsCounts() {
  AppFolder folder("look-count-keep");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.press("2");
  app.action("Count what is in");
  app.press("18");
  app.press(KeyType::Enter);
  app.press(KeyType::Escape);
  assert(app.shows("Press Space to go on or save it"));
  app.press("1");
  app.press("q");
  assert(!app.closing());
  assert(app.shows("1 count that isn't saved"));
  app.action("Save 1 count");
  assert(app.shows("20 to 18"));
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 18 && folder.count("r22") == 9);
}

// Three arrive after the part was counted, so they come on top of the count.
void testCountAndAScan() {
  AppFolder folder("look-count-scan");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.press("2");
  app.action("Count what is in");
  app.press("18");
  app.press(KeyType::Enter);
  folder.scan("r10", 3);
  assert(app.waitUntil([&] { return folder.count("r10") == 23; }));
  app.press("f");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 21);
}

void testCountsPartsOutsideRacks() {
  AppFolder folder("look-count-list");
  auto loose = resistor("r10", "10k", 20);
  loose.location = "Drawer 4";
  loose.rackAssignment = RackAssignmentMode::Unassigned;
  folder.save({loose, resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.action("Count the parts outside");
  assert(app.shows("0 of 1 counted"));
  app.press("25");
  assert(app.shows("5 more"));
  app.press(KeyType::Enter);
  app.press("f");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 25 && folder.count("r22") == 9);
}

// A DigiKey order with 50 capacitors that are in stock already and 20 new LEDs.
filesystem::path orderFile(const AppFolder& folder) {
  const auto path = folder.root() / "order.csv";
  ofstream file(path, ios::binary);
  file
      << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
         "1,399-CAP-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,0.10,5.00\n"
         "2,160-LED-ND,LTST-C190GKT,Lite-On,LED GREEN CLEAR 0603,20,0.20,4.00\n";
  return path;
}

InventoryItem orderedCapacitor() {
  auto item = capacitor("cap", "1 µF", 7);
  item.sku = item.digikeyPartNumber = "399-CAP-ND";
  return item;
}

int otherPieces(const AppFolder& folder) {
  int sum = 0;
  const auto store = folder.load();
  for (const auto& item : store.items()) sum += item.id == "cap" ? 0 : item.quantity;
  return sum;
}

void testAddsAnOrder() {
  AppFolder folder("look-order");
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  app.openFile(orderFile(folder));
  assert(app.shows("order.csv"));
  assert(app.shows("Already in stock"));
  assert(app.shows("+ 50 pcs"));
  // The other pages wait, and nothing has changed yet.
  app.press("2");
  assert(app.shows("order.csv"));
  assert(folder.count("cap") == 7 && otherPieces(folder) == 0);
  app.press(KeyType::Enter);
  assert(folder.count("cap") == 57 && otherPieces(folder) == 20);
  assert(app.shows("Where they go"));
  app.press(KeyType::Enter);
  assert(app.shows("Added 2 parts"));
  app.press("u");
  assert(folder.count("cap") == 7 && otherPieces(folder) == 0);
}

// With a printer set up, an order prints its labels by itself, and one for each rack it starts.
void testAnOrderPrintsItsLabels() {
  AppFolder folder("look-order-labels");
  folder.save({orderedCapacitor()});
  ofstream(folder.data() / "printer.conf") << quoted(string(kTestPrinterName)) << '\n';
  AppDriver app(folder);
  app.openFile(orderFile(folder));
  app.press(KeyType::Enter);
  // Two parts, and the LEDs start a rack.
  assert(app.waitUntil([&] { return printedLabels().size() == 3; }));
  app.press("f");
  assert(app.waitUntil([&] { return printedLabels().size() == 4; }));
}

void testOrderRowsCanBeChanged() {
  AppFolder folder("look-order-rows");
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  app.openFile(orderFile(folder));
  // The capacitors are another part after all, and three of the LEDs were missing.
  app.press("g");
  app.press(KeyType::Down);
  app.press("e");
  assert(app.shows("Editing"));
  app.click("Count");
  app.press("17");
  assert(app.shows("was 20"));
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  assert(folder.count("cap") == 7);
  assert(otherPieces(folder) == 67);
}

void testLeavesAnOrderOut() {
  AppFolder folder("look-order-out");
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  app.openFile(orderFile(folder));
  app.press(KeyType::Escape);
  assert(app.shows("1 part"));
  assert(folder.count("cap") == 7 && otherPieces(folder) == 0);
  app.openFile(orderFile(folder));
  app.press(KeyType::Delete);
  app.press(KeyType::Enter);
  assert(folder.count("cap") == 7 && otherPieces(folder) == 20);
}

void testOrderIsNotAddedTwice() {
  AppFolder folder("look-order-twice");
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.openFile(orderFile(folder));
    app.press(KeyType::Enter);
    assert(app.shows("aren't saved yet"));
    app.press("R");
  }
  assert(folder.count("cap") == 7);
  app.press("R");
  assert(folder.count("cap") == 57 && otherPieces(folder) == 20);
  app.press(KeyType::Enter);
  app.openFile(orderFile(folder));
  assert(app.shows("You have added this order before"));
  app.press(KeyType::Escape);
  assert(folder.count("cap") == 57 && otherPieces(folder) == 20);
}

// A list out of somebody's spreadsheet, where the app can't know what "Anzahl" means.
void testAddsAnOwnPartsList() {
  AppFolder folder("look-own-list");
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  const auto path = folder.root() / "drawer.csv";
  ofstream(path, ios::binary) << "Name,Anzahl,MPN,Place\n"
                                 "10k 0603 resistor,120,RC0603FR-0710KL,Drawer 4\n"
                                 "Half a reel,\"1,5\",X1,\n"
                                 "1uF 0603 capacitor,30,399-CAP-ND,\n";
  app.openFile(path);
  assert(app.shows("Which column says how many there are?"));
  app.press(KeyType::Enter);
  assert(app.shows("Goes to"));
  app.press(KeyType::Down);
  for (int step = 0; step < 20 && !app.shows("See the parts"); ++step) app.press(KeyType::Right);
  assert(app.shows("Count"));
  app.press(KeyType::Enter);
  assert(app.shows("Already in stock"));
  assert(app.shows("Skipped row 3"));
  assert(folder.count("cap") == 7);
  app.press(KeyType::Enter);
  assert(folder.count("cap") == 37);
  const auto store = folder.load();
  const auto* added = partNamed(store, "10k 0603 resistor");
  assert(added != nullptr && added->quantity == 120 && added->location == "Drawer 4");
}

void testTheFirstPartAddedByHandGetsARack() {
  AppFolder folder("look-first-rack");
  folder.save({});
  AppDriver app(folder);
  app.press("/BC547");
  app.press(KeyType::Enter);
  assert(app.shows("New part"));
  app.press("Transistors");
  app.press(KeyType::Enter);
  app.press("20");
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.items().size() == 1 && store.racks().size() == 1);
  assert(!store.items().front().rackSlot.empty());
}

// A list adds pieces to parts you have. It moves only those that have no location.
void testAListKeepsTheLocationOfAPartYouHave() {
  AppFolder folder("look-list-location");
  auto drawn = mergeTestItem("drawn", "10k resistor", 5);
  drawn.vendorMetadata.manufacturerPartNumber = "RC0603FR-0710KL";
  drawn.location = "Drawer 2";
  auto loose = mergeTestItem("loose", "100nF capacitor", 5);
  loose.vendorMetadata.manufacturerPartNumber = "CL10B104KB8NNNC";
  loose.location.clear();
  loose.rackAssignment = RackAssignmentMode::Unassigned;
  auto racked = resistor("r10", "10k", 20);
  racked.vendorMetadata.manufacturerPartNumber = "ERJ-3EKF1002V";
  folder.save({drawn, loose, racked});
  const auto before = folder.load();
  assert(!before.findById("r10")->rackSlot.empty());
  AppDriver app(folder);
  const auto path = folder.root() / "more.csv";
  ofstream(path, ios::binary) << "Name,Anzahl,MPN,Place\n"
                                 "10k resistor,10,RC0603FR-0710KL,Drawer 9\n"
                                 "Reel in a rack,10,ERJ-3EKF1002V,\n"
                                 "100nF capacitor,10,CL10B104KB8NNNC,Drawer 7\n";
  app.openFile(path);
  app.press(KeyType::Enter);
  app.press(KeyType::Down);
  for (int step = 0; step < 20 && !app.shows("See the parts"); ++step) app.press(KeyType::Right);
  app.press(KeyType::Enter);
  assert(app.shows("Already in stock"));
  app.press(KeyType::Enter);
  const auto after = folder.load();
  assert(after.findById("drawn")->quantity == 15 && after.findById("drawn")->location == "Drawer 2");
  assert(after.findById("loose")->quantity == 15 && after.findById("loose")->location == "Drawer 7");
  assert(after.findById("r10")->quantity == 30 && after.findById("r10")->rackSlot == before.findById("r10")->rackSlot);
}

void testEditsAndDeletesTheShownPart() {
  AppFolder folder("look-edit");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9), capacitor("c100", "0.1 µF", 10)});
  AppDriver app(folder);
  app.press("/22k");
  app.press(KeyType::Enter);
  app.press("e");
  assert(app.shows("Editing 22k"));
  app.press(KeyType::Escape);
  app.press(KeyType::Delete);
  assert(app.shows("Delete it and its 9 pieces?"));
  app.press("y");
  app.press(KeyType::Escape);
  assert(folder.load().findById("r22") != nullptr);
  app.press(KeyType::Delete);
  app.press(KeyType::Enter);
  assert(app.shows("Deleted 22k"));
  const auto store = folder.load();
  assert(store.findById("r10") != nullptr);
  assert(store.findById("c100") != nullptr);
  assert(store.findById("r22") == nullptr);
  app.press("u");
  assert(folder.count("r22") == 9);
}

void testAddsChangesAndDeletesStorage() {
  AppFolder folder("look-storage");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("2n");
  assert(app.shows("New storage"));
  assert(app.shows("Add it"));
  app.press(KeyType::Enter);
  assert(app.shows("It needs a name"));
  app.press("Drawers");
  assert(app.shows("Add Drawers"));
  app.press(KeyType::Tab);
  app.press("12");
  assert(app.shows("1 to 10"));
  app.press(KeyType::Enter);
  assert(folder.load().racks().size() == 1);
  app.press(KeyType::Backspace, 2);
  app.press("8");
  app.press(KeyType::Enter);
  assert(app.shows("Added Drawers, 32 slots"));
  {
    const auto store = folder.load();
    const auto* drawers = findStorageByCode(store, "Drawers");
    assert(drawers != nullptr && storageGridRows(*drawers) == 8 && storageGridColumns(*drawers) == 4);
  }

  app.action("Change Drawers");
  retype(app, "Cabinet");
  app.press(KeyType::Enter);
  assert(findStorageByCode(folder.load(), "Cabinet") != nullptr &&
         findStorageByCode(folder.load(), "Drawers") == nullptr);
  app.action("Delete Cabinet");
  app.press(KeyType::Enter);
  assert(folder.load().racks().size() == 1);
  app.press("u");
  assert(findStorageByCode(folder.load(), "Cabinet") != nullptr);
}

void testKeepsARackWithParts() {
  AppFolder folder("look-storage-used");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("2");
  app.action("Delete Rack 1");
  assert(app.shows("still has 1 part in it"));
  app.press(KeyType::Enter);
  assert(folder.load().racks().size() == 1);

  // Printed racks only ask what goes into them.
  app.press("2n");
  app.press(KeyType::Right);
  assert(app.shows("Rack 2"));
  app.press(KeyType::Tab);
  app.press("Capa");
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.racks().size() == 2);
}

void testStartsEmpty() {
  AppFolder folder("look-empty");
  folder.save({});
  AppDriver app(folder);
  assert(app.shows("Nothing here yet"));
  app.press("2");
  assert(app.shows("No racks yet"));
  app.press("3");
  assert(app.shows("No projects yet"));
  app.press("4");
  app.press("1");
  app.press(KeyType::Down, 3);
  app.press(KeyType::Up, 3);
  app.press("tamb");
  assert(app.shows("Nothing here yet"));
}

}  // namespace

void inventatory_test::registerAppPageTests(TestList& tests) {
  tests.add("app", "TakesAndUndoes", testTakesAndUndoes);
  tests.add("app", "NeverTakesMoreThanThereIs", testNeverTakesMoreThanThereIs);
  tests.add("app", "KeepsAScanThatComesInBetween", testKeepsAScanThatComesInBetween);
  tests.add("app", "UndoAsksWhenSomethingElseCameLast", testUndoAsksWhenSomethingElseCameLast);
  tests.add("app", "MovesAndSwaps", testMovesAndSwaps);
  tests.add("app", "MoveCanBeCancelled", testMoveCanBeCancelled);
  tests.add("app", "FindsValues", testFindsValues);
  tests.add("app", "CollectsAProject", testCollectsAProject);
  tests.add("app", "CollectingCanEndWithoutTaking", testCollectingCanEndWithoutTaking);
  tests.add("app", "AnswersAProject", testAnswersAProject);
  tests.add("app", "UsesAPartThatTheUserHas", testUsesAPartThatTheUserHas);
  tests.add("app", "ANoToOnePartOffersTheNext", testANoToOnePartOffersTheNext);
  tests.add("app", "ALineWithoutAVoltageSaysItAll", testALineWithoutAVoltageSaysItAll);
  tests.add("app", "ALineToConfirmNamesTheVoltageWithItsUnit", testALineToConfirmNamesTheVoltageWithItsUnit);
  tests.add("app", "AnOwnPartWithALowerVoltageIsRefused", testAnOwnPartWithALowerVoltageIsRefused);
  tests.add("app", "ChoosesAPartToBuy", testChoosesAPartToBuy);
  tests.add("app", "OrdersAndReceives", testOrdersAndReceives);
  tests.add("app", "AnOrderCanBeTakenBack", testAnOrderCanBeTakenBack);
  tests.add("app", "ASecondCollectSaysWhenTheFirstWas", testASecondCollectSaysWhenTheFirstWas);
  tests.add("app", "OpensSettingsLikeAPage", testOpensSettingsLikeAPage);
  tests.add("app", "ChangesSettings", testChangesSettings);
  tests.add("app", "KeepsQuickLabels", testKeepsQuickLabels);
  tests.add("app", "StartsForTheFirstTime", testStartsForTheFirstTime);
  tests.add("app", "ConnectsAStore", testConnectsAStore);
  tests.add("app", "GoesBackInHistory", testGoesBackInHistory);
  tests.add("app", "TakesBackAMove", testTakesBackAMove);
  tests.add("app", "AddsToAPartItKnows", testAddsToAPartItKnows);
  tests.add("app", "FormKeepsAScan", testFormKeepsAScan);
  tests.add("app", "FormAsksBeforeItDropsWork", testFormAsksBeforeItDropsWork);
  tests.add("app", "FormKeepsAWrongNumberInItsField", testFormKeepsAWrongNumberInItsField);
  tests.add("app", "AddsANewPartByHand", testAddsANewPartByHand);
  tests.add("app", "TheFirstPartAddedByHandGetsARack", testTheFirstPartAddedByHandGetsARack);
  tests.add("app", "ReadsTheNameOfANewPart", testReadsTheNameOfANewPart);
  tests.add("app", "TheHelpButtonsOpenTheirPages", testTheHelpButtonsOpenTheirPages);
  tests.add("app", "MakesAnOrganizerFromTheForm", testMakesAnOrganizerFromTheForm);
  tests.add("app", "FormRefusesATakenSlot", testFormRefusesATakenSlot);
  tests.add("app", "CountsARack", testCountsARack);
  tests.add("app", "KeepsCounts", testKeepsCounts);
  tests.add("app", "TheCursorIsSeenOnALitSlot", testTheCursorIsSeenOnALitSlot);
  tests.add("app", "CountAndAScan", testCountAndAScan);
  tests.add("app", "CountsPartsOutsideRacks", testCountsPartsOutsideRacks);
  tests.add("app", "AddsAnOrder", testAddsAnOrder);
  tests.add("app", "AnOrderPrintsItsLabels", testAnOrderPrintsItsLabels);
  tests.add("app", "OrderRowsCanBeChanged", testOrderRowsCanBeChanged);
  tests.add("app", "LeavesAnOrderOut", testLeavesAnOrderOut);
  tests.add("app", "OrderIsNotAddedTwice", testOrderIsNotAddedTwice);
  tests.add("app", "AddsAnOwnPartsList", testAddsAnOwnPartsList);
  tests.add("app", "AListKeepsTheLocationOfAPartYouHave", testAListKeepsTheLocationOfAPartYouHave);
  tests.add("app", "EditsAndDeletesTheShownPart", testEditsAndDeletesTheShownPart);
  tests.add("app", "AddsChangesAndDeletesStorage", testAddsChangesAndDeletesStorage);
  tests.add("app", "KeepsARackWithParts", testKeepsARackWithParts);
  tests.add("app", "StartsEmpty", testStartsEmpty);
  tests.add("app", "APrinterStaysChosen", testAPrinterStaysChosen);
  tests.add("app", "AStoreWhoseKeyCannotBeRead", testAStoreWhoseKeyCannotBeRead);
  tests.add("app", "AStoreAfterTheKeyringWasUnlocked", testAStoreAfterTheKeyringWasUnlocked);
}
