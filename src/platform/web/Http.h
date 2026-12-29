// Inventatory
// Sends requests to the web services of the stores.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <cstddef>
#include <cstdint>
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
inline constexpr unsigned kMaximumHttpAttempts = 2;

struct HttpResponse {
  std::uint32_t statusCode = 0;
  string body;
  // Retry-After capped at 2 seconds: how long the transport sleeps before it retries a GET.
  std::uint32_t retryAfterSeconds = 0;
  // Rate-limit headers as sent, -1 when absent. The request tracker reads them.
  std::int64_t retryAfterFullSeconds = -1;    // Retry-After, uncapped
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
// Before and after each request to a vendor. rateLimitAdmit counts the request, waits for a short
// limit and returns false (with response set to a local 429) when the limit is reached for longer.
bool rateLimitAdmit(const string& service, HttpResponse& response);
void rateLimitNote(const string& service, const HttpResponse& response);

bool requestHttp(const wstring& method, const wstring& url, const wstring& headers, const string& body,
                 HttpResponse& response, string* error, const string& service);

}  // namespace web_api
}  // namespace inventatory
