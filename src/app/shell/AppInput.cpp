// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Who gets a key or a click.

#include "App.h"

#include "core/text/AsciiText.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/mouse.hpp>

#include <algorithm>

namespace inventatory {

using namespace std;

void App::handleKey(const KeyEvent& key) {
  if (droppingInput_ > 0) return;
  // Only the resize notice is drawn then, and a key must not act on a page that nobody sees.
  if (workspaceBlockedByTerminalSize()) return;
  if (inventoryRecoveryRequired_) return handleRecoveryKey(key);
  if (page_ == Page::Update) return handleUpdateKey(key);
  if (inputMode_ == InputMode::PathEntry) return handlePathEntryKey(key);
  if (inputMode_ == InputMode::ExitConfirmation) return handleExitConfirmationKey(key);
  // A setup takes every key, so a Wi-Fi password is never read as a shortcut.
  switch (page_) {
    case Page::ScanSetup: return handleInventatoryScanSetupKey(key);
    case Page::VendorSetup: return handleVendorSetupKey(key);
    case Page::Onboarding: return handleOnboardingKey(key);
    default: return handlePageKey(key);
  }
}

void App::handleExitConfirmationKey(const KeyEvent& key) {
  if (key.type == KeyType::Escape) {
    inputMode_ = InputMode::None;
    dirty_ = true;
    return;
  }
  if (key.type != KeyType::Character) return;
  const auto ch = asciiToLower(static_cast<unsigned char>(key.ch));
  if (ch == 's') {
    if (inventorySaver_.status() == InventorySaveStatus::Conflict) return;
    retrySaveState();
    if (hasPendingPersistence()) return;
    inputMode_ = InputMode::None;
    requestUserExit();
  } else if (ch == 'd') {
    inputMode_ = InputMode::None;
    discardOnExit_ = true;
    running_ = false;
  }
}

bool App::handleMouse(const ftxui::Mouse& mouse) {
  if (droppingInput_ > 0 || workspaceBlockedByTerminalSize()) return false;
  // What is drawn last is on top.
  const auto hit = find_if(uiTargets_.rbegin(), uiTargets_.rend(),
                           [&](const UiTarget& target) { return uiBoxContains(target.bounds, mouse.x, mouse.y); });
  const auto hovered = hit == uiTargets_.rend() ? string() : hit->id;
  if (hoveredTargetId_ != hovered) {
    hoveredTargetId_ = hovered;
    dirty_ = true;
  }

  if (mouse.button == ftxui::Mouse::WheelUp || mouse.button == ftxui::Mouse::WheelDown) {
    const int delta = mouse.button == ftxui::Mouse::WheelUp ? -1 : 1;
    if (page_ == Page::Update) {
      handleUpdateKey({delta < 0 ? KeyType::Up : KeyType::Down, '\0', {}});
    } else if (!guidePage()) {
      moveCursor(delta);
    }
    return true;
  }

  if (mouse.button == ftxui::Mouse::Left && mouse.motion == ftxui::Mouse::Pressed && hit != uiTargets_.rend()) {
    // It may draw a new frame, which clears the list.
    const auto activate = hit->activate;
    activate();
    dirty_ = true;
    return true;
  }
  return !hovered.empty();
}

}  // namespace inventatory
