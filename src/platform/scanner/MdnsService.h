// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Announces the scanner service on the local network (DNS-SD), so the Scan R1 can find this computer.

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windns.h>
#endif

namespace inventatory {

class MdnsService {
 public:
  MdnsService() = default;
  ~MdnsService();
  MdnsService(const MdnsService&) = delete;
  MdnsService& operator=(const MdnsService&) = delete;

  bool start(std::uint16_t port, const std::string& boundAddress);
  void stop();
  bool running() const;

 private:
#ifdef _WIN32
  struct RegistrationState;
  static void WINAPI registrationComplete(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance);
  bool waitForRegistrationCompletion(std::chrono::milliseconds timeout);
  std::shared_ptr<RegistrationState> registrationState_;
#endif
  bool running_ = false;
#ifndef _WIN32
  // Avahi state (own D-Bus connection and entry group); defined in MdnsService.cpp.
  struct AvahiPublication;
  std::shared_ptr<AvahiPublication> publication_;
#endif
};

}  // namespace inventatory
