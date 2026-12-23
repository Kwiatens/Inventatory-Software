// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - quick-label actions.

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::addQuickLabelPreset() {
  if (settingsDraft_.quickLabelPresets.size() >= kQuickLabelPresetLimit) {
    setMessage("A maximum of 12 quick labels is supported", 3);
    return;
  }
  settingsDraft_.quickLabelPresets.push_back("New label");
  settingsField_ = static_cast<int>(settingsDraft_.quickLabelPresets.size() - 1);
  settingsDirty_ = true;
  beginSettingsFieldEdit(settingsField_);
}

void App::deleteQuickLabelPreset() {
  if (settingsField_ < 0 || settingsField_ >= static_cast<int>(settingsDraft_.quickLabelPresets.size())) return;
  settingsDraft_.quickLabelPresets.erase(settingsDraft_.quickLabelPresets.begin() + settingsField_);
  if (settingsField_ >= static_cast<int>(settingsDraft_.quickLabelPresets.size())) --settingsField_;
  settingsDirty_ = true;
  dirty_ = true;
}

void App::moveQuickLabelPreset(int direction) {
  const int destination = settingsField_ + direction;
  if (settingsField_ < 0 || destination < 0 || destination >= static_cast<int>(settingsDraft_.quickLabelPresets.size())) return;
  swap(settingsDraft_.quickLabelPresets[settingsField_], settingsDraft_.quickLabelPresets[destination]);
  settingsField_ = destination;
  settingsDirty_ = true;
  dirty_ = true;
}

void App::testQuickLabelPreset() {
  if (settingsField_ < 0 || settingsField_ >= static_cast<int>(settingsDraft_.quickLabelPresets.size())) {
    setMessage("Select a quick label first", 3);
    return;
  }
  if (settingsDraft_.printerQueue.empty()) {
    setMessage("No printer configured", 4);
    return;
  }
  const auto context = currentWorkspaceContext();
  if (context == nullptr) {
    setMessage("Printer unavailable while the workspace is changing", 4);
    return;
  }
  if (printerJobs_.running()) {
    setMessage("A printer job is already running; try again shortly", 3);
    return;
  }
  PrinterJob job;
  job.kind = PrinterJobKind::PrintWire;
  job.workspaceGeneration = context->generation;
  job.printerName = settingsDraft_.printerQueue;
  job.text = settingsDraft_.quickLabelPresets[settingsField_];
  job.successPrefix = "Quick label sent";
  queuePrinterJob(move(job));
}

}  // namespace inventatory
