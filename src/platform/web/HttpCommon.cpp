// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Request encoding and response checks shared by the WinHTTP and libcurl transports.

#include "platform/web/Http.h"
#include "core/vendor/VendorRateLimits.h"

#include <iomanip>
#include <sstream>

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

}  // namespace

void readRateLimitHeader(const string& lowerName, const string& value, HttpResponse& response) {
  if (lowerName == "retry-after") response.retryAfterFullSeconds = headerNumber(value);
  else if (lowerName == "x-ratelimit-limit") response.rateLimitLimit = headerNumber(value);
  else if (lowerName == "x-ratelimit-remaining") response.rateLimitRemaining = headerNumber(value);
  else if (lowerName == "x-ratelimit-reset" || lowerName == "x-burstlimit-reset") {
    response.rateLimitResetSeconds = headerNumber(value);
  }
}

bool rateLimitAdmit(const string& service, HttpResponse& response) {
  const auto vendor = vendorFromService(service);
  if (!vendor.has_value()) return true;
  if (VendorRateLimits::instance().admit(*vendor)) return true;
  response = {};
  response.statusCode = 429;
  response.refusedLocally = true;
  return false;
}

void rateLimitNote(const string& service, const HttpResponse& response) {
  const auto vendor = vendorFromService(service);
  if (!vendor.has_value() || response.refusedLocally) return;
  VendorRateLimits::Response seen;
  seen.status = response.statusCode;
  seen.retryAfterSeconds = response.retryAfterFullSeconds;
  seen.dailyLimit = response.rateLimitLimit;
  seen.dailyRemaining = response.rateLimitRemaining;
  seen.windowResetSeconds = response.rateLimitResetSeconds;
  VendorRateLimits::instance().noteResponse(*vendor, seen);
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
