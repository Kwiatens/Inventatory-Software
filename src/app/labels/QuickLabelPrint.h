// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// A quick label the Scan R1 asked for.
//
// The scanner sends a request id and polls with the same id until the result is "completed" or
// "failed", so a lost reply never prints the label twice.

#include "core/scanner/InventatoryScanProtocol.h"

#include <string>

namespace inventatory {

// One press of the print key on one scanner. The scanner makes a new id for each press, also after a
// restart, so the same id is the same press even when the data folder or the pairing has changed since.
struct QuickLabelPrintCacheIdentity {
  DeviceQuickLabelPrintRequest request;
  std::string deviceId;
};

inline bool quickLabelPrintCacheIdentityMatches(const QuickLabelPrintCacheIdentity& cached,
                                                const QuickLabelPrintCacheIdentity& requested) {
  return cached.deviceId == requested.deviceId &&
         cached.request.requestId == requested.request.requestId &&
         cached.request.presetIndex == requested.request.presetIndex &&
         cached.request.revision == requested.request.revision;
}

}  // namespace inventatory
