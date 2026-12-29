// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The test files of inventatory_tests, in run order.

#include "support/TestRegistry.h"

std::vector<inventatory_test::RegisterTests> inventatory_test::testFiles() {
  return {
      registerBomMatchingTests,
      registerBomPickerTests,
      registerBomProjectTests,
      registerBomReadingTests,
      registerCredentialTests,
      registerDigiKeyTests,
      registerCommitTests,
      registerHistoryTests,
      registerCsvReaderTests,
      registerStockCsvTests,
      registerDigiKeyImportTests,
      registerInventorySearchTests,
      registerInventoryTests,
      registerPhysicalValueTests,
      registerStorageLocationTests,
      registerLabelTests,
      registerPartDescriptorTests,
      registerMouserTests,
      registerPlatformTests,
      registerPrinterTests,
      registerPrinterSetupTests,
      registerScanTests,
      registerScannerLinkTests,
      registerScannerTests,
      registerSettingsTests,
      registerFuzzReplayTests,
      registerDiskFaultTests,
      registerKillTests,
      registerStorageTests,
      registerTmeTests,
      registerTransferTests,
      registerUiTests,
      registerUpdateTests,
      registerVendorTests,
      registerHttpTests,
      registerJsonTests,
  };
}
