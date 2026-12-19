// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Rack classification, allocation, and manual placement validation.

#include "core/inventory/Inventory.h"
#include "core/text/AsciiText.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <optional>
#include <unordered_map>

namespace inventatory {

using namespace std;

bool isOrganizer(const InventatoryRack& rack) {
  return rackNumberFromCode(rack.code) == 0;
}

int storageGridRows(const InventatoryRack& rack) {
  return clamp(rack.rows, 0, isOrganizer(rack) ? kOrganizerMaxRows : kRackGridSize);
}

int storageGridColumns(const InventatoryRack& rack) {
  return clamp(rack.columns, 0, isOrganizer(rack) ? kOrganizerMaxColumns : kRackGridSize);
}

namespace {

bool containsAny(const string& text, initializer_list<const char*> values) {
  return any_of(values.begin(), values.end(), [&](const char* value) { return containsInsensitive(text, value); });
}

string normalizedRackType(string value) {
  value = toLower(trim(value));
  value.erase(remove_if(value.begin(), value.end(), [](unsigned char ch) { return !isalnum(ch); }), value.end());
  return value;
}

bool sameRackType(const string& lhs, const string& rhs) {
  return normalizedRackType(lhs) == normalizedRackType(rhs);
}

// True when the word stands alone in the text, so "led" is an LED and not the end of "controlled".
bool containsWord(const string& text, const string& word) {
  for (auto at = text.find(word); at != string::npos; at = text.find(word, at + 1)) {
    const bool startsWord = at == 0 || !isalnum(static_cast<unsigned char>(text[at - 1]));
    const auto end = at + word.size();
    const bool endsWord = end >= text.size() || !isalnum(static_cast<unsigned char>(text[end]));
    if (startsWord && endsWord) return true;
  }
  return false;
}

// Text saying what a part is: category, name, notes, tags and identity parameters. Spec lists
// are left out, since "Interface: CAN, I2C" would make a microcontroller a bus part.
string classificationText(const InventoryItem& item) {
  static const vector<string> identityParameters = {
      "mounting type", "package", "package / case", "supplier device package", "size / dimension", "type", "function",
      "technology", "topology", "transistor type", "fet type", "diode type", "sensor type", "connector type",
      "core processor", "output type", "channel type", "logic type", "amplifier type", "memory type", "reference type",
      "filter type"};
  string text = item.category + " " + item.partName + " " + item.notes;
  for (const auto& tag : item.tags) text += " " + tag;
  for (const auto& parameter : item.parameters) {
    const auto name = toLower(trim(parameter.name));
    if (find(identityParameters.begin(), identityParameters.end(), name) != identityParameters.end()) {
      text += " " + parameter.name + " " + parameter.value;
    }
  }
  return toLower(text);
}

bool isBulky(const string& text) {
  // A diameter mark ("Ø8x10.2mm") means a can, which racks do not hold.
  return containsAny(text, {"module", "development board", "dev board", "dev kit", "breakout", "evaluation board",
                            "esp32", "esp8266", "to-220", "to220", "to-247", "to247", "to-3 ", "to-3,",
                            "to-126", "to126", "to-218", "to218", "to-262", "to262", "to-263", "to263",
                            "d2pak", "d-pak", "dpak", "power module", u8"ø", u8"Ø"});
}

bool hasThroughHoleEvidence(const string& text) {
  return containsAny(text, {"through hole", "through-hole", "tht", "radial", "axial", "wire leads", "wire lead",
                            "pc pins", "pc pin", "to-92", "to92", "dip-", "pdip", "cdip"});
}

bool hasSurfaceMountEvidence(const string& text) {
  return containsAny(text, {"surface mount", "surface-mount", "smd", "smt"});
}

bool hasChipPassivePackage(const string& text) {
  return containsAny(text, {"01005", "0201", "0402", "0603", "0805", "1206", "1210", "1806", "1812", "2010",
                            "2512"});
}

bool hasCompactSemiconductorPackage(const string& text) {
  return containsAny(text, {"sot-23", "sot23", "sot-323", "sot323", "sot-363", "sot363", "sc-70", "sc70",
                            "soic", "sop", "ssop", "tssop", "msop", "qfn", "dfn", "qfp", "tqfp", "lqfp",
                            "bga", "wson", "vson", "ucsp", "csp"});
}

bool hasCompactDiscretePackage(const string& text) {
  return containsAny(text, {"sod-123", "sod123", "sod-323", "sod323", "sod-523", "sod523", "sma", "smb", "smc",
                            "mini-melf", "minimelf"});
}

bool isSmdRackEligible(const string& text) {
  return !isBulky(text) && !hasThroughHoleEvidence(text) &&
         (hasSurfaceMountEvidence(text) || hasChipPassivePackage(text) || hasCompactSemiconductorPackage(text) ||
          hasCompactDiscretePackage(text));
}

// Placeholder category (a scan, or an import awaiting metadata): the part stays pending.
bool hasPlaceholderCategory(const InventoryItem& item) {
  const auto category = toLower(trim(item.category));
  return category.empty() || category == "unsorted" || category == "unknown" ||
         category == "scanned digikey item";
}

optional<string> componentTypeFor(const InventoryItem& item) {
  const auto text = classificationText(item);
  if (containsAny(text, {"fuse", "fuses"})) return "Fuses";
  if (containsAny(text, {"connector", "connectors"})) return "Connectors";
  if (containsAny(text, {"transistor", "transistors", "mosfet", " fet", "bjt", "npn", "pnp"})) {
    return "Transistors";
  }
  if (containsAny(text, {"integrated circuit", "integrated circuits", "microcontroller", " mcu", "logic", "memory",
                         "op amp", "op-amp", "amplifier", "regulator", "power management", "converter ic",
                         "switching regulator", "buck", "boost", "step-down", "step-up", "pmic"})) {
    return "Integrated Circuits";
  }
  if (!isSmdRackEligible(text)) return nullopt;
  if (containsAny(text, {"resistor", "resistors"})) return "Resistors";
  if (containsAny(text, {"capacitor", "capacitors"})) return "Capacitors";
  if (containsAny(text, {"inductor", "inductors", "choke", "coil"})) return "Inductors";
  // Checked before diodes: a TME LED is listed with "Diode Type" LED.
  if (containsAny(text, {"indicator", "indicators", "light emitting"}) || containsWord(text, "led") ||
      containsWord(text, "leds")) {
    return "Indicators";
  }
  if (containsAny(text, {"diode", "diodes", "rectifier", "schottky", "zener", "tvs"})) return "Diodes";
  if (containsAny(text, {"crystal", "oscillator", "resonator"})) {
    return "Timing";
  }
  return nullopt;
}

int rackNumber(const string& code) {
  if (code.size() < 2 || asciiToUpper(static_cast<unsigned char>(code.front())) != 'R') return 0;
  int result = 0;
  for (size_t index = 1; index < code.size(); ++index) {
    const auto character = static_cast<unsigned char>(code[index]);
    if (!isdigit(character)) return 0;
    const int digit = static_cast<int>(character - '0');
    if (result > (numeric_limits<int>::max() - digit) / 10) return 0;
    result = result * 10 + digit;
  }
  return result;
}

bool slotOccupied(const InventoryStore& store, const string& rackId, const string& slot, const InventoryItem* except) {
  const auto normalizedSlot = toUpper(trim(slot));
  return any_of(store.items().begin(), store.items().end(), [&](const InventoryItem& candidate) {
    return &candidate != except && (except == nullptr || candidate.id != except->id) &&
           candidate.rackId == rackId && toUpper(trim(candidate.rackSlot)) == normalizedSlot;
  });
}

// Slot occupancy, built once per pass and keyed by rack id and normalized slot. `hints` holds, per
// rack, the first slot that may still be free.
class SlotIndex {
 public:
  explicit SlotIndex(const InventoryStore& store) {
    for (const auto& item : store.items()) add(item);
  }

