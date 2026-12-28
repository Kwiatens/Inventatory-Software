// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The test files of inventatory_app_tests, in run order.

#include "support/TestRegistry.h"

std::vector<inventatory_test::RegisterTests> inventatory_test::testFiles() {
  return {
      registerAppDiskFaultTests,
      registerAppFolderTests,
      registerAppImportTests,
      registerAppPageTests,
      registerAppOrderTests,
      registerAppQuestionTests,
      registerAppCheckpointTests,
      registerAppRandomWorkTests,
      registerAppScanTests,
      registerAppStockTests,
      registerStartTests,
  };
}
