// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/TestSupport.h"

#include "platform/security/CredentialStore.h"

namespace inventatory_test {

void testAssertionFailed(const char* expression, const std::string& values, const char* file, int line) {
  std::cerr << "Assertion failed: " << expression << " at " << file << ":" << line << " (in test "
            << currentTestLabel().load() << ")" << values << '\n';
  TestCleanup::runAllPending();
  std::exit(1);
}

bool credentialStoreAvailable() {
  static const bool available = [] {
    const std::string key =
        "inventatory-test-probe-" +
        std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const bool wrote = inventatory::CredentialStore::write(key, "probe");
    const auto stored = inventatory::CredentialStore::read(key);
    inventatory::CredentialStore::erase(key);
    return wrote && stored.has_value() && *stored == "probe";
  }();
  return available;
}

}  // namespace inventatory_test
