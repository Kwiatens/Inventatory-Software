// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/inventory/Inventory.h"
#include "core/racks/SlotFit.h"
#include "core/text/AsciiText.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <optional>
#include <unordered_map>

namespace inventatory {

using namespace std;

bool isOrganizer(const InventatoryRack& rack) { return rackNumberFromCode(rack.code) == 0; }

string rackTitle(const InventatoryRack& rack) {
  return isOrganizer(rack) ? rack.code : "Rack " + to_string(rackNumberFromCode(rack.code));
}

int storageGridRows(const InventatoryRack& rack) {
  return clamp(rack.rows, 0, isOrganizer(rack) ? kOrganizerMaxRows : kRackGridSize);
}

int storageGridColumns(const InventatoryRack& rack) {
  return clamp(rack.columns, 0, isOrganizer(rack) ? kOrganizerMaxColumns : kRackGridSize);
}

namespace {

// A part with more than fits into this many slots is hardly kept loose in them, and gets no more.
constexpr long long kMaxSlotsPerPart = 5;

bool containsAny(const string& text, initializer_list<const char*> values) {
  return any_of(values.begin(), values.end(), [&](const char* value) { return containsInsensitive(text, value); });
}

bool sameRackType(const string& lhs, const string& rhs) { return normalizeKey(lhs) == normalizeKey(rhs); }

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
  static const vector<string> identityParameters = {"mounting type",    "package",
                                                    "package / case",   "supplier device package",
                                                    "size / dimension", "type",
                                                    "function",         "technology",
                                                    "topology",         "transistor type",
                                                    "fet type",         "diode type",
                                                    "sensor type",      "connector type",
                                                    "core processor",   "output type",
                                                    "channel type",     "logic type",
                                                    "amplifier type",   "memory type",
                                                    "reference type",   "filter type"};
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
  return containsAny(text, {"module",    "development board",
                            "dev board", "dev kit",
                            "breakout",  "evaluation board",
                            "esp32",     "esp8266",
                            "to-220",    "to220",
                            "to-247",    "to247",
                            "to-3 ",     "to-3,",
                            "to-126",    "to126",
                            "to-218",    "to218",
                            "to-262",    "to262",
                            "to-263",    "to263",
                            "d2pak",     "d-pak",
                            "dpak",      "power module",
                            u8"ø",       u8"Ø"});
}

bool hasThroughHoleEvidence(const string& text) {
  return containsAny(text, {"through hole", "through-hole", "tht", "radial", "axial", "wire leads", "wire lead",
                            "pc pins", "pc pin", "to-92", "to92", "dip-", "pdip", "cdip"});
}

bool hasSurfaceMountEvidence(const string& text) {
  return containsAny(text, {"surface mount", "surface-mount", "smd", "smt"});
}

bool hasChipPassivePackage(const string& text) {
  return containsAny(text, {"01005", "0201", "0402", "0603", "0805", "1206", "1210", "1806", "1812", "2010", "2512"});
}

bool hasCompactSemiconductorPackage(const string& text) {
  return containsAny(text, {"sot-23", "sot23", "sot-323", "sot323", "sot-363", "sot363", "sc-70", "sc70",
                            "soic",   "sop",   "ssop",    "tssop",  "msop",    "qfn",    "dfn",   "qfp",
                            "tqfp",   "lqfp",  "bga",     "wson",   "vson",    "ucsp",   "csp"});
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
  return category.empty() || category == "unsorted" || category == "unknown" || category == "scanned digikey item";
}

// `smdOnly` leaves out through-hole passives, LEDs, diodes and crystals, which don't go into a rack by themselves.
optional<string> componentTypeFor(const InventoryItem& item, bool smdOnly = true) {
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
  if (smdOnly && !isSmdRackEligible(text)) return nullopt;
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
  return any_of(store.items().begin(), store.items().end(), [&](const InventoryItem& candidate) {
    return &candidate != except && (except == nullptr || candidate.id != except->id) &&
           holdsSlot(candidate, rackId, slot);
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
    if (!item.rackId.empty()) add(item.rackId, item.rackSlot);
    for (const auto& held : item.moreSlots) add(held.rackId, held.slot);
  }

  void add(const string& rackId, const string& slot) { ++counts_[key(rackId, slot)]; }

  // Must be called before the item's slots change.
  void remove(const InventoryItem& item) {
    if (!item.rackId.empty()) remove(item.rackId, item.rackSlot);
    for (const auto& held : item.moreSlots) remove(held.rackId, held.slot);
  }

  // True when a different item holds the slot; `except` is the item being placed.
  bool occupied(const string& rackId, const string& slot, const InventoryItem* except) const {
    const auto found = counts_.find(key(rackId, slot));
    if (found == counts_.end()) return false;
    const bool own = except != nullptr && holdsSlot(*except, rackId, slot);
    return found->second > (own ? 1 : 0);
  }

  int hint(const string& rackId) const {
    const auto found = hints_.find(rackId);
    return found == hints_.end() ? 0 : found->second;
  }
  void setHint(const string& rackId, int value) { hints_[rackId] = value; }

 private:
  static string key(const string& rackId, const string& slot) { return rackId + '\x1f' + toUpper(trim(slot)); }

  void remove(const string& rackId, const string& slot) {
    const auto found = counts_.find(key(rackId, slot));
    if (found != counts_.end() && --found->second <= 0) counts_.erase(found);
    hints_.erase(rackId);  // a slot may have become free
  }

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
  const auto it = find_if(store.racks().begin(), store.racks().end(),
                          [&](const InventatoryRack& rack) { return rack.id == id; });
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
  const auto it = find_if(racks.begin(), racks.end(),
                          [&](const InventatoryRack& rack) { return rack.id == item.rackId; });
  return it == racks.end() ? string() : it->code + "-" + item.rackSlot;
}

vector<ExtraSlot> heldSlots(const InventoryItem& item) {
  vector<ExtraSlot> slots;
  if (item.rackId.empty()) return slots;
  slots.push_back({item.rackId, item.rackSlot});
  slots.insert(slots.end(), item.moreSlots.begin(), item.moreSlots.end());
  return slots;
}

string rackLocationAt(const InventoryItem& item, const vector<InventatoryRack>& racks, size_t index) {
  const auto slots = heldSlots(item);
  if (index >= slots.size()) return {};
  const auto it = find_if(racks.begin(), racks.end(),
                          [&](const InventatoryRack& rack) { return rack.id == slots[index].rackId; });
  return it == racks.end() ? string() : it->code + "-" + slots[index].slot;
}

string rackLocations(const InventoryItem& item, const vector<InventatoryRack>& racks) {
  string all = rackLocation(item, racks);
  for (size_t index = 1; index <= item.moreSlots.size(); ++index) all += ", " + rackLocationAt(item, racks, index);
  return all;
}

string handSlotLocation(const InventoryItem& item, const vector<InventatoryRack>& racks) {
  return rackLocationAt(item, racks, item.moreSlots.size());
}

bool isValidRackSlot(const string& value) {
  int row = 0;
  int column = 0;
  return parseSlot(value, row, column);
}

namespace {

// The kind of rack a part goes to by itself. Through-hole parts of which the size is known count as well, as long as
// they get into a tube or into an organizer of their kind.
optional<string> autoRackType(const InventoryStore& store, const InventoryItem& item) {
  auto kind = componentTypeFor(item);
  if (!kind && partSize(item)) kind = componentTypeFor(item, false);
  if (!kind) return nullopt;
  InventatoryRack printed;
  printed.code = "R1";
  const bool fits = fitsInSlot(item, printed) ||
                    any_of(store.racks().begin(), store.racks().end(), [&](const InventatoryRack& rack) {
                      return isOrganizer(rack) && sameRackType(rack.componentType, *kind) && fitsInSlot(item, rack);
                    });
  return fits ? kind : nullopt;
}

// The first free slot of this kind that the part gets into, in a new rack when all are full. Nothing when no rack
// code is left or the part gets into no tube.
optional<ExtraSlot> takeFreeSlot(InventoryStore& store, const InventoryItem& item, const string& componentType,
                                 SlotIndex& slots) {
  vector<InventatoryRack*> compatible;
  for (auto& rack : store.racks())
    if (sameRackType(rack.componentType, componentType) && fitsInSlot(item, rack)) compatible.push_back(&rack);
  // An organizer the user gave this part type is filled before the numbered racks.
  stable_sort(compatible.begin(), compatible.end(), [](const InventatoryRack* lhs, const InventatoryRack* rhs) {
    const bool lhsOrganizer = isOrganizer(*lhs);
    if (lhsOrganizer != isOrganizer(*rhs)) return lhsOrganizer;
    return rackNumber(lhs->code) < rackNumber(rhs->code);
  });
  for (auto* rack : compatible) {
    const auto slot = firstFreeSlot(slots, *rack);
    if (!slot.empty()) return ExtraSlot{rack->id, slot};
  }

  int nextNumber = 1;
  for (const auto& rack : store.racks()) {
    const int number = rackNumber(rack.code);
    if (number < nextNumber) continue;
    // No rack code follows R2147483647; stay pending rather than wrap into a duplicate.
    if (number == numeric_limits<int>::max()) return nullopt;
    nextNumber = number + 1;
  }
  InventatoryRack rack;
  rack.id = makeId();
  rack.code = "R" + to_string(nextNumber);
  rack.componentType = componentType;
  rack.createdAt = time(nullptr);
  if (!fitsInSlot(item, rack)) return nullopt;
  store.racks().push_back(rack);
  return ExtraSlot{rack.id, "A1"};
}

bool reconcileRackAssignmentWithIndex(InventoryStore& store, InventoryItem& item, SlotIndex& slots) {
  if (item.rackAssignment != RackAssignmentMode::Automatic) return false;
  const auto componentType = autoRackType(store, item);
  auto* currentRack = findRack(store, item.rackId);
  const auto release = [&] {
    slots.remove(item);
    item.rackId.clear();
    item.rackSlot.clear();
    item.moreSlots.clear();
  };
  if (!componentType) {
    if (hasPlaceholderCategory(item)) {
      // Not classifiable yet: stay Automatic with no slot, so a later reconcile places it once
      // enrichment adds a category. Unassigned is for parts that cannot be racked or opted out.
      const bool pending = !item.rackId.empty() || !item.rackSlot.empty();
      release();
      return pending;
    }
    const bool changed = item.rackAssignment != RackAssignmentMode::Unassigned || !item.rackId.empty() ||
                         !item.rackSlot.empty();
    release();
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

  release();
  const auto free = takeFreeSlot(store, item, *componentType, slots);
  if (!free) return false;
  item.rackId = free->rackId;
  item.rackSlot = free->slot;
  item.rackAssignment = RackAssignmentMode::Manual;
  slots.add(item.rackId, item.rackSlot);
  return true;
}

// How many slots the count needs, as far as the estimate says.
size_t slotsWanted(const InventoryItem& item) {
  const long long each = piecesPerTube(item);
  if (each <= 0 || item.quantity <= 0) return 1;
  return static_cast<size_t>(min(kMaxSlotsPerPart, (item.quantity - 1) / each + 1));
}

// How many slots after the first one the part gets. Only more pieces, another limit or a first slot add any. Fewer
// pieces only free them, and otherwise they stay, so that opening an old file invents no tubes. An organizer only
// gets the note, but tubes the part has in printed racks are still where they were.
size_t laterSlotsWanted(const InventoryItem& item, const InventatoryRack* first, const InventoryItem* before) {
  if (first == nullptr) return 0;
  const size_t held = item.moreSlots.size();
  const size_t needed = slotsWanted(item) - 1;
  if (!isOrganizer(*first)) {
    if (before == nullptr || before->rackId.empty() || before->perSlot != item.perSlot) return needed;
    if (item.quantity > before->quantity) return max(needed, held);
  }
  if (before == nullptr || item.quantity < before->quantity) return min(needed, held);
  return held;
}

// Gives a part with a slot as many later ones as laterSlotsWanted() says. Pieces are taken from the last one, so
// that one is freed first. `before` is the part as it was saved, nullptr for a new one.
bool fitExtraSlots(InventoryStore& store, InventoryItem& item, const InventoryItem* before, SlotIndex& slots) {
  const auto* first = findRack(store, item.rackId);
  if (first == nullptr && item.moreSlots.empty()) return false;
  const size_t wanted = laterSlotsWanted(item, first, before);
  // Copied, because a new rack moves the list of racks. New tubes are only for the kind of the first one's rack.
  const string componentType = first == nullptr ? string() : first->componentType;

  const auto held = item.moreSlots;
  slots.remove(item);
  item.moreSlots.clear();
  slots.add(item);
  const auto take = [&](const ExtraSlot& held) {
    item.moreSlots.push_back(held);
    slots.add(held.rackId, held.slot);
  };
  for (const auto& slot : held) {
    const auto* rack = findRack(store, slot.rackId);
    if (item.moreSlots.size() < wanted && rack != nullptr && rackSupportsSlot(*rack, slot.slot) &&
        !slots.occupied(slot.rackId, slot.slot, nullptr))
      take(slot);
  }
  while (item.moreSlots.size() < wanted) {
    const auto free = takeFreeSlot(store, item, componentType, slots);
    if (!free) break;
    take(*free);
  }
  return item.moreSlots != held;
}

}  // namespace

bool reconcileRackAssignment(InventoryStore& store, InventoryItem& item) {
  SlotIndex slots(store);
  return reconcileRackAssignmentWithIndex(store, item, slots);
}

bool reconcileExtraSlots(InventoryStore& store, InventoryItem& item, const InventoryItem& before) {
  SlotIndex slots(store);
  return fitExtraSlots(store, item, &before, slots);
}

bool reconcileRackAssignments(InventoryStore& store, const InventoryStore* before) {
  // One index for the whole pass; a per-part index made large imports cubic.
  SlotIndex slots(store);
  bool changed = false;
  for (auto& item : store.items()) changed = reconcileRackAssignmentWithIndex(store, item, slots) || changed;
  unordered_map<string, const InventoryItem*> saved;
  if (before != nullptr) {
    for (const auto& item : before->items()) saved.emplace(item.id, &item);
  }
  // After every part has its first slot, so that an extra one never takes a part's first.
  for (auto& item : store.items()) {
    const auto old = saved.find(item.id);
    changed = fitExtraSlots(store, item, old == saved.end() ? nullptr : old->second, slots) || changed;
  }
  return changed;
}

bool storageHasSlot(const InventatoryRack& rack, const string& slot) { return rackSupportsSlot(rack, slot); }

int rackNumberFromCode(const string& code) { return rackNumber(code); }

string rackSlotLabel(int row, int column) {
  if (row < 0 || row >= kOrganizerMaxRows || column < 0 || column >= kOrganizerMaxColumns) return {};
  return string(1, static_cast<char>('A' + row)) + to_string(column + 1);
}

bool holdsSlot(const InventoryItem& item, const string& rackId, const string& slot) {
  const auto wanted = toUpper(trim(slot));
  const auto is = [&](const string& heldRack, const string& held) {
    return heldRack == rackId && toUpper(trim(held)) == wanted;
  };
  return is(item.rackId, item.rackSlot) || any_of(item.moreSlots.begin(), item.moreSlots.end(),
                                                  [&](const ExtraSlot& held) { return is(held.rackId, held.slot); });
}

size_t rackOccupiedSlotCount(const InventoryStore& store, const InventatoryRack& rack) {
  size_t count = 0;
  for (const auto& item : store.items()) {
    if (item.rackId == rack.id && rackSupportsSlot(rack, item.rackSlot)) ++count;
    count += static_cast<size_t>(count_if(item.moreSlots.begin(), item.moreSlots.end(), [&](const ExtraSlot& held) {
      return held.rackId == rack.id && rackSupportsSlot(rack, held.slot);
    }));
  }
  return count;
}

InventoryItem* itemAtRackSlot(InventoryStore& store, const string& rackId, const string& slot) {
  const auto it = find_if(store.items().begin(), store.items().end(),
                          [&](const InventoryItem& item) { return holdsSlot(item, rackId, slot); });
  return it == store.items().end() ? nullptr : &*it;
}

const InventoryItem* itemAtRackSlot(const InventoryStore& store, const string& rackId, const string& slot) {
  const auto it = find_if(store.items().begin(), store.items().end(),
                          [&](const InventoryItem& item) { return holdsSlot(item, rackId, slot); });
  return it == store.items().end() ? nullptr : &*it;
}

bool rackIsForAnotherKind(const InventatoryRack& rack, const InventoryItem& item) {
  const auto kind = componentTypeFor(item, false);
  return kind && !trim(rack.componentType).empty() && !sameRackType(rack.componentType, *kind);
}

bool moveItemToRackSlot(InventoryStore& store, InventoryItem& item, const InventatoryRack& rack, const string& slot,
                        string& error) {
  error.clear();
  if (!isValidRackSlot(slot)) {
    error = "A slot is a letter and a number, such as B4";
    return false;
  }
  if (!rackSupportsSlot(rack, slot)) {
    error = rack.code + " has no slot " + toUpper(trim(slot));
    return false;
  }
  if (slotOccupied(store, rack.id, slot, &item)) {
    error = rack.code + "-" + slot + " is already occupied";
    return false;
  }
  item.rackId = rack.id;
  item.rackSlot = toUpper(trim(slot));
  // Moved onto one of its own extra slots, that one is the first now.
  item.moreSlots.erase(remove_if(item.moreSlots.begin(), item.moreSlots.end(),
                                 [&](const ExtraSlot& held) {
                                   return held.rackId == rack.id && toUpper(trim(held.slot)) == item.rackSlot;
                                 }),
                       item.moreSlots.end());
  item.rackAssignment = RackAssignmentMode::Manual;
  return true;
}

bool unassignItemFromRack(InventoryItem& item) {
  const bool changed = item.rackAssignment != RackAssignmentMode::Unassigned || !item.rackId.empty() ||
                       !item.rackSlot.empty();
  item.rackId.clear();
  item.rackSlot.clear();
  item.moreSlots.clear();
  item.rackAssignment = RackAssignmentMode::Unassigned;
  return changed;
}

}  // namespace inventatory
