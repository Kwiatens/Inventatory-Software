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

enum StorageField : int { kWhat, kName, kAcross, kDown, kFor };

int numberIn(const look::TextEdit& edit) {
  const auto text = trim(edit.text);
  if (text.empty() || text.size() > 4 || text.find_first_not_of("0123456789") != string::npos) return 0;
  return atoi(text.c_str());
}

}  // namespace

string App::nextRackCode() const {
  long long next = 1;
  for (const auto& rack : store_.racks()) next = max(next, static_cast<long long>(rackNumberFromCode(rack.code)) + 1);
  return "R" + to_string(next);
}

void App::beginLookStorage(const InventatoryRack* existing) {
  NewLook::Storage form;
  if (existing != nullptr) {
    form.rackId = existing->id;
    form.organizer = isOrganizer(*existing);
    form.name.set(existing->code, true);
    form.across.set(to_string(storageGridRows(*existing)));
    form.down.set(to_string(storageGridColumns(*existing)));
    form.type.set(existing->componentType);
    form.active = kName;
  } else {
    form.across.set("6");
    form.down.set("4");
  }
  look_.storage = move(form);
  look_.mode = NewLook::Mode::Storage;
  message_.clear();
  dirty_ = true;
}

vector<int> App::lookStorageFields() const {
  const auto& form = look_.storage;
  if (!form.rackId.empty()) return {kName, kFor};
  if (!form.organizer) return {kWhat, kFor};
  return {kWhat, kName, kAcross, kDown, kFor};
}

// Empty when it can be saved. The words stand beside the field they are about.
string App::lookStorageProblem(int field) const {
  const auto& form = look_.storage;
  if (field == kName && (form.organizer || !form.rackId.empty())) {
    const auto name = trim(form.name.text);
    if (form.organizer) {
      string error;
      return validateStorageName(store_, name, form.rackId, error) ? string() : name.empty() ? "It needs a name" : error;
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
  return {};
}

void App::saveLookStorage() {
  auto& form = look_.storage;
  for (const int field : lookStorageFields()) {
    if (lookStorageProblem(field).empty()) continue;
    form.active = field;
    form.asked = true;
    return;
  }
  const auto type = trim(form.type.text);
  look_.mode = NewLook::Mode::Browse;
  if (form.rackId.empty()) {
    const auto before = store_.racks().size();
    if (form.organizer) {
      storagePendingName_ = trim(form.name.text);
      storagePendingRows_ = numberIn(form.across);
      storagePendingColumns_ = numberIn(form.down);
      createPendingOrganizer(type);
    } else {
      createRackWithType(type);
    }
    rackRow_ = 0;
    rackColumn_ = 0;
    if (store_.racks().size() == before) return;
    if (const auto* rack = selectedRack(); rack != nullptr && inventorySaver_.status() == InventorySaveStatus::Quiet) {
      lookSaid("Added " + rackTitle(*rack) + ", " + to_string(storageGridRows(*rack) * storageGridColumns(*rack)) + " slots");
    }
    return;
  }

  auto& racks = store_.racks();
  const auto rack = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& each) { return each.id == form.rackId; });
  if (rack == racks.end()) return;
  const auto code = form.organizer ? trim(form.name.text) : toUpper(trim(form.name.text));
  if (rack->code == code && rack->componentType == type) return;
  const auto before = rackTitle(*rack);
  const bool renamed = rack->code != code;
  rack->code = code;
  rack->componentType = type;
  const auto after = rackTitle(*rack);
  InventoryCommitDraft draft;
  draft.message = renamed ? "Renamed " + before + " to " + after : after + " is for " + (type.empty() ? string("anything") : type) + " now";
  logActivity("rack", draft.message);
  const auto rackId = form.rackId;
  const bool saved = saveInventoryState(draft);
  // A rack with another number moves in the list.
  const auto order = sortedRackIndices();
  for (size_t position = 0; position < order.size(); ++position) {
    if (store_.racks()[order[position]].id == rackId) rackSelection_ = position;
  }
  syncRackSelection();
  message_.clear();
  if (saved) lookSaid(draft.message);
}

