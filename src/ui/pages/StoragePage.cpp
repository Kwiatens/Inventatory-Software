// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Adding a rack or an organizer, changing its name, and deleting storage or a part.

#include "App.h"

#include "core/text/Voice.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <ctime>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

enum StorageField : int { kWhat, kName, kAcross, kDown, kFor, kWidth, kDeep, kTall };

int numberIn(const look::TextEdit& edit) {
  const auto text = trim(edit.text);
  if (text.empty() || text.size() > 4 || text.find_first_not_of("0123456789") != string::npos) return 0;
  return atoi(text.c_str());
}

bool isSize(int field) { return field == kWidth || field == kDeep || field == kTall; }

look::TextEdit& editOf(PageState::Storage& form, int field) {
  switch (field) {
    case kAcross: return form.across;
    case kDown: return form.down;
    case kFor: return form.type;
    case kWidth: return form.width;
    case kDeep: return form.depth;
    case kTall: return form.height;
    default: return form.name;
  }
}

// All zero when the three are empty: then there is no estimate for this organizer.
array<int, 3> slotSize(const PageState::Storage& form) {
  return {numberIn(form.width), numberIn(form.depth), numberIn(form.height)};
}

}  // namespace

string App::nextRackCode() const {
  long long next = 1;
  for (const auto& rack : store_.racks()) next = max(next, static_cast<long long>(rackNumberFromCode(rack.code)) + 1);
  return "R" + to_string(next);
}

void App::beginStorage(const InventatoryRack* existing) {
  PageState::Storage form;
  if (existing != nullptr) {
    form.rackId = existing->id;
    form.organizer = isOrganizer(*existing);
    form.name.set(existing->code, true);
    form.across.set(to_string(storageGridRows(*existing)));
    form.down.set(to_string(storageGridColumns(*existing)));
    form.type.set(existing->componentType);
    const auto millimetres = [](int value) { return value > 0 ? to_string(value) : string(); };
    form.width.set(millimetres(existing->slotWidth));
    form.depth.set(millimetres(existing->slotDepth));
    form.height.set(millimetres(existing->slotHeight));
    form.active = kName;
  } else {
    form.across.set("6");
    form.down.set("4");
  }
  ui_.storage = move(form);
  ui_.mode = PageState::Mode::Storage;
  message_.clear();
  dirty_ = true;
}

vector<int> App::storageFields() const {
  const auto& form = ui_.storage;
  if (!form.rackId.empty() && !form.organizer) return {kName, kFor};
  if (!form.rackId.empty()) return {kName, kWidth, kDeep, kTall, kFor};
  if (!form.organizer) return {kWhat, kFor};
  return {kWhat, kName, kAcross, kDown, kWidth, kDeep, kTall, kFor};
}

// Empty when it can be saved. The words stand beside the field they are about.
string App::storageProblem(int field) const {
  const auto& form = ui_.storage;
  if (field == kName && (form.organizer || !form.rackId.empty())) {
    const auto name = trim(form.name.text);
    if (form.organizer) {
      string error;
      return validateStorageName(store_, name, form.rackId, error) ? string()
             : name.empty()                                        ? "It needs a name"
                                                                   : error;
    }
    const auto code = toUpper(name);
    if (rackNumberFromCode(code) <= 0 || code != "R" + to_string(rackNumberFromCode(code))) return "Like R12";
    const auto& racks = store_.racks();
    const bool taken = any_of(racks.begin(), racks.end(), [&](const InventatoryRack& rack) {
      return rack.id != form.rackId && toLower(rack.code) == toLower(code);
    });
    return taken ? "You have a " + code + " already" : string();
  }
  if (field == kAcross && form.organizer && form.rackId.empty()) {
    const int across = numberIn(form.across);
    return across >= 1 && across <= kOrganizerMaxRows ? string() : "1 to " + to_string(kOrganizerMaxRows);
  }
  if (field == kDown && form.organizer && form.rackId.empty()) {
    const int down = numberIn(form.down);
    return down >= 1 && down <= kOrganizerMaxColumns ? string() : "1 to " + to_string(kOrganizerMaxColumns);
  }
  if (field == kFor && !form.organizer && trim(form.type.text).empty()) return "Every rack is for one kind of part";
  if (isSize(field) && form.organizer) {
    const auto size = slotSize(form);
    const bool empty = trim(form.width.text).empty() && trim(form.depth.text).empty() && trim(form.height.text).empty();
    if (!empty && (size[0] <= 0 || size[1] <= 0 || size[2] <= 0)) return "All three in mm, or none";
  }
  return {};
}

