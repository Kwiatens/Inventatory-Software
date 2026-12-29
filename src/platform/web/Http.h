// Inventatory
// Sends requests to the web services of the stores.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace inventatory {
namespace web_api {

using std::string;
using std::wstring;

// Bounds for one request and its answer, so a broken answer cannot fill the memory.
inline constexpr std::size_t kMaximumResponseBytes = 4U * 1024U * 1024U;
inline constexpr std::size_t kMaximumFieldBytes = 4096;
inline constexpr std::size_t kMaximumRequestBodyBytes = 64U * 1024U;
inline constexpr std::size_t kMaximumUrlBytes = 64U * 1024U;

struct HttpResponse {
  std::uint32_t statusCode = 0;
  string body;
  // Rate-limit headers as sent, -1 when absent. The request tracker reads them.
  std::int64_t retryAfterSeconds = -1;        // Retry-After
  std::int64_t rateLimitLimit = -1;           // X-RateLimit-Limit (requests per day)
  std::int64_t rateLimitRemaining = -1;       // X-RateLimit-Remaining
  std::int64_t rateLimitResetSeconds = -1;    // X-RateLimit-Reset or X-BurstLimit-Reset
  // True when the request was not sent because the vendor's limit is known to be reached. The
  // status is then 429, so callers report it like any other limit answer.
  bool refusedLocally = false;
};

string encodeFormValue(const string& value);
string encodePathSegment(const string& value);
string encodeComponent(const string& value, bool formEncoding);
wstring widen(const string& value);
string narrow(const wstring& value);
bool isSafeHeaderValue(const string& value);
// Reads one response header (name in lower case) into the rate-limit fields of response.
void readRateLimitHeader(const string& lowerName, const string& value, HttpResponse& response);

// Asks once, or twice when a GET meets a store that is busy. A POST is never repeated, because no store
// promises that asking twice counts once.
bool sendWithRetry(const string& service, bool isGet, const std::function<bool(HttpResponse&, string*)>& send,
                   HttpResponse& response, string* error);
std::chrono::milliseconds retryDelay(const HttpResponse& response);

// False when there was no answer. A store that refuses is an answer, so check the status code too.
bool requestHttp(const wstring& method, const wstring& url, const wstring& headers, const string& body,
                 HttpResponse& response, string* error, const string& service);

}  // namespace web_api
}  // namespace inventatory
