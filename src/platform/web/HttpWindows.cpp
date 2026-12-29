// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "platform/web/Http.h"

#ifdef _WIN32

#include "platform/system/WindowsText.h"
#include "platform/web/WinHttp.h"

#include <limits>
#include <sstream>
#include <utility>

namespace inventatory {
using namespace std;
namespace web_api {

namespace {

// With the number of the last Windows error, so ask for it before anything else is called.
string withWindowsError(const string& words) {
  const DWORD code = GetLastError();
  ostringstream out;
  out << words << " (Win32 " << code << ")";
  return out.str();
}

void readRateLimitHeaders(const WinHttpHandle& request, HttpResponse& response) {
  for (const auto& [name, lowerName] : {pair{L"Retry-After", "retry-after"},
                                        pair{L"X-RateLimit-Limit", "x-ratelimit-limit"},
                                        pair{L"X-RateLimit-Remaining", "x-ratelimit-remaining"},
                                        pair{L"X-RateLimit-Reset", "x-ratelimit-reset"},
                                        pair{L"X-BurstLimit-Reset", "x-burstlimit-reset"}}) {
    wchar_t value[64]{};
    DWORD size = sizeof(value);
    if (WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CUSTOM, name, value, &size, WINHTTP_NO_HEADER_INDEX)) {
      readRateLimitHeader(lowerName, narrow(value), response);
    }
  }
}

// Returns what went wrong, or nothing.
string readBody(const WinHttpHandle& request, const string& service, string& body) {
  for (;;) {
    DWORD available = 0;
    if (!WinHttpQueryDataAvailable(request.get(), &available)) {
      return withWindowsError(service + " can't be reached. Are you online?");
    }
    if (available == 0) return {};
    if (available > kMaximumResponseBytes || body.size() > kMaximumResponseBytes - available) {
      return service + " response exceeds the 4 MiB safety limit";
    }
    const size_t before = body.size();
    body.resize(before + available);
    DWORD read = 0;
    if (!WinHttpReadData(request.get(), body.data() + before, available, &read)) {
      return withWindowsError("this file couldn't be copied: " + service + " response");
    }
    body.resize(before + read);
  }
}

bool sendOnce(const wstring& method, const wstring& url, const wstring& headers, const string& body,
              const string& service, HttpResponse& response, string* error) {
  response = {};
  const auto fail = [&](const string& words) {
    if (error != nullptr) *error = words;
    return false;
  };
  const auto unreachable = [&] { return fail(withWindowsError(service + " can't be reached. Are you online?")); };

  if (url.empty() || url.size() > kMaximumUrlBytes || headers.size() > static_cast<size_t>(numeric_limits<int>::max())) {
    return fail(service + " request URL or headers are too large");
  }
  if (body.size() > kMaximumRequestBodyBytes) return fail(service + " request body is too large");
  const auto address = splitWebAddress(url);
  if (!address.has_value()) return unreachable();
  // Credentials travel in these requests, so plain HTTP is refused, as on Linux.
  if (!address->https) return fail(service + " requests require HTTPS");

  const auto session = openWinHttpSession(widen("Inventatory " + service + " client/1.0"));
  if (session == nullptr) return unreachable();
  // A broad keyword search can take DigiKey several seconds to answer.
  WinHttpSetTimeouts(session.get(), 5000, 5000, 5000, 20000);
  const WinHttpHandle connection(WinHttpConnect(session.get(), address->host.c_str(), address->port, 0));
  if (connection == nullptr) return unreachable();
  const WinHttpHandle request(WinHttpOpenRequest(connection.get(), method.c_str(), address->path.c_str(), nullptr,
                                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                 WINHTTP_FLAG_SECURE));
  if (request == nullptr) return fail(withWindowsError("Couldn't open " + service + " request"));

  // No redirects: the bearer token and client secret must not reach another host.
  DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy))) {
    return unreachable();
  }
  if (!headers.empty() && !WinHttpAddRequestHeaders(request.get(), headers.c_str(), static_cast<DWORD>(-1),
                                                    WINHTTP_ADDREQ_FLAG_ADD)) {
    return unreachable();
  }
  const auto bodySize = static_cast<DWORD>(body.size());
  // WinHTTP takes the body as a pointer it could write to, but it only reads it.
  void* bodyData = body.empty() ? nullptr : const_cast<char*>(body.data());
  if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, bodyData, bodySize, bodySize, 0) ||
      !WinHttpReceiveResponse(request.get(), nullptr)) {
    return unreachable();
  }
  const auto status = winHttpStatus(request);
  if (!status.has_value()) return unreachable();
  readRateLimitHeaders(request, response);
  string received;
  if (const auto problem = readBody(request, service, received); !problem.empty()) return fail(problem);
  response.statusCode = *status;
  response.body = move(received);
  return true;
}

}  // namespace

wstring widen(const string& value) { return utf8ToWide(value); }

string narrow(const wstring& value) { return wideToUtf8(value); }

bool requestHttp(const wstring& method, const wstring& url, const wstring& headers, const string& body,
                 HttpResponse& response, string* error, const string& service) {
  const auto send = [&](HttpResponse& answer, string* problem) {
    return sendOnce(method, url, headers, body, service, answer, problem);
  };
  return sendWithRetry(service, method == L"GET", send, response, error);
}

}  // namespace web_api
}  // namespace inventatory

#endif
