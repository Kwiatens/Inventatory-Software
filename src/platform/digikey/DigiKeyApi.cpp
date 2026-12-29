// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "platform/digikey/DigiKeyApiPrivate.h"

#include "app/settings/AppSettings.h"
#include "core/vendor/VendorOffer.h"
#include "core/vendor/VendorRateLimits.h"
#include "platform/security/CredentialStore.h"
#include "platform/system/Environment.h"

#include <ctime>
#include <sstream>
#include <utility>

namespace inventatory {
using namespace std;
using namespace digikey_detail;

namespace {

bool appendHeader(std::ostringstream& headers, const char* name, const string& value, string* error) {
  if (!isSafeHeaderValue(value)) {
    if (error != nullptr) *error = "DigiKey configuration contains invalid header characters";
    return false;
  }
  headers << name << ": " << value << "\r\n";
  return true;
}

bool appendAuthorizationHeader(std::ostringstream& headers, const string& token, string* error) {
  if (token.size() > 2048U || !isSafeHeaderValue(token)) {
    if (error != nullptr) *error = "DigiKey returned an invalid access token";
    return false;
  }
  headers << "Authorization: Bearer " << token << "\r\n";
  return true;
}

// True for a 2xx status; otherwise reports `what` as failed with the HTTP status.
bool isSuccessStatus(std::uint32_t statusCode, const char* what, string* error) {
  if (statusCode >= 200 && statusCode < 300) return true;
  if (statusCode == 429) {
    if (error != nullptr) *error = VendorRateLimits::instance().limitMessage(Vendor::DigiKey);
    return false;
  }
  if (error != nullptr) *error = string("DigiKey refused the ") + what + " (HTTP " + to_string(statusCode) + ")";
  return false;
}

}  // namespace

bool DigiKeyConfig::valid() const {
  return !trim(clientId).empty() && !trim(clientSecret).empty() &&
         clientId.size() <= kMaximumFieldBytes && clientSecret.size() <= kMaximumFieldBytes &&
         accountId.size() <= kMaximumFieldBytes && site.size() <= kMaximumFieldBytes &&
         language.size() <= kMaximumFieldBytes && currency.size() <= kMaximumFieldBytes &&
         isSafeHeaderValue(clientId) && isSafeHeaderValue(accountId) && isSafeHeaderValue(site) &&
         isSafeHeaderValue(language) && isSafeHeaderValue(currency);
}

bool validateDigiKeyJsonPayload(const string& payload, string* error) {
  if (error != nullptr) error->clear();
  string parseError;
  if (!parseJson(payload, &parseError).has_value()) {
    if (error != nullptr) *error = move(parseError);
    return false;
  }
  return true;
}

DigiKeyConfig loadDigiKeyConfig() {
  DigiKeyConfig config;
  if (const auto value = environmentValue("DIGIKEY_CLIENT_ID"); value.has_value()) {
    config.clientId = *value;
  }
  if (const auto value = environmentValue("DIGIKEY_ACCOUNT_ID"); value.has_value()) {
    config.accountId = *value;
  }
  if (const auto value = environmentValue("DIGIKEY_SITE"); value.has_value() && !value->empty()) {
    config.site = *value;
  }
  if (const auto value = environmentValue("DIGIKEY_LANGUAGE"); value.has_value() && !value->empty()) {
    config.language = *value;
  }
  if (const auto value = environmentValue("DIGIKEY_CURRENCY"); value.has_value() && !value->empty()) {
    config.currency = *value;
  }
  AppSettings settings;
  if (loadAppSettings(appSettingsPath(), settings)) {
    if (!settings.digiKeyClientId.empty()) config.clientId = settings.digiKeyClientId;
    if (!settings.digiKeyAccountId.empty()) config.accountId = settings.digiKeyAccountId;
    if (!settings.digiKeySite.empty()) config.site = settings.digiKeySite;
    if (!settings.digiKeyLanguage.empty()) config.language = settings.digiKeyLanguage;
    if (!settings.digiKeyCurrency.empty()) config.currency = settings.digiKeyCurrency;
  }
  if (const auto secret = CredentialStore::read(kDigiKeySecretCredentialName); secret.has_value()) {
    config.clientSecret = *secret;
  }
  return config;
}

DigiKeyApiClient::DigiKeyApiClient(DigiKeyConfig config) : config_(move(config)) {}

bool DigiKeyApiClient::testConnection(string* error) {
  return ensureAccessToken(error);
}

optional<string> DigiKeyApiClient::requestToken(string* error) {
  if (!config_.valid()) {
    if (error != nullptr) *error = "The keys for DigiKey aren't complete";
    return nullopt;
  }
  const wstring url = L"https://api.digikey.com/v1/oauth2/token";
  ostringstream body;
  body << "client_id=" << encodeFormValue(config_.clientId) << "&client_secret=" << encodeFormValue(config_.clientSecret)
       << "&grant_type=client_credentials";

  HttpResponse response;
  if (!requestHttp(L"POST", url, L"Content-Type: application/x-www-form-urlencoded\r\n", body.str(), response, error, "DigiKey")) {
    return nullopt;
  }
  if (!isSuccessStatus(response.statusCode, "token request", error)) {
    return nullopt;
  }

  string parseError;
  const auto root = parseJson(response.body, &parseError);
  if (!root.has_value()) {
    if (error != nullptr) {
      *error = "DigiKey sent something that can't be read: " + parseError;
    }
    return nullopt;
  }

  const auto token = readStringPath(*root, {"access_token"});
  if (!token.has_value() || token->empty() || token->size() > 2048U) {
    if (error != nullptr) {
      *error = "DigiKey didn't accept the client ID and secret";
    }
    return nullopt;
  }

  tokenExpiresAt_ = time(nullptr) + tokenLifetimeSeconds(readPath(*root, {"expires_in"}).value_or(""));
  return token;
}

bool DigiKeyApiClient::ensureAccessToken(string* error) {
  if (!accessToken_.empty() && time(nullptr) < tokenExpiresAt_) {
    return true;
  }

  const auto token = requestToken(error);
  if (!token.has_value()) {
    return false;
  }

  accessToken_ = *token;
  return true;
}

// A 401 means the token was revoked before our expiry estimate: drop it and retry once.
bool DigiKeyApiClient::sendAuthorized(const wstring& method, const wstring& url, const string& body,
                                      bool jsonBody, std::uint32_t& statusCode, string& responseBody,
                                      string* error) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (!ensureAccessToken(error)) {
      return false;
    }
    ostringstream headers;
    if (!appendAuthorizationHeader(headers, accessToken_, error) ||
        !appendHeader(headers, "X-DIGIKEY-Client-Id", config_.clientId, error) ||
        !appendHeader(headers, "X-DIGIKEY-Locale-Language", config_.language, error) ||
        !appendHeader(headers, "X-DIGIKEY-Locale-Currency", config_.currency, error) ||
        !appendHeader(headers, "X-DIGIKEY-Locale-Site", config_.site, error)) {
      return false;
    }
    if (!config_.accountId.empty() && !appendHeader(headers, "X-DIGIKEY-Account-Id", config_.accountId, error)) {
      return false;
    }
    if (jsonBody) headers << "Content-Type: application/json\r\n";
    HttpResponse response;
    if (!requestHttp(method, url, widen(headers.str()), body, response, error, "DigiKey")) {
      return false;
    }
    statusCode = response.statusCode;
    responseBody = move(response.body);
    if (statusCode != 401 || attempt > 0) {
      return true;
    }
    accessToken_.clear();
    tokenExpiresAt_ = 0;
  }
  return true;
}

