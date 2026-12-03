// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "platform/system/InstanceStop.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace inventatory {

namespace {

constexpr auto kPollInterval = std::chrono::milliseconds(10);
// A process that cannot be asked at all is not waited for longer than this.
constexpr auto kUndeliverableWait = std::chrono::seconds(3);

bool waitUntilStopped(const InstanceStopSteps& steps, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (steps.running()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(kPollInterval);
  }
  return true;
}

}  // namespace

BackgroundStopResult stopInstance(const InstanceStopSteps& steps, int gracefulTimeoutMs, int forcedTimeoutMs,
                                  const std::function<void(int)>& onWaiting) {
  if (!steps.running()) return BackgroundStopResult::NotRunning;
  const auto begin = std::chrono::steady_clock::now();
  const auto graceful = std::chrono::milliseconds(std::max(0, gracefulTimeoutMs));
  bool requested = false;
  int reportedSeconds = 0;
  while (steps.running()) {
    // The owner's identity is recorded just after it takes the lock, so the request is retried until it lands.
    if (!requested) requested = steps.requestQuit();
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    if (elapsed >= graceful || (!requested && elapsed >= kUndeliverableWait)) break;
    const int seconds = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());
    if (seconds > reportedSeconds) {
      reportedSeconds = seconds;
      if (onWaiting) onWaiting(seconds);
    }
    std::this_thread::sleep_for(kPollInterval);
  }
  if (!steps.running()) return BackgroundStopResult::Stopped;
  if (!steps.forceStop()) return BackgroundStopResult::Failed;
  return waitUntilStopped(steps, std::chrono::milliseconds(std::max(0, forcedTimeoutMs)))
             ? BackgroundStopResult::Forced
             : BackgroundStopResult::Failed;
}

}  // namespace inventatory
