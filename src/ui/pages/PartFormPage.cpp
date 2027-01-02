// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The form for a part: a new one by hand, or the details of one that is there.

#include "App.h"

#include "core/inventory/VendorBagCode.h"
#include "core/inventory/VendorProvider.h"
#include "core/text/Voice.h"
#include "import/digikey/DigiKeyCsvImport.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <iterator>
#include <sstream>
#include <unordered_set>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

constexpr const char* kNoPlace = "No location";
constexpr int kNarrowField = 20;
constexpr int kWideField = 30;
constexpr int kFieldColumn = 29;  // room for the longest label, "Low stock warning"
constexpr size_t kSuggestions = 8;

bool sameText(const string& lhs, const string& rhs) { return toLower(trim(lhs)) == toLower(trim(rhs)); }

// The one a type of parts is known by, such as Resistance.
bool isMainValue(const vector<string>& names) {
  if (names.empty()) return false;
  return names.front() == "Resistance" || names.front() == "Capacitance" || names.front() == "Inductance";
}

PhysicalValueType valueKind(const string& name) {
  if (name == "Resistance") return PhysicalValueType::Resistance;
  if (name == "Capacitance") return PhysicalValueType::Capacitance;
  if (name == "Inductance") return PhysicalValueType::Inductance;
  return PhysicalValueType::Unknown;
}

int columnsOf(const string& text) { return ftxui::string_width(text); }

}  // namespace

vector<App::FieldOption> App::formOptions() const {
  vector<EditField> wanted;
  if (ui_.form.placeOnly) {
    wanted = {EditField::Storage};
  } else {
    wanted = {EditField::PartName, EditField::Category, EditField::TypeParameter};
    if (workingCopy_.isNew || workingCopy_.importRow.has_value())
      wanted.insert(wanted.end(), {EditField::Quantity, EditField::Storage});
    wanted.insert(wanted.end(), {EditField::Manufacturer, EditField::PartNumber});
    if (anyStoreConnected() && originProvider(workingCopy_.item).empty()) wanted.push_back(EditField::VendorSource);
    wanted.insert(wanted.end(), {EditField::ReorderThreshold, EditField::Notes, EditField::Parameters, EditField::Tags,
                                 EditField::LabelOverride, EditField::PerSlot, EditField::DigiKeyPart,
                                 EditField::TmeSymbol, EditField::DatasheetUrl, EditField::ProductUrl, EditField::Sku});
  }
  const auto all = fieldOptions();
  vector<FieldOption> options;
  for (const auto field : wanted) {
    copy_if(all.begin(), all.end(), back_inserter(options),
            [field](const FieldOption& option) { return option.field == field; });
  }
  return options;
}

PageState::Form::Field App::formField(size_t option) const {
  const auto& choice = menuOptions_[option];
  PageState::Form::Field field;
  field.option = option;
  field.label = choice.label;
  auto value = currentFieldValue(choice);
  switch (choice.field) {
    case EditField::PartName:
    case EditField::PartNumber:
    case EditField::Notes:
    case EditField::Tags:
    case EditField::LabelOverride: field.wide = true; break;
    case EditField::Category: field.label = "Type"; break;
    case EditField::TypeParameter:
      if (isMainValue(choice.parameterNames)) field.label = "Value";
      break;
    case EditField::Quantity:
      field.label = "Count";
      if (!ui_.form.counted && workingCopy_.isNew) value.clear();
      break;
    case EditField::Storage:
      field.label = "Location";
      if (value == "AUTO") value.clear();
      else if (value.empty()) value = kNoPlace;
      break;
    case EditField::Manufacturer: field.label = "Maker"; break;
    case EditField::VendorSource:
      field.label.clear();
      field.button = true;
      field.wide = true;
      value = "Fill in the rest from a store";
      break;
    case EditField::ReorderThreshold:
      field.label = "Low stock warning";
      if (value == "0") value.clear();
      break;
    case EditField::PerSlot: field.label = "Pieces per slot"; break;
    case EditField::Parameters:
      field.label = "All specs";
      field.wide = true;
      break;
    case EditField::DigiKeyPart: field.label = "DigiKey no."; break;
    case EditField::TmeSymbol: field.label = "TME no."; break;
    case EditField::DatasheetUrl:
      field.label = "Datasheet";
      field.wide = true;
      break;
    case EditField::ProductUrl:
      field.label = "Shop page";
      field.wide = true;
      break;
    case EditField::Sku: field.label = "SKU"; break;
    default: break;
  }
  field.edit.set(value);
  field.kept = value;
  return field;
}

// Whether the form asks how many slots this location gets, because the app doesn't know it yet.
bool App::asksForSlots(const string& place) const {
  if (place.empty() || place == kNoPlace || !workingCopy_.item.rackId.empty() || workingCopy_.importRow.has_value())
    return false;
  StorageChoice choice;
  string error;
  return resolveStorageInput(store_, workingCopy_.item, place, choice, error) && choice.newPlace;
}