optional<string> DigiKeyApiClient::requestProductDetails(const string& productNumber,
                                                                    string* error,
                                                                    const string& manufacturerId) {
  if (trim(productNumber).empty() || productNumber.size() > kMaximumFieldBytes ||
      manufacturerId.size() > kMaximumFieldBytes) {
    if (error != nullptr) *error = "DigiKey can't look up this part number";
    return nullopt;
  }
  ostringstream url;
  url << "https://api.digikey.com/products/v4/search/" << encodePathSegment(productNumber) << "/productdetails";
  if (!trim(manufacturerId).empty()) {
    url << "?manufacturerId=" << encodeComponent(manufacturerId, false);
  }

  std::uint32_t statusCode = 0;
  string responseBody;
  if (!sendAuthorized(L"GET", widen(url.str()), "", false, statusCode, responseBody, error) ||
      !isSuccessStatus(statusCode, "details request", error)) {
    return nullopt;
  }

  return responseBody;
}

optional<string> DigiKeyApiClient::requestKeywordSearch(const string& keywords, string* error, int limit) {
  if (trim(keywords).empty() || keywords.size() > kMaximumFieldBytes) {
    if (error != nullptr) *error = "DigiKey can't search for these words";
    return nullopt;
  }
  ostringstream body;
  body << "{\"Keywords\":\"" << escapeJsonString(keywords) << "\",\"Limit\":" << limit << ",\"Offset\":0}";

  std::uint32_t statusCode = 0;
  string responseBody;
  if (!sendAuthorized(L"POST", L"https://api.digikey.com/products/v4/search/keyword", body.str(), true,
                      statusCode, responseBody, error) ||
      !isSuccessStatus(statusCode, "keyword search", error)) {
    return nullopt;
  }

  return responseBody;
}