void App::saveStorage() {
  auto& form = ui_.storage;
  for (const int field : storageFields()) {
    if (storageProblem(field).empty()) continue;
    form.active = field;
    form.asked = true;
    return;
  }
  const auto type = trim(form.type.text);
  ui_.mode = PageState::Mode::Browse;
  if (form.rackId.empty()) {
    const bool added = form.organizer ? addOrganizer(trim(form.name.text), numberIn(form.across), numberIn(form.down),
                                                     type, slotSize(form))
                                      : addPrintedRack(type);
    if (!added) return;
    if (const auto* rack = selectedRack(); rack != nullptr && inventorySaver_.status() == InventorySaveStatus::Quiet) {
      sayDone("Added " + rackTitle(*rack) + ", " + to_string(storageGridRows(*rack) * storageGridColumns(*rack)) +
              " slots");
    }
    return;
  }

  auto& racks = store_.racks();
  const auto rack = find_if(racks.begin(), racks.end(),
                            [&](const InventatoryRack& each) { return each.id == form.rackId; });
  if (rack == racks.end()) return;
  const auto code = form.organizer ? trim(form.name.text) : toUpper(trim(form.name.text));
  const auto size = form.organizer ? slotSize(form) : array<int, 3>{};
  const bool resized = size != array<int, 3>{rack->slotWidth, rack->slotDepth, rack->slotHeight};
  if (rack->code == code && rack->componentType == type && !resized) return;
  const auto before = rackTitle(*rack);
  const bool renamed = rack->code != code;
  const bool kind = rack->componentType != type;
  rack->code = code;
  rack->componentType = type;
  rack->slotWidth = size[0];
  rack->slotDepth = size[1];
  rack->slotHeight = size[2];
  const auto after = rackTitle(*rack);
  InventoryCommitDraft draft;
  draft.message = renamed ? "Renamed " + before + " to " + after
                  : kind  ? after + " is for " + (type.empty() ? string("anything") : type) + " now"
                          : "Changed the slot size of " + after;
  logActivity("rack", draft.message);
  const auto rackId = form.rackId;
  const bool saved = saveInventoryState(draft);
  // A rack with another number moves in the list.
  selectRackById(rackId);
  message_.clear();
  if (saved) sayDone(draft.message);
}

void App::handleStorageKey(const KeyEvent& key) {
  dirty_ = true;
  auto& form = ui_.storage;
  const auto fields = storageFields();
  const auto at = find(fields.begin(), fields.end(), form.active);
  const auto position = at == fields.end() ? 0 : static_cast<int>(at - fields.begin());
  const auto go = [&](int delta) {
    form.active = fields[static_cast<size_t>(clamp(position + delta, 0, static_cast<int>(fields.size()) - 1))];
    form.suggestion = -1;
    if (form.active == kWhat) return;
    auto& edit = editOf(form, form.active);
    edit.set(edit.text, form.active != kName);
  };
  switch (key.type) {
    case KeyType::Escape: ui_.mode = PageState::Mode::Browse; return;
    case KeyType::Enter: saveStorage(); return;
    case KeyType::Tab: go(1); return;
    case KeyType::TabReverse: go(-1); return;
    default: break;
  }
  const int step = key.type == KeyType::Down ? 1 : key.type == KeyType::Up ? -1 : 0;
  if (form.active == kWhat) {
    if (key.type == KeyType::Left || key.type == KeyType::Right || (key.type == KeyType::Character && key.ch == ' ')) {
      form.organizer = !form.organizer;
      form.asked = false;
    } else if (step != 0) {
      go(step);
    } else if (key.type == KeyType::Character) {
      // Somebody who starts to type means the name.
      go(1);
      handleStorageKey(key);
    }
    return;
  }
  if (form.active == kAcross || form.active == kDown) {
    auto& number = form.active == kAcross ? form.across : form.down;
    const int most = form.active == kAcross ? kOrganizerMaxRows : kOrganizerMaxColumns;
    if (step != 0) number.set(to_string(clamp(numberIn(number) - step, 1, most)));
    else if (key.type != KeyType::Character || (key.ch >= '0' && key.ch <= '9')) look::editText(number, key, 4);
    return;
  }
  if (form.active == kFor && step != 0) {
    if (form.suggestion < 0) form.suggestedFor = form.type.chosen ? string() : form.type.text;
    const auto kinds = kindsLike(form.suggestedFor);
    if (kinds.empty() || (form.suggestion < 0 && step < 0)) {
      go(step);
      return;
    }
    form.suggestion = clamp(form.suggestion + step, 0, static_cast<int>(kinds.size()) - 1);
    form.type.set(kinds[static_cast<size_t>(form.suggestion)]);
    return;
  }
  if (step != 0) {
    go(step);
    return;
  }
  if (isSize(form.active)) {
    if (key.type != KeyType::Character || (key.ch >= '0' && key.ch <= '9'))
      look::editText(editOf(form, form.active), key, 4);
    return;
  }
  form.suggestion = -1;
  look::editText(form.active == kName ? form.name : form.type, key, 60);
}