  void add(const InventoryItem& item) {
    if (item.rackId.empty()) return;
    ++counts_[key(item.rackId, item.rackSlot)];
  }

  // Must be called before the item's rackId/rackSlot change.
  void remove(const InventoryItem& item) {
    if (item.rackId.empty()) return;
    const auto found = counts_.find(key(item.rackId, item.rackSlot));
    if (found != counts_.end() && --found->second <= 0) counts_.erase(found);
    hints_.erase(item.rackId);  // a slot may have become free
  }

  // True when a different item holds the slot; `except` is the item being placed.
  bool occupied(const string& rackId, const string& slot, const InventoryItem* except) const {
    const auto found = counts_.find(key(rackId, slot));
    if (found == counts_.end()) return false;
    int holders = found->second;
    if (except != nullptr && !except->rackId.empty() && key(except->rackId, except->rackSlot) == found->first) {
      --holders;
    }
    return holders > 0;
  }

  int hint(const string& rackId) const {
    const auto found = hints_.find(rackId);
    return found == hints_.end() ? 0 : found->second;
  }
  void setHint(const string& rackId, int value) { hints_[rackId] = value; }

 private:
  static string key(const string& rackId, const string& slot) { return rackId + '\x1f' + toUpper(trim(slot)); }

  unordered_map<string, int> counts_;
  unordered_map<string, int> hints_;
};

// Parses "B4" into row 1 and column 4 (one-based). Columns have no leading zero.
bool parseSlot(const string& value, int& row, int& column) {
  const auto slot = toUpper(trim(value));
  if (slot.size() < 2 || slot.size() > 3 || slot.front() < 'A' || slot.front() > 'Z' || slot[1] == '0') return false;
  column = 0;
  for (size_t index = 1; index < slot.size(); ++index) {
    if (!isdigit(static_cast<unsigned char>(slot[index]))) return false;
    column = column * 10 + (slot[index] - '0');
  }
  row = slot.front() - 'A';
  return column >= 1 && column <= kOrganizerMaxColumns;
}

bool rackSupportsSlot(const InventatoryRack& rack, const string& slot) {
  int row = 0;
  int column = 0;
  if (!parseSlot(slot, row, column)) return false;
  // Persisted dimensions are clamped to the grid the UI can address, so corrupt or legacy values
  // cannot produce invalid letters or unbounded loops.
  return row < storageGridRows(rack) && column <= storageGridColumns(rack);
}

// The first free slot of `rack` in row-major order (A1, A2, ... B1, ...), or empty when it is full.
string firstFreeSlot(SlotIndex& index, const InventatoryRack& rack) {
  const int rows = storageGridRows(rack);
  const int columns = storageGridColumns(rack);
  const int total = rows * columns;
  for (int position = index.hint(rack.id); position < total; ++position) {
    const string slot = rackSlotLabel(position / columns, position % columns);
    if (!index.occupied(rack.id, slot, nullptr)) {
      index.setHint(rack.id, position);
      return slot;
    }
  }
  index.setHint(rack.id, total);
  return {};
}

InventatoryRack* findRack(InventoryStore& store, const string& id) {
  const auto it = find_if(store.racks().begin(), store.racks().end(), [&](const InventatoryRack& rack) { return rack.id == id; });
  return it == store.racks().end() ? nullptr : &*it;
}

}  // namespace

string rackAssignmentModeName(RackAssignmentMode mode) {
  if (mode == RackAssignmentMode::Manual) return "manual";
  if (mode == RackAssignmentMode::Unassigned) return "unassigned";
  return "automatic";
}

RackAssignmentMode parseRackAssignmentMode(const string& value) {
  const auto lowered = toLower(trim(value));
  if (lowered == "manual") return RackAssignmentMode::Manual;
  if (lowered == "unassigned") return RackAssignmentMode::Unassigned;
  return RackAssignmentMode::Automatic;
}

string rackLocation(const InventoryItem& item, const vector<InventatoryRack>& racks) {
  if (item.rackId.empty() || item.rackSlot.empty()) return {};
  const auto it = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& rack) { return rack.id == item.rackId; });
  return it == racks.end() ? string() : it->code + "-" + item.rackSlot;
}

