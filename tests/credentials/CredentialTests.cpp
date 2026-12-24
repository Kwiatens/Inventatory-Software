// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The credential store of the system.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"

#include "core/scanner/InventatoryScanProtocol.h"
#include "platform/security/CredentialStore.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testCredentialPresenceWhenStoreUnavailable() {
  // A credential store that cannot answer must not turn a stored secret into "not configured".
  const CredentialLookup found{CredentialReadStatus::Found, string("secret")};
  const CredentialLookup missing{CredentialReadStatus::NotFound, nullopt};
  const CredentialLookup unavailable{CredentialReadStatus::Unavailable, nullopt};
  for (const bool previous : {false, true}) {
    assert(credentialPresence(found, previous));
    assert(!credentialPresence(missing, previous));
    assert(credentialPresence(unavailable, previous) == previous);
  }
}

void testCredentialStoreRoundTrip() {
if (!credentialStoreAvailable()) {
  skipMissingCredentialStore("credential store round trip");
} else {
  const string key = "release-readiness-credential-test-" +
                     to_string(static_cast<unsigned long long>(chrono::steady_clock::now().time_since_epoch().count()));
  const TestCleanup cleanup([key] { CredentialStore::erase(key); });
  assert(CredentialStore::lookup(key).status == CredentialReadStatus::NotFound);
  for (const string value : {"inventatory-canary-first", "inventatory-canary-replacement"}) {
    assert(CredentialStore::write(key, value));
    const auto stored = CredentialStore::lookup(key);
    assert(stored.status == CredentialReadStatus::Found);
    assert(stored.secret == value);
    assert(CredentialStore::read(key) == value);
  }
  assert(CredentialStore::write(key, ""));
  const auto removed = CredentialStore::lookup(key);
  assert(removed.status == CredentialReadStatus::NotFound);
  assert(!removed.secret);
  assert(CredentialStore::erase(key));
}
}

void testWorkspaceScopedScannerCredentials() {
if (!credentialStoreAvailable()) {
  skipMissingCredentialStore("workspace-scoped scanner credentials");
} else {
  const string key = "release-readiness-scanner-scope-test-" +
                     to_string(static_cast<unsigned long long>(chrono::steady_clock::now().time_since_epoch().count()));
  const auto scopeRoot = testTempRoot() / ("inventatory-scanner-scope-" + key);
  const auto workspaceA = scopeRoot / "workspace-a";
  const auto workspaceB = scopeRoot / "workspace-b";
  error_code cleanupError;
  filesystem::remove_all(scopeRoot, cleanupError);
  assert(filesystem::create_directories(workspaceA));
  assert(filesystem::create_directories(workspaceB));

  // A global target must not be visible through a workspace scope; pairing is workspace-local.
  const auto legacyKey = key + "-legacy";
  // Erase every credential this block creates, even if an assert fails.
  const TestCleanup credentialCleanup([workspaceA, workspaceB, key, legacyKey] {
    CredentialStore::erase(legacyKey);
    CredentialStore::eraseForWorkspace(workspaceA, key);
    CredentialStore::eraseForWorkspace(workspaceB, key);
  });
  CredentialStore::erase(legacyKey);
  CredentialStore::eraseForWorkspace(workspaceA, key);
  CredentialStore::eraseForWorkspace(workspaceB, key);
  assert(CredentialStore::write(legacyKey, "legacy-token"));
  assert(!CredentialStore::readForWorkspace(workspaceA, key).has_value());
  assert(!CredentialStore::readForWorkspace(workspaceB, key).has_value());

  assert(CredentialStore::workspaceScopedKey(workspaceA, key) !=
         CredentialStore::workspaceScopedKey(workspaceB, key));
  assert(CredentialStore::writeForWorkspace(workspaceA, key, "workspace-a-token"));
  assert(CredentialStore::writeForWorkspace(workspaceB, key, "workspace-b-token"));
  const auto scopedA = CredentialStore::readForWorkspace(workspaceA, key);
  const auto scopedB = CredentialStore::readForWorkspace(workspaceB, key);
  assert(scopedA.has_value());
  assert(*scopedA == "workspace-a-token");
  assert(scopedB.has_value());
  assert(*scopedB == "workspace-b-token");
  // The workspace path is normalised, so an equivalent spelling reaches the same entry.
  const auto equivalentSpelling = CredentialStore::readForWorkspace(workspaceA / "child" / "..", key);
  assert(equivalentSpelling.has_value());
  assert(*equivalentSpelling == "workspace-a-token");

  const auto replayA = inventatoryScanReplayStatePath(workspaceA);
  const auto replayB = inventatoryScanReplayStatePath(workspaceB);
  assert(replayA != replayB);
  assert(replayA.parent_path() == workspaceA);
  assert(replayB.parent_path() == workspaceB);
  assert(inventatoryScanReplayStatePath(workspaceA / "." / "nested" / "..") == replayA);
  assert(inventatoryScanReplayStatePath({}).empty());

  assert(CredentialStore::eraseForWorkspace(workspaceA, key));
  assert(CredentialStore::lookupForWorkspace(workspaceA, key).status == CredentialReadStatus::NotFound);
  assert(CredentialStore::readForWorkspace(workspaceB, key) == scopedB);
  assert(CredentialStore::eraseForWorkspace(workspaceB, key));
  assert(CredentialStore::erase(legacyKey));
  filesystem::remove_all(scopeRoot, cleanupError);
  assert(!cleanupError);
}
}

}  // namespace

void inventatory_test::registerCredentialTests(TestList& tests) {
  tests.add("credentials", "CredentialPresenceWhenStoreUnavailable", testCredentialPresenceWhenStoreUnavailable);
  tests.add("credentials", "CredentialStoreRoundTrip", testCredentialStoreRoundTrip);
  tests.add("credentials", "WorkspaceScopedScannerCredentials", testWorkspaceScopedScannerCredentials);
}
