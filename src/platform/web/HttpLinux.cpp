// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "platform/web/Http.h"
#include "core/text/AsciiText.h"
#include "core/text/Utf8.h"
#include "platform/web/Curl.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace inventatory {
namespace web_api {
namespace {

struct CurlResponse {
  HttpResponse answer;
  bool oversized = false;
};

size_t receiveBody(char* data, size_t size, size_t count, void* context) {
  auto* response = static_cast<CurlResponse*>(context);
  if (size != 0 && count > static_cast<size_t>(-1) / size) return 0;
  const auto bytes = size * count;
  auto& body = response->answer.body;
  if (bytes > kMaximumResponseBytes || body.size() > kMaximumResponseBytes - bytes) {
    response->oversized = true;
    return 0;
  }
  body.append(data, bytes);
  return bytes;
}

size_t receiveHeader(char* data, size_t size, size_t count, void* context) {
  if (size != 0 && count > static_cast<size_t>(-1) / size) return 0;
  const auto bytes = size * count;
  auto* response = static_cast<CurlResponse*>(context);
  const std::string line(data, bytes);
  if (const auto colon = line.find(':'); colon != std::string::npos) {
    readRateLimitHeader(toLower(line.substr(0, colon)), line.substr(colon + 1U), response->answer);
  }
  return bytes;
}

bool sendOnce(const string& method, const string& url, const string& headers, const string& body, const string& service,
              HttpResponse& response, string* error) {
  response = {};
  const auto fail = [&](const string& words) {
    if (error != nullptr) *error = service + words;
    return false;
  };
  if (url.empty() || url.size() > kMaximumUrlBytes || body.size() > kMaximumRequestBodyBytes) {
    return fail(" request exceeds the configured size limit");
  }
  if (url.rfind("https://", 0) != 0) return fail(" requests require HTTPS");

  CurlResponse received;
  CurlHeaders headerList;
  std::size_t begin = 0;
  while (begin < headers.size()) {
    const auto end = std::min(headers.find("\r\n", begin), headers.size());
    const auto line = headers.substr(begin, end - begin);
    if (!line.empty() && !addCurlHeader(headerList, line)) return fail(" can't be reached. Are you online?");
    begin = end + 2U;
  }
  const CurlHandle request(curl_easy_init());
  if (request == nullptr) return fail(" can't be reached. Are you online?");
  auto* handle = request.get();
  curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
  curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, method.c_str());
  curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headerList.get());
  const auto userAgent = "Inventatory " + service + " client/1.0";
  curl_easy_setopt(handle, CURLOPT_USERAGENT, userAgent.c_str());
  curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
  // A broad keyword search can take DigiKey several seconds to answer.
  curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, 20000L);
  // Worker threads share libcurl; NOSIGNAL stops it installing signal handlers.
  curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
  // No redirects, so authenticated headers never leave the HTTPS origin.
  curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receiveBody);
  curl_easy_setopt(handle, CURLOPT_WRITEDATA, &received);
  curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, receiveHeader);
  curl_easy_setopt(handle, CURLOPT_HEADERDATA, &received);
  if (!body.empty()) {
    curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
  }
  const auto result = curl_easy_perform(handle);
  if (received.oversized) return fail(" sent more than fits");
  if (result == CURLE_OPERATION_TIMEDOUT) return fail(" took too long to answer");
  if (result != CURLE_OK) return fail(" can't be reached. Are you online?");
  long status = 0;
  curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
  response = std::move(received.answer);
  response.statusCode = static_cast<std::uint32_t>(std::max(0L, status));
  return true;
}

}  // namespace

wstring widen(const string& value) {
  std::wstring output;
  size_t offset = 0;
  while (offset < value.size()) {
    std::uint32_t codePoint = 0;
    if (!nextUtf8CodePoint(value, offset, codePoint)) return {};
    output.push_back(static_cast<wchar_t>(codePoint));
  }
  return output;
}

string narrow(const wstring& value) {
  string output;
  for (const wchar_t character : value) {
    const std::uint32_t codePoint = std::char_traits<wchar_t>::to_int_type(character);
    if (codePoint > 0x10ffffU || (codePoint >= 0xd800U && codePoint <= 0xdfffU)) return {};
    appendUtf8(output, codePoint);
  }
  return output;
}

bool requestHttp(const wstring& method, const wstring& url, const wstring& headers, const string& body,
                 HttpResponse& response, string* error, const string& service) {
  if (!curlReady()) {
    if (error != nullptr) *error = "The internet can't be used from here";
    return false;
  }
  const auto encodedMethod = narrow(method);
  const auto encodedUrl = narrow(url);
  const auto encodedHeaders = narrow(headers);
  if (encodedMethod.empty() || encodedUrl.empty() || (!headers.empty() && encodedHeaders.empty())) {
    if (error != nullptr) *error = service + " request contains invalid UTF-8";
    return false;
  }
  const auto send = [&](HttpResponse& answer, string* problem) {
    return sendOnce(encodedMethod, encodedUrl, encodedHeaders, body, service, answer, problem);
  };
  return sendWithRetry(service, encodedMethod == "GET", send, response, error);
}

}  // namespace web_api
}  // namespace inventatory