optional<DigiKeyProductDetails> DigiKeyApiClient::fetchProductDetails(const string& productNumber,
                                                                           string* error) {
  DigiKeyLookupOutcome outcome = DigiKeyLookupOutcome::Failed;
  return lookupProductDetails(productNumber, outcome, error);
}

optional<DigiKeyProductDetails> DigiKeyApiClient::lookupProductDetails(const string& productNumber,
                                                                            DigiKeyLookupOutcome& outcome,
                                                                            string* error) {
  outcome = DigiKeyLookupOutcome::Failed;
  if (trim(productNumber).empty() || productNumber.size() > kMaximumFieldBytes) {
    if (error != nullptr) *error = "DigiKey can't look up this part number";
    return nullopt;
  }
  const auto parseDetails = [this](const string& lookupKey, const string& bodyText, string* parseError) {
    string bodyParseError;
    const auto root = parseJson(bodyText, &bodyParseError);
    if (!root.has_value()) {
      if (parseError != nullptr) {
        *parseError = "DigiKey sent something that can't be read: " + bodyParseError;
      }
      return optional<DigiKeyProductDetails>{};
    }

    const auto* rootObject = asObject(*root);
    if (rootObject == nullptr) {
      if (parseError != nullptr) *parseError = "DigiKey sent something that can't be read";
      return optional<DigiKeyProductDetails>{};
    }
    if (const auto* product = findMember(*root, "Product"); product != nullptr && asObject(*product) == nullptr) {
      if (parseError != nullptr) *parseError = "DigiKey sent something that can't be read";
      return optional<DigiKeyProductDetails>{};
    }

    auto details = parseProductDetails(lookupKey, *root);
    details.vendorMetadata.locale = config_.language;
    const auto fetchedAt = time(nullptr);
    for (auto& offer : details.offers) offer.fetchedAt = fetchedAt;
    if (details.productDescription.empty() && details.parameters.empty()) {
      if (parseError != nullptr) {
        *parseError = "DigiKey has no details for this part";
      }
      return optional<DigiKeyProductDetails>{};
    }

    // Stock, lead time and price are display-only: an odd value must not discard the rest.
    clearInvalidOptionalFields(details);

    return optional<DigiKeyProductDetails>{move(details)};
  };

  string directError;
  if (const auto body = requestProductDetails(productNumber, &directError); body.has_value()) {
    string parseError;
    if (const auto details = parseDetails(productNumber, *body, &parseError); details.has_value()) {
      outcome = DigiKeyLookupOutcome::Found;
      return details;
    }
    directError = move(parseError);
  }

  string keywordError;
  const auto keywordBody = requestKeywordSearch(productNumber, &keywordError);
  if (!keywordBody.has_value()) {
    if (error != nullptr) {
      *error = directError.empty() ? keywordError : directError + ". " + keywordError;
    }
    return nullopt;
  }

  string searchParseError;
  const auto searchRoot = parseJson(*keywordBody, &searchParseError);
  if (!searchRoot.has_value()) {
    if (error != nullptr) {
      *error = "DigiKey sent something that can't be read: " + searchParseError;
    }
    return nullopt;
  }

  const auto match = resolveSearchResult(*searchRoot, productNumber);
  if (!match.has_value()) {
    // The keyword search itself succeeded and returned nothing usable.
    outcome = DigiKeyLookupOutcome::NoMatch;
    if (error != nullptr) {
      *error = directError.empty() ? "DigiKey found nothing that fits"
                                   : directError + ". DigiKey found nothing that fits";
    }
    return nullopt;
  }

  string resolvedError;
  if (const auto resolvedBody = requestProductDetails(match->productNumber, &resolvedError, match->manufacturerId);
      resolvedBody.has_value()) {
    string parseError;
    if (const auto details = parseDetails(match->productNumber, *resolvedBody, &parseError); details.has_value()) {
      outcome = DigiKeyLookupOutcome::Found;
      return details;
    }
    resolvedError = move(parseError);
  }

  if (error != nullptr) {
    *error = directError.empty() ? resolvedError : directError + ". " + resolvedError;
  }
  return nullopt;
}