// How many slots across and down the form has now. Nothing when an organizer can't be that big.
optional<pair<int, int>> App::storageSize() const {
  const auto& form = ui_.storage;
  if (!form.organizer && form.rackId.empty()) return pair{5, 5};
  const int across = numberIn(form.across);
  const int down = numberIn(form.down);
  if (across < 1 || across > kOrganizerMaxRows || down < 1 || down > kOrganizerMaxColumns) return nullopt;
  return pair{across, down};
}

string App::storageName() const {
  const auto& form = ui_.storage;
  const auto typed = trim(form.name.text);
  if (form.organizer) return typed.empty() ? "New organizer" : typed;
  if (form.rackId.empty()) return "Rack " + nextRackCode().substr(1);
  return "Rack " + (typed.empty() ? typed : toUpper(typed).substr(1));
}

vector<look::KeyHint> App::storageKeys() const {
  const auto& form = ui_.storage;
  const bool number = form.active == kAcross || form.active == kDown;
  const look::KeyHint arrows = form.active == kWhat ? look::KeyHint{"Left/Right", "change"}
                                                    : look::KeyHint{"Up/Down", number ? "one more or less"
                                                                               : form.active == kFor ? "choose"
                                                                                                     : "other field"};
  return {{"Tab", "next"}, arrows, {"Enter", form.rackId.empty() ? "add" : "save"}, {"Esc", "cancel"}};
}

void App::drawStorage(look::PageCanvas& page, look::FrameText& about) const {
  const bool isNew = ui_.storage.rackId.empty();
  const auto size = storageSize();
  about.searchable = false;
  about.text = isNew ? "New storage" : "Editing " + storageName();
  about.note = size ? to_string(size->first * size->second) + " slots" : "";
  about.keys = storageKeys();

  const int height = (page.small ? 8 : 9) + (ui_.storage.organizer ? 2 : 0);
  // In a tall window the form stays near the picture.
  const int y = min(page.bottom - height + 1, page.top + 22);
  drawStoragePicture(page, y);
  page.opened(y, height);
  drawStorageFields(page, page.small ? y : y + 1);
  drawStorageButtons(page, y + height - (page.small ? 1 : 2));
}

void App::drawStoragePicture(look::PageCanvas& page, int formAt) const {
  auto& canvas = page.canvas;
  const auto size = storageSize();
  look::StoreFace face;
  face.name = storageName();
  if (size) tie(face.across, face.down) = *size;
  if (!ui_.storage.rackId.empty()) {
    const auto& racks = store_.racks();
    const auto indices = sortedRackIndices();
    const auto stores = storeFaces(false);
    for (size_t index = 0; index < indices.size() && index < stores.size(); ++index) {
      if (racks[indices[index]].id == ui_.storage.rackId) face.slots = stores[index].slots;
    }
  }
  if (page.small) {
    if (size) look::placePicture(page, page.top, face, {-1, -1});
    return;
  }
  // Ten slots down need the row of the name too.
  const int gridAt = size ? max(page.top, min(page.top + 2, formAt - 1 - look::slotGridRows(face))) : page.top + 2;
  if (gridAt > page.top) {
    const int after = canvas.put(page.text, page.top, look::fit(face.name, 50), Ink::Text, true) + 1;
    if (size) canvas.put(after, page.top, to_string(face.across) + " by " + to_string(face.down), Ink::Muted);
  }
  if (size) {
    look::slotGrid(page, gridAt, face, {-1, -1}, false, [](look::SlotAt) {});
  } else {
    canvas.put(page.text, page.top + 2,
               "An organizer can be up to " + to_string(kOrganizerMaxRows) + " by " + to_string(kOrganizerMaxColumns) +
                   ". Add a bigger one as two.",
               Ink::Warn);
  }
}

