cmake_minimum_required(VERSION 3.20)

project(InventatorySoftware VERSION 0.1.9 LANGUAGES C CXX)

option(INVENTATORY_PARALLEL_MSVC "Enable MSVC parallel compilation" ON)

if(MSVC)
    if(INVENTATORY_PARALLEL_MSVC)
        add_compile_options(/MP)
    endif()
endif()

set(INVENTATORY_VERSION "${PROJECT_VERSION}" CACHE STRING "Inventatory application version")
set(INVENTATORY_RELEASE_REPOSITORY "" CACHE STRING "GitHub owner/repository for application updates")
set(INVENTATORY_SCAN_FIRMWARE_REPOSITORY "" CACHE STRING "GitHub owner/repository for Scan R1 firmware updates")

include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static MSVC runtime, so release builds run without a VC++ redistributable.
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(MSVC)
  # Sources are UTF-8 without BOM; /utf-8 ignores the build machine's ANSI code page.
  add_compile_options(/W4 /permissive- /utf-8)
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# Hardening from the OpenSSF compiler options guide. Set before the dependencies are fetched, so
# SQLite and FTXUI are built with it too.
include(CheckPIESupported)
check_pie_supported()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(MSVC)
  # Control-flow guard, shadow-stack compatibility, and imported DLLs loaded only from System32,
  # so a DLL planted beside the executable is never picked up.
  add_compile_options(/guard:cf)
  add_link_options(/guard:cf /CETCOMPAT /DEPENDENTLOADFLAG:0x800)
else()
  # Fortify needs optimization, so Debug builds leave it out. Level 3 needs GCC 12 or Clang; glibc
  # warns on every file when an older GCC asks for it.
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12)
    set(INVENTATORY_FORTIFY_LEVEL 2)
  else()
    set(INVENTATORY_FORTIFY_LEVEL 3)
  endif()
  add_compile_options(-fstack-protector-strong -fstack-clash-protection -D_GLIBCXX_ASSERTIONS
                      "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=${INVENTATORY_FORTIFY_LEVEL}>")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    add_compile_options(-fcf-protection=full)
  endif()
  add_link_options(LINKER:-z,relro LINKER:-z,now LINKER:-z,noexecstack)
endif()

include(FetchContent)

find_package(Threads REQUIRED)

if(WIN32)
  set(INVENTATORY_STARTUP_SOURCE src/platform/system/StartupRegistration.cpp)
  set(INVENTATORY_PRINTER_SOURCE src/label_printer/platform/LabelPrinterWindows.cpp)
  set(INVENTATORY_DIGIKEY_TRANSPORT_SOURCE src/platform/digikey/DigiKeyTransport.cpp)
  set(INVENTATORY_CONSOLE_SOURCE src/platform/system/Console.cpp)
  set(INVENTATORY_BACKGROUND_SOURCE src/platform/system/BackgroundController.cpp src/platform/system/InstanceStop.cpp)
  set(INVENTATORY_CREDENTIAL_SOURCE src/platform/security/CredentialStore.cpp)
  set(INVENTATORY_BLE_SOURCE src/platform/scanner/BleProvisioningService.cpp)
  set(INVENTATORY_UPDATE_SOURCE src/platform/system/UpdateService.cpp)
  set(INVENTATORY_CHILD_PROCESS_SOURCE)
  set(INVENTATORY_WINDOWS_TEXT_SOURCE src/platform/system/WindowsText.cpp)
else()
  find_package(PkgConfig REQUIRED)
  find_package(OpenSSL REQUIRED)
  pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1)
  pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
  pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
  set(INVENTATORY_STARTUP_SOURCE src/platform/system/StartupRegistrationLinux.cpp)
  set(INVENTATORY_PRINTER_SOURCE src/label_printer/platform/LabelPrinterLinux.cpp)
  set(INVENTATORY_DIGIKEY_TRANSPORT_SOURCE src/platform/digikey/DigiKeyTransportLinux.cpp)
  set(INVENTATORY_CONSOLE_SOURCE src/platform/system/ConsoleLinux.cpp)
  set(INVENTATORY_BACKGROUND_SOURCE src/platform/system/BackgroundControllerLinux.cpp src/platform/system/InstanceStop.cpp)
  set(INVENTATORY_CREDENTIAL_SOURCE src/platform/security/CredentialStoreLinux.cpp)
  set(INVENTATORY_BLE_SOURCE src/platform/scanner/BleProvisioningServiceLinux.cpp)
  set(INVENTATORY_UPDATE_SOURCE src/platform/system/UpdateService.cpp)
  set(INVENTATORY_CHILD_PROCESS_SOURCE src/platform/system/ChildProcess.cpp)
  set(INVENTATORY_WINDOWS_TEXT_SOURCE)
