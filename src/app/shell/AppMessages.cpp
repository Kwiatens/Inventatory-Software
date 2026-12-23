// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - the message in the bottom row.

#include "App.h"

#include "core/vendor/VendorRateLimits.h"
#include "ui/shared/AppUiShared.h"

#include <ctime>
#include <string>
#include <utility>

namespace inventatory {

using namespace std;

void App::setMessage(string text, int seconds) {
  setMessage(move(text), seconds, kLegacyMessageSeverity);
}

void App::setMessage(string text, int seconds, UiMessageSeverity severity) {
  message_ = move(text);
  messageSeverity_ = severity;
  messageUntil_ = time(nullptr) + seconds;
  messageFlashStartedAt_ = uiAnimationTicks();
  dirty_ = true;
}

bool App::messageVisible() const {
  return !message_.empty() && time(nullptr) <= messageUntil_;
}

void App::clearMessageIfExpired() {
  if (!messageVisible() && !message_.empty()) {
    message_.clear();
    messageSeverity_ = kLegacyMessageSeverity;
    messageFlashStartedAt_ = -1;
    dirty_ = true;
  }
}

void App::processVendorNotices() {
  for (const auto& notice : VendorRateLimits::instance().takeNotices()) {
    setMessage(notice.text, 10, notice.limitReached ? UiMessageSeverity::Error : UiMessageSeverity::Warning);
  }
}

}  // namespace inventatory