void App::handleLookStorageKey(const KeyEvent& key) {
  dirty_ = true;
  auto& form = look_.storage;
  const auto fields = lookStorageFields();
  const auto at = find(fields.begin(), fields.end(), form.active);
  const auto position = at == fields.end() ? 0 : static_cast<int>(at - fields.begin());
  const auto go = [&](int delta) {
    form.active = fields[static_cast<size_t>(clamp(position + delta, 0, static_cast<int>(fields.size()) - 1))];
    form.suggestion = -1;
    auto* edit = form.active == kName ? &form.name : form.active == kAcross ? &form.across : form.active == kDown ? &form.down : &form.type;
    if (form.active != kWhat) edit->set(edit->text, form.active != kName);
  };
  switch (key.type) {
    case KeyType::Escape:
      look_.mode = NewLook::Mode::Browse;
      return;
    case KeyType::Enter: saveLookStorage(); return;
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
    const auto kinds = lookKinds(form.suggestedFor);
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
  form.suggestion = -1;
  look::editText(form.active == kName ? form.name : form.type, key, 60);
}

void App::drawLookStorage(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& form = look_.storage;
  const bool isNew = form.rackId.empty();
  const int across = form.organizer || !isNew ? numberIn(form.across) : 5;
  const int down = form.organizer || !isNew ? numberIn(form.down) : 5;
  const bool drawable = across >= 1 && across <= kOrganizerMaxRows && down >= 1 && down <= kOrganizerMaxColumns;
  const auto typedName = trim(form.name.text);
  const auto name = form.organizer ? (typedName.empty() ? string("New organizer") : typedName)
                                   : "Rack " + (isNew ? nextRackCode() : toUpper(typedName)).substr(isNew || !typedName.empty() ? 1 : 0);

  about.searchable = false;
  about.text = isNew ? "New storage" : "Editing " + name;
  about.note = drawable ? to_string(across * down) + " slots" : "";
  const bool number = form.active == kAcross || form.active == kDown;
  about.keys = {{"Tab", "next"}, {"Up/Down", number ? "one more or less" : form.active == kFor ? "choose" : "other field"},
                {"Enter", isNew ? "add" : "save"}, {"Esc", "cancel"}};
  if (form.active == kWhat) about.keys[1] = {"Left/Right", "change"};

  look::StoreFace face;
  face.name = name;
  face.across = drawable ? across : 0;
  face.down = drawable ? down : 0;
  if (!isNew) {
    const auto& racks = store_.racks();
    const auto indices = sortedRackIndices();
    const auto stores = lookStores(false);
    for (size_t index = 0; index < indices.size() && index < stores.size(); ++index) {
      if (racks[indices[index]].id == form.rackId) face.slots = stores[index].slots;
    }
  }
  const int blockRows = page.small ? 8 : 9;
  // In a tall window the form stays near the picture.
  const int block = min(page.bottom - blockRows + 1, page.top + 22);
  if (page.small) {
    if (drawable) look::placePicture(page, page.top, face, {-1, -1});
  } else {
    // Ten slots down need the row of the name too.
    const int gridAt = drawable ? max(page.top, min(page.top + 2, block - 1 - look::slotGridRows(face))) : page.top + 2;
    if (gridAt > page.top) {
      const int after = canvas.put(page.text, page.top, look::fit(name, 50), Ink::Text, true) + 1;
      if (drawable) canvas.put(after, page.top, to_string(across) + " by " + to_string(down), Ink::Muted);
    }
    if (drawable) {
      look::slotGrid(page, gridAt, face, {-1, -1}, false, [](look::SlotAt) {});
    } else {
      canvas.put(page.text, page.top + 2, "An organizer can be up to " + to_string(kOrganizerMaxRows) + " by " + to_string(kOrganizerMaxColumns) +
                                              ". Add a bigger one as two.", Ink::Warn);
    }
  }

  page.opened(block, blockRows);
  const int fieldAt = page.text + 11;
  const auto label = [&](int field, int x, int y, const string& words) {
    const bool here = form.active == field;
    const string id = "storage." + to_string(field);
    canvas.put(x, y, words, here ? Ink::Text : canvas.hovered(id) ? Ink::Second : Ink::Muted, here);
    canvas.click(x, y, 34, 1, id, [self, field] {
      self->look_.storage.active = field;
      self->look_.storage.suggestion = -1;
      self->dirty_ = true;
    });
  };
  const auto hint = [&](int field, int x, int y, const string& words) {
    const auto problem = form.asked || (field != kFor && !(field == kName && typedName.empty())) ? lookStorageProblem(field) : string();
    canvas.put(x, y, look::fit(problem.empty() ? words : problem, page.right - x + 1), problem.empty() ? Ink::Muted : Ink::Warn);
  };
  int y = block + (page.small ? 0 : 1);
  if (isNew) {
    label(kWhat, page.text, y, "What");
    int x = fieldAt;
    for (const bool organizer : {true, false}) {
      const string words = organizer ? "Organizer or box" : "Printed rack";
      const bool chosen = organizer == form.organizer;
      const int columns = static_cast<int>(words.size()) + 2;
      const string id = organizer ? "what.organizer" : "what.rack";
      canvas.fill(x, y, columns, 1, chosen ? (form.active == kWhat ? Ink::Lit : Ink::Selected) : canvas.hovered(id) ? Ink::Selected : Ink::Raised);
      canvas.put(x + 1, y, words, chosen ? (form.active == kWhat ? Ink::LitText : Ink::Text) : Ink::Muted, chosen);
      canvas.click(x, y, columns, 1, id, [self, organizer] {
        self->look_.storage.organizer = organizer;
        self->look_.storage.active = kWhat;
        self->look_.storage.asked = false;
        self->dirty_ = true;
      });
      x += columns + 1;
    }
    y += 2;
  }
  if (form.organizer || !isNew) {
    label(kName, page.text, y, "Name");
    page.editField(fieldAt, y, 28, form.name, form.active == kName);
    hint(kName, fieldAt + 30, y, {});
  } else {
    canvas.put(page.text, y, "Name", Ink::Muted);
    canvas.put(fieldAt + 1, y, nextRackCode(), Ink::Text, true);
    canvas.put(fieldAt + 30, y, "The next free number, always 5 by 5", Ink::Muted);
  }
  y += 2;
  if (form.organizer && isNew) {
    label(kAcross, page.text, y, "Across");
    page.editField(fieldAt, y, 6, form.across, form.active == kAcross);
    label(kDown, fieldAt + 11, y, "Down");
    page.editField(fieldAt + 17, y, 6, form.down, form.active == kDown);
    const auto problem = lookStorageProblem(kAcross).empty() ? kDown : kAcross;
    hint(problem, fieldAt + 30, y,
         drawable ? "Slots A1 to " + look::slotName({across - 1, down - 1}) : string());
    y += 2;
  }
  label(kFor, page.text, y, "For");
  page.editField(fieldAt, y, 28, form.type, form.active == kFor);
  if (form.organizer && form.active != kFor && trim(form.type.text).empty()) canvas.put(fieldAt + 1, y, "All kinds of parts", Ink::Muted);
  const auto problem = form.asked ? lookStorageProblem(kFor) : string();
  if (!problem.empty()) canvas.put(fieldAt + 30, y, problem, Ink::Warn);
  const int buttonRow = block + blockRows - (page.small ? 1 : 2);
  const bool sized = lookStorageProblem(kAcross).empty() && lookStorageProblem(kDown).empty();
  if (!problem.empty() || !sized) {
    page.buttonsRight(buttonRow, {{"Cancel", "Esc"}});
  } else {
    page.buttonsRight(buttonRow, {{isNew ? "Add " + look::fit(name, 18) : string("Save"), "Enter", look::ButtonKind::Main}, {"Cancel", "Esc"}});
  }
}

// Deleting asks once, in the place where the thing is shown. `u` brings it back.
void App::askLookDelete(const string& id) {
  look_.deleting = id;
  look_.mode = NewLook::Mode::Deleting;
  message_.clear();
  dirty_ = true;
}

void App::askLookRackDelete() {
  const auto* rack = selectedRack();
  if (rack == nullptr) return;
  if (const int parts = rackOccupiedSlotCount(store_, *rack); parts > 0) {
    setMessage(rackTitle(*rack) + " still has " + voiceCount(parts, "part", "parts") + " in it. Move " + (parts == 1 ? "it" : "them") + " first", 7,
               UiMessageSeverity::Warning);
    return;
  }
  askLookDelete(rack->id);
}

void App::handleLookDeleteKey(const KeyEvent& key) {
  if (key.type != KeyType::Enter && key.type != KeyType::Escape) return;
  dirty_ = true;
  look_.mode = NewLook::Mode::Browse;
  const auto id = move(look_.deleting);
  look_.deleting.clear();
  if (key.type == KeyType::Escape) return;
  const auto before = inventoryCommits_.empty() ? string() : inventoryCommits_.front().id;
  string name;
  if (page_ == Page::Racks) {
    const auto& racks = store_.racks();
    const auto rack = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& each) { return each.id == id; });
    if (rack == racks.end()) return;
    name = rackTitle(*rack);
    rackDeleteConfirmationRackId_ = id;
    rackDeleteConfirmationUntil_ = 0;
    confirmRackDeletion();
  } else {
    const auto* item = store_.findById(id);
    if (item == nullptr) return;
    name = look::partFacts(*item).name();
    // The next part takes its place in the list.
    const auto order = lookPartOrder();
    const auto at = find_if(order.begin(), order.end(), [&](size_t index) { return store_.items()[index].id == id; });
    string next;
    if (at != order.end() && at + 1 != order.end()) next = store_.items()[*(at + 1)].id;
    else if (at != order.end() && at != order.begin()) next = store_.items()[*(at - 1)].id;
    deleteConfirmationItemId_ = id;
    confirmDeleteSelectedItem();
    look_.open = false;
    look_.partId = next;
  }
  if (!inventoryCommits_.empty() && inventoryCommits_.front().id != before) lookSaid("Deleted " + name);
}

}  // namespace inventatory