bool isValidRackSlot(const string& value) {
  int row = 0;
  int column = 0;
  return parseSlot(value, row, column);
}

namespace {

bool reconcileRackAssignmentWithIndex(InventoryStore& store, InventoryItem& item, SlotIndex& slots) {
  if (item.rackAssignment != RackAssignmentMode::Automatic) return false;
  const auto componentType = componentTypeFor(item);
  auto* currentRack = findRack(store, item.rackId);
  if (!componentType) {
    if (hasPlaceholderCategory(item)) {
      // Not classifiable yet: stay Automatic with no slot, so a later reconcile places it once
      // enrichment adds a category. Unassigned is for parts that cannot be racked or opted out.
      const bool pending = !item.rackId.empty() || !item.rackSlot.empty();
      slots.remove(item);
      item.rackId.clear();
      item.rackSlot.clear();
      return pending;
    }
    const bool changed = item.rackAssignment != RackAssignmentMode::Unassigned || !item.rackId.empty() ||
                         !item.rackSlot.empty();
    slots.remove(item);
    item.rackId.clear();
    item.rackSlot.clear();
    item.rackAssignment = RackAssignmentMode::Unassigned;
    return changed;
  }
  if (currentRack != nullptr && sameRackType(currentRack->componentType, *componentType) &&
      rackSupportsSlot(*currentRack, item.rackSlot) && !slots.occupied(item.rackId, item.rackSlot, &item)) {
    const auto canonicalSlot = toUpper(trim(item.rackSlot));
    const bool changed = item.rackSlot != canonicalSlot;
    item.rackSlot = canonicalSlot;
    return changed;
  }

  slots.remove(item);
  item.rackId.clear();
  item.rackSlot.clear();
  vector<InventatoryRack*> compatible;
  for (auto& rack : store.racks())
    if (sameRackType(rack.componentType, *componentType)) compatible.push_back(&rack);
  // An organizer the user gave this part type is filled before the numbered racks.
  stable_sort(compatible.begin(), compatible.end(), [](const InventatoryRack* lhs, const InventatoryRack* rhs) {
    const bool lhsOrganizer = isOrganizer(*lhs);
    if (lhsOrganizer != isOrganizer(*rhs)) return lhsOrganizer;
    return rackNumber(lhs->code) < rackNumber(rhs->code);
  });
  for (auto* rack : compatible) {
    const auto slot = firstFreeSlot(slots, *rack);
    if (!slot.empty()) {
      item.rackId = rack->id;
      item.rackSlot = slot;
      item.rackAssignment = RackAssignmentMode::Manual;
      slots.add(item);
      return true;
    }
  }

  int nextNumber = 1;
  for (const auto& rack : store.racks()) {
    const int number = rackNumber(rack.code);
    if (number < nextNumber) continue;
    if (number == numeric_limits<int>::max()) {
      // No rack code follows R2147483647; stay pending rather than wrap into a duplicate.
      return false;
    }
    nextNumber = number + 1;
  }
  InventatoryRack rack;
  rack.id = makeId();
  rack.code = "R" + to_string(nextNumber);
  rack.componentType = *componentType;
  rack.createdAt = time(nullptr);
  store.racks().push_back(rack);
  item.rackId = rack.id;
  item.rackSlot = "A1";
  item.rackAssignment = RackAssignmentMode::Manual;
  slots.add(item);
  return true;
}

}  // namespace

