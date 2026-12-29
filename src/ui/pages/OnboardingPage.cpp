// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The questions of the first start. GuidePage.cpp draws them.

#include "App.h"

#include "core/text/AsciiText.h"
#include "platform/system/StartupRegistration.h"

namespace inventatory {

using namespace std;

void App::advanceOnboarding() {
  dirty_ = true;
  if (onboardingStep_ == OnboardingStep::ScanR1) finishOnboarding();
  else onboardingStep_ = static_cast<OnboardingStep>(static_cast<int>(onboardingStep_) + 1);
}

void App::finishOnboarding() {
  settings_.completedOnboardingVersion = 1;
  settingsDraft_ = settings_;
  const bool saved = saveAppSettings(settingsPath_, settings_);
#ifndef _WIN32  // The installer makes the shortcuts there, and the user may have said no to them.
  string shortcutError;
  if (!createDesktopShortcut(shortcutError))
    setMessage("Inventatory isn't in your list of apps: " + shortcutError, 7, UiMessageSeverity::Warning);
#endif
  changePage(Page::Stock);
  if (!saved)
    setMessage("Your answers couldn't be saved, so Inventatory asks again next time", 7, UiMessageSeverity::Warning);
}

void App::handleOnboardingKey(const KeyEvent& key) {
  char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch))) : '\0';
  if (ch == 'x') ch = 'n';
  if (onboardingStep_ == OnboardingStep::Currency && key.type == KeyType::Enter &&
      sharedVendorCurrency(settings_).empty())
    ch = 'e';
  if (key.type == KeyType::Escape) {
    finishOnboarding();
    return;
  }
  switch (onboardingStep_) {
    case OnboardingStep::Welcome:
      if (key.type == KeyType::Enter) advanceOnboarding();
      return;
    case OnboardingStep::DataFolder:
      if (ch == 'b') {
        settingsDraft_ = settings_;
        stageInventatoryFolder([this] {
          if (!saveSettingsDraft()) return;
          settingsDraft_ = settings_;
          setMessage("Data folder updated", 3);
        });
      } else if (key.type == KeyType::Enter) {
        advanceOnboarding();
      }
      return;
    case OnboardingStep::Currency: {
      const char* chosen = ch == 'e' ? "EUR" : ch == 'p' ? "PLN" : ch == 'u' ? "USD" : nullptr;
      if (chosen == nullptr) {
        if (key.type == KeyType::Enter && !sharedVendorCurrency(settings_).empty()) advanceOnboarding();
        return;
      }
      settingsDraft_ = settings_;
      setSharedVendorCurrency(settingsDraft_, chosen);
      if (saveSettingsDraft()) advanceOnboarding();
      return;
    }
    case OnboardingStep::BackgroundService:
      if (ch == 'y' || ch == 'n') {
        settingsDraft_ = settings_;
        settingsDraft_.backgroundServiceEnabled = ch == 'y';
        settingsDraft_.backgroundConsentAsked = true;
        if (saveSettingsDraft()) advanceOnboarding();
      }
      return;
    case OnboardingStep::ScanR1:
      if (ch == 'y') {
        returnToOnboardingAfterScan_ = true;
        openInventatoryScanSetup();
      } else if (ch == 'n') {
        advanceOnboarding();
      }
      return;
  }
}

}  // namespace inventatory
