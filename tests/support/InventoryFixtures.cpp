// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/InventoryFixtures.h"

using namespace std;

namespace inventatory_test {

using namespace inventatory;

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
      1710000000,
      "",
      0,
      "",
      "",
      "",
      RackAssignmentMode::Automatic,
      "",
      {},
      {},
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
      1710000100,
      "",
      0,
      "",
      "",
      "",
      RackAssignmentMode::Automatic,
      "",
      {},
      {},
  });

  ensureInventoryIdentifiers(items);
  return items;
}

namespace {

string refusedSql;
int statementsUntilRefused = 0;
bool refuseEvery = false;

int refusingStep(sqlite3_stmt* statement) {
  const char* sql = sqlite3_sql(statement);
  if (sql != nullptr && string(sql).find(refusedSql) != string::npos &&
      (--statementsUntilRefused == 0 || refuseEvery)) {
    return SQLITE_ERROR;
  }
  return sqlite3_step(statement);
}

}  // namespace

FailingStatement::FailingStatement(const string& sql, int number) {
  assert(sqliteApi().step == &sqlite3_step);
  refusedSql = sql;
  refuseEvery = number == kEvery;
  statementsUntilRefused = refuseEvery ? 1 : number;
  sqliteApi().step = refusingStep;
}

FailingStatement::~FailingStatement() { sqliteApi().step = &sqlite3_step; }

bool FailingStatement::happened() const { return statementsUntilRefused <= 0; }

}  // namespace inventatory_test