endif()

# Finds inputs that break the readers, see docs/testing.md. Everything is built to be watched by it.
option(INVENTATORY_BUILD_FUZZERS "Build the fuzz targets (clang only)" OFF)
if(INVENTATORY_BUILD_FUZZERS)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "The fuzz targets need clang: -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++")
  endif()
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
endif()

# Compiled in so releases never need an ambient sqlite3.dll. The hash pins the source.
FetchContent_Declare(sqlite3_amalgamation
  URL https://www.sqlite.org/2026/sqlite-amalgamation-3530400.zip
  URL_HASH SHA3_256=628a44cfe82c66aed1ccbbe85a562d2e33ebe64b3288981ed76285612227934e
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(sqlite3_amalgamation)

add_library(sqlite3_amalgamation STATIC
  ${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c
)
target_include_directories(sqlite3_amalgamation PUBLIC ${sqlite3_amalgamation_SOURCE_DIR})
# Fortify makes GCC report a known false positive in SQLite's column code.
target_compile_options(sqlite3_amalgamation PRIVATE $<$<C_COMPILER_ID:GNU>:-Wno-stringop-overread>)
# The tests run SQLite thousands of times with a failing disk, which takes minutes without this.
target_compile_options(sqlite3_amalgamation PRIVATE
  $<$<AND:$<CONFIG:Debug>,$<C_COMPILER_ID:GNU,Clang>>:-O2>)

FetchContent_Declare(ftxui
  GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI.git
  # Pinned commit includes the Escape-sequence parser fix and stays fixed if tags move.
  GIT_TAG 182ef70cd4dc1109d06e66361a9da86445928578
)
set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "Do not package FTXUI separately" FORCE)
FetchContent_MakeAvailable(ftxui)

# App and its pages, compiled once for the application and for the tests of App.
add_library(inventatory_app OBJECT
  src/app.cpp
  src/app/AppUpdate.cpp
  src/app/shell/AppInput.cpp
  src/app/shell/AppInputModes.cpp
  src/app/shell/AppMessages.cpp
  src/app/shell/AppPages.cpp
  src/app/shell/AppRuntime.cpp
  src/app/shell/AppShell.cpp
  src/app/shell/AppShellRender.cpp
  src/app/persistence/AppPersistence.cpp
  src/app/persistence/AppHistoryPersistence.cpp
  src/app/persistence/AppBackupRestore.cpp
  src/app/workspace/AppWorkspace.cpp
  src/app/workspace/AppRecovery.cpp
  src/app/workspace/FolderAccess.cpp
  src/app/inventory/AppInventoryEdit.cpp
  src/app/inventory/AppPartForm.cpp
  src/app/inventory/AppVendorLookup.cpp
  src/app/inventory/AppInventorySelection.cpp
  src/app/racks/AppRackActions.cpp
  src/app/racks/AppRackPlacementActions.cpp
  src/app/scanner/AppDeviceActions.cpp
  src/app/labels/AppPrinting.cpp
  src/app/labels/AppQuickLabelActions.cpp
  src/app/scanner/AppScanEnrichment.cpp
  src/app/tme/AppTmeActions.cpp
  src/app/mouser/AppMouserActions.cpp
  src/app/vendor/AppVendorOffers.cpp
  src/app/import/AppImportActions.cpp
  src/app/shell/AppPathPrompt.cpp
  src/app/bom/AppBomPartPicker.cpp
  src/app/bom/AppBomSteps.cpp
  src/app/bom/AppBomProjectActions.cpp
  src/app/bom/AppBomBuildActions.cpp
  src/ui/ActionRegistry.cpp
  src/ui/look/Canvas.cpp
  src/ui/look/PartFacts.cpp
  src/ui/look/Pieces.cpp
  src/ui/look/TextEdit.cpp
  src/ui/pages/look/LookShell.cpp
  src/ui/pages/look/LookParts.cpp
  src/ui/pages/look/LookAdd.cpp
  src/ui/pages/look/LookForm.cpp
  src/ui/pages/look/LookCount.cpp
  src/ui/pages/look/LookImport.cpp
  src/ui/pages/look/LookStorage.cpp
  src/ui/pages/look/LookBuy.cpp
  src/ui/pages/look/LookSettings.cpp
  src/ui/pages/look/LookGuide.cpp
  src/ui/pages/look/LookRacks.cpp
  src/ui/pages/look/LookProjects.cpp
  src/ui/pages/look/LookHistory.cpp
  src/ui/pages/stock/StockPage.cpp
  src/ui/pages/stock/StockPageList.cpp
  src/ui/pages/stock/StockPageDetail.cpp
  src/ui/pages/stock/StockPageInput.cpp
  src/ui/pages/stock/StockPageFilters.cpp
  src/ui/pages/stock/StockPageStocktake.cpp
  src/ui/pages/racks/RackManagementPage.cpp
  src/ui/pages/printer/PrinterSetupPage.cpp
  src/ui/pages/scanner/InventatoryScanSetupPage.cpp
  src/ui/pages/scanner/InventatoryScanSetupPageRender.cpp
  src/ui/pages/digikey/VendorSetupPage.cpp
  src/ui/pages/onboarding/OnboardingPage.cpp
  src/ui/pages/import/ImportCsvPage.cpp
  src/ui/pages/bom/BomProjectPage.cpp
  src/ui/pages/bom/BomProjectPageRender.cpp
  src/ui/pages/bom/BomProjectStepsRender.cpp
  src/ui/pages/history/HistoryPage.cpp
  src/ui/pages/history/HistoryPageRender.cpp
  src/ui/pages/settings/SettingsPage.cpp
  src/ui/pages/settings/SettingsPageAppearance.cpp
  src/ui/pages/settings/SettingsPageInput.cpp
  src/ui/pages/settings/SettingsPageState.cpp
  src/ui/pages/settings/SettingsPageSave.cpp
)

add_executable(inventatory src/main.cpp)

if(WIN32)
  target_sources(inventatory PRIVATE src/platform/system/Inventatory.rc)
  add_executable(inventatory_background WIN32
    src/platform/system/BackgroundLauncher.cpp
    src/platform/system/BackgroundLauncher.rc
  )
  set_target_properties(inventatory_background PROPERTIES OUTPUT_NAME "inventatory-background")
endif()

# The Linux desktop icons are embedded from branding/icons; editing a PNG reconfigures the build.
set(INVENTATORY_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
if(NOT WIN32)
  set(INVENTATORY_ICON_ARRAYS "")
  set(INVENTATORY_ICON_TABLE "")
  foreach(size 16 24 32 48 64 128 256 512)
    set(icon "${CMAKE_CURRENT_SOURCE_DIR}/branding/icons/inventatory-${size}.png")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${icon}")
    file(READ "${icon}" icon_hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," icon_bytes "${icon_hex}")
    string(APPEND INVENTATORY_ICON_ARRAYS "inline constexpr unsigned char kIcon${size}Png[] = {${icon_bytes}};\n")
    string(APPEND INVENTATORY_ICON_TABLE "    {${size}, kIcon${size}Png, sizeof(kIcon${size}Png)},\n")
  endforeach()
  configure_file(src/platform/system/AppIconsLinux.h.in
                 "${INVENTATORY_GENERATED_DIR}/platform/system/AppIconsLinux.h" @ONLY)
endif()

# Sources compiled once and linked into both the application and the core tests, so the tests
# exercise the same object files the application ships. An object library keeps the link exactly
# as it was with the sources listed per executable. Entry points, the app-only workflows and UI
# pages stay on the application target; the test files stay on the test target.
add_library(inventatory_shared OBJECT
  src/app/inventory/Stocktake.cpp
  src/app/labels/PrinterJobs.cpp
  src/app/persistence/InventorySaver.cpp
  src/app/scanner/ScannerEventStep.cpp
  src/app/scanner/ScannerLink.cpp
  src/app/shell/AppBootstrap.cpp
  src/core/settings/AppSettings.cpp
  src/core/settings/AppSettingsAppearance.cpp
  src/platform/system/UpdateService.cpp
  src/platform/scanner/HttpServer.cpp
  src/platform/scanner/HttpServerConnection.cpp
  src/platform/scanner/HttpServerProtocol.cpp
  src/platform/scanner/HttpServerLifecycle.cpp
  src/platform/scanner/HttpServerFirmware.cpp
  src/platform/scanner/ScanFirmwareCourier.cpp
  src/platform/system/Environment.cpp
  ${INVENTATORY_CHILD_PROCESS_SOURCE}
  ${INVENTATORY_WINDOWS_TEXT_SOURCE}
  ${INVENTATORY_BACKGROUND_SOURCE}
  src/platform/tme/TmeApi.cpp
  src/platform/tme/TmeEncoding.cpp
  src/platform/tme/TmeVocabulary.cpp
  src/platform/mouser/MouserApi.cpp
  src/platform/mouser/MouserDescription.cpp
  src/core/vendor/VendorOffer.cpp
  src/core/vendor/VendorPurchase.cpp
  src/core/vendor/VendorOfferStore.cpp
  src/core/vendor/VendorRateLimits.cpp
  src/platform/digikey/DigiKeyApi.cpp
  src/platform/digikey/DigiKeyJson.cpp
  src/platform/digikey/DigiKeyJsonParser.cpp
  src/platform/digikey/DigiKeyProduct.cpp
  src/platform/digikey/DigiKeyProductDetails.cpp
  src/platform/digikey/DigiKeyTransportCommon.cpp
  src/import/csv/CsvReader.cpp
  src/import/csv/CsvFormat.cpp
  src/import/kicad/KicadBom.cpp
  src/import/bom/BomRows.cpp
  src/import/bom/BomImport.cpp
  src/import/easyeda/EasyEdaBom.cpp
  src/import/altium/AltiumBom.cpp
  src/import/digikey/DigiKeyCsvImport.cpp
  src/import/stock/StockCsvImport.cpp
  src/core/bom/BomMatch.cpp
  src/core/bom/BomPickPlan.cpp
  src/core/bom/BomProjectProgress.cpp
  src/core/bom/BomMatchHelpers.cpp
  src/core/bom/BomProjectStore.cpp
  src/core/bom/BomVendorMatch.cpp
  src/ui/shared/AppUiShared.cpp
  src/ui/shared/AppUiItemDetails.cpp
  src/core/inventory/Inventory.cpp
  src/core/inventory/InventoryHelpers.cpp
  src/core/inventory/InventoryIdentifiers.cpp
  src/core/inventory/ParameterLookup.cpp
  src/core/parts/PartDescriptor.cpp
  src/core/parts/PartDescriptorContext.cpp
  src/core/parts/PartDescriptorRules.cpp
  src/core/query/InventoryQuery.cpp
  src/core/query/InventoryQueryMatching.cpp
  src/core/parts/PhysicalValue.cpp
  src/core/racks/RackAllocation.cpp
  src/core/racks/StorageLocation.cpp
  src/core/racks/StorageGridLayout.cpp
  src/core/inventory/InventorySerialization.cpp
  src/core/history/InventoryHistory.cpp
  src/core/history/InventoryVersion.cpp
  src/core/history/InventoryVersionHistory.cpp
  src/core/history/InventoryVersionRows.cpp
  src/core/history/InventoryChangeText.cpp
  src/core/history/InventoryVersionDiff.cpp
  src/ui/pages/history/HistoryPagePrivate.cpp
  src/core/inventory/InventoryMovements.cpp
  src/core/inventory/InventoryMerge.cpp
  src/core/inventory/SameNameParts.cpp
  src/core/storage/AtomicFile.cpp
  src/core/storage/InventoryStorage.cpp
  src/core/storage/InventoryStorageSqlite.cpp
  src/core/storage/PrivateFiles.cpp
  src/core/transfer/InventoryTransfer.cpp
  src/core/transfer/InventoryBackup.cpp
  src/core/transfer/InventoryRestore.cpp
  src/core/transfer/InventoryTransferManifest.cpp
  src/core/transfer/InventoryTransferOps.cpp
  src/core/transfer/InventoryTransferSpace.cpp
  src/core/transfer/InventoryTransferRecovery.cpp
  src/core/transfer/InventoryTransferValidation.cpp
  src/core/inventory/InventoryScan.cpp
  src/core/inventory/VendorBagCode.cpp
  src/core/inventory/VendorProvider.cpp
  src/core/storage/InventorySqlite.cpp
  src/core/storage/InventorySqliteSchema.cpp
  src/core/scanner/InventatoryScanProtocol.cpp
  src/core/scanner/InventatoryScanProtocolConfig.cpp
  src/core/scanner/InventatoryScanProtocolJson.cpp
  src/core/scanner/InventatoryScanProtocolJsonParser.cpp
  src/core/scanner/InventatoryScanProtocolSecurity.cpp
  src/core/scanner/InventatoryScanFirmware.cpp
  src/core/scanner/InventatoryScanFirmwareCrypto.cpp
  src/core/scanner/DeviceSyncStore.cpp
  src/label_printer/core/LabelPrinter.cpp
  src/label_printer/core/LabelPrinterContext.cpp
  src/label_printer/core/LabelPrinterDetails.cpp
  src/label_printer/platform/LabelPrinterPlatform.cpp
  src/label_printer/platform/LabelPrinterRack.cpp
  src/label_printer/symbols/RackSymbols.cpp
  src/label_printer/symbols/RackSymbolsData.generated.cpp
  src/label_printer/layout/LabelPrinterText.cpp
  src/label_printer/layout/LabelPrinterTextLayout.cpp
)
target_include_directories(inventatory_shared PUBLIC src "${INVENTATORY_GENERATED_DIR}")
target_compile_definitions(inventatory_shared PUBLIC
  Inventatory_RELEASE_REPOSITORY="${INVENTATORY_RELEASE_REPOSITORY}"
  Inventatory_SCAN_FIRMWARE_REPOSITORY="${INVENTATORY_SCAN_FIRMWARE_REPOSITORY}"
)
if(WIN32)
  target_link_libraries(inventatory_shared PUBLIC ws2_32 shell32 ole32 propsys winspool winhttp bcrypt advapi32)
else()
  target_link_libraries(inventatory_shared PUBLIC OpenSSL::Crypto PkgConfig::LIBSECRET PkgConfig::CURL PkgConfig::GIO Threads::Threads)
endif()
target_link_libraries(inventatory_shared PUBLIC sqlite3_amalgamation ftxui::screen ftxui::dom ftxui::component)

# What reaches the rest of the computer: the keyring, the printer queues, the startup entry, file
# dialogs, the clipboard, the browser and the stores' web services. The tests of App link
# tests/app/StandIns.cpp instead, so they never touch the real ones. The same goes for Bluetooth and the
# announcement on the network, which are sources of the program itself below.
add_library(inventatory_machine OBJECT
  ${INVENTATORY_CONSOLE_SOURCE}
  ${INVENTATORY_CREDENTIAL_SOURCE}
  ${INVENTATORY_DIGIKEY_TRANSPORT_SOURCE}
  ${INVENTATORY_PRINTER_SOURCE}
  ${INVENTATORY_STARTUP_SOURCE}
)
target_link_libraries(inventatory_machine PUBLIC inventatory_shared)

target_link_libraries(inventatory_app PUBLIC inventatory_shared)
if(WIN32)
  target_link_libraries(inventatory_app PUBLIC comdlg32 dnsapi runtimeobject windowsapp)
endif()

# Objects of an object library are linked only where it is named, so every program names all of them.
target_link_libraries(inventatory PRIVATE inventatory_app inventatory_machine inventatory_shared)
target_sources(inventatory PRIVATE src/platform/scanner/MdnsService.cpp ${INVENTATORY_BLE_SOURCE})
target_compile_definitions(inventatory PRIVATE
  # GitHub's current MSVC toolset still needs WinRT's legacy coroutine header.
  _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS
)
target_compile_definitions(inventatory PRIVATE Inventatory_VERSION_STRING="${INVENTATORY_VERSION}")
set_source_files_properties(src/app/AppUpdate.cpp PROPERTIES COMPILE_DEFINITIONS
  "Inventatory_VERSION_STRING=\"${INVENTATORY_VERSION}\"")

# The core test program. tests/TestMain.cpp is the runner; each other file holds the tests of one
# area and registers them (see tests/support/TestRegistry.h).
add_executable(inventatory_tests
  tests/TestMain.cpp
  tests/CoreTestFiles.cpp
  tests/fuzz/FuzzReplayTests.cpp
  tests/fuzz/FuzzTargets.cpp
  tests/support/BomFixtures.cpp
  tests/support/DatabaseCheck.cpp
  tests/support/DiskFaults.cpp
  tests/support/FileFixtures.cpp
  tests/support/InventoryFixtures.cpp
  tests/support/LabelFixtures.cpp
  tests/support/TestSupport.cpp
  tests/support/VendorParityFixture.cpp
  tests/bom/BomMatchingTests.cpp
  tests/bom/BomPickerTests.cpp
  tests/bom/BomProjectTests.cpp
  tests/bom/BomReadingTests.cpp
  tests/credentials/CredentialTests.cpp
  tests/credentials/LockedKeyring.cpp
  tests/digikey/DigiKeyTests.cpp
  tests/history/CommitTests.cpp
  tests/history/HistoryRowsTests.cpp
  tests/import/CsvReaderTests.cpp
  tests/import/DigiKeyImportTests.cpp
  tests/import/StockCsvTests.cpp
  tests/inventory/InventorySearchTests.cpp
  tests/inventory/InventoryTests.cpp
  tests/inventory/PhysicalValueTests.cpp
  tests/inventory/StorageLocationTests.cpp
  tests/label/LabelTests.cpp
  tests/label/PartDescriptorTests.cpp
  tests/mouser/MouserTests.cpp
  tests/platform/PlatformTests.cpp
  tests/printer/PrinterJobsTests.cpp
  tests/printer/PrinterTests.cpp
  tests/scan/ScanTests.cpp
  tests/scanner/ScannerLinkTests.cpp
  tests/scanner/ScannerTests.cpp
  tests/settings/SettingsTests.cpp
  tests/storage/DiskFaultTests.cpp
  tests/storage/KillTests.cpp
  tests/storage/StorageTests.cpp
  tests/tme/TmeTests.cpp
  tests/transfer/TransferTests.cpp
  tests/ui/UiTests.cpp
  tests/update/UpdateTests.cpp
  tests/vendor/VendorTests.cpp
)
target_include_directories(inventatory_tests PRIVATE tests)
target_link_libraries(inventatory_tests PRIVATE inventatory_machine inventatory_shared)

if(NOT WIN32)
  # Linux publishes through avahi-daemon over D-Bus (GIO).
  target_sources(inventatory_tests PRIVATE src/platform/scanner/MdnsService.cpp)
endif()

# The tests of App: they press keys, read the screen and look at the database afterwards. A program of
# their own, because they need stand-ins for the keyring, the printer, file dialogs and the like.
add_executable(inventatory_app_tests
  tests/TestMain.cpp
  tests/support/BomFixtures.cpp
  tests/support/DatabaseCheck.cpp
  tests/support/DiskFaults.cpp
  tests/support/FileFixtures.cpp
  tests/support/InventoryFixtures.cpp
  tests/support/TestSupport.cpp
  tests/app/AppDriver.cpp
  tests/app/AppTestFiles.cpp
  tests/app/DiskFaultTests.cpp
  tests/app/FolderTests.cpp
  tests/app/ImportTests.cpp
  tests/app/LookTests.cpp
  tests/app/OrderTests.cpp
  tests/app/ProjectFixtures.cpp
  tests/app/RandomWorkTests.cpp
  tests/app/ScanTests.cpp
  tests/app/StandIns.cpp
  tests/app/StockTests.cpp
  tests/app/StartTests.cpp
)
target_include_directories(inventatory_app_tests PRIVATE tests)
target_link_libraries(inventatory_app_tests PRIVATE inventatory_app inventatory_shared)
# Whoever builds the core tests needs these too: CTest runs both.
add_dependencies(inventatory_tests inventatory_app_tests)

foreach(test_program IN ITEMS inventatory_tests inventatory_app_tests)
  if(NOT MSVC)
    # A test function that is not registered is an unused function. It would never run.
    target_compile_options(${test_program} PRIVATE -Werror=unused-function)
    # GCC takes the `<=` at the start of every assert (tests/support/TestAssert.h) for a mistake.
    target_compile_options(${test_program} PRIVATE -Wno-parentheses)
  endif()
  target_compile_definitions(${test_program} PRIVATE
    Inventatory_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  )
endforeach()

add_executable(inventatory_input_tests
  tests/terminal_input_parser_tests.cpp
)

target_include_directories(inventatory_input_tests PRIVATE ${ftxui_SOURCE_DIR}/src)
target_link_libraries(inventatory_input_tests PRIVATE ftxui::screen ftxui::dom ftxui::component)
target_link_libraries(inventatory_input_tests PRIVATE Threads::Threads)

set_source_files_properties(tests/fuzz/FuzzReplayTests.cpp PROPERTIES COMPILE_DEFINITIONS
  "INVENTATORY_FUZZ_FOLDER=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz\"")
if(INVENTATORY_BUILD_FUZZERS)
  # One program per target: fuzz_csv, fuzz_bom and so on. docs/testing.md tells how to run them.
  foreach(fuzz_target IN ITEMS csv bom scanner update)
    add_executable(fuzz_${fuzz_target}
      tests/fuzz/FuzzMain.cpp
      tests/fuzz/FuzzTargets.cpp
      tests/support/InventoryFixtures.cpp
      tests/support/TestSupport.cpp
    )
    target_include_directories(fuzz_${fuzz_target} PRIVATE tests)
    target_compile_definitions(fuzz_${fuzz_target} PRIVATE INVENTATORY_FUZZ_TARGET="${fuzz_target}")
    target_link_libraries(fuzz_${fuzz_target} PRIVATE inventatory_machine inventatory_shared)
    target_link_options(fuzz_${fuzz_target} PRIVATE -fsanitize=fuzzer)
    if(NOT WIN32)
      target_sources(fuzz_${fuzz_target} PRIVATE src/platform/scanner/MdnsService.cpp)
    endif()
  endforeach()
endif()

# Storage benchmark (plan section 6). Off by default: it is a measuring tool, not a test, and
# it is never part of CI or a release. See tools/bench/README.md.
option(INVENTATORY_BUILD_BENCHMARKS "Build the inventory storage benchmark" OFF)
if(INVENTATORY_BUILD_BENCHMARKS AND NOT WIN32)
  add_executable(inventatory_bench tools/bench/InventoryBench.cpp src/platform/scanner/MdnsService.cpp)
  target_link_libraries(inventatory_bench PRIVATE inventatory_machine inventatory_shared)
endif()

if(BUILD_TESTING)
  # Exit code 77 means tests were skipped: no comma-decimal locale, no Secret Service, or an area
  # with no tests on this platform.
  #
  # One CTest case per area, so a failed assert in one area does not hide the others. The areas are
  # read from the tests.add("area", ...) lines of the test files; inventatory_core.areas fails if
  # the runner knows an area this scan missed.
  file(GLOB_RECURSE INVENTATORY_TEST_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
  # A test file that belongs to no program, or that the runner does not ask, would never run, and
  # nobody would notice.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tests/CoreTestFiles.cpp tests/app/AppTestFiles.cpp)
  file(READ tests/CoreTestFiles.cpp INVENTATORY_ASKED_TEST_FILES)
  file(READ tests/app/AppTestFiles.cpp INVENTATORY_ASKED_APP_TEST_FILES)
  string(APPEND INVENTATORY_ASKED_TEST_FILES "${INVENTATORY_ASKED_APP_TEST_FILES}")
  set(INVENTATORY_LISTED_TEST_FILES "")
  foreach(test_program IN ITEMS inventatory_tests inventatory_app_tests inventatory_input_tests)
    get_target_property(test_program_files ${test_program} SOURCES)
    list(APPEND INVENTATORY_LISTED_TEST_FILES ${test_program_files})
  endforeach()
  foreach(test_file IN LISTS INVENTATORY_TEST_FILES)
    file(RELATIVE_PATH test_file "${CMAKE_CURRENT_SOURCE_DIR}" "${test_file}")
    if(NOT test_file IN_LIST INVENTATORY_LISTED_TEST_FILES AND NOT test_file STREQUAL "tests/fuzz/FuzzMain.cpp")
      message(FATAL_ERROR "${test_file} is in no test program. Add it to CMakeLists.txt.")
    endif()
    file(STRINGS "${test_file}" register_function REGEX "^void inventatory_test::register[A-Za-z]+\\(")
    string(REGEX REPLACE "^void inventatory_test::([A-Za-z]+).*" "\\1" register_function "${register_function}")
    if(register_function AND NOT INVENTATORY_ASKED_TEST_FILES MATCHES "[ ]${register_function},")
      message(FATAL_ERROR "${test_file} is never asked for its tests. Add ${register_function} to CoreTestFiles.cpp "
                          "or app/AppTestFiles.cpp.")
    endif()
  endforeach()
  set(INVENTATORY_TEST_AREAS "")
  foreach(test_file IN LISTS INVENTATORY_TEST_FILES)
    file(STRINGS "${test_file}" registrations REGEX "tests\\.add\\(\"[a-z]+\"")
    foreach(registration IN LISTS registrations)
      string(REGEX REPLACE ".*tests\\.add\\(\"([a-z]+)\".*" "\\1" test_area "${registration}")
      list(APPEND INVENTATORY_TEST_AREAS "${test_area}")
    endforeach()
  endforeach()
  list(REMOVE_DUPLICATES INVENTATORY_TEST_AREAS)
  list(REMOVE_ITEM INVENTATORY_TEST_AREAS app)  # in a program of its own, below
  list(SORT INVENTATORY_TEST_AREAS)
  foreach(test_area IN LISTS INVENTATORY_TEST_AREAS)
    add_test(NAME inventatory_core.${test_area} COMMAND inventatory_tests --area ${test_area})
    set_tests_properties(inventatory_core.${test_area} PROPERTIES SKIP_RETURN_CODE 77 LABELS core)
  endforeach()
  # These areas use the user's Secret Service, so they never run at the same time.
  foreach(test_area IN ITEMS credentials scanner)
    if(test_area IN_LIST INVENTATORY_TEST_AREAS)
      set_tests_properties(inventatory_core.${test_area} PROPERTIES RESOURCE_LOCK secret-service)
    endif()
  endforeach()
  string(REPLACE ";" "," INVENTATORY_TEST_AREA_LIST "${INVENTATORY_TEST_AREAS}")
  add_test(NAME inventatory_core.areas COMMAND inventatory_tests --check-areas "${INVENTATORY_TEST_AREA_LIST}")
  # The full run in one process keeps catching order dependence between areas.
  add_test(NAME inventatory_core COMMAND inventatory_tests)
  set_tests_properties(inventatory_core PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS core)
  # Reject synthetic credential values in stdout/stderr even if the variable has a generic name.
  set_tests_properties(inventatory_core inventatory_core.credentials inventatory_core.scanner
    PROPERTIES FAIL_REGULAR_EXPRESSION "inventatory-canary-;d00dcafe1234beef;workspace-[ab]-token;legacy-token")
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME inventatory_core.offline_keyring COMMAND inventatory_tests --filter ScannerCredentialResolution)
    set_tests_properties(inventatory_core.offline_keyring PROPERTIES LABELS core TIMEOUT 20
      ENVIRONMENT "DBUS_SESSION_BUS_ADDRESS=unix:path=/dev/null;INVENTATORY_TEST_OFFLINE_KEYRING=1")
  endif()
  add_test(NAME inventatory_app COMMAND inventatory_app_tests)
  set_tests_properties(inventatory_app PROPERTIES LABELS app)
  add_test(NAME inventatory_input COMMAND inventatory_input_tests)
  # Labels and vendor values must read the same in every language: no locale-dependent calls in src/.
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME locale_safety COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_locale_safety.py
                                        ${CMAKE_CURRENT_SOURCE_DIR})
  endif()
endif()

if(NOT WIN32)
  install(TARGETS inventatory RUNTIME DESTINATION bin)
  install(FILES LICENSE LICENSE.md THIRD_PARTY_NOTICES.md DESTINATION share/doc/Inventatory)
  install(FILES README.md DESTINATION share/doc/Inventatory)
  install(FILES packaging/linux/inventatory.desktop DESTINATION share/applications)
  foreach(icon_size 16 24 32 48 64 128 256 512)
    install(FILES branding/icons/inventatory-${icon_size}.png
      DESTINATION share/icons/hicolor/${icon_size}x${icon_size}/apps
      RENAME inventatory.png)
  endforeach()
endif()