bool reconcileRackAssignment(InventoryStore& store, InventoryItem& item) {
  if (item.rackAssignment != RackAssignmentMode::Automatic) return false;
  SlotIndex slots(store);
  return reconcileRackAssignmentWithIndex(store, item, slots);
}

bool reconcileRackAssignments(InventoryStore& store) {
  // One index for the whole pass; a per-part index made large imports cubic.
  SlotIndex slots(store);
  bool changed = false;
  for (auto& item : store.items()) changed = reconcileRackAssignmentWithIndex(store, item, slots) || changed;
  return changed;
}

bool setManualRackLocation(InventoryStore& store, InventoryItem& item, const string& value, string& error) {
  const auto requested = trim(value);
  error.clear();
  if (requested.empty()) {
    item.rackId.clear();
    item.rackSlot.clear();
    item.rackAssignment = RackAssignmentMode::Unassigned;
    return true;
  }
  if (toLower(requested) == "auto") {
    item.rackId.clear();
    item.rackSlot.clear();
    item.rackAssignment = RackAssignmentMode::Automatic;
    return true;
  }
  const auto dash = requested.rfind('-');
  if (dash == string::npos) {
    error = "Use R3-E3, AUTO, or leave blank";
    return false;
  }
  const auto code = toLower(trim(requested.substr(0, dash)));
  auto slot = toLower(trim(requested.substr(dash + 1)));
  transform(slot.begin(), slot.end(), slot.begin(), [](unsigned char ch) { return static_cast<char>(asciiToUpper(ch)); });
  if (!isValidRackSlot(slot)) {
    error = "A slot is a letter and a number, such as B4";
    return false;
  }
  const auto rack = find_if(store.racks().begin(), store.racks().end(), [&](const InventatoryRack& candidate) {
    return toLower(candidate.code) == code;
  });
  if (rack == store.racks().end()) {
    error = "Rack " + requested.substr(0, dash) + " does not exist";
    return false;
  }
  if (!rackSupportsSlot(*rack, slot)) {
    error = rack->code + " does not contain slot " + slot;
    return false;
  }
  if (slotOccupied(store, rack->id, slot, &item)) {
    error = rack->code + "-" + slot + " is already occupied";
    return false;
  }
  item.rackId = rack->id;
  item.rackSlot = slot;
  item.rackAssignment = RackAssignmentMode::Manual;
  return true;
}