void App::drawStorageLabel(look::PageCanvas& page, int x, int y, int field, const string& words) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const bool here = ui_.storage.active == field;
  const string id = "storage." + to_string(field);
  canvas.put(x, y, words, here ? Ink::Text : canvas.hovered(id) ? Ink::Second : Ink::Muted, here);
  canvas.click(x, y, 34, 1, id, [self, field] {
    self->ui_.storage.active = field;
    self->ui_.storage.suggestion = -1;
    self->dirty_ = true;
  });
}

// The words beside a field, or what is wrong with it once something is typed.
void App::drawStorageHint(look::PageCanvas& page, int x, int y, int field, const string& words) const {
  const auto& form = ui_.storage;
  // Half a slot size is only a problem once Enter was pressed.
  const bool untouched = (field == kName && trim(form.name.text).empty()) || isSize(field);
  const auto problem = form.asked || !untouched ? storageProblem(field) : string();
  page.canvas.put(x, y, look::fit(problem.empty() ? words : problem, page.right - x + 1),
                  problem.empty() ? Ink::Muted : Ink::Warn);
}

void App::drawStorageKind(look::PageCanvas& page, int x, int y) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& form = ui_.storage;
  const bool here = form.active == kWhat;
  for (const bool organizer : {true, false}) {
    const string words = organizer ? "Organizer or box" : "Printed rack";
    const string id = organizer ? "what.organizer" : "what.rack";
    const bool chosen = organizer == form.organizer;
    const int columns = static_cast<int>(words.size()) + 2;
    canvas.fill(x, y, columns, 1,
                chosen               ? (here ? Ink::Lit : Ink::Selected)
                : canvas.hovered(id) ? Ink::Selected
                                     : Ink::Raised);
    canvas.put(x + 1, y, words, chosen ? (here ? Ink::LitText : Ink::Text) : Ink::Muted, chosen);
    canvas.click(x, y, columns, 1, id, [self, organizer] {
      self->ui_.storage.organizer = organizer;
      self->ui_.storage.active = kWhat;
      self->ui_.storage.asked = false;
      self->dirty_ = true;
    });
    x += columns + 1;
  }
}

void App::drawStorageFields(look::PageCanvas& page, int y) const {
  auto& canvas = page.canvas;
  const auto& form = ui_.storage;
  const bool isNew = form.rackId.empty();
  const int fieldAt = page.text + 11;
  const int hintAt = fieldAt + 30;
  if (isNew) {
    drawStorageLabel(page, page.text, y, kWhat, "What");
    drawStorageKind(page, fieldAt, y);
    y += 2;
  }
  if (form.organizer || !isNew) {
    drawStorageLabel(page, page.text, y, kName, "Name");
    page.editField(fieldAt, y, 28, form.name, form.active == kName);
    drawStorageHint(page, hintAt, y, kName, {});
  } else {
    canvas.put(page.text, y, "Name", Ink::Muted);
    canvas.put(fieldAt + 1, y, nextRackCode(), Ink::Text, true);
    canvas.put(hintAt, y, "The next free number, always 5 by 5", Ink::Muted);
  }
  y += 2;
  if (form.organizer && isNew) {
    drawStorageLabel(page, page.text, y, kAcross, "Across");
    page.editField(fieldAt, y, 6, form.across, form.active == kAcross);
    drawStorageLabel(page, fieldAt + 11, y, kDown, "Down");
    page.editField(fieldAt + 17, y, 6, form.down, form.active == kDown);
    const auto size = storageSize();
    drawStorageHint(page, hintAt, y, storageProblem(kAcross).empty() ? kDown : kAcross,
                    size ? "Slots A1 to " + look::slotName({size->first - 1, size->second - 1}) : string());
    y += 2;
  }
  if (form.organizer) {
    drawStorageLabel(page, page.text, y, isSize(form.active) ? form.active : kWidth, "Slot size");
    int x = fieldAt;
    for (const int field : {kWidth, kDeep, kTall}) {
      auto& edit = field == kWidth ? form.width : field == kDeep ? form.depth : form.height;
      page.editField(x, y, 6, edit, form.active == field);
      if (field != kTall) canvas.put(x + 7, y, "by", Ink::Muted);
      x += 10;
    }
    drawStorageHint(page, hintAt, y, kWidth, "Inside, in mm, can stay empty");
    y += 2;
  }
  drawStorageLabel(page, page.text, y, kFor, "For");
  page.editField(fieldAt, y, 28, form.type, form.active == kFor);
  if (form.organizer && form.active != kFor && trim(form.type.text).empty())
    canvas.put(fieldAt + 1, y, "All kinds of parts", Ink::Muted);
  if (form.asked) canvas.put(hintAt, y, storageProblem(kFor), Ink::Warn);
}