vector<DigiKeyProductDetails> DigiKeyApiClient::searchProducts(const string& keywords, DigiKeyLookupOutcome& outcome,
                                                                string* error) {
  // DigiKey's largest page. The search is fuzzy, so the caller verifies every product by its parameters.
  constexpr int kSearchLimit = 50;
  outcome = DigiKeyLookupOutcome::Failed;
  const auto body = requestKeywordSearch(keywords, error, kSearchLimit);
  if (!body.has_value()) return {};
  string parseError;
  const auto root = parseJson(*body, &parseError);
  if (!root.has_value() || asObject(*root) == nullptr) {
    if (error != nullptr) *error = "DigiKey sent something that can't be read: " + parseError;
    return {};
  }
  auto products = parseSearchProducts(*root);
  const auto fetchedAt = time(nullptr);
  for (auto& product : products) {
    product.vendorMetadata.locale = config_.language;
    for (auto& offer : product.offers) offer.fetchedAt = fetchedAt;
    clearInvalidOptionalFields(product);
  }
  outcome = products.empty() ? DigiKeyLookupOutcome::NoMatch : DigiKeyLookupOutcome::Found;
  return products;
}

VendorCandidate digiKeyCandidate(const DigiKeyProductDetails& details) {
  VendorCandidate candidate;
  candidate.manufacturer = details.manufacturerName;
  candidate.manufacturerPartNumber = details.manufacturerPartNumber;
  candidate.description = details.productDescription;
  candidate.category = details.categoryName;
  candidate.status = details.productStatus;
  candidate.discontinued = toLower(details.productStatus).find("discontinued") != string::npos;
  candidate.parameters = details.parameters;
  if (isUnsignedDecimal(details.quantityAvailable, 1000000000000ULL)) {
    candidate.stock = stoull(trim(details.quantityAvailable));
  }
  candidate.offers = details.offers;
  // The page opens in a browser, so only a link to DigiKey itself is kept.
  candidate.productUrl = vendorLinkAllowed("digikey", details.productUrl) ? details.productUrl : string();
  return candidate;
}

}  // namespace inventatory
