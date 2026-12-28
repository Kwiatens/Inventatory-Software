// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "App.h"

namespace inventatory {

// Final status line after a settings save that restarted the device service.
struct SettingsBridgeNotice {
  const char* text = "";
  UiMessageSeverity severity = UiMessageSeverity::Info;
};

inline SettingsBridgeNotice settingsBridgeNotice(DeviceServiceRestart restart) {
  switch (restart) {
    case DeviceServiceRestart::Restarted:
      return {"Settings saved", UiMessageSeverity::Success};
    case DeviceServiceRestart::DisabledUntilPaired:
      return {"Settings saved. The scanner can connect after you pair it",
              UiMessageSeverity::Info};
    case DeviceServiceRestart::KeyringLocked:
      return {kScannerKeyringLocked, UiMessageSeverity::Warning};
    case DeviceServiceRestart::Failed:
      break;
  }
  return {"Settings saved, but the scanner can't connect right now", UiMessageSeverity::Warning};
}

}  // namespace inventatory