void App::drawStorageButtons(look::PageCanvas& page, int y) const {
  const auto& form = ui_.storage;
  const bool wrongKind = form.asked && !storageProblem(kFor).empty();
  const bool wrongSize = form.asked && !storageProblem(kWidth).empty();
  if (wrongKind || wrongSize || !storageProblem(kAcross).empty() || !storageProblem(kDown).empty()) {
    page.buttonsRight(y, {{"Cancel", "Esc"}});
    return;
  }
  const bool unnamed = form.organizer && trim(form.name.text).empty();
  const auto words = !form.rackId.empty() ? string("Save")
                     : unnamed            ? string("Add it")
                                          : "Add " + look::fit(storageName(), 18);
  page.buttonsRight(y, {{words, "Enter", look::ButtonKind::Main}, {"Cancel", "Esc"}});
}

// Deleting asks once, in the place where the thing is shown. `u` brings it back.
void App::askDelete(const string& id) {
  ui_.deleting = id;
  ui_.mode = PageState::Mode::Deleting;
  message_.clear();
  dirty_ = true;
}

void App::askRackDelete() {
  const auto* rack = selectedRack();
  if (rack == nullptr) return;
  if (const auto parts = static_cast<int>(rackOccupiedSlotCount(store_, *rack)); parts > 0) {
    setMessage(rackTitle(*rack) + " still has " + voiceCount(parts, "part", "parts") + " in it. Move " +
                   (parts == 1 ? "it" : "them") + " first",
               7, UiMessageSeverity::Warning);
    return;
  }
  askDelete(rack->id);
}

void App::handleDeleteKey(const KeyEvent& key) {
  // Nothing brings a project back, so for that one Enter isn't enough.
  const bool forGood = page_ == Page::Projects;
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                                                 : '\0';
  const bool yes = forGood ? ch == 'y' : key.type == KeyType::Enter;
  if (!yes && key.type != KeyType::Escape && !(forGood && ch == 'x')) return;
  dirty_ = true;
  ui_.mode = PageState::Mode::Browse;
  const auto id = move(ui_.deleting);
  ui_.deleting.clear();
  if (!yes) return;
  if (forGood) {
    deleteBomProject(id);
    return;
  }
  const auto before = inventoryCommits_.empty() ? string() : inventoryCommits_.front().id;
  string name;
  if (page_ == Page::Racks) {
    const auto& racks = store_.racks();
    const auto rack = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& each) { return each.id == id; });
    if (rack == racks.end()) return;
    name = rackTitle(*rack);
    deleteRack(id);
  } else {
    const auto* item = store_.findById(id);
    if (item == nullptr) return;
    name = look::partFacts(*item).name();
    // The next part takes its place in the list.
    const auto order = partOrder();
    const auto at = find_if(order.begin(), order.end(), [&](size_t index) { return store_.items()[index].id == id; });
    string next;
    if (at != order.end() && at + 1 != order.end()) next = store_.items()[*(at + 1)].id;
    else if (at != order.end() && at != order.begin()) next = store_.items()[*(at - 1)].id;
    deletePart(id);
    ui_.open = false;
    ui_.partId = next;
  }
  if (!inventoryCommits_.empty() && inventoryCommits_.front().id != before) sayDone("Deleted " + name);
}

}  // namespace inventatory
