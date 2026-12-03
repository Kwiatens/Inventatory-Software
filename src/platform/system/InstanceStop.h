// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <functional>

namespace inventatory {

enum class BackgroundStopResult {
  NotRunning,  // no other process held the lock
  Stopped,     // it quit after the polite request
  Forced,      // it ignored the request and was terminated
  Failed,      // it is still running
};

// How to see, ask and force one other Inventatory process (the background service or another window).
struct InstanceStopSteps {
  std::function<bool()> running;
  std::function<bool()> requestQuit;  // false while the request cannot be delivered yet
  std::function<bool()> forceStop;
};

// Asks the process to quit and waits gracefulTimeoutMs for it; then terminates it and waits
// forcedTimeoutMs. onWaiting is called about once a second with the seconds waited.
BackgroundStopResult stopInstance(const InstanceStopSteps& steps, int gracefulTimeoutMs, int forcedTimeoutMs,
                                  const std::function<void(int)>& onWaiting = {});

}  // namespace inventatory