// The cursor stays in its field, also when there are more or fewer fields than before.
void App::readForm() {
  auto& form = ui_.form;
  const bool hadFields = !form.fields.empty();
  const auto option = form.active < form.fields.size() ? form.fields[form.active].option : 0;
  const bool onSlots = option == PageState::Form::kSlots;
  const auto last = !onSlots && option < menuOptions_.size() ? menuOptions_[option] : FieldOption{};

  menuOptions_ = formOptions();
  form.fields.clear();
  bool slotsAsked = false;
  for (size_t index = 0; index < menuOptions_.size(); ++index) {
    form.fields.push_back(formField(index));
    if (menuOptions_[index].field != EditField::Storage || !asksForSlots(form.fields.back().kept)) continue;
    PageState::Form::Field slots;
    slots.label = "Slots";
    slots.option = PageState::Form::kSlots;
    slots.edit.set(form.slots);
    slots.kept = form.slots;
    form.fields.push_back(move(slots));
    slotsAsked = true;
  }
  if (!slotsAsked) form.slots.clear();
  if (!hadFields) return;

  const auto same = find_if(form.fields.begin(), form.fields.end(), [&](const PageState::Form::Field& field) {
    if (field.option == PageState::Form::kSlots || onSlots) return field.option == PageState::Form::kSlots && onSlots;
    const auto& now = menuOptions_[field.option];
    return now.field == last.field && now.parameterNames == last.parameterNames;
  });
  if (same != form.fields.end()) form.active = static_cast<size_t>(same - form.fields.begin());
  else form.active = min(form.active, form.fields.size() - 1);
}

void App::beginPartForm() {
  ui_.form = {};
  vendorCandidates_.clear();
  vendorLookupNotes_.clear();
  ui_.mode = PageState::Mode::Form;
  inputMode_ = InputMode::None;
  // What a new part starts with is nothing that the user has typed.
  if (workingCopy_.isNew) workingCopy_.original = workingCopy_.item;
  menuOptions_.clear();
  readForm();
  enterField(0);
  message_.clear();
  dirty_ = true;
}

void App::beginPlaceForm(const string& itemId) {
  const auto* item = store_.findById(itemId);
  if (item == nullptr) return;
  const bool fromRacks = page_ == Page::Racks;
  beginEditPart(*item);
  workingCopy_.fromRacks = fromRacks;
  ui_.form.placeOnly = true;
  readForm();
  enterField(0);
}

void App::beginNewPartNamed(const string& typed) {
  if (page_ == Page::Racks) beginNewPartInRack();
  else beginNewPart();
  if (typed.empty()) return;
  const auto value = look::typedValue(typed);
  if (value.has_value()) workingCopy_.item.partName = look::typedValueText(typed, *value);
  else workingCopy_.item.partName = typed;
  // "res 10k 0603" is a name, a part number has no spaces.
  if (!value.has_value() && typed.find(' ') == string::npos)
    workingCopy_.item.vendorMetadata.manufacturerPartNumber = typed;
  beginPartForm();
  // "res 10k 0603" says what it is. A value alone doesn't, so then the kind is the next question.
  const auto kind = inferCategoryFromDescription(typed);
  if (typed.find(' ') == string::npos || kind == "Unsorted") {
    enterField(1);
    return;
  }
  workingCopy_.item.category = kind;
  readForm();
  fillFormFromName();
  const auto& fields = ui_.form.fields;
  const auto count = find_if(fields.begin(), fields.end(), [&](const auto& field) {
    return !field.button && field.option != PageState::Form::kSlots &&
           menuOptions_[field.option].field == EditField::Quantity;
  });
  enterField(static_cast<size_t>(count - fields.begin()));
}

// The name says a lot of what the form asks for. What is filled in already stays as it is.
void App::fillFormFromName() {
  auto& item = workingCopy_.item;
  const auto wordLike = [&](const char* unit, bool package) {
    istringstream words(item.partName);
    for (string word; words >> word;) {
      const auto digits = word.find_first_not_of("0123456789.");
      if (package ? isImperialPackageCode(word)
                  : digits != 0 && digits != string::npos && sameText(word.substr(digits), unit))
        return word;
    }
    return string();
  };
  for (const auto& option : vector<FieldOption>(menuOptions_)) {
    if (option.field != EditField::TypeParameter || !currentFieldValue(option).empty()) continue;
    const auto& name = option.parameterNames.front();
    string text;
    if (isMainValue(option.parameterNames)) {
      for (const auto& part : {item.partName, splitPartName(item.partName).value}) {
        const auto value = look::typedValue(part, valueKind(name));
        if (text.empty() && value.has_value() && value->type == valueKind(name))
          text = look::typedValueText(part, *value);
      }
    } else if (option.parameterNames.back() == "Package") {
      text = wordLike("", true);
    } else if (name == "Tolerance") {
      text = wordLike("%", false);
    } else if (option.parameterNames.back() == "Voltage") {
      text = wordLike("V", false);
    }
    string error;
    string notice;
    if (!text.empty()) setPartField(item, option, text, error, notice);
  }
  readForm();
}

