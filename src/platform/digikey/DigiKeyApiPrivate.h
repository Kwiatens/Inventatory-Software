// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - Private DigiKey implementation contracts.

#pragma once

#include "core/parts/PhysicalValue.h"
#include "platform/digikey/DigiKeyApi.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace inventatory {
namespace digikey_detail {

using std::initializer_list;
using std::optional;
using std::shared_ptr;
using std::string;
using std::vector;
using std::wstring;

// Bounds for one request and its answer, so a broken answer cannot fill the memory.
inline constexpr std::size_t kMaximumDigiKeyResponseBytes = 4U * 1024U * 1024U;
inline constexpr unsigned kMaximumJsonDepth = 64;
inline constexpr std::size_t kMaximumJsonContainerEntries = 100000;
inline constexpr std::size_t kMaximumDigiKeyFieldBytes = 4096;
inline constexpr std::size_t kMaximumDigiKeyRequestBodyBytes = 64U * 1024U;
inline constexpr std::size_t kMaximumDigiKeyUrlBytes = 64U * 1024U;
inline constexpr std::size_t kMaximumCategoryPathEntries = 256;
inline constexpr unsigned kMaximumDigiKeyHttpAttempts = 2;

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

struct JsonValue {
  struct Number {
    string text;
  };
  // A string over kMaximumDigiKeyFieldBytes is validated, but its text is dropped so no cut-off
  // prefix is read as the value. Readers treat it as absent.
  struct OversizedText {};
  using Object = std::unordered_map<string, shared_ptr<JsonValue>>;
  using Array = vector<shared_ptr<JsonValue>>;

  JsonValue() = default;
  explicit JsonValue(string text) : data(std::move(text)) {}
  explicit JsonValue(Number number) : data(std::move(number)) {}
  explicit JsonValue(bool flag) : data(flag) {}
  explicit JsonValue(OversizedText) : data(OversizedText{}) {}
  explicit JsonValue(Object object) : data(std::move(object)) {}
  explicit JsonValue(Array array) : data(std::move(array)) {}

  std::variant<std::nullptr_t, bool, string, Number, OversizedText, Object, Array> data = nullptr;
};

using JsonPtr = shared_ptr<JsonValue>;

struct SearchMatch {
  string productNumber;
  // Every DigiKey number the product is sold under (one per packaging variation).
  vector<string> productNumbers;
  string manufacturerId;
  string manufacturerPartNumber;
  string productDescription;
  string detailedDescription;
};

string encodeFormValue(const string& value);
string encodePathSegment(const string& value);
string encodeComponent(const string& value, bool formEncoding);
string escapeJsonString(const string& value);
wstring widen(const string& value);
string narrow(const wstring& value);
// Reads one response header (name in lower case) into the rate-limit fields of response.
void readRateLimitHeader(const string& lowerName, const string& value, HttpResponse& response);
// Before and after each request to a vendor. rateLimitAdmit counts the request, waits for a short
// limit and returns false (with response set to a local 429) when the limit is reached for longer.
bool rateLimitAdmit(const string& service, HttpResponse& response);
void rateLimitNote(const string& service, const HttpResponse& response);

bool requestHttp(const wstring& method, const wstring& url, const wstring& headers, const string& body,
                 HttpResponse& response, string* error, const string& service = "DigiKey");

optional<JsonPtr> parseJson(const string& body, string* error);
const JsonValue* asValue(const JsonPtr& value);
const JsonValue::Object* asObject(const JsonPtr& value);
const JsonValue::Array* asArray(const JsonPtr& value);
string valueText(const JsonPtr& value);
const JsonPtr* findMember(const JsonPtr& object, const string& key);
optional<string> readPath(const JsonPtr& root, initializer_list<const char*> path);
optional<string> readStringPath(const JsonPtr& root, initializer_list<const char*> path);
optional<string> readFirstMember(const JsonPtr& root, initializer_list<const char*> keys);
vector<string> extractCategoryPath(const JsonPtr& product);

using value_text::looksLikeFrequencyValue;
using value_text::looksLikeInductanceValue;
optional<string> readParameterText(const JsonPtr& entry, const string& label);
bool looksLikePackagingType(const string& value);
// Looks up a parameter by label. Exact labels beat substring matches; `accept` skips entries.
optional<string> readParameterValue(const JsonPtr& product, initializer_list<const char*> names,
                                    const std::function<bool(const string&)>& accept = {});
optional<string> extractInductanceFromText(const string& text);
// Package name (SOT-23, 0805, QFN-32, ...) in product text; only a bounded prefix is searched.
optional<string> extractComponentPackageFromText(const string& text);

optional<SearchMatch> resolveSearchResult(const JsonPtr& root, const string& query);
// Every product of a keyword search answer, each parsed as a details answer is. Exact matches come first;
// a product listed in both buckets is kept once.
vector<DigiKeyProductDetails> parseSearchProducts(const JsonPtr& root);
DigiKeyProductDetails parseProductDetails(const string& lookupKey, const JsonPtr& root);

bool isSafeHeaderValue(const string& value);
bool appendHeader(std::ostringstream& headers, const char* name, const string& value, string* error);
bool appendAuthorizationHeader(std::ostringstream& headers, const string& token, string* error);
// Blanks invalid display-only numbers (stock, lead time, price) instead of discarding the product.
// Returns true when something was cleared.
bool clearInvalidOptionalFields(DigiKeyProductDetails& details);
// Seconds a token may be reused: expires_in less a margin, or a default if unusable.
int tokenLifetimeSeconds(const string& expiresIn);
bool isUnsignedDecimal(const string& value, unsigned long long maximum);
bool isFiniteDecimal(const string& value, double maximum);

}  // namespace digikey_detail
}  // namespace inventatory
