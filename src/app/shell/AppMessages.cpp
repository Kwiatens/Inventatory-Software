// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The message above the keys.

#include "App.h"

#include "core/vendor/VendorRateLimits.h"
#include "ui/shared/AppUiShared.h"

#include <ctime>
#include <string>
#include <utility>

namespace inventatory {

using namespace std;

void App::setMessage(string text, int seconds) {
  setMessage(move(text), seconds, UiMessageSeverity::Info);
}

void App::setMessage(string text, int seconds, UiMessageSeverity severity) {
  message_ = move(text);
  messageSeverity_ = severity;
  messageUntil_ = time(nullptr) + seconds;
  dirty_ = true;
}

bool App::messageVisible() const {
  return !message_.empty() && time(nullptr) <= messageUntil_;
}

void App::clearMessageIfExpired() {
  if (!messageVisible() && !message_.empty()) {
    message_.clear();
    messageSeverity_ = UiMessageSeverity::Info;
    dirty_ = true;
  }
}

void App::processVendorNotices() {
  for (const auto& notice : VendorRateLimits::instance().takeNotices()) {
    setMessage(notice.text, 10, notice.limitReached ? UiMessageSeverity::Error : UiMessageSeverity::Warning);
  }
}

}  // namespace inventatory