InventoryItem App::formItem() const {
  auto item = workingCopy_.item;
  const auto& form = ui_.form;
  if (form.active >= form.fields.size()) return item;
  const auto& field = form.fields[form.active];
  if (field.button || field.option == PageState::Form::kSlots || field.edit.text == field.kept) return item;
  const auto& option = menuOptions_[field.option];
  string text = field.edit.text;
  if (option.field == EditField::Storage) {
    if (sameText(text, kNoPlace)) text.clear();
    else if (trim(text).empty()) text = "auto";
  }
  string error;
  string notice;
  auto changed = item;
  return setPartField(changed, option, text, error, notice) ? changed : item;
}

// A part with the same value and package, and with every rating that was typed for this one.
const InventoryItem* App::partLike(const InventoryItem& item) const {
  const auto facts = look::partFacts(item);
  if (!facts.measured || facts.package.empty()) return nullptr;
  const auto& items = store_.items();
  const auto found = find_if(items.begin(), items.end(), [&](const InventoryItem& other) {
    const auto known = look::partFacts(other);
    if (other.id == item.id || known.kind != facts.kind || known.value != facts.value || known.package != facts.package)
      return false;
    istringstream ratings(facts.rating);
    for (string rating; ratings >> rating;) {
      if ((" " + known.rating + " ").find(" " + rating + " ") == string::npos) return false;
    }
    return true;
  });
  return found == items.end() ? nullptr : &*found;
}

string App::piecesAndPlace(const InventoryItem& item) const {
  const auto pieces = voiceCount(item.quantity, "piece", "pieces");
  return look::hasPlace(item, store_.racks()) ? pieces + " in " + look::placeText(item, store_.racks()) : pieces;
}

int App::formChanges() const {
  const auto item = formItem();
  int changes = 0;
  for (const auto& option : menuOptions_) {
    if (option.field == EditField::VendorSource || option.field == EditField::Parameters) continue;
    if (partFieldValue(item, option) != partFieldValue(workingCopy_.original, option)) ++changes;
  }
  if (changes > 0) return changes;
  // Everything that the other fields show is in this one too, so it counts only when nothing else has changed.
  const FieldOption specs{{}, EditField::Parameters};
  return partFieldValue(item, specs) != partFieldValue(workingCopy_.original, specs) ? 1 : 0;
}

bool App::formChanged() const { return formChanges() > 0 || !ui_.form.slots.empty(); }

// The kinds of parts that are used already, then the usual ones.
vector<string> App::kindsLike(const string& text) const {
  const auto typed = toLower(trim(text));
  vector<string> known;
  unordered_set<string> seen;
  const auto add = [&](const string& name) {
    const auto key = toLower(trim(name));
    if (!key.empty() && key != "unsorted" && seen.insert(key).second) known.push_back(trim(name));
  };
  for (const auto& item : store_.items()) add(item.category);
  sort(known.begin(), known.end());
  for (const auto* usual :
       {"Resistors", "Capacitors", "Inductors", "Diodes", "Transistors", "Integrated Circuits", "Connectors", "LEDs"})
    add(usual);
  vector<string> kinds;
  for (const auto& name : known) {
    if (toLower(name).rfind(typed, 0) == 0) kinds.push_back(name);
  }
  for (const auto& name : known) {
    if (!typed.empty() && toLower(name).find(typed, 1) != string::npos && toLower(name).rfind(typed, 0) != 0)
      kinds.push_back(name);
  }
  return kinds;
}

vector<string> App::formSuggestions() const {
  const auto& form = ui_.form;
  if (form.active >= form.fields.size()) return {};
  const auto& field = form.fields[form.active];
  if (field.button || field.option == PageState::Form::kSlots) return {};
  const auto kind = menuOptions_[field.option].field;
  const auto base = trim(form.suggestion >= 0 ? form.suggestedFor : field.edit.chosen ? string() : field.edit.text);
  const auto typed = toLower(base);
  vector<string> suggestions;
  if (kind == EditField::Category) {
    suggestions = kindsLike(base);
  } else if (kind == EditField::Storage) {
    suggestions = storageSuggestions(store_, base, kSuggestions - 1);
    if (typed.empty() && !store_.racks().empty()) suggestions.emplace_back(kNoPlace);
  }
  suggestions.erase(remove_if(suggestions.begin(), suggestions.end(),
                              [&](const string& name) { return toLower(name) == typed; }),
                    suggestions.end());
  if (suggestions.size() > kSuggestions) suggestions.resize(kSuggestions);
  return suggestions;
}

