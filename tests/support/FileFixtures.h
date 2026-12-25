// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Environment variables and small text files for tests. All but readTextFile is Linux only.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

namespace inventatory_test {

std::string readTextFile(const std::filesystem::path& path);

#ifndef _WIN32

// Sets or clears an environment variable, and puts the old value back at the end of the scope.
class ScopedEnvironment final {
 public:
  ScopedEnvironment(const char* name, const std::optional<std::string>& value) : name_(name) {
    const char* previous = std::getenv(name);
    if (previous != nullptr) previous_ = std::string(previous);
    if (value.has_value()) setenv(name, value->c_str(), 1);
    else unsetenv(name);
  }
  ~ScopedEnvironment() {
    if (previous_.has_value()) setenv(name_.c_str(), previous_->c_str(), 1);
    else unsetenv(name_.c_str());
  }
  ScopedEnvironment(const ScopedEnvironment&) = delete;
  ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

// Creates the folder too. The file is readable by its owner only, like the files the app writes.
void writeTextFile(const std::filesystem::path& path, const std::string& text, bool executable = false);

#endif

}  // namespace inventatory_test
