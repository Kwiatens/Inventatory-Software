// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The redesigned pages: what they change in the stock, and that all of it can be undone.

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

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

InventoryItem resistor(const string& id, const string& value, int quantity) {
  auto item = mergeTestItem(id, "RES " + value + " OHM 1% 1/10W 0603", quantity);
  item.parameters = {{"Resistance", value + "Ohms"}, {"Tolerance", "±1%"}};
  item.vendorMetadata.manufacturerPartNumber = "RC-" + id;
  return item;
}

InventoryItem capacitor(const string& id, const string& value, int quantity) {
  auto item = mergeTestItem(id, "CAP CER " + value + " 16V X7R 0603", quantity);
  item.category = "Capacitors";
  item.parameters = {{"Capacitance", value}, {"Voltage - Rated", "16V"}, {"Temperature Coefficient", "X7R"}};
  return item;
}

string placeOf(const AppFolder& folder, const string& id) {
  const auto store = folder.load();
  return rackLocation(*store.findById(id), store.racks());
}

void testLookTakesAndUndoes() {
  AppFolder folder("look-take");
  folder.useNewLook();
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

void testLookNeverTakesMoreThanThereIs() {
  AppFolder folder("look-take-more");
  folder.useNewLook();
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
void testLookKeepsAScanThatComesInBetween() {
  AppFolder folder("look-scan");
  folder.useNewLook();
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
void testLookUndoAsksWhenSomethingElseCameLast() {
  AppFolder folder("look-undo-scan");
  folder.useNewLook();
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

void testLookMovesAndSwaps() {
  AppFolder folder("look-move");
  folder.useNewLook();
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

void testLookMoveCanBeCancelled() {
  AppFolder folder("look-move-cancel");
  folder.useNewLook();
  folder.save({resistor("r10", "10k", 5)});
  AppDriver app(folder);
  const auto before = placeOf(folder, "r10");
  app.press("m");
  app.press(KeyType::Right, 2);
  app.press(KeyType::Escape);
  assert(placeOf(folder, "r10") == before);
  assert(app.shows("Set count"));
}

void testLookFindsValues() {
  AppFolder folder("look-search");
  folder.useNewLook();
  auto transistor = mergeTestItem("q1", "TRANS PNP 40V", 9);
  transistor.category = "Transistors";
  transistor.parameters = {{"Current - Collector Cutoff (Max)", "100nA"}};
  folder.save({capacitor("c100", "0.1 µF", 5), capacitor("c470", "0.47 µF", 5), transistor});
  AppDriver app(folder);
  app.press("/100n");
  assert(app.shows("1 part"));
  assert(app.shows("Close to it"));
  assert(!app.shows("PNP"));
  app.press(KeyType::Escape);
  app.press("/330n");
  assert(app.shows("You have no 330 nF."));
  assert(app.shows("0.47 µF"));
}

void openAction(AppDriver& app, const string& words) {
  app.press(" ");
  app.press(words);
  app.press(KeyType::Enter);
}

void testLookCollectsAProject() {
  AppFolder folder("look-collect");
  folder.useNewLook();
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

void testLookCollectingCanEndWithoutTaking() {
  AppFolder folder("look-collect-no");
  folder.useNewLook();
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

void testLookAnswersAProject() {
  AppFolder folder("look-confirm");
  folder.useNewLook();
  // Two parts fit, so the project asks which one it is.
  folder.save({resistor("r10", "10k", 20), resistor("r11", "10k", 7)});
  Project project;
  project.save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  assert(app.shows("To confirm"));
  app.press(KeyType::Enter);
  assert(!app.shows("To confirm"));
  const auto saved = projectsOnDisk(folder).front();
  assert(saved.overrides.count(lineKey("10K")) == 1);
}

// The board asks for 100nF. The user has one that the app would never offer for it.
void testLookUsesAPartThatTheUserHas() {
  AppFolder folder("look-have-it");
  folder.useNewLook();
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
  openAction(app, "See every line");
  assert(app.shows("take your answer back"));
  app.press("x");
  assert(projectsOnDisk(folder).front().overrides.count(lineKey("100nF")) == 0);
}

void testLookChoosesAPartToBuy() {
  AppFolder folder("look-choose");
  folder.useNewLook();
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

void testLookOrdersAndReceives() {
  AppFolder folder("look-order-receive");
  folder.useNewLook();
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
void testLookOpensSettingsLikeAPage() {
  AppFolder folder("look-settings-page");
  folder.useNewLook();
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

void testLookChangesSettings() {
  AppFolder folder("look-settings");
  folder.useNewLook();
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

void testLookKeepsQuickLabels() {
  AppFolder folder("look-quick-labels");
  folder.useNewLook();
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
void testLookStartsForTheFirstTime() {
  AppFolder folder("look-first-start");
  folder.useNewLook();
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

void testLookConnectsAStore() {
  AppFolder folder("look-connect");
  folder.useNewLook();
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

void testLookGoesBackInHistory() {
  AppFolder folder("look-history");
  folder.useNewLook();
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

void testLookTakesBackAMove() {
  AppFolder folder("look-history-move");
  folder.useNewLook();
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

void testLookAddsToAPartItKnows() {
  AppFolder folder("look-add");
  folder.useNewLook();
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
void testLookFormKeepsAScan() {
  AppFolder folder("look-form-scan");
  folder.useNewLook();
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

void testLookFormAsksBeforeItDropsWork() {
  AppFolder folder("look-form-leave");
  folder.useNewLook();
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

void testLookFormKeepsAWrongNumberInItsField() {
  AppFolder folder("look-form-wrong");
  folder.useNewLook();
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

void testLookAddsANewPartByHand() {
  AppFolder folder("look-form-new");
  folder.useNewLook();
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

// "Cabinet" is new, so the form asks if it has slots, and then the part goes into the first one.
void testLookMakesAnOrganizerFromTheForm() {
  AppFolder folder("look-form-organizer");
  folder.useNewLook();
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

void testLookFormRefusesATakenSlot() {
  AppFolder folder("look-form-taken");
  folder.useNewLook();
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
void testLookCountsARack() {
  AppFolder folder("look-count");
  folder.useNewLook();
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9), resistor("r47", "47k", 5)});
  AppDriver app(folder);
  app.press("2");
  openAction(app, "Count what is in");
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

// Counts are the work of an hour, so Esc, another page and one press of q all keep them.
void testLookKeepsCounts() {
  AppFolder folder("look-count-keep");
  folder.useNewLook();
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.press("2");
  openAction(app, "Count what is in");
  app.press("18");
  app.press(KeyType::Enter);
  app.press(KeyType::Escape);
  app.press("1");
  app.press("q");
  assert(!app.closing());
  assert(app.shows("1 count that isn't saved"));
  openAction(app, "Save 1 count");
  assert(app.shows("20 to 18"));
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 18 && folder.count("r22") == 9);
}

// Three arrive after the part was counted, so they come on top of the count.
void testLookCountAndAScan() {
  AppFolder folder("look-count-scan");
  folder.useNewLook();
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.press("2");
  openAction(app, "Count what is in");
  app.press("18");
  app.press(KeyType::Enter);
  folder.scan("r10", 3);
  assert(app.waitUntil([&] { return folder.count("r10") == 23; }));
  app.press("f");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 21);
}

void testLookCountsPartsOutsideRacks() {
  AppFolder folder("look-count-list");
  folder.useNewLook();
  auto loose = resistor("r10", "10k", 20);
  loose.location = "Drawer 4";
  loose.rackAssignment = RackAssignmentMode::Unassigned;
  folder.save({loose, resistor("r22", "22k", 9)});
  AppDriver app(folder);
  openAction(app, "Count the parts outside");
  assert(app.shows("0 of 1 counted"));
  app.press("25");
  assert(app.shows("5 more"));
  app.press(KeyType::Enter);
  app.press("f");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 25 && folder.count("r22") == 9);
}

// A DigiKey order with 50 capacitors that are in stock already and 20 new LEDs.
filesystem::path lookOrderFile(const AppFolder& folder) {
  const auto path = folder.root() / "order.csv";
  ofstream file(path, ios::binary);
  file << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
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

void testLookAddsAnOrder() {
  AppFolder folder("look-order");
  folder.useNewLook();
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  app.drop(lookOrderFile(folder));
  assert(app.shows("order.csv"));
  assert(app.shows("You have these"));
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

void testLookOrderRowsCanBeChanged() {
  AppFolder folder("look-order-rows");
  folder.useNewLook();
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  app.drop(lookOrderFile(folder));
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

void testLookLeavesAnOrderOut() {
  AppFolder folder("look-order-out");
  folder.useNewLook();
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  app.drop(lookOrderFile(folder));
  app.press(KeyType::Escape);
  assert(app.shows("1 part"));
  assert(folder.count("cap") == 7 && otherPieces(folder) == 0);
  app.drop(lookOrderFile(folder));
  app.press(KeyType::Delete);
  app.press(KeyType::Enter);
  assert(folder.count("cap") == 7 && otherPieces(folder) == 20);
}

void testLookOrderIsNotAddedTwice() {
  AppFolder folder("look-order-twice");
  folder.useNewLook();
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.drop(lookOrderFile(folder));
    app.press(KeyType::Enter);
    assert(app.shows("not saved yet"));
    app.press("R");
  }
  assert(folder.count("cap") == 7);
  app.press("R");
  assert(folder.count("cap") == 57 && otherPieces(folder) == 20);
  app.press(KeyType::Enter);
  app.drop(lookOrderFile(folder));
  assert(app.shows("You have added this order before"));
  app.press(KeyType::Escape);
  assert(folder.count("cap") == 57 && otherPieces(folder) == 20);
}

// A list out of somebody's spreadsheet, where the app can't know what "Anzahl" means.
void testLookAddsAnOwnPartsList() {
  AppFolder folder("look-own-list");
  folder.useNewLook();
  folder.save({orderedCapacitor()});
  AppDriver app(folder);
  const auto path = folder.root() / "drawer.csv";
  ofstream(path, ios::binary) << "Name,Anzahl,MPN,Place\n"
                                 "10k 0603 resistor,120,RC0603FR-0710KL,Drawer 4\n"
                                 "Half a reel,\"1,5\",X1,\n"
                                 "1uF 0603 capacitor,30,399-CAP-ND,\n";
  app.drop(path);
  assert(app.shows("Which column says how many there are?"));
  app.press(KeyType::Enter);
  assert(app.shows("Goes to"));
  app.press(KeyType::Down);
  for (int step = 0; step < 20 && !app.shows("See the parts"); ++step) app.press(KeyType::Right);
  assert(app.shows("Count"));
  app.press(KeyType::Enter);
  assert(app.shows("You have these"));
  assert(app.shows("Skipped row 3"));
  assert(folder.count("cap") == 7);
  app.press(KeyType::Enter);
  assert(folder.count("cap") == 37);
  const auto store = folder.load();
  const auto* added = partNamed(store, "10k 0603 resistor");
  assert(added != nullptr && added->quantity == 120 && added->location == "Drawer 4");
}

void testLookEditsAndDeletesTheShownPart() {
  AppFolder folder("look-edit");
  folder.useNewLook();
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

void testLookAddsChangesAndDeletesStorage() {
  AppFolder folder("look-storage");
  folder.useNewLook();
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("2n");
  assert(app.shows("New storage"));
  app.press(KeyType::Enter);
  assert(app.shows("It needs a name"));
  app.press("Drawers");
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

  openAction(app, "Change Drawers");
  retype(app, "Cabinet");
  app.press(KeyType::Enter);
  assert(findStorageByCode(folder.load(), "Cabinet") != nullptr && findStorageByCode(folder.load(), "Drawers") == nullptr);
  openAction(app, "Delete Cabinet");
  app.press(KeyType::Enter);
  assert(folder.load().racks().size() == 1);
  app.press("u");
  assert(findStorageByCode(folder.load(), "Cabinet") != nullptr);
}

void testLookKeepsARackWithParts() {
  AppFolder folder("look-storage-used");
  folder.useNewLook();
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("2");
  openAction(app, "Delete Rack 1");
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

void testLookStartsEmpty() {
  AppFolder folder("look-empty");
  folder.useNewLook();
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

void inventatory_test::registerAppLookTests(TestList& tests) {
  tests.add("app", "LookTakesAndUndoes", testLookTakesAndUndoes);
  tests.add("app", "LookNeverTakesMoreThanThereIs", testLookNeverTakesMoreThanThereIs);
  tests.add("app", "LookKeepsAScanThatComesInBetween", testLookKeepsAScanThatComesInBetween);
  tests.add("app", "LookUndoAsksWhenSomethingElseCameLast", testLookUndoAsksWhenSomethingElseCameLast);
  tests.add("app", "LookMovesAndSwaps", testLookMovesAndSwaps);
  tests.add("app", "LookMoveCanBeCancelled", testLookMoveCanBeCancelled);
  tests.add("app", "LookFindsValues", testLookFindsValues);
  tests.add("app", "LookCollectsAProject", testLookCollectsAProject);
  tests.add("app", "LookCollectingCanEndWithoutTaking", testLookCollectingCanEndWithoutTaking);
  tests.add("app", "LookAnswersAProject", testLookAnswersAProject);
  tests.add("app", "LookUsesAPartThatTheUserHas", testLookUsesAPartThatTheUserHas);
  tests.add("app", "LookChoosesAPartToBuy", testLookChoosesAPartToBuy);
  tests.add("app", "LookOrdersAndReceives", testLookOrdersAndReceives);
  tests.add("app", "LookOpensSettingsLikeAPage", testLookOpensSettingsLikeAPage);
  tests.add("app", "LookChangesSettings", testLookChangesSettings);
  tests.add("app", "LookKeepsQuickLabels", testLookKeepsQuickLabels);
  tests.add("app", "LookStartsForTheFirstTime", testLookStartsForTheFirstTime);
  tests.add("app", "LookConnectsAStore", testLookConnectsAStore);
  tests.add("app", "LookGoesBackInHistory", testLookGoesBackInHistory);
  tests.add("app", "LookTakesBackAMove", testLookTakesBackAMove);
  tests.add("app", "LookAddsToAPartItKnows", testLookAddsToAPartItKnows);
  tests.add("app", "LookFormKeepsAScan", testLookFormKeepsAScan);
  tests.add("app", "LookFormAsksBeforeItDropsWork", testLookFormAsksBeforeItDropsWork);
  tests.add("app", "LookFormKeepsAWrongNumberInItsField", testLookFormKeepsAWrongNumberInItsField);
  tests.add("app", "LookAddsANewPartByHand", testLookAddsANewPartByHand);
  tests.add("app", "LookMakesAnOrganizerFromTheForm", testLookMakesAnOrganizerFromTheForm);
  tests.add("app", "LookFormRefusesATakenSlot", testLookFormRefusesATakenSlot);
  tests.add("app", "LookCountsARack", testLookCountsARack);
  tests.add("app", "LookKeepsCounts", testLookKeepsCounts);
  tests.add("app", "LookCountAndAScan", testLookCountAndAScan);
  tests.add("app", "LookCountsPartsOutsideRacks", testLookCountsPartsOutsideRacks);
  tests.add("app", "LookAddsAnOrder", testLookAddsAnOrder);
  tests.add("app", "LookOrderRowsCanBeChanged", testLookOrderRowsCanBeChanged);
  tests.add("app", "LookLeavesAnOrderOut", testLookLeavesAnOrderOut);
  tests.add("app", "LookOrderIsNotAddedTwice", testLookOrderIsNotAddedTwice);
  tests.add("app", "LookAddsAnOwnPartsList", testLookAddsAnOwnPartsList);
  tests.add("app", "LookEditsAndDeletesTheShownPart", testLookEditsAndDeletesTheShownPart);
  tests.add("app", "LookAddsChangesAndDeletesStorage", testLookAddsChangesAndDeletesStorage);
  tests.add("app", "LookKeepsARackWithParts", testLookKeepsARackWithParts);
  tests.add("app", "LookStartsEmpty", testLookStartsEmpty);
}
