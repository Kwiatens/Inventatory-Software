// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What reads data from outside: files the user imports, requests from the network, update packages.
// Each target takes any bytes, runs them through the readers, and checks what must hold whatever the
// bytes are. A crash, a sanitizer report or a failed assert is a bug.
//
// The files in tests/fuzz/<target>/ are run by every test run (FuzzReplayTests.cpp). An input that
// ever broke a reader stays there. To look for new ones with clang, see docs/testing.md.
#pragma once

#include <string>
#include <vector>

namespace inventatory_test {

struct FuzzTarget {
  std::string name;  // also the folder with its files
  void (*run)(const std::string& input);
};
const std::vector<FuzzTarget>& fuzzTargets();

}  // namespace inventatory_test
