// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Small inventory fixtures used by the tests of more than one area. A fixture used by one area
// stays in that area's file.
#pragma once

#include "core/inventory/Inventory.h"
#include "core/storage/InventorySqlite.h"
#include "support/TestSupport.h"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace inventatory_test {

// DigiKey bag code as the scanner forwards it: an ISO/IEC 15434 Macro 06 envelope.
inline std::string digiKeyBagCode(const std::string& partNumber, const std::string& manufacturerPartNumber) {
  const std::string rs(1, '\x1e');
  const std::string gs(1, '\x1d');
  const std::string eot(1, '\x04');
  return "[)>" + rs + "06" + gs + "P" + partNumber + gs + "1P" + manufacturerPartNumber + gs + "Q1" + rs + eot;
}

// A complete resistor record with fixed timestamps, for merge, history and scanner tests.
inline inventatory::InventoryItem mergeTestItem(const std::string& id, const std::string& name, int quantity) {
  inventatory::InventoryItem item;
  item.id = id;
  item.partName = name;
  item.manufacturer = "Acme";
  item.category = "Resistors";
  item.quantity = quantity;
  item.lastUpdated = 1710000000;
  item.createdAt = 1700000000;
  return item;
}

// A resistor and a capacitor that get a slot in a rack, "10k" and "0.1 µF" for example.
inline inventatory::InventoryItem resistor(const std::string& id, const std::string& value, int quantity) {
  auto item = mergeTestItem(id, "RES " + value + " OHM 1% 1/10W 0603", quantity);
  item.parameters = {{"Resistance", value + "Ohms"}, {"Tolerance", "±1%"}};
  item.vendorMetadata.manufacturerPartNumber = "RC-" + id;
  return item;
}

inline inventatory::InventoryItem capacitor(const std::string& id, const std::string& value, int quantity) {
  auto item = mergeTestItem(id, "CAP CER " + value + " 16V X7R 0603", quantity);
  item.category = "Capacitors";
  item.parameters = {{"Capacitance", value}, {"Voltage - Rated", "16V"}, {"Temperature Coefficient", "X7R"}};
  return item;
}

// A few parts of different kinds, with values, locations and links.
std::vector<inventatory::InventoryItem> makeSampleInventory();

// Refuses one statement of a transaction, as a damaged page of the database would: the Nth one whose text
// contains `sql`, or each of them with kEvery. What the transaction did before it is still there, and only a
// rollback removes it.
//   const FailingStatement refused("INTO inventatory_stock_movements");
class FailingStatement final {
 public:
  static constexpr int kEvery = 0;
  explicit FailingStatement(const std::string& sql, int number = 1);
  ~FailingStatement();
  FailingStatement(const FailingStatement&) = delete;
  FailingStatement& operator=(const FailingStatement&) = delete;
  bool happened() const;
};

inline void dropVersion4Columns(inventatory::SqliteConnection& connection) {
  using namespace inventatory;
  for (const char* column : {"on_the_way", "per_slot", "more_slots"})
    assert(execSql(connection, std::string("ALTER TABLE inventatory_items DROP COLUMN ") + column));
  for (const char* column : {"slot_width", "slot_depth", "slot_height"})
    assert(execSql(connection, std::string("ALTER TABLE inventatory_racks DROP COLUMN ") + column));
}

// Turns a database back into schema version 2, which kept every part again in every commit.
inline void storeAsFullSnapshots(const std::filesystem::path& path) {
  using namespace inventatory;
  SqliteConnection connection;
  assert(openDatabase(path, connection));
  assert(execSql(connection,
                 "CREATE TABLE inventatory_inventory_commit_items (commit_id TEXT NOT NULL, item_id TEXT NOT NULL, "
                 "item_data TEXT NOT NULL, PRIMARY KEY (commit_id, item_id));"
                 "CREATE TABLE inventatory_inventory_commit_racks (commit_id TEXT NOT NULL, rack_id TEXT NOT NULL, "
                 "rack_data TEXT NOT NULL, PRIMARY KEY (commit_id, rack_id));"));
  for (const auto& [kind, column] : std::map<std::string, std::string>{{"item", "items"}, {"rack", "racks"}}) {
    assert(execSql(connection,
                   "INSERT INTO inventatory_inventory_commit_" + column +
                       " SELECT c.commit_id, r.entity_id, "
                       "r.entity_data FROM inventatory_inventory_commits c JOIN inventatory_history_rows r "
                       "ON r.entity_type='" +
                       kind +
                       "' AND r.sequence=(SELECT MAX(n.sequence) FROM "
                       "inventatory_history_rows n WHERE n.entity_type=r.entity_type AND n.entity_id=r.entity_id "
                       "AND n.sequence<=c.sequence) WHERE r.entity_data IS NOT NULL"));
  }
  assert(execSql(connection, "DROP TABLE inventatory_history_rows"));
  dropVersion4Columns(connection);
  assert(execSql(connection, "PRAGMA user_version = 2"));
}

}  // namespace inventatory_test
