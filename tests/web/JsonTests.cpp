// Inventatory
// Checks that JSON from a store is read correctly and that broken JSON is refused.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"

#include "platform/web/Json.h"

using namespace inventatory;
using namespace inventatory::web_api;
using namespace inventatory_test;
using namespace std;

namespace {

bool readable(const string& json, string* error) { return parseJson(json, error).has_value(); }

// An oversized string must not fail the whole answer. It is validated but never stored, so readers see it
// as absent.
void testOversizedStrings() {
  const string oversized(5000, 'm');

  {
    // An unused marketing string does not stop the normal fields from being read.
    string error;
    const string payload = R"({"ManufacturerProductNumber":"ABC-100","Marketing":")" + oversized +
                           R"(","Description":{"ProductDescription":"Resistor 10k"},"Count":3})";
    assert(readable(payload, &error));
    assert(error.empty());
    const auto root = parseJson(payload, &error);
    assert(root.has_value());
    assert(readStringPath(*root, {"ManufacturerProductNumber"}).value_or("") == "ABC-100");
    assert(readStringPath(*root, {"Description", "ProductDescription"}).value_or("") == "Resistor 10k");
    assert(readPath(*root, {"Count"}).value_or("") == "3");
    assert(!readStringPath(*root, {"Marketing"}).has_value());
    assert(!readPath(*root, {"Marketing"}).has_value());
  }

  {
    // An oversized description reads as no value, never as a cut-off prefix.
    string error;
    const auto root = parseJson(R"({"Product":{"Description":{"ProductDescription":")" + oversized + R"("}}})", &error);
    assert(root.has_value());
    assert(!readPath(*root, {"Product", "Description", "ProductDescription"}).has_value());
    assert(!readStringPath(*root, {"Product", "Description", "ProductDescription"}).has_value());
    const auto* product = findMember(*root, "Product");
    assert(product != nullptr);
    assert(!readFirstMember(*product, {"ProductDescription"}).has_value());
  }

  {
    // Oversized entries inside an array are absent values; their neighbours are unaffected.
    string error;
    const auto root = parseJson(R"({"items":[")" + oversized + R"(","kept"]})", &error);
    assert(root.has_value());
    const auto* items = findMember(*root, "items");
    assert(items != nullptr);
    const auto* array = asArray(*items);
    assert(array != nullptr);
    assert(array->size() == 2);
    assert(valueText((*array)[0]).empty());
    assert(valueText((*array)[1]) == "kept");
  }

  {
    // Escapes inside an oversized string are still decoded and validated; valid ones pass.
    string error;
    assert(readable(R"({"d":")" + oversized + R"(\né😀"})", &error));
    assert(error.empty());

    // Malformed content inside an oversized string is refused exactly as it is in a short one.
    const vector<string> malformed = {
        R"({"d":")" + oversized + R"(\q"})",       // invalid escape
        R"({"d":")" + oversized + R"(\u12g4"})",   // bad hex digit
        R"({"d":")" + oversized + R"(\uD800"})",   // lone high surrogate
        R"({"d":")" + oversized + R"(\uDC00"})",   // lone low surrogate
        R"({"d":")" + oversized + R"(\u0000"})",   // NUL escape
        R"({"d":")" + oversized + "\x01" + R"("})",  // raw control character
        R"({"d":")" + oversized,                   // unterminated
    };
    for (const auto& payload : malformed) {
      error.clear();
      assert(!readable(payload, &error));
      assert(!error.empty());
    }
  }

  {
    // Duplicate keys are still refused when the earlier value is oversized.
    string error;
    assert(!readable(R"({"a":")" + oversized + R"(","a":"x"})", &error));
    assert(error.find("duplicate") != string::npos);

    // Numbers keep their own limit, and an oversized string next to them does not change it.
    error.clear();
    assert(!readable("{\"number\":" + string(4097, '1') + ",\"text\":\"" + oversized + "\"}", &error));
    assert(error.find("number") != string::npos);
  }

  {
    // Object keys keep the field limit: only values are allowed to exceed it.
    string error;
    assert(!readable("{\"" + oversized + "\":1}", &error));
    assert(error.find("4 KiB field limit") != string::npos);
  }

  {
    // Many oversized values fit the payload limit, which still applies to the whole body.
    string error;
    string many = "[";
    for (int index = 0; index < 200; ++index) {
      if (index > 0) many += ",";
      many += "\"" + oversized + "\"";
    }
    many += "]";
    assert(readable(many, &error));
    assert(error.empty());

    string tooLarge = "{\"d\":\"";
    tooLarge.append(4U * 1024U * 1024U, 'q');
    tooLarge += "\"}";
    assert(!readable(tooLarge, &error));
    assert(error.find("4 MiB") != string::npos);
  }
}

void testBrokenJsonIsRefused() {
  string error;
  assert(readable(R"({"ok":true,"value":-0.25e+2,"text":"\\u20ac"})", &error));
  assert(error.empty());

  const vector<string> malformed = {
      R"({"bad":"\q"})",
      R"({"bad":"\u12g4"})",
      R"({"bad":"\uD800"})",
      R"({"bad":"\uDC00"})",
      R"({"a":1,"a":2})",
      R"({"number":01})",
      R"({"number":1.})",
      R"({"number":1e})",
      R"({"number":-})",
  };
  for (const auto& payload : malformed) {
    error.clear();
    assert(!readable(payload, &error));
    assert(!error.empty());
  }

  // A NUL escape is refused; other escaped control characters are not kept as such.
  error.clear();
  assert(!parseJson(R"({"d":"a\u0000b"})", &error).has_value());
  assert(error.find("NUL") != string::npos);
  {
    string controlError;
    const auto controls = parseJson(R"({"d":"a\u001bb\n\u009bc\t"})", &controlError);
    assert(controls.has_value());
    assert(readStringPath(*controls, {"d"}).value_or("") == "a b  c");
  }

  string deeplyNested = "0";
  for (size_t index = 0; index < 66; ++index) deeplyNested = "{\"nested\":" + deeplyNested + "}";
  assert(!readable(deeplyNested, &error));
  assert(error.find("nesting") != string::npos);

  const string oversizedNumber = "{\"number\":" + string(4097, '1') + "}";
  assert(!readable(oversizedNumber, &error));
  assert(error.find("number") != string::npos);

  const string oversizedPayload(4U * 1024U * 1024U + 1U, ' ');
  assert(!readable(oversizedPayload, &error));
  assert(error.find("4 MiB") != string::npos);
}

}  // namespace

void inventatory_test::registerJsonTests(TestList& tests) {
  tests.add("web", "OversizedStrings", testOversizedStrings);
  tests.add("web", "BrokenJsonIsRefused", testBrokenJsonIsRefused);
}
