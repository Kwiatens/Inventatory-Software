// Inventatory
// Checks how requests to the stores are sent, repeated and refused.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"

#include "core/vendor/VendorRateLimits.h"
#include "platform/web/Http.h"

#include <chrono>
#include <ctime>
#include <vector>

using namespace inventatory;
using namespace inventatory::web_api;
using namespace inventatory_test;
using namespace std;

namespace {

// Answers with these status codes, one after the other, and counts the requests.
struct Shop {
  vector<uint32_t> answers;
  size_t asked = 0;

  uint32_t ask(bool isGet, const string& service = "A shop without limits") {
    HttpResponse response;
    string error;
    const auto send = [this](HttpResponse& answer, string*) {
      answer = {};
      answer.statusCode = answers.at(asked++);
      return true;
    };
    assert(sendWithRetry(service, isGet, send, response, &error));
    assert(error.empty());
    return response.statusCode;
  }
};

void testABusyShopIsAskedTwice() {
  for (const uint32_t busy : {408U, 425U, 429U, 500U, 502U, 503U, 504U}) {
    Shop recovers{{busy, 200}};
    assert(recovers.ask(true) == 200);
    assert(recovers.asked == 2);
  }
  Shop staysBusy{{503, 503, 200}};
  assert(staysBusy.ask(true) == 503);
  assert(staysBusy.asked == 2);
}

void testAClearAnswerIsNotAskedAgain() {
  for (const uint32_t answer : {200U, 301U, 400U, 401U, 403U, 404U, 501U}) {
    Shop shop{{answer, 200}};
    assert(shop.ask(true) == answer);
    assert(shop.asked == 1);
  }
}

void testAPostIsSentOnce() {
  Shop shop{{503, 200}};
  assert(shop.ask(false) == 503);
  assert(shop.asked == 1);
}

void testNoAnswerIsReportedAtOnce() {
  int asked = 0;
  HttpResponse response;
  string error;
  const auto send = [&](HttpResponse&, string* problem) {
    ++asked;
    *problem = "offline";
    return false;
  };
  assert(!sendWithRetry("A shop without limits", true, send, response, &error));
  assert(error == "offline");
  assert(asked == 1);
}

void testAShopWithAReachedLimitIsNotAsked() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  limits.recordLimitReached(Vendor::Tme, time(nullptr), 3600);
  Shop shop{{200}};
  assert(shop.ask(true, "TME") == 429);
  assert(shop.asked == 0);
  limits.reset();
}

void testTheWaitBeforeTheSecondTry() {
  using chrono::milliseconds;
  const auto wait = [](const char* retryAfter) {
    HttpResponse response;
    readRateLimitHeader("retry-after", retryAfter, response);
    return retryDelay(response);
  };
  assert(wait(" 1\r\n") == milliseconds(1000));
  assert(wait("2") == milliseconds(2000));
  assert(wait("3600") == milliseconds(2000));
  assert(wait("0") == milliseconds(250));
  assert(wait("Wed, 21 Oct 2026 07:28:00 GMT") == milliseconds(250));
  assert(retryDelay({}) == milliseconds(250));
}

void testLimitHeadersAreRead() {
  HttpResponse response;
  assert(response.rateLimitLimit == -1 && response.rateLimitRemaining == -1 && response.rateLimitResetSeconds == -1);
  readRateLimitHeader("x-ratelimit-limit", " 1000", response);
  readRateLimitHeader("x-ratelimit-remaining", "998 ", response);
  readRateLimitHeader("x-burstlimit-reset", "17", response);
  readRateLimitHeader("content-length", "5", response);
  assert(response.rateLimitLimit == 1000);
  assert(response.rateLimitRemaining == 998);
  assert(response.rateLimitResetSeconds == 17);
  assert(response.retryAfterSeconds == -1);
  readRateLimitHeader("x-ratelimit-reset", "60", response);
  assert(response.rateLimitResetSeconds == 60);
  readRateLimitHeader("x-ratelimit-limit", "-5", response);
  assert(response.rateLimitLimit == -1);
}

void testTextIsEncodedForAddresses() {
  assert(encodePathSegment("A-1_b.c~") == "A-1_b.c~");
  assert(encodePathSegment("10k 1%/0603") == "10k%201%25%2F0603");
  assert(encodeFormValue("10k 1%&x=y") == "10k+1%25%26x%3Dy");
  assert(encodePathSegment("\xC2\xB5") == "%C2%B5");
  assert(isSafeHeaderValue("Bearer abc"));
  assert(!isSafeHeaderValue("abc\r\nX-Other: 1"));
  assert(!isSafeHeaderValue(string(kMaximumFieldBytes + 1U, 'a')));
}

string refusal(const wstring& url, const string& body = {}) {
  HttpResponse response;
  string error;
  assert(!requestHttp(L"GET", url, L"X-Test: 1\r\n", body, response, &error, "A shop"));
  assert(response.body.empty());
  return error;
}

void testKeysOnlyTravelOverHttps() { assert(refusal(L"http://127.0.0.1:1/") == "A shop requests require HTTPS"); }

void testARequestThatIsTooBigIsNotSent() {
  // Anything that is sent fails here with "can't be reached".
  const auto isSent = [](const wstring& url, const string& body) {
    return refusal(url, body).find("reached") != string::npos;
  };
  const wstring address = L"https://127.0.0.1:1/";
  assert(!isSent(L"", {}));
  assert(!isSent(address + wstring(kMaximumUrlBytes, L'a'), {}));
  assert(!isSent(address, string(kMaximumRequestBodyBytes + 1U, 'a')));
}

// Nothing listens on this port, so the request gets as far as it can without a network.
void testAShopThatCannotBeReached() {
  assert(refusal(L"https://127.0.0.1:1/search").find("A shop can't be reached. Are you online?") == 0);
}

}  // namespace

void inventatory_test::registerHttpTests(TestList& tests) {
  tests.add("web", "ABusyShopIsAskedTwice", testABusyShopIsAskedTwice);
  tests.add("web", "AClearAnswerIsNotAskedAgain", testAClearAnswerIsNotAskedAgain);
  tests.add("web", "APostIsSentOnce", testAPostIsSentOnce);
  tests.add("web", "NoAnswerIsReportedAtOnce", testNoAnswerIsReportedAtOnce);
  tests.add("web", "AShopWithAReachedLimitIsNotAsked", testAShopWithAReachedLimitIsNotAsked);
  tests.add("web", "TheWaitBeforeTheSecondTry", testTheWaitBeforeTheSecondTry);
  tests.add("web", "LimitHeadersAreRead", testLimitHeadersAreRead);
  tests.add("web", "TextIsEncodedForAddresses", testTextIsEncodedForAddresses);
  tests.add("web", "KeysOnlyTravelOverHttps", testKeysOnlyTravelOverHttps);
  tests.add("web", "ARequestThatIsTooBigIsNotSent", testARequestThatIsTooBigIsNotSent);
  tests.add("web", "AShopThatCannotBeReached", testAShopThatCannotBeReached);
}