// Keeps what was typed in the field. False when it can't be kept, and then the cursor stays there.
bool App::leaveField() {
  auto& form = ui_.form;
  if (form.active >= form.fields.size()) return true;
  auto& field = form.fields[form.active];
  if (field.button) return true;
  field.problem.clear();
  auto text = field.edit.text;
  // Walking past a field changes nothing, not even the way its value is written.
  if (text == field.kept) return true;

  if (field.option == PageState::Form::kSlots) {
    int letters = 0;
    int numbers = 0;
    if (!trim(text).empty() && !parseOrganizerSize(text, letters, numbers)) {
      field.problem = "Type it like 4x6, up to 10x10";
      return false;
    }
    form.slots = trim(text);
    return true;
  }

  const auto option = menuOptions_[field.option];
  auto& item = workingCopy_.item;
  if (option.field == EditField::Quantity && trim(text).empty()) {
    form.counted = false;
    item.quantity = 0;
    return true;
  }
  if (option.field == EditField::Storage) {
    if (sameText(text, kNoPlace)) text.clear();
    else if (trim(text).empty()) text = store_.racks().empty() ? string() : string("auto");
  }
  // "330n" is kept the way it is shown beside the field.
  if (option.field == EditField::TypeParameter && isMainValue(option.parameterNames)) {
    if (const auto value = look::typedValue(text, valueKind(option.parameterNames.front())))
      text = look::typedValueText(text, *value);
  }
  string error;
  string notice;
  if (!setPartField(item, option, text, error, notice)) {
    const bool counts = option.field == EditField::Quantity || option.field == EditField::ReorderThreshold ||
                        option.field == EditField::PerSlot;
    field.problem = counts ? "Only digits, like 12" : error;
    return false;
  }
  if (option.field == EditField::Quantity) form.counted = true;
  if (option.field == EditField::Storage && (!item.rackId.empty() || trim(item.location).empty())) form.slots.clear();
  item.lastUpdated = time(nullptr);

  readForm();
  // "330 nF" was typed as the name before the app knew that it is a capacitor.
  if (option.field == EditField::Category) fillFormFromName();
  return true;
}

void App::enterField(size_t index) {
  auto& form = ui_.form;
  if (form.fields.empty()) return;
  form.active = min(index, form.fields.size() - 1);
  form.suggestion = -1;
  form.suggestedFor.clear();
  auto& field = form.fields[form.active];
  // A number or a choice is replaced, a name is mostly corrected.
  bool replace = false;
  if (!field.button && field.option != PageState::Form::kSlots) {
    const auto kind = menuOptions_[field.option].field;
    replace = kind == EditField::Quantity || kind == EditField::ReorderThreshold || kind == EditField::PerSlot ||
              kind == EditField::Category || kind == EditField::Storage;
  }
  field.edit.set(field.edit.text, replace);
  dirty_ = true;
}

void App::moveField(int delta) {
  auto& form = ui_.form;
  if (form.fields.empty() || !leaveField()) return;
  const auto last = static_cast<int>(form.fields.size()) - 1;
  enterField(static_cast<size_t>(clamp(static_cast<int>(form.active) + delta, 0, last)));
}

// A place that is new and has slots becomes an organizer, and the part goes into its first slot.
bool App::makeStorage() {
  auto& form = ui_.form;
  if (form.slots.empty()) return true;
  auto& item = workingCopy_.item;
  int letters = 0;
  int numbers = 0;
  if (!parseOrganizerSize(form.slots, letters, numbers)) return true;
  auto name = item.location;
  string slot;
  string first;
  if (splitTrailingSlot(item.location, first, slot) && findStorageByCode(store_, first) == nullptr) name = first;
  else slot.clear();
  if (!slot.empty()) {
    InventatoryRack sized;
    sized.code = name;
    sized.rows = letters;
    sized.columns = numbers;
    if (!storageHasSlot(sized, slot)) {
      setMessage(name + " would have no slot " + slot, 6, UiMessageSeverity::Warning);
      return false;
    }
  }
  string error;
  if (!createOrganizer(store_, name, letters, numbers, error)) {
    setMessage(error, 6, UiMessageSeverity::Warning);
    return false;
  }
  logActivity("rack", name + " organizer created, " + to_string(numbers) + "x" + to_string(letters));
  StorageChoice choice;
  if (resolveStorageInput(store_, item, slot.empty() ? name : name + "-" + slot, choice, error))
    applyStorageChoice(item, choice);
  form.slots.clear();
  return true;
}

