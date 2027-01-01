// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The fields of a part: what each one reads and writes, and saving a part that was added, copied or edited.
// PartFormPage.cpp draws the form.

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "core/inventory/InventoryMerge.h"
#include "core/inventory/VendorProvider.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <limits>
#include <sstream>
#include <unordered_set>

namespace inventatory {

using namespace std;
using namespace app_actions;

namespace {

struct TypeFieldSpec {
  const char* label;
  vector<string> names;  // saved under the first, read from any
};

struct CategoryFields {
  vector<const char*> categoryWords;
  vector<TypeFieldSpec> fields;
};

// The names match the ones the detail panel and the closest-value search already read.
const vector<CategoryFields>& categoryFieldTable() {
  static const vector<string> package = {"Package / Case", "Package Case", "Case / Package", "Supplier Device Package",
                                         "Package"};
  static const vector<CategoryFields> table = {
      {{"resistor"},
       {{"Resistance", {"Resistance", "Value"}},
        {"Package", package},
        {"Tolerance", {"Tolerance"}},
        {"Power", {"Power (Watts)", "Power Dissipation", "Power Rating", "Power"}}}},
      {{"capacitor"},
       {{"Capacitance", {"Capacitance", "Value"}},
        {"Voltage", {"Voltage - Rated", "Rated Voltage", "Operating Voltage", "Voltage"}},
        {"Package", package},
        {"Tolerance", {"Tolerance"}}}},
      {{"inductor", "choke", "coil"},
       {{"Inductance", {"Inductance", "Value"}},
        {"Current", {"Current Rating (Amps)", "Current Rating", "Current"}},
        {"Package", package}}},
      {{"crystal", "oscillator", "resonator"}, {{"Frequency", {"Frequency"}}, {"Package", package}}},
      {{"led", "indicator"}, {{"Color", {"Color"}}, {"Package", package}}},
  };
  return table;
}

const CategoryFields* categoryFieldsFor(const string& category) {
  const auto lowered = toLower(category);
  for (const auto& group : categoryFieldTable()) {
    for (const auto* word : group.categoryWords) {
      if (lowered.find(word) != string::npos) return &group;
    }
  }
  return nullptr;
}

Parameter* findNamedParameter(vector<Parameter>& parameters, const vector<string>& names) {
  for (const auto& name : names) {
    for (auto& parameter : parameters) {
      if (toLower(trim(parameter.name)) == toLower(name)) return &parameter;
    }
  }
  return nullptr;
}

const Parameter* findNamedParameter(const vector<Parameter>& parameters, const vector<string>& names) {
  return findNamedParameter(const_cast<vector<Parameter>&>(parameters), names);
}

void setNamedParameter(vector<Parameter>& parameters, const vector<string>& names, const string& value) {
  auto* existing = findNamedParameter(parameters, names);
  if (value.empty()) {
    if (existing != nullptr) {
      parameters.erase(parameters.begin() + (existing - parameters.data()));
    }
    return;
  }
  if (existing != nullptr) {
    existing->value = value;
  } else {
    parameters.push_back({names.front(), value});
  }
}

}  // namespace

vector<App::FieldOption> App::fieldOptions() const {
  vector<FieldOption> options = {
      {"Name", EditField::PartName},
      {"Quantity", EditField::Quantity},
      {"Storage", EditField::Storage},
      {"Category", EditField::Category},
  };
  if (const auto* group = categoryFieldsFor(workingCopy_.item.category)) {
    for (const auto& spec : group->fields) options.push_back({spec.label, EditField::TypeParameter, spec.names});
  }
  options.push_back({"Notes", EditField::Notes});
  options.push_back({"Manufacturer", EditField::Manufacturer});
  options.push_back({"Part number", EditField::PartNumber});
  options.push_back({"Reorder at", EditField::ReorderThreshold});
  options.push_back({"Per slot", EditField::PerSlot});
  options.push_back({"Vendor", EditField::VendorSource});
  options.push_back({"Parameters", EditField::Parameters});
  options.push_back({"Tags", EditField::Tags});
  options.push_back({"Label text", EditField::LabelOverride});
  options.push_back({"DigiKey part", EditField::DigiKeyPart});
  options.push_back({"TME part", EditField::TmeSymbol});
  options.push_back({"Datasheet URL", EditField::DatasheetUrl});
  options.push_back({"Product URL", EditField::ProductUrl});
  options.push_back({"SKU", EditField::Sku});
  return options;
}

string App::currentFieldValue(const FieldOption& option) const { return partFieldValue(workingCopy_.item, option); }

string App::partFieldValue(const InventoryItem& item, const FieldOption& option) const {
  switch (option.field) {
    case EditField::PartName: return item.partName;
    case EditField::Manufacturer: return item.manufacturer;
    case EditField::Category: return item.category;
    case EditField::Quantity: return to_string(item.quantity);
    case EditField::ReorderThreshold: return to_string(item.reorderThreshold);
    case EditField::PerSlot: return item.perSlot > 0 ? to_string(item.perSlot) : string();
    case EditField::Location: return item.location;
    case EditField::Tags: return join(item.tags, ',');
    case EditField::Parameters: {
      ostringstream out;
      for (size_t index = 0; index < item.parameters.size(); ++index) {
        if (index > 0) out << "; ";
        out << item.parameters[index].name << '=' << item.parameters[index].value;
      }
      return out.str();
    }
    case EditField::Notes: return item.notes;
    case EditField::LabelOverride: return item.labelOverride;
    case EditField::DigiKeyPart: return item.digikeyPartNumber;
    case EditField::TmeSymbol: return tmeProductSymbol(item);
    case EditField::DatasheetUrl: return item.datasheetUrl;
    case EditField::ProductUrl: return item.productUrl;
    case EditField::Sku: return item.sku;
    case EditField::PartNumber: return item.vendorMetadata.manufacturerPartNumber;
    case EditField::VendorSource: {
      const auto vendorName = vendorDisplayName(originProvider(item));
      return vendorName.empty() ? string("look up") : vendorName;
    }
    case EditField::RackLocation:
    case EditField::Storage: {
      if (look::hasPlace(item, store_.racks())) return look::placeText(item, store_.racks());
      return item.rackAssignment == RackAssignmentMode::Automatic ? string("AUTO") : string();
    }
    case EditField::TypeParameter: {
      const auto* parameter = findNamedParameter(item.parameters, option.parameterNames);
      return parameter == nullptr ? string() : parameter->value;
    }
  }
  return {};
}

bool App::setPartField(InventoryItem& item, const FieldOption& option, const string& value, string& error,
                       string& notice) const {
  const auto trimmed = trim(value);
  switch (option.field) {
    case EditField::PartName: item.partName = trimmed; break;
    case EditField::Manufacturer: item.manufacturer = trimmed; break;
    case EditField::Category: item.category = trimmed; break;
    case EditField::Quantity:
      if (trimmed.empty()) {
        item.quantity = 0;
      } else if (!parseIntegerInRange(trimmed, 0, (numeric_limits<int>::max)(), item.quantity)) {
        error = "Quantity is a whole number, such as 12";
        return false;
      }
      break;
    case EditField::ReorderThreshold:
      if (trimmed.empty()) {
        item.reorderThreshold = 0;
      } else if (!parseIntegerInRange(trimmed, 0, (numeric_limits<int>::max)(), item.reorderThreshold)) {
        error = "Reorder at is a whole number.";
        return false;
      }
      break;
    case EditField::PerSlot:
      if (trimmed.empty()) {
        item.perSlot = 0;
      } else if (!parseIntegerInRange(trimmed, 0, (numeric_limits<int>::max)(), item.perSlot)) {
        error = "Per slot is a whole number.";
        return false;
      }
      break;
    case EditField::Location: item.location = trimmed; break;
    case EditField::Tags: item.tags = splitFlexible(trimmed); break;
    case EditField::Parameters: item.parameters = parseParameters(trimmed); break;
    case EditField::Notes: item.notes = trimmed; break;
    case EditField::LabelOverride: item.labelOverride = trimmed; break;
    case EditField::DigiKeyPart: item.digikeyPartNumber = trimmed; break;
    case EditField::TmeSymbol:
      if (!setTmeSymbol(item, trimmed)) {
        error = "A TME part number is letters, digits and - _ . / + # only, up to 64 characters";
        return false;
      }
      break;
    case EditField::DatasheetUrl: item.datasheetUrl = trimmed; break;
    case EditField::ProductUrl: item.productUrl = trimmed; break;
    case EditField::Sku: item.sku = trimmed; break;
    case EditField::PartNumber: item.vendorMetadata.manufacturerPartNumber = trimmed; break;
    case EditField::TypeParameter: setNamedParameter(item.parameters, option.parameterNames, trimmed); break;
    case EditField::RackLocation:
    case EditField::Storage: {
      StorageChoice choice;
      if (!resolveStorageInput(store_, item, trimmed, choice, error)) return false;
      applyStorageChoice(item, choice);
      if (choice.pickedFreeSlot) notice = "Storage: " + choice.display + ", the first free slot";
      else if (choice.newPlace) notice = "New location: " + choice.place;
      break;
    }
    case EditField::VendorSource: return false;  // not typed
  }
  return true;
}

namespace {

InventoryItem blankManualPart() {
  InventoryItem item;
  item.id = makeId();
  item.syncStatus = kManualSyncStatus;
  // It goes to a slot by itself if it is the kind of part racks are for, and the first rack is made for it.
  item.rackAssignment = RackAssignmentMode::Automatic;
  item.lastUpdated = time(nullptr);
  item.createdAt = item.lastUpdated;
  return item;
}

}  // namespace

void App::beginNewPart() {
  workingCopy_ = {};
  workingCopy_.isNew = true;
  workingCopy_.item = blankManualPart();
  beginPartForm();
}

void App::beginEditPart(const InventoryItem& item) {
  workingCopy_ = {};
  workingCopy_.item = item;
  workingCopy_.original = item;
  beginPartForm();
}

// It starts in the slot under the cursor if that one is free.
void App::beginNewPartInRack() {
  workingCopy_ = {};
  workingCopy_.isNew = true;
  workingCopy_.item = blankManualPart();
  if (const auto* rack = selectedRack()) {
    const auto slot = rackSlotLabel(rackRow_, rackColumn_);
    const auto where = itemAtRackSlot(store_, rack->id, slot) == nullptr ? rack->code + " " + slot : rack->code;
    StorageChoice choice;
    string error;
    if (resolveStorageInput(store_, workingCopy_.item, where, choice, error))
      applyStorageChoice(workingCopy_.item, choice);
  }
  workingCopy_.fromRacks = true;
  beginPartForm();
}

// Ends the part form on the page it was opened from, showing the saved part's slot when it has one.
void App::leavePartFormPage(const InventoryItem* shown) {
  if (!workingCopy_.fromRacks) {
    page_ = Page::Stock;
    return;
  }
  page_ = Page::Racks;
  if (shown != nullptr) showPlace(*shown);
}

// What it is carries over, where and how many do not, and nothing that names one product of a store does.
void App::beginCopyOfPart(const InventoryItem& source) {
  workingCopy_ = {};
  workingCopy_.isNew = true;
  auto& item = workingCopy_.item = blankManualPart();
  item.partName = source.partName;
  item.manufacturer = source.manufacturer;
  item.category = source.category;
  item.tags = source.tags;
  item.parameters = source.parameters;
  item.notes = source.notes;
  item.perSlot = source.perSlot;
  if (source.rackId.empty() && !isPlaceholderLocation(source.location)) item.location = source.location;
  workingCopy_.copiedFrom = source.partName;
  beginPartForm();
}

void App::beginEditImportCandidate() {
  const auto* row = currentImportCandidate();
  if (row == nullptr) return;
  workingCopy_ = {};
  workingCopy_.item = row->item;
  workingCopy_.original = row->item;
  workingCopy_.importRow = import_.selection;
  beginPartForm();
}

void App::saveWorkingCopy() {
  if (workingCopy_.importRow.has_value()) {
    if (*workingCopy_.importRow < import_.candidates.size()) {
      auto& row = import_.candidates[*workingCopy_.importRow];
      // The maker's number is only asked about when there is no DigiKey number.
      const bool renumbered = row.item.sku != workingCopy_.item.sku ||
                              row.item.digikeyPartNumber != workingCopy_.item.digikeyPartNumber ||
                              (trim(workingCopy_.item.digikeyPartNumber).empty() &&
                               row.item.vendorMetadata.manufacturerPartNumber !=
                                   workingCopy_.item.vendorMetadata.manufacturerPartNumber);
      // A typed count has the last word: what it adds came off the backorder, and + and - must not move it again.
      const int added = workingCopy_.item.quantity - row.item.quantity;
      if (added != 0) {
        workingCopy_.item.onTheWay = max(0, workingCopy_.item.onTheWay - max(0, added));
        row.backordered = workingCopy_.item.onTheWay;
      }
      for (const auto& value : workingCopy_.item.parameters) {
        if (find_if(row.item.parameters.begin(), row.item.parameters.end(), [&](const Parameter& was) {
              return was.name == value.name && was.value == value.value;
            }) == row.item.parameters.end())
          upsertParameter(row.typed, value.name, value.value);
      }
      // A value cleared again is no longer a typed one.
      const auto cleared = [&](const Parameter& typed) {
        return none_of(workingCopy_.item.parameters.begin(), workingCopy_.item.parameters.end(),
                       [&](const Parameter& value) { return value.name == typed.name; });
      };
      row.typed.erase(remove_if(row.typed.begin(), row.typed.end(), cleared), row.typed.end());
      // Every edit is made to the row without a store's answer too, which is what's left when the numbers change.
      if (row.unanswered) {
        auto plain = mergeEditedItem(workingCopy_.original, workingCopy_.item, *row.unanswered,
                                     QuantityMerge::PreferEdited);
        plain.parameters = row.unanswered->parameters;
        const auto removed = [&](const Parameter& had) {
          const auto named = [&](const Parameter& value) { return value.name == had.name; };
          return any_of(row.item.parameters.begin(), row.item.parameters.end(), named) &&
                 none_of(workingCopy_.item.parameters.begin(), workingCopy_.item.parameters.end(), named);
        };
        plain.parameters.erase(remove_if(plain.parameters.begin(), plain.parameters.end(), removed),
                               plain.parameters.end());
        for (const auto& value : row.typed) upsertParameter(plain.parameters, value.name, value.value);
        // + and - change these in the review without touching that copy.
        plain.quantity = workingCopy_.item.quantity;
        plain.onTheWay = workingCopy_.item.onTheWay;
        row.unanswered = move(plain);
      }
      if (renumbered && row.unanswered) workingCopy_.item = *row.unanswered;
      row.item = workingCopy_.item;
      ++import_.changes;
      if (renumbered) askAboutRowAgain(row);
    }
    dirty_ = true;
    return;
  }

  bool answerDropped = false;
  if (!workingCopy_.isNew) {
    const auto& edited = workingCopy_.item;
    answerDropped = dropOldAnswer(digiKeyRefresh_, edited.id, digiKeyRefreshLookup(edited));
    answerDropped = dropOldAnswer(tmeRefresh_, edited.id, tmeRefreshIdentifier(edited).value) || answerDropped;
    answerDropped = dropOldAnswer(mouserRefresh_, edited.id, mouserRefreshLookup(edited)) || answerDropped;
    // What else the stores have sent goes in first, or it would replace what the user has just typed.
    writeStoreAnswers();
  }
  // The scanner may change store_ while the form is open, so the item is found by id and only the
  // user's changed fields are replayed onto it.
  vector<string> mergeNotices;
  string addedSummary;
  if (workingCopy_.isNew) {
    if (!hasVendorRecord(workingCopy_.item)) workingCopy_.item.syncStatus = kManualSyncStatus;
    store_.items().push_back(workingCopy_.item);
    auto& added = store_.items().back();
    const bool taken = releaseConflictingRackPlacement(store_, added, &mergeNotices);
    reconcileRackAssignment(store_, added);
    const auto where = storageLocation(added, store_.racks());
    addedSummary = "Added " + workingCopy_.item.partName + (where.empty() ? string() : " to " + where) +
                   (taken           ? ". Its slot was taken in the meantime"
                    : where.empty() ? ""
                                    : ". Press p to print its label");
  } else if (auto* live = store_.findById(workingCopy_.item.id)) {
    *live = mergeEditedItem(workingCopy_.original, workingCopy_.item, *live, QuantityMerge::PreferEdited,
                            &mergeNotices);
    releaseConflictingRackPlacement(store_, *live, &mergeNotices);
    reconcileRackAssignment(store_, *live);
    if (answerDropped) finishScanAutoPrint(live->id, true);
  } else {
    page_ = Page::Stock;
    setMessage(workingCopy_.item.partName + " isn't in your inventory any more", 5, UiMessageSeverity::Warning);
    return;
  }

  logActivity(workingCopy_.isNew ? "add" : "edit",
              workingCopy_.item.partName + (workingCopy_.isNew ? " added" : " updated"));
  for (const auto& notice : mergeNotices) logActivity("edit conflict", notice);
  InventoryCommitDraft draft;
  draft.message = workingCopy_.forHistory;
  saveInventoryState(draft);
  leavePartFormPage(workingCopy_.isNew ? store_.findById(workingCopy_.item.id) : nullptr);
  if (page_ == Page::Stock) selectPart(workingCopy_.item.id, true);
  if (!addedSummary.empty()) {
    setMessage(addedSummary, 6, mergeNotices.empty() ? UiMessageSeverity::Success : UiMessageSeverity::Warning);
  } else if (mergeNotices.empty()) {
    setMessage("Changes saved", 2, UiMessageSeverity::Success);
  } else {
    setMessage("Changes saved. " + mergeNotices.front() +
                   (mergeNotices.size() > 1 ? " (+" + to_string(mergeNotices.size() - 1) + " more in History)"
                                            : string()),
               6, UiMessageSeverity::Warning);
  }
}

}  // namespace inventatory
