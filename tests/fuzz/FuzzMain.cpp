// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// One program per target, for libFuzzer. Built only with -DINVENTATORY_BUILD_FUZZERS=ON and clang.

#include "support/TestSupport.h"
#include "fuzz/FuzzTargets.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  for (const auto& target : inventatory_test::fuzzTargets()) {
    if (target.name == INVENTATORY_FUZZ_TARGET) target.run(std::string(reinterpret_cast<const char*>(data), size));
  }
  return 0;
}