void App::saveForm() {
  auto& form = ui_.form;
  form.asking = false;
  if (!leaveField()) return;
  auto& item = workingCopy_.item;
  const auto ask = [&](EditField field, const string& problem) {
    for (size_t index = 0; index < form.fields.size(); ++index) {
      if (form.fields[index].option == PageState::Form::kSlots ||
          menuOptions_[form.fields[index].option].field != field)
        continue;
      enterField(index);
      form.fields[index].problem = problem;
      return;
    }
  };
  if (trim(item.partName).empty() && workingCopy_.isNew) {
    // "330 nF 16 V 0603" is a better name than none.
    for (const auto& option : menuOptions_) {
      const auto value = option.field == EditField::TypeParameter ? trim(currentFieldValue(option)) : string();
      if (!value.empty()) item.partName += (item.partName.empty() ? "" : " ") + value;
    }
    if (item.partName.empty()) item.partName = trim(item.vendorMetadata.manufacturerPartNumber);
  }
  if (trim(item.partName).empty()) {
    ask(EditField::PartName, "It needs a name");
    return;
  }
  if (workingCopy_.isNew && !form.counted) {
    ask(EditField::Quantity, "How many do you have?");
    return;
  }
  if (!workingCopy_.isNew && !formChanged()) {
    closeForm();
    return;
  }
  if (workingCopy_.importRow.has_value()) {
    ui_.mode = PageState::Mode::Browse;
    ui_.form = {};
    saveWorkingCopy();
    message_.clear();
    return;
  }
  if (!makeStorage()) return;

  const bool isNew = workingCopy_.isNew;
  const auto itemId = item.id;
  const auto name = look::partFacts(item).name();
  const bool moved = form.placeOnly;
  const auto from = look::placeText(workingCopy_.original, store_.racks());
  const auto to = look::placeText(item, store_.racks());
  const bool hadPlace = look::hasPlace(workingCopy_.original, store_.racks());
  const bool hasPlace = look::hasPlace(item, store_.racks());
  workingCopy_.forHistory = isNew       ? "Added " + to_string(item.quantity) + " of " + name
                            : !moved    ? "Edited " + name
                            : !hasPlace ? "Took " + name + " out of " + from
                            : !hadPlace ? "Put " + name + " in " + to
                                        : "Moved " + name + " from " + from + " to " + to;
  const auto before = inventoryCommits_.empty() ? string() : inventoryCommits_.front().id;
  ui_.mode = PageState::Mode::Browse;
  ui_.form = {};
  const bool fromRacks = workingCopy_.fromRacks;
  saveWorkingCopy();
  if (fromRacks) ui_.partId = itemId;
  if (moved && fromRacks) {
    if (const auto* now = store_.findById(itemId)) showPlace(*now);
  }
  // A warning says that a scan has changed the part in the meantime, or that it is gone.
  if (messageSeverity_ == UiMessageSeverity::Warning || messageSeverity_ == UiMessageSeverity::Error) return;
  if (inventoryCommits_.empty() || inventoryCommits_.front().id == before) return;
  const auto* saved = store_.findById(itemId);
  if (saved == nullptr) return;
  if (moved) sayDone(hasPlace ? "Moved " + name + " to " + look::fitPlace(to, 15) : name + " has no slot now");
  else if (!isNew) sayDone("Saved " + name);
  else if (look::hasPlace(*saved, store_.racks())) sayDone(name + " is in " + look::placeText(*saved, store_.racks()));
  else sayDone("Added " + to_string(saved->quantity) + " of " + name);
}

void App::closeForm() {
  ui_.mode = PageState::Mode::Browse;
  ui_.form = {};
  message_.clear();
  dirty_ = true;
}

void App::handleFormKey(const KeyEvent& key) {
  dirty_ = true;
  auto& form = ui_.form;
  if (form.fields.empty()) {
    closeForm();
    return;
  }
  if (form.answers) {
    if (key.type == KeyType::Up && vendorCandidateIndex_ > 0) --vendorCandidateIndex_;
    else if (key.type == KeyType::Down && vendorCandidateIndex_ + 1 < vendorCandidates_.size()) ++vendorCandidateIndex_;
    else if (key.type == KeyType::Enter || key.type == KeyType::Escape) {
      form.answers = false;
      message_.clear();
      if (key.type == KeyType::Enter) {
        const auto store = vendorCandidateIndex_ < vendorCandidates_.size()
                               ? vendorDisplayName(vendorCandidates_[vendorCandidateIndex_].provider)
                               : string();
        chooseVendorCandidate(vendorCandidateIndex_);
        setMessage("Filled in from " + store + ". Press Enter to save it", 6, UiMessageSeverity::Success);
      }
      vendorCandidates_.clear();
      vendorLookupNotes_.clear();
      vendorCandidateIndex_ = 0;
      readForm();
      enterField(form.active);
    }
    return;
  }
  if (form.asking) {
    if (key.type == KeyType::Enter) saveForm();
    else if (key.type == KeyType::Escape) form.asking = false;
    else if (key.type == KeyType::Character && (key.ch == 'x' || key.ch == 'X')) closeForm();
    return;
  }

  auto& field = form.fields[form.active];
  if (key.type == KeyType::Escape) {
    if (formChanged()) form.asking = true;
    else closeForm();
    return;
  }
  if (key.type == KeyType::Enter) {
    if (field.button) openStoreAnswers();
    else saveForm();
    return;
  }
  if (key.type == KeyType::Tab || key.type == KeyType::TabReverse) {
    moveField(key.type == KeyType::Tab ? 1 : -1);
    return;
  }
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    const auto suggestions = formSuggestions();
    const int step = key.type == KeyType::Down ? 1 : -1;
    if (suggestions.empty() || (form.suggestion < 0 && step < 0)) {
      moveField(step);
      return;
    }
    if (form.suggestion < 0) form.suggestedFor = field.edit.chosen ? string() : field.edit.text;
    form.suggestion = clamp(form.suggestion + step, 0, static_cast<int>(suggestions.size()) - 1);
    field.problem.clear();
    field.edit.set(suggestions[static_cast<size_t>(form.suggestion)]);
    return;
  }
  if (field.button || !look::editText(field.edit, key)) return;
  field.problem.clear();
  form.suggestion = -1;
  form.suggestedFor.clear();
}

