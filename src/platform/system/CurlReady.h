// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <curl/curl.h>

namespace inventatory {

// Every use of curl asks here first. Update checks and store lookups run on threads of their own, and in
// curl before 7.84 two threads must not initialise it at the same time.
inline bool curlReady() {
  static const bool ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
  return ready;
}

}  // namespace inventatory
