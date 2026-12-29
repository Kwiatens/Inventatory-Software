// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Linux Secret Service credential storage.

#include "platform/security/CredentialStore.h"
#include "core/text/HexText.h"

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

#include <openssl/evp.h>
#include <libsecret/secret.h>

namespace inventatory {
namespace filesystem = std::filesystem;
namespace {

// The reserved members after the attribute array are private to libsecret and must stay zero.
const SecretSchema kCredentialSchema = {"org.kwiatens.Inventatory",
                                        SECRET_SCHEMA_NONE,
                                        {{"key", SECRET_SCHEMA_ATTRIBUTE_STRING}},
                                        0,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        nullptr};

std::string credentialAttribute(const std::string& key) { return "Inventatory/" + key; }

std::optional<std::string> workspaceDigest(const filesystem::path& workspaceDirectory) {
  if (workspaceDirectory.empty()) return std::nullopt;
  std::error_code error;
  auto normalized = filesystem::weakly_canonical(workspaceDirectory, error).lexically_normal();
  if (error || normalized.empty()) return std::nullopt;
  if (normalized != normalized.root_path() && normalized.filename().empty()) {
    normalized = normalized.parent_path();
  }
  const auto encoded = normalized.u8string();
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int digestSize = 0;
  if (EVP_Digest(encoded.data(), encoded.size(), digest.data(), &digestSize, EVP_sha256(), nullptr) != 1 ||
      digestSize != 32U)
    return std::nullopt;
  return hexText(digest.data(), digestSize);
}

// Whether this secret is stored and readable now. Never asks the user.
bool holds(const std::string& key, const std::string& secret) {
  GList* found = secret_password_search_sync(&kCredentialSchema,
                                             static_cast<SecretSearchFlags>(SECRET_SEARCH_ALL |
                                                                            SECRET_SEARCH_LOAD_SECRETS),
                                             nullptr, nullptr, "key", credentialAttribute(key).c_str(), nullptr);
  bool result = false;
  for (const GList* entry = found; entry != nullptr && !result; entry = entry->next) {
    SecretValue* value = secret_retrievable_retrieve_secret_sync(SECRET_RETRIEVABLE(entry->data), nullptr, nullptr);
    if (value == nullptr) continue;
    const gchar* text = secret_value_get_text(value);
    result = text != nullptr && secret == text;
    secret_value_unref(value);
  }
  g_list_free_full(found, g_object_unref);
  return result;
}

}  // namespace

CredentialLookup CredentialStore::lookup(const std::string& key) {
  if (key.empty()) return {};
  GError* error = nullptr;
  gchar* secret = secret_password_lookup_sync(&kCredentialSchema, nullptr, &error, "key",
                                              credentialAttribute(key).c_str(), nullptr);
  // No match is a null result without an error, and an absent Secret Service sets one. But if the user
  // cancels the question for the keyring password, the result is null without an error as well.
  const bool failed = error != nullptr;
  if (error != nullptr) g_error_free(error);
  if (secret == nullptr) {
    return {failed || mayHold(key) ? CredentialReadStatus::Unavailable : CredentialReadStatus::NotFound, std::nullopt};
  }
  std::string value(secret);
  secret_password_free(secret);
  return {CredentialReadStatus::Found, std::move(value)};
}

std::optional<std::string> CredentialStore::read(const std::string& key) { return lookup(key).secret; }

bool CredentialStore::mayHold(const std::string& key) {
  GError* error = nullptr;
  GList* found = secret_password_search_sync(&kCredentialSchema, SECRET_SEARCH_NONE, nullptr, &error, "key",
                                             credentialAttribute(key).c_str(), nullptr);
  const bool result = found != nullptr || error != nullptr;
  g_list_free_full(found, g_object_unref);
  if (error != nullptr) g_error_free(error);
  return result;
}

bool CredentialStore::write(const std::string& key, const std::string& secret) {
  if (key.empty()) return false;
  if (secret.empty()) return erase(key);
  GError* error = nullptr;
  const auto attribute = credentialAttribute(key);
  const gboolean stored = secret_password_store_sync(&kCredentialSchema, SECRET_COLLECTION_DEFAULT,
                                                     "Inventatory credential", secret.c_str(), nullptr, &error, "key",
                                                     attribute.c_str(), nullptr);
  if (error != nullptr) g_error_free(error);
  // Success is also reported when the user cancels the question of the keyring, and then nothing is stored.
  return stored != FALSE && holds(key, secret);
}

bool CredentialStore::erase(const std::string& key) {
  if (key.empty()) return false;
  GError* error = nullptr;
  const auto attribute = credentialAttribute(key);
  secret_password_clear_sync(&kCredentialSchema, nullptr, &error, "key", attribute.c_str(), nullptr);
  const bool succeeded = error == nullptr;
  if (error != nullptr) g_error_free(error);
  // Nothing to erase counts as success, as on Windows. A locked entry is left out without an error.
  return succeeded && !mayHold(key);
}

std::string CredentialStore::workspaceScopedKey(const filesystem::path& workspaceDirectory, const std::string& key) {
  if (key.empty()) return {};
  const auto digest = workspaceDigest(workspaceDirectory);
  return digest.has_value() ? key + "@" + *digest : std::string();
}

CredentialLookup CredentialStore::lookupForWorkspace(const filesystem::path& workspaceDirectory,
                                                     const std::string& key) {
  const auto scopedKey = workspaceScopedKey(workspaceDirectory, key);
  return scopedKey.empty() ? CredentialLookup{} : lookup(scopedKey);
}

std::optional<std::string> CredentialStore::readForWorkspace(const filesystem::path& workspaceDirectory,
                                                             const std::string& key) {
  const auto scopedKey = workspaceScopedKey(workspaceDirectory, key);
  return scopedKey.empty() ? std::nullopt : read(scopedKey);
}

bool CredentialStore::writeForWorkspace(const filesystem::path& workspaceDirectory, const std::string& key,
                                        const std::string& secret) {
  const auto scopedKey = workspaceScopedKey(workspaceDirectory, key);
  return !scopedKey.empty() && write(scopedKey, secret);
}

bool CredentialStore::eraseForWorkspace(const filesystem::path& workspaceDirectory, const std::string& key) {
  const auto scopedKey = workspaceScopedKey(workspaceDirectory, key);
  return !scopedKey.empty() && erase(scopedKey);
}

}  // namespace inventatory