void App::drawFormSide(look::PageCanvas& page, int top, int bottom, const InventoryItem& item) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const int left = page.text + 60;
  int y = top;
  const auto suggestions = formSuggestions();

  if (workingCopy_.isNew) {
    if (const auto rack = rackOf(item)) {
      look::placePicture(page, y, *rack, look::slotAt(item.rackSlot).value_or(look::SlotAt{}));
      y += page.small ? 13 : 14;
    }
  } else if (suggestions.empty()) {
    const auto plan = printerService_.buildLabelPlan(item, storageLocation(item, store_.racks()));
    const auto old = printerService_.buildLabelPlan(workingCopy_.original,
                                                    storageLocation(workingCopy_.original, store_.racks()));
    const auto lines = [](const InventatoryLabelPlan& label) {
      vector<string> words{trim(label.mainValue + " " + label.mainTolerance)};
      string specs;
      for (const auto& tile : label.parameters) {
        if (specs.size() + tile.value.size() > 18) break;
        specs += (specs.empty() ? "" : "  ") + tile.value;
      }
      words.push_back(specs);
      words.push_back(trim(label.packageLine + "  " + label.manufacturerLine));
      return words;
    };
    const auto words = lines(plan);
    canvas.put(left + 6, y, "The label", Ink::Muted);
    canvas.fill(left + 6, y + 2, 21, 7, Ink::Paper);
    for (size_t index = 0; index < words.size(); ++index) {
      canvas.put(left + 7, y + 3 + static_cast<int>(index), look::fit(words[index], 19),
                 index == 0 ? Ink::PaperText : Ink::PaperMuted, index == 0);
    }
    canvas.put(left + 7, y + 7, look::fitPlace(look::placeText(item, store_.racks()), 19), Ink::PaperText, true);
    const bool moved = look::placeText(item, store_.racks()) != look::placeText(workingCopy_.original, store_.racks());
    if (moved || words != lines(old)) {
      canvas.put(left + 6, y + 10, "Print a new one", Ink::Warn);
      canvas.put(left + 6, y + 11, "after you save", Ink::Warn);
    } else {
      canvas.put(left + 6, y + 10, "Stays as it is", Ink::Muted);
    }
    return;
  }

  if (suggestions.empty()) return;
  const bool places = menuOptions_[ui_.form.fields[ui_.form.active].option].field == EditField::Storage;
  canvas.put(left + 1, y, places ? "Your locations" : "Types", Ink::Muted);
  y += page.small ? 1 : 2;
  for (size_t index = 0; index < suggestions.size() && y <= bottom; ++index, ++y) {
    const bool chosen = static_cast<int>(index) == ui_.form.suggestion;
    const string id = "suggest." + to_string(index);
    if (chosen || canvas.hovered(id)) canvas.fill(left, y, 27, 1, chosen ? Ink::Selected : Ink::Raised);
    canvas.put(left + 1, y, look::fit(suggestions[index], 25), chosen ? Ink::Text : Ink::Second, chosen);
    canvas.click(left, y, 27, 1, id, [self, words = suggestions[index]] {
      auto& form = self->ui_.form;
      if (form.active >= form.fields.size()) return;
      form.fields[form.active].edit.set(words);
      form.fields[form.active].problem.clear();
      self->moveField(1);
    });
  }
}

void App::drawStoreAnswers(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  about.text = "Which one is it?";
  about.note = vendorLookupQuery_;
  about.keys = {{"Up/Down", "choose"}, {"Enter", "fill it in"}, {"Esc", "back"}};
  int y = page.top;
  for (size_t index = 0; index < vendorCandidates_.size() && y + 6 <= page.bottom; ++index) {
    const auto& answer = vendorCandidates_[index];
    const bool chosen = index == vendorCandidateIndex_;
    const string id = "answer." + to_string(index);
    if (chosen) page.opened(y, 7);
    canvas.put(page.text, y + 1, vendorDisplayName(answer.provider), Ink::Text, true);
    canvas.put(page.text + 11, y + 1, look::fit(answer.partNumber, 34), Ink::Text, true);
    canvas.putRight(page.right, y + 1, look::fit(answer.price, 20), Ink::Text);
    canvas.put(page.text + 11, y + 2, look::fit(answer.description, 76), Ink::Second);
    canvas.put(page.text + 11, y + 3,
               look::fit(answer.manufacturer + (answer.packageName.empty() ? "" : "  " + answer.packageName), 60),
               Ink::Muted);
    if (chosen) page.buttons(page.text + 11, y + 5, {{"Fill it in", "Enter", look::ButtonKind::Main}});
    else
      canvas.click(page.left, y, look::kColumnWidth, 5, id, [self, index] {
        self->vendorCandidateIndex_ = index;
        self->dirty_ = true;
      });
    y += chosen ? 8 : 5;
  }
  if (!vendorLookupNotes_.empty() && y + 1 <= page.bottom)
    canvas.put(page.text, y + 1, look::fit(vendorLookupNotes_.front(), 86), Ink::Muted);
}

