// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The part of a request that is the same on Windows and Linux.

#include "platform/web/Http.h"
#include "core/vendor/VendorRateLimits.h"

#include <algorithm>
#include <iomanip>
#include <sstream>
#include <thread>

namespace inventatory {
namespace web_api {

namespace {

// Digits only, at most 15 of them; -1 otherwise (a Retry-After date, for one).
std::int64_t headerNumber(const string& value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end && (value[begin] == ' ' || value[begin] == '\t')) ++begin;
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r' || value[end - 1] == '\n')) --end;
  if (begin == end || end - begin > 15) return -1;
  std::int64_t number = 0;
  for (auto i = begin; i < end; ++i) {
    if (value[i] < '0' || value[i] > '9') return -1;
    number = number * 10 + (value[i] - '0');
  }
  return number;
}

// Counts the request and waits for a short limit. False, with a local 429, when the limit lasts longer.
bool rateLimitAdmit(const string& service, HttpResponse& response) {
  const auto vendor = vendorFromService(service);
  if (!vendor.has_value()) return true;
  if (VendorRateLimits::instance().admit(*vendor)) return true;
  response = {};
  response.statusCode = 429;
  response.refusedLocally = true;
  return false;
}

// Tells the counter what the store said about its limits.
void rateLimitNote(const string& service, const HttpResponse& response) {
  const auto vendor = vendorFromService(service);
  if (!vendor.has_value() || response.refusedLocally) return;
  VendorRateLimits::Response seen;
  seen.status = response.statusCode;
  seen.retryAfterSeconds = response.retryAfterSeconds;
  seen.dailyLimit = response.rateLimitLimit;
  seen.dailyRemaining = response.rateLimitRemaining;
  seen.windowResetSeconds = response.rateLimitResetSeconds;
  VendorRateLimits::instance().noteResponse(*vendor, seen);
}

bool worthAnotherTry(std::uint32_t statusCode) {
  return statusCode == 408 || statusCode == 425 || statusCode == 429 || statusCode == 500 || statusCode == 502 ||
         statusCode == 503 || statusCode == 504;
}

}  // namespace

void readRateLimitHeader(const string& lowerName, const string& value, HttpResponse& response) {
  if (lowerName == "retry-after") response.retryAfterSeconds = headerNumber(value);
  else if (lowerName == "x-ratelimit-limit") response.rateLimitLimit = headerNumber(value);
  else if (lowerName == "x-ratelimit-remaining") response.rateLimitRemaining = headerNumber(value);
  else if (lowerName == "x-ratelimit-reset" || lowerName == "x-burstlimit-reset") {
    response.rateLimitResetSeconds = headerNumber(value);
  }
}

std::chrono::milliseconds retryDelay(const HttpResponse& response) {
  if (response.retryAfterSeconds <= 0) return std::chrono::milliseconds(250);
  return std::chrono::seconds(std::min<std::int64_t>(response.retryAfterSeconds, 2));
}

bool sendWithRetry(const string& service, bool isGet, const std::function<bool(HttpResponse&, string*)>& send,
                   HttpResponse& response, string* error) {
  constexpr int kAttempts = 2;
  for (int attempt = 1;; ++attempt) {
    if (!rateLimitAdmit(service, response)) return true;
    if (!send(response, error)) return false;
    rateLimitNote(service, response);
    if (!isGet || attempt == kAttempts || !worthAnotherTry(response.statusCode)) return true;
    std::this_thread::sleep_for(retryDelay(response));
  }
}

string encodeComponent(const string& value, bool formEncoding) {
  std::ostringstream out;
  for (const unsigned char ch : value) {
    const bool asciiAlphaNumeric = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                                   (ch >= '0' && ch <= '9');
    if (asciiAlphaNumeric || ch == '-' || ch == '_' || ch == '.' || ch == '~') out << static_cast<char>(ch);
    else if (ch == ' ' && formEncoding) out << '+';
    else if (ch == ' ' && !formEncoding) out << "%20";
    else out << '%' << std::uppercase << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(ch)
             << std::nouppercase << std::dec;
  }
  return out.str();
}

string encodeFormValue(const string& value) { return encodeComponent(value, true); }
string encodePathSegment(const string& value) { return encodeComponent(value, false); }

bool isSafeHeaderValue(const string& value) {
  if (value.size() > kMaximumFieldBytes) return false;
  for (const unsigned char character : value) if (character < 0x20U || character > 0x7eU) return false;
  return true;
}

}  // namespace web_api
}  // namespace inventatory
