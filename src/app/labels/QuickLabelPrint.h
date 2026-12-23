// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// Inventatory - a quick label the Scan R1 asked for.
//
// The scanner sends a request id and polls with the same id until the result is "completed" or
// "failed", so a lost reply never prints the label twice.

#include "app/workspace/WorkspaceContext.h"
#include "core/scanner/InventatoryScanProtocol.h"

#include <string>

namespace inventatory {

// Polling reuses the request id; only completed or failed ends the exchange. Pending is retryable.
inline bool quickLabelResultIsTerminal(const DeviceQuickLabelPrintResult& result) {
  return result.status == "completed" || result.status == "failed";
}

inline bool quickLabelResultMatchesRequest(const DeviceQuickLabelPrintResult& result,
                                           const std::string& requestId) {
  return !requestId.empty() && result.requestId == requestId;
}

// A cached quick-label result is reused only for the same payload, device and workspace.
struct QuickLabelPrintCacheIdentity {
  DeviceQuickLabelPrintRequest request;
  std::string deviceId;
  std::string labelText;
  WorkspaceGeneration workspaceGeneration = 0;
};

inline bool quickLabelPrintCacheIdentityMatches(const QuickLabelPrintCacheIdentity& cached,
                                                const QuickLabelPrintCacheIdentity& requested) {
  return cached.workspaceGeneration == requested.workspaceGeneration &&
         cached.deviceId == requested.deviceId &&
         cached.request.requestId == requested.request.requestId &&
         cached.request.presetIndex == requested.request.presetIndex &&
         cached.request.revision == requested.request.revision &&
         cached.labelText == requested.labelText;
}

}  // namespace inventatory