vector<look::KeyHint> App::formKeys() const {
  const auto& form = ui_.form;
  const bool isNew = workingCopy_.isNew;
  if (form.asking) return {{"Enter", isNew ? "add" : "save"}, {"x", "no"}, {"Esc", "keep editing"}};
  const bool suggested = !formSuggestions().empty();
  const bool onButton = form.active < form.fields.size() && form.fields[form.active].button;
  vector<look::KeyHint> keys;
  if (form.fields.size() > 1) keys.push_back({"Tab", "next"});
  if (suggested || form.fields.size() > 1) keys.push_back({"Up/Down", suggested ? "choose" : "other field"});
  keys.push_back({"Enter", onButton ? "look it up" : isNew ? "add" : "save"});
  keys.push_back({"Esc", "cancel"});
  return keys;
}

// What stands beside or below a field: what is wrong with it, what it was before, or how to fill it in.
App::FieldHint App::fieldHint(const PageState::Form::Field& field, bool here, const InventoryItem& item) const {
  if (!field.problem.empty()) return {field.problem, Ink::Warn};
  if (field.button) return {};
  if (field.option == PageState::Form::kSlots) return {"New location. Type 4x6 if it has slots", Ink::Muted};

  const bool isNew = workingCopy_.isNew;
  const auto& option = menuOptions_[field.option];
  if (option.field == EditField::TypeParameter && isMainValue(option.parameterNames)) {
    const auto value = here ? look::typedValue(field.edit.text, valueKind(option.parameterNames.front())) : nullopt;
    const auto words = value.has_value() ? look::typedValueText(field.edit.text, *value) : string();
    if (!words.empty() && !sameText(words, field.edit.text)) return {words, Ink::Muted};
    const auto* other = isNew ? partLike(item) : nullptr;
    if (other != nullptr) return {"You have one like it: " + piecesAndPlace(*other), Ink::Warn};
  }
  const auto now = partFieldValue(item, option);
  if (option.field == EditField::PartNumber && !trim(now).empty()) {
    const auto& items = store_.items();
    const auto other = find_if(items.begin(), items.end(), [&](const InventoryItem& candidate) {
      return candidate.id != item.id && sameText(candidate.vendorMetadata.manufacturerPartNumber, now);
    });
    if (other != items.end()) return {"You have this one already: " + piecesAndPlace(*other), Ink::Warn};
  }
  const auto was = partFieldValue(workingCopy_.original, option);
  if (option.field == EditField::Storage && (isNew || now != was)) {
    // A typed slot is not asked about again, so say it while the form is still open.
    StorageChoice choice;
    string error;
    if (resolveStorageInput(store_, workingCopy_.item, field.edit.text, choice, error) &&
        choice.kind == StorageChoice::Kind::Slot) {
      for (const auto& rack : store_.racks())
        if (rack.id == choice.rackId && rackIsForAnotherKind(rack, item))
          return {rackTitle(rack) + " is for " + toLower(rack.componentType), Ink::Warn};
    }
  }
  if (!isNew && now != was && option.field != EditField::Parameters)
    return {was.empty() ? "was empty" : "was " + was, Ink::Warn};

  if (!here) return {};
  switch (option.field) {
    case EditField::Storage: {
      if (trim(field.edit.text).empty()) return {"Leave empty for a free slot", Ink::Muted};
      StorageChoice choice;
      string error;
      if (sameText(field.edit.text, kNoPlace) ||
          resolveStorageInput(store_, workingCopy_.item, field.edit.text, choice, error))
        return {};
      return {error, Ink::Warn};
    }
    case EditField::ReorderThreshold: return {"Yellow at this count", Ink::Muted};
    case EditField::PerSlot: return {"Leave empty for an estimate", Ink::Muted};
    case EditField::Tags: return {"Put commas between them", Ink::Muted};
    case EditField::Parameters: return {"Like Height=2 mm; Color=red", Ink::Muted};
    default: return {};
  }
}

void App::clickField(size_t index) {
  auto& form = ui_.form;
  if (form.asking || index >= form.fields.size()) return;
  const auto label = form.fields[index].label;
  if (!leaveField()) return;
  // Leaving a field can add others, such as Slots for a new place.
  for (size_t now = 0; now < form.fields.size(); ++now) {
    if (form.fields[now].label != label) continue;
    enterField(now);
    if (form.fields[now].button) openStoreAnswers();
    return;
  }
}

