// Inventatory
// Helpers for web requests through curl, on Linux.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <curl/curl.h>

#include <memory>
#include <string>

namespace inventatory {

// Every use of curl asks here first. Update checks and store lookups run on threads of their own, and in
// curl before 7.84 two threads must not initialise it at the same time.
inline bool curlReady() {
  static const bool ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
  return ready;
}

struct CurlCloser {
  void operator()(CURL* handle) const noexcept { curl_easy_cleanup(handle); }
  void operator()(curl_slist* list) const noexcept { curl_slist_free_all(list); }
};
using CurlHandle = std::unique_ptr<CURL, CurlCloser>;
// Declare it before the handle that sends these headers, because curl reads them until the handle is gone.
using CurlHeaders = std::unique_ptr<curl_slist, CurlCloser>;

// False when there is no memory left. The headers from before stay as they were.
inline bool addCurlHeader(CurlHeaders& headers, const std::string& line) {
  auto* longer = curl_slist_append(headers.get(), line.c_str());
  if (longer == nullptr) return false;
  // The first call makes the list, and the later ones return the same one.
  if (headers == nullptr) headers.reset(longer);
  return true;
}

}  // namespace inventatory