bool storageHasSlot(const InventatoryRack& rack, const string& slot) {
  return rackSupportsSlot(rack, slot);
}

int rackNumberFromCode(const string& code) {
  return rackNumber(code);
}

string rackSlotLabel(int row, int column) {
  if (row < 0 || row >= kOrganizerMaxRows || column < 0 || column >= kOrganizerMaxColumns) return {};
  return string(1, static_cast<char>('A' + row)) + to_string(column + 1);
}

size_t rackOccupiedSlotCount(const InventoryStore& store, const InventatoryRack& rack) {
  return static_cast<size_t>(count_if(store.items().begin(), store.items().end(), [&](const InventoryItem& item) {
    return item.rackId == rack.id && rackSupportsSlot(rack, item.rackSlot);
  }));
}

InventoryItem* itemAtRackSlot(InventoryStore& store, const string& rackId, const string& slot) {
  const auto normalizedSlot = trim(slot);
  const auto it = find_if(store.items().begin(), store.items().end(), [&](const InventoryItem& item) {
    return item.rackId == rackId && toUpper(trim(item.rackSlot)) == toUpper(normalizedSlot);
  });
  return it == store.items().end() ? nullptr : &*it;
}

const InventoryItem* itemAtRackSlot(const InventoryStore& store, const string& rackId, const string& slot) {
  const auto normalizedSlot = trim(slot);
  const auto it = find_if(store.items().begin(), store.items().end(), [&](const InventoryItem& item) {
    return item.rackId == rackId && toUpper(trim(item.rackSlot)) == toUpper(normalizedSlot);
  });
  return it == store.items().end() ? nullptr : &*it;
}

bool moveItemToRackSlot(InventoryStore& store, InventoryItem& item, const InventatoryRack& rack, const string& slot,
                        string& error) {
  error.clear();
  if (!isValidRackSlot(slot)) {
    error = "A slot is a letter and a number, such as B4";
    return false;
  }
  if (!rackSupportsSlot(rack, slot)) {
    error = rack.code + " does not contain slot " + toUpper(trim(slot));
    return false;
  }
  if (slotOccupied(store, rack.id, slot, &item)) {
    error = rack.code + "-" + slot + " is already occupied";
    return false;
  }
  item.rackId = rack.id;
  item.rackSlot = toUpper(trim(slot));
  item.rackAssignment = RackAssignmentMode::Manual;
  return true;
}

bool unassignItemFromRack(InventoryItem& item) {
  const bool changed = item.rackAssignment != RackAssignmentMode::Unassigned || !item.rackId.empty() ||
                       !item.rackSlot.empty();
  item.rackId.clear();
  item.rackSlot.clear();
  item.rackAssignment = RackAssignmentMode::Unassigned;
  return changed;
}

bool restoreAutomaticRackAssignment(InventoryStore& store, InventoryItem& item) {
  item.rackId.clear();
  item.rackSlot.clear();
  item.rackAssignment = RackAssignmentMode::Automatic;
  return reconcileRackAssignment(store, item);
}

}  // namespace inventatory