void App::drawFormField(look::PageCanvas& page, int y, size_t index, const InventoryItem& item) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& field = ui_.form.fields[index];
  const bool here = index == ui_.form.active;
  const int label = page.text + 11;
  const int fieldAt = page.text + kFieldColumn;
  const int columns = field.wide ? kWideField : kNarrowField;
  const string id = "field." + to_string(index);
  if (field.button) {
    canvas.fill(fieldAt, y, columnsOf(field.edit.text) + 2, 1,
                here                 ? Ink::Lit
                : canvas.hovered(id) ? Ink::Selected
                                     : Ink::Raised);
    canvas.put(fieldAt + 1, y, field.edit.text, here ? Ink::LitText : Ink::Text, here);
  } else {
    canvas.put(label, y, field.label, here ? Ink::Text : canvas.hovered(id) ? Ink::Second : Ink::Muted, here);
    page.editField(fieldAt, y, columns, field.edit, here && !ui_.form.asking);
  }
  canvas.click(label, y, columns + kFieldColumn - 11, 1, id, [self, index] { self->clickField(index); });

  const auto hint = fieldHint(field, here, item);
  if (hint.words.empty()) return;
  const bool below = field.wide || field.option == PageState::Form::kSlots || columnsOf(hint.words) > 16;
  if (below) canvas.put(fieldAt + 1, y + 1, look::fit(hint.words, 52), hint.ink);
  else canvas.put(fieldAt + columns + 1, y, hint.words, hint.ink);
}

void App::drawForm(look::PageCanvas& page, look::FrameText& about) const {
  auto& canvas = page.canvas;
  const auto& form = ui_.form;
  about.searchable = false;
  if (form.answers) {
    drawStoreAnswers(page, about);
    return;
  }
  const bool isNew = workingCopy_.isNew;
  const auto item = formItem();
  const int changes = formChanges();
  about.text = isNew ? (workingCopy_.copiedFrom.empty() ? string("New part") : "A copy of " + workingCopy_.copiedFrom)
                     : (form.placeOnly ? "Moving " : "Editing ") + look::partFacts(workingCopy_.original).name();
  about.note = isNew          ? "Not added yet"
               : changes == 0 ? "Nothing changed yet"
                              : to_string(changes) + " changed, not saved";
  about.keys = formKeys();

  constexpr int kLabelRows = 13;  // beside the fields
  const int details = page.text + 11;
  const int lastColumn = page.text + kFieldColumn + kWideField - 1;
  const int first = page.top + (page.small ? 0 : 1);
  const int firstField = first + (page.small ? 2 : 3);
  // Two rows for each field, and at the end the buttons with an empty row above them.
  const int end = page.small ? 2 : 4;
  const int above = firstField - page.top;
  const int room = page.bottom - page.top + 1;
  const int total = static_cast<int>(form.fields.size());
  const int shown = min(total, max(1, (room - above - end) / 2));
  const int from = clamp(static_cast<int>(form.active) - shown + 2, 0, total - shown);
  const int height = above + max(shown * 2 + end, isNew ? 0 : kLabelRows);

  page.opened(page.top, min(height, room), form.asking ? Ink::Warn : Ink::Accent);
  look::partHead(page, first, look::partFacts(item));
  if (!isNew) {
    canvas.put(page.text + 59, first, look::fitPlace(look::placeText(item, store_.racks()), 20), Ink::Text, true);
    page.pieces(first, item.quantity, Ink::Text);
  }
  for (int row = 0; row < shown; ++row)
    drawFormField(page, firstField + row * 2, static_cast<size_t>(from + row), item);

  const int below = total - from - shown;
  const int buttonRow = firstField + shown * 2 + (page.small ? 0 : 2);
  // The small window has no row to spare for it.
  if (below > 0 && page.small) canvas.putRight(lastColumn, buttonRow, to_string(below) + " more", Ink::Dim);
  else if (below > 0) canvas.put(details, buttonRow - 2, to_string(below) + " more", Ink::Dim);
  if (from > 0) canvas.putRight(lastColumn, firstField - 1, to_string(from) + " above", Ink::Dim);

  const bool onButton = form.active < form.fields.size() && form.fields[form.active].button;
  if (form.asking) {
    const int at = canvas.put(details, buttonRow, isNew ? "Add it first?" : "Save the change?", Ink::Text, true) + 2;
    page.buttons(at, buttonRow,
                 {{isNew ? "Add" : "Save", "Enter", look::ButtonKind::Main}, {"No", "x"}, {"Keep editing", "Esc"}});
  } else if (!onButton) {
    page.buttons(details, buttonRow, {{isNew ? "Add" : "Save", "Enter", look::ButtonKind::Main}, {"Cancel", "Esc"}});
  }
  drawFormSide(page, firstField, min(page.top + height, page.bottom), item);
}

}  // namespace inventatory
