// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/TestSupport.h"

#include "platform/security/CredentialStore.h"

#include <utility>

namespace inventatory_test {

namespace {

std::mutex& testNoteMutex() {
  static std::mutex instance;
  return instance;
}
std::string& testNote() {
  static std::string instance;
  return instance;
}
std::function<std::string()>& testPicture() {
  static std::function<std::string()> instance;
  return instance;
}

}  // namespace

void setTestPicture(std::function<std::string()> picture) { testPicture() = std::move(picture); }

void setTestNote(const std::string& note) {
  const std::lock_guard<std::mutex> lock(testNoteMutex());
  testNote() = note;
}

void testAssertionFailed(const char* expression, const std::string& values, const char* file, int line) {
  std::cerr << "Assertion failed: " << expression << " at " << file << ":" << line << " (in test "
            << currentTestLabel().load() << ")" << values << '\n';
  {
    const std::lock_guard<std::mutex> lock(testNoteMutex());
    if (!testNote().empty()) std::cerr << "  case:  " << testNote() << '\n';
  }
  // An assert in the picture itself must not start over here.
  if (const auto picture = std::exchange(testPicture(), nullptr)) std::cerr << picture() << '\n';
  TestCleanup::runAllPending();
  std::exit(1);
}

bool credentialStoreAvailable() {
  static const bool available = [] {
    const std::string key = "inventatory-test-probe-" +
                            std::to_string(static_cast<unsigned long long>(
                                std::chrono::steady_clock::now().time_since_epoch().count()));
    const bool wrote = inventatory::CredentialStore::write(key, "probe");
    const auto stored = inventatory::CredentialStore::read(key);
    inventatory::CredentialStore::erase(key);
    return wrote && stored.has_value() && *stored == "probe";
  }();
  return available;
}

}  // namespace inventatory_test
