// Inventatory
// Helpers for web requests through WinHTTP, the web client of Windows.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <memory>
#include <optional>
#include <string>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

namespace inventatory {

struct WinHttpCloser {
  void operator()(HINTERNET handle) const noexcept { WinHttpCloseHandle(handle); }
};
// Closes itself. Declare the session first, then the connection, then the request, so that they close in the
// opposite order.
using WinHttpHandle = std::unique_ptr<void, WinHttpCloser>;

// Uses the proxy that Windows finds by itself (WPAD), or the one that was set for WinHTTP.
inline WinHttpHandle openWinHttpSession(const std::wstring& userAgent) {
  for (const DWORD proxy : {static_cast<DWORD>(WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY),
                            static_cast<DWORD>(WINHTTP_ACCESS_TYPE_DEFAULT_PROXY)}) {
    WinHttpHandle session(
        WinHttpOpen(userAgent.c_str(), proxy, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (session != nullptr) return session;
  }
  return nullptr;
}

struct WebAddress {
  std::wstring host;
  std::wstring path;  // with everything after a "?"
  INTERNET_PORT port = 0;
  bool https = false;
};

inline std::optional<WebAddress> splitWebAddress(const std::wstring& url) {
  URL_COMPONENTS parts{};
  parts.dwStructSize = sizeof(parts);
  // WinHTTP fills in only the parts whose length isn't 0.
  parts.dwSchemeLength = static_cast<DWORD>(-1);
  parts.dwHostNameLength = static_cast<DWORD>(-1);
  parts.dwUrlPathLength = static_cast<DWORD>(-1);
  parts.dwExtraInfoLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts)) return std::nullopt;
  WebAddress address;
  // The parts point into the url and don't end with a zero.
  if (parts.lpszHostName != nullptr) address.host.assign(parts.lpszHostName, parts.dwHostNameLength);
  if (parts.lpszUrlPath != nullptr) address.path.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
  if (parts.lpszExtraInfo != nullptr) address.path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
  address.port = parts.nPort;
  address.https = parts.nScheme == INTERNET_SCHEME_HTTPS;
  return address;
}

inline std::optional<DWORD> winHttpStatus(const WinHttpHandle& request) {
  DWORD status = 0;
  DWORD size = sizeof(status);
  if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
    return std::nullopt;
  }
  return status;
}

}  // namespace inventatory

#endif
