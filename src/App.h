// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Terminal application controller and shared app state.

#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include "core/inventory/Inventory.h"
#include "core/transfer/InventoryTransfer.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/bom/BomMatch.h"
#include "core/bom/BomPickPlan.h"
#include "core/bom/BomProjectProgress.h"
#include "core/bom/BomProjectStore.h"
#include "core/bom/BomVendorMatch.h"
#include "app/settings/AppSettings.h"
#include "app/shell/AppBootstrap.h"
#include "app/shell/AppNavigation.h"
#include "app/common/SupplierRefresh.h"
#include "app/scanner/ScannerEventStep.h"
#include "app/persistence/InventorySaveStep.h"
#include "import/digikey/DigiKeyCsvImport.h"
#include "import/kicad/KicadBom.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/tme/TmeApi.h"
#include "platform/mouser/MouserApi.h"
#include "core/vendor/VendorOffer.h"
#include "core/vendor/VendorPurchase.h"
#include "label_printer/core/LabelPrinter.h"
#include "platform/system/Console.h"
#include "platform/scanner/BleProvisioningService.h"
#include "platform/system/BackgroundController.h"
#include "platform/scanner/HttpServer.h"
#include "platform/scanner/ScanFirmwareCourier.h"
#include "platform/scanner/MdnsService.h"
#include "platform/system/UpdateService.h"
#include "ui/pages/history/HistoryPagePrivate.h"
#include "ui/pages/stock/StockFilterState.h"

#include <ftxui/dom/elements.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/screen/box.hpp>

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <chrono>
#include <charconv>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <set>
#include <string>
#include <vector>
#include <unordered_map>

namespace inventatory {

std::filesystem::path documentsInventatoryPath();
std::filesystem::path discoverInventatoryDataPath();

using WorkspaceGeneration = std::uint64_t;

enum class UiMessageSeverity { Info, Success, Warning, Error };

// Result of App::restartDeviceService(). DisabledUntilPaired is expected, not a failure.
enum class DeviceServiceRestart { Restarted, DisabledUntilPaired, Failed };

enum class UiMessageColorRole { Info, Success, Warning, Error };

struct UiMessagePresentation {
  const char* prefix = "";
  UiMessageColorRole color = UiMessageColorRole::Info;
};

inline constexpr UiMessageSeverity kLegacyMessageSeverity = UiMessageSeverity::Info;

inline constexpr UiMessagePresentation uiMessagePresentation(UiMessageSeverity severity) {
  switch (severity) {
    case UiMessageSeverity::Success:
      return {"", UiMessageColorRole::Success};
    case UiMessageSeverity::Warning:
      return {"Warning: ", UiMessageColorRole::Warning};
    case UiMessageSeverity::Error:
      return {"Error: ", UiMessageColorRole::Error};
    case UiMessageSeverity::Info:
      return {"", UiMessageColorRole::Info};
  }
  return {"", UiMessageColorRole::Info};
}

inline constexpr bool uiMessageAcknowledgementPulseActive(long long startedAt, long long now) {
  constexpr long long kPulseDurationMs = 200;
  return startedAt >= 0 && now >= startedAt && now - startedAt < kPulseDurationMs;
}

inline constexpr int uiMessageRowHeight() { return 1; }

// Generation zero is never valid, so an uninitialized result fails closed.
inline WorkspaceGeneration advanceWorkspaceGeneration(WorkspaceGeneration current) {
  return current == std::numeric_limits<WorkspaceGeneration>::max() ? 1 : current + 1;
}

inline bool workspaceGenerationMatches(WorkspaceGeneration current, WorkspaceGeneration captured) {
  return current != 0 && current == captured;
}

// Polling reuses the request id; only completed or failed ends the exchange. Pending is retryable.
inline bool quickLabelResultIsTerminal(const DeviceQuickLabelPrintResult& result) {
  return result.status == "completed" || result.status == "failed";
}

inline bool quickLabelResultMatchesRequest(const DeviceQuickLabelPrintResult& result,
                                           const std::string& requestId) {
  return !requestId.empty() && result.requestId == requestId;
}

// A cached quick-label result is reused only for the same payload, device and workspace.
struct QuickLabelPrintCacheIdentity {
  DeviceQuickLabelPrintRequest request;
  std::string deviceId;
  std::string labelText;
  WorkspaceGeneration workspaceGeneration = 0;
};

inline bool quickLabelPrintCacheIdentityMatches(const QuickLabelPrintCacheIdentity& cached,
                                                const QuickLabelPrintCacheIdentity& requested) {
  return cached.workspaceGeneration == requested.workspaceGeneration &&
         cached.deviceId == requested.deviceId &&
         cached.request.requestId == requested.request.requestId &&
         cached.request.presetIndex == requested.request.presetIndex &&
         cached.request.revision == requested.request.revision &&
         cached.labelText == requested.labelText;
}

// Printer selection is staged as a draft until the shared Settings Save runs.
inline bool stagePrinterQueueSelection(const std::vector<PrinterQueueInfo>& queues,
                                       std::size_t selection,
                                       std::string& draftPrinterQueue,
                                       bool& settingsDirty) {
  if (selection >= queues.size()) return false;
  draftPrinterQueue = queues[selection].name;
  settingsDirty = true;
  return true;
}

inline bool parseIntegerInRange(const std::string& text, int minimum, int maximum, int& value) {
  if (text.empty()) return false;
  int parsed = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed, 10);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
      parsed < minimum || parsed > maximum) {
    return false;
  }
  value = parsed;
  return true;
}

// One vendor's answer to a price check: the offers, or why there are none.
struct OfferAnswer {
  std::string provider;
  std::string lookupKey;  // The product number the vendor was asked for
  bool answered = false;  // False: the request failed; the saved offers stay
  std::vector<VendorOffer> offers;
  std::string error;
};
struct OfferRefreshResult {
  std::string itemId;
  WorkspaceGeneration workspaceGeneration = 0;
  std::vector<OfferAnswer> answers;
};

// What a manual search for a BOM line's part found, from the store's worker.
struct BomPartPickerSearch {
  std::string lineKey;  // the line searched for; a result for a line the user has moved past is dropped
  bool ok = false;
  std::string error;
  std::vector<VendorCandidate> candidates;
};
// The steps a manual search has made of the steps it expects. The worker writes them; the page reads them.
struct BomPickerProgress {
  std::atomic<size_t> done{0};
  std::atomic<size_t> total{0};
};
// Bytes of a Scan R1 firmware download from GitHub. The worker writes them; the bottom row reads them.
struct ScanFirmwareDownloadProgress {
  std::atomic<std::uint64_t> downloaded{0};
  std::atomic<std::uint64_t> total{0};
};

class App {
 public:
  App(bool startInBackground, BackgroundController& backgroundController);
  int run();
  bool updateInstallerLaunched() const { return updateInstallerLaunched_; }
  // A network worker was still running at shutdown; destroying the App would block on it.
  bool workAbandoned() const { return workAbandoned_; }
  const std::filesystem::path& updateMarkerPath() const { return updateMarkerPath_; }

 private:
  enum class Page {
    Stock,
    Racks,
    Import,
    Projects,
    History,
    ScanSetup,
    VendorSetup,
    Settings,
    Onboarding,
    Update,
  };

  // Projects page views. A project opens on its Overview: Find in racks, what is in stock, and the steps
  // that get the rest. Each step is its own view; Lines is the full table.
  enum class BomView { List, Overview, Lines, StartNotice, Confirm, Choose, Order, Receive, Build, Browse };

  enum class ScanSetupStep {
    Introduction,
    WifiName,
    WifiPassword,
    PairingCode,
    FindScanner,
    Confirm,
    Complete,
  };

  // Vendors with a credentials form. The form's step is 0 for the introduction, then one per field, then the review.
  enum class VendorSetupVendor { DigiKey, Tme, Mouser };

  enum class OnboardingStep { Welcome, DataFolder, Currency, BackgroundService, ScanR1, Complete };

  enum class WizardTransitionPhase { None, SelectionHold, Blank };

  struct WizardTransition {
    WizardTransitionPhase phase = WizardTransitionPhase::None;
    long long startedAt = -1;
    Page targetPage = Page::Onboarding;
    OnboardingStep targetOnboardingStep = OnboardingStep::Welcome;
    ScanSetupStep targetScanSetupStep = ScanSetupStep::Introduction;
    bool targetReturnToOnboardingAfterScan = false;
  };

  enum class UpdateWizardStep {
    Preparing,
    SavePrompt,
    Preview,
    Downloading,
    Verifying,
    HandingOff,
    Complete,
    Failed,
  };

  struct UpdatePackage {
    UpdateCheckResult release;
    std::filesystem::path downloadDirectory;
    std::filesystem::path archivePath;
    std::filesystem::path checksumsPath;
    std::filesystem::path installerPath;
  };

  struct UpdateOperationResult {
    bool success = false;
    bool cancelled = false;
    UpdatePackage package;
    std::string error;
  };

  struct UpdateDownloadState {
    std::mutex mutex;
    std::atomic<bool> cancelRequested{false};
    std::string assetName;
    std::uint64_t downloadedBytes = 0;
    std::uint64_t totalBytes = 0;
    double bytesPerSecond = 0.0;
    std::chrono::steady_clock::time_point startedAt;
    bool verifying = false;
  };

  enum class SettingsCategory {
    General,
    Appearance,
    Updates,
    Printer,
    QuickLabels,
    InventatoryScan,
    Vendors,
  };

  // Non-actionable overlay region that consumes pointer hits so clicks do not reach targets below.
  enum class UiTargetKind { Navigation, Action, Row, Cell, Field, Link, Category, Button, Surface };

  struct UiTarget {
    std::string id;
    UiTargetKind kind = UiTargetKind::Button;
    ftxui::Box bounds;
    bool enabled = true;
    bool focusable = true;
    std::function<void()> activate;
  };

  enum class InputMode {
    None,
    Search,
    ClosestSearch,
    EditFieldMenu,
    EditValue,
    VendorPick,
    RackRename,
    RackType,
    RackCreate,
    OrganizerCreate,
    StorageKindChoice,  // a new storage name: a place, or a grid with slots
    StorageGridSize,    // the rows x columns of that grid
    StorageGridType,    // its category, optional
    OrganizerType,      // Racks page: the category of a new organizer, optional
    StorageNew,         // Racks page: a numbered rack, or a container with slots
    StorageForm,        // Racks page: the form for a container with slots
    RackJump,
    RackFilter,
    StockFilter,
    StocktakeCount,
    QuantityAdjust,
    BomReceive,
    BomPartSearch,
    HistorySearch,
    HistoryCheckpoint,
    HistoryConfirm,
    PathEntry,  // a typed file or folder path, when no file dialog can open
    ExitConfirmation,
    ActionSheet,
  };

  // A command shown in the action bar and sheet; trigger runs it directly. Unknown means menu-only.
  struct Action {
    std::string id;       // stable identity, e.g. "stock.edit"
    std::string label;    // concise, sentence case
    std::string group;
    std::string keyHint;
    KeyEvent trigger;
    std::function<void()> run;
  };

  enum class EditField {
    PartName,
    Manufacturer,
    Category,
    Quantity,
    ReorderThreshold,
    Location,
    Tags,
    Parameters,
    Notes,
    LabelOverride,
    DigiKeyPart,
    TmeSymbol,
    DatasheetUrl,
    ProductUrl,
    Sku,
    RackLocation,
    VendorSource,
    Storage,
    PartNumber,
    TypeParameter,  // a parameter the category asks for, such as Resistance
    MoreDetails,    // the row that shows or hides the less used fields
  };

  struct FieldOption {
    std::string label;
    EditField field;
    // TypeParameter only: the name it is saved under, then the names it is also read from.
    std::vector<std::string> parameterNames = {};
  };

  struct WorkingCopy {
    InventoryItem item;
    // Snapshot at edit start; save replays only changed fields so scanner edits survive.
    InventoryItem original;
    bool isNew = false;
    size_t originalIndex = 0;
    std::string copiedFrom;  // name of the part a copy started from
  };

  // Settings rows; one model per category drives rendering, input and mouse targets.
  struct SettingsButton {
    std::string label;
    std::string key;  // shown on the button; the action is registered in currentActions()
    std::string targetId;
    std::function<void()> run;
    bool primary = false;
    bool danger = false;
    bool enabled = true;
  };
  struct SettingsRow {
    std::string group;  // named in the gutter on the first row of a group
    std::string label;
    std::string value;
    VoiceTone tone = VoiceTone::Strong;  // Strong: changeable value; Plain/Muted: read-only
    std::string note;
    VoiceTone noteTone = VoiceTone::Muted;
    std::string targetId;
    std::function<void()> activate;  // Enter on the row, or a click on it
    std::vector<SettingsButton> buttons;
    std::optional<std::uint32_t> swatch;
    int field = -1;  // settingsField_ to select while the cursor is on this row
    bool buttonsOnFocus = false;  // contextual buttons, shown only on the focused row
    bool clickSelects = false;  // a click only moves the cursor here: the row's action changes stock
    bool buttonsOnly = false;  // no label or value: buttons start the row
    bool editing = false;
    bool focusable() const { return static_cast<bool>(activate) || !buttons.empty(); }
  };
  struct SettingsPageModel {
    VoiceLine status;
    std::vector<SettingsRow> rows;
  };

  struct UndoSnapshot {
    std::vector<InventoryItem> items;
    std::vector<InventatoryRack> racks;
    std::vector<ActivityEntry> activities;
    size_t selectedPosition = 0;
    bool valid = false;
  };

  // Immutable once published, so background work keeps its database across a folder change.
  struct WorkspaceContext {
    InventatoryDataPaths paths;
    WorkspaceGeneration generation = 0;
  };

  struct QueuedDeviceStatus {
    DeviceStatusReport report;
    WorkspaceGeneration workspaceGeneration = 0;
  };

  struct DigiKeyRefreshResult {
    std::string itemId;
    std::optional<DigiKeyProductDetails> details;
    std::string error;
    WorkspaceGeneration workspaceGeneration = 0;
  };

  struct ScanDigiKeyEnrichmentResult {
    std::string itemId;
    std::optional<DigiKeyProductDetails> details;
    std::string error;
    WorkspaceGeneration workspaceGeneration = 0;
  };

  struct BleProvisionResult {
    BleProvisioningOutcome outcome = BleProvisioningOutcome::Failed;
    std::string error;
    std::string candidateToken;
    WorkspaceGeneration workspaceGeneration = 0;
  };

  // The outcome of a DigiKey, TME or Mouser credential test.
  struct SupplierTestResult {
    bool ok = false;
    std::string error;
    WorkspaceGeneration generation = 0;
  };

  struct TmeRefreshResult {
    std::string itemId;
    std::optional<TmeProductDetails> details;
    TmeLookupOutcome outcome = TmeLookupOutcome::Failed;
    std::string error;
    WorkspaceGeneration workspaceGeneration = 0;
  };

  // One Mouser refresh lookup; the manufacturer, when known, tells apart products sharing a number.
  struct MouserRefreshRequest {
    std::string partNumber;
    std::string manufacturer;
  };

  struct MouserRefreshResult {
    std::string itemId;
    std::optional<MouserProductDetails> details;
    MouserLookupOutcome outcome = MouserLookupOutcome::Failed;
    std::string error;
    WorkspaceGeneration workspaceGeneration = 0;
  };

  // Printer work runs on a value snapshot with its own LabelPrinterService, never App state.
  enum class PrinterWorkKind { Refresh, Probe, PrintItem, PrintWire, PrintRack };

  struct QuickLabelPrintCacheEntry {
    QuickLabelPrintCacheIdentity identity;
    DeviceQuickLabelPrintResult result;
  };

  struct PrinterWork {
    PrinterWorkKind kind = PrinterWorkKind::Refresh;
    WorkspaceGeneration workspaceGeneration = 0;
    std::string printerName;
    InventoryItem item;
    InventatoryRack rack;
    std::string text;
    std::string rackLocation;
    // Saved setting, captured when the rack label job is queued.
    SymbolStandard symbolStandard = SymbolStandard::Eu;
    std::string successPrefix;
    std::string requestId;
    std::optional<QuickLabelPrintCacheIdentity> quickLabelIdentity;
  };

  struct PrinterWorkResult {
    PrinterWork work;
    std::vector<PrinterQueueInfo> queues;
    PrinterCheckResult check;
    bool success = false;
    std::string error;
  };

  // Printer workers publish only here; shutdown cancels it, so a stuck spooler call stays isolated.
  struct PrinterWorkCompletion {
    std::mutex completionMutex;
    std::optional<PrinterWorkResult> result;
    bool cancelled = false;
    // Set before the worker starts and never changed; identifies the quick-label request.
    std::string requestId;
  };

  struct ImportSyncBatchResult {
    std::vector<std::pair<std::string, std::optional<DigiKeyProductDetails>>> results;
    std::vector<std::string> failedItemIds;
    WorkspaceGeneration workspaceGeneration = 0;
    std::string unavailableReason;  // set when the worker could not start (no DigiKey credentials)
  };

  // Vendor answers for a hand-added part; the user picks one as its origin.
  struct VendorLookupCandidate {
    std::string provider;  // "digikey", "tme" or "mouser"
    std::string partNumber;
    std::string manufacturer;
    std::string packageName;
    std::string description;
    std::string stock;
    std::string price;
    size_t parameterCount = 0;
    bool hasDatasheet = false;
    std::optional<DigiKeyProductDetails> digiKey;
    std::optional<TmeProductDetails> tme;
    std::optional<MouserProductDetails> mouser;
  };

  struct VendorLookupBatch {
    std::string query;
    std::vector<VendorLookupCandidate> candidates;
    std::vector<std::string> notes;  // what a vendor did not answer, in words
    WorkspaceGeneration workspaceGeneration = 0;
  };

  void loadState();
  // Saves inventory.db (saveInventoryChanges()), then printer, scanner and application settings
  // and activity history. True only when all of them were saved. False does not by itself mean
  // the stock change is unsaved: when only a later file failed, inventory.db already holds it
  // (persistedStore_ == store_), and R skips the unchanged inventory.
  bool saveState(const std::string& movementSource = "manual",
                 const std::string& movementReference = {}, const std::string& commitMessage = {});
  bool reloadInventoryState();
  bool saveInventoryState(const InventoryCommitDraft& draft);
  void refreshHistoryDetail();
  void moveHistorySelection(int delta);
  void moveHistoryRecordSelection(int delta);
  void beginHistoryCheckpoint();
  void beginHistoryRestore(InventoryRevertMode mode);
  void startHistorySearch();
  void handleHistorySearchKey(const KeyEvent& key);
  void cycleHistoryFilter();
  void syncHistorySelectionToFilter();
  void cancelHistoryAction();
  bool applyHistoryRevert(InventoryRevertMode mode);
  void handleKey(const KeyEvent& key);
  void handleStockKey(const KeyEvent& key);
  void handleRackManagementKey(const KeyEvent& key);
  void handleInventatoryScanSetupKey(const KeyEvent& key);
  void handleVendorSetupKey(const KeyEvent& key);
  void handleImportCsvKey(const KeyEvent& key);
  void handleBomProjectKey(const KeyEvent& key);
  void handleSettingsKey(const KeyEvent& key);
  void handleOnboardingKey(const KeyEvent& key);
  void handleUpdateKey(const KeyEvent& key);
  void handleSearchKey(const KeyEvent& key);
  void handleEditMenuKey(const KeyEvent& key);
  void handleEditValueKey(const KeyEvent& key);
  void handleRackValueKey(const KeyEvent& key);
  // Folder may name a new folder, which is created after a second Enter.
  enum class PathKind { OpenFile, SaveFile, Folder, ExistingFolder };
  struct PathPrompt {
    PathKind kind = PathKind::OpenFile;
    std::string label;
    std::string cancelled;
    std::function<void(const std::filesystem::path&)> chosen;
    std::string extension;  // added to a saved file typed without one
  };
  // Hands on the dialog's path, or asks for a typed one when no dialog could open.
  void choosePath(PathDialogResult result, const std::filesystem::path& selected, PathPrompt prompt);
  void handlePathEntryKey(const KeyEvent& key);
  std::string pathPromptText() const;
  // The prompt and its message for screens without the search bar: first setup and recovery.
  ftxui::Elements pathPromptRows() const;
  void handleStockFilterKey(const KeyEvent& key);
  void focusStockFilterOption(int row, int option);
  void activateStockFilterOption(int row, int option);
  void handleStocktakeCountKey(const KeyEvent& key);
  void handleQuantityAdjustKey(const KeyEvent& key);
  void handleBomReceiveKey(const KeyEvent& key);
  void handleHistoryKey(const KeyEvent& key);
  void handleExitConfirmationKey(const KeyEvent& key);

  ftxui::Element renderUi() const;
  ftxui::Element renderHeaderUi() const;
  std::string pageName() const;
  ftxui::Element renderStockUi() const;
  ftxui::Element renderStockFilterPanel(int width, int shownCount) const;
  ftxui::Elements renderStockListRows(const std::vector<InventorySearchMatch>& searchMatches,
                                      const std::vector<size_t>& filtered, bool rankedView,
                                      size_t activeSelection, int qtyWidth,
                                      int partWidth, int categoryWidth, int matchWidth,
                                      bool groupByCategory,
                                      const std::unordered_map<std::string, std::string>& nameDetails) const;
  ftxui::Elements renderStockDetailRows(const std::vector<InventorySearchMatch>& searchMatches,
                                        bool rankedView, size_t activeSelection,
                                        int detailInnerWidth) const;
  ftxui::Element renderRackManagementUi() const;
  ftxui::Element renderInventatoryScanSetupUi() const;
  ftxui::Element renderVendorSetupUi() const;
  ftxui::Element renderImportCsvUi() const;
  ftxui::Element renderBomProjectUi() const;
  ftxui::Element renderBomOverview(int screenWidth) const;
  ftxui::Element renderBomStartNotice(int screenWidth) const;
  ftxui::Element renderBomConfirm(int screenWidth) const;
  ftxui::Element renderBomChoose(int screenWidth) const;
  ftxui::Element renderBomBrowse(int screenWidth) const;
  ftxui::Element renderBomOrder(int screenWidth) const;
  ftxui::Element renderBomReceive(int screenWidth) const;
  ftxui::Element renderBomLines(int screenWidth) const;
  ftxui::Element renderHistoryUi() const;
  ftxui::Element renderSettingsUi() const;
  ftxui::Elements renderSettingsAppearancePicker() const;
  SettingsPageModel settingsPageModel() const;
  bool settingsCategoryDirty(SettingsCategory category) const;
  void selectSettingsCategory(SettingsCategory category);
  void moveSettingsRow(int delta);
  void activateSettingsRow();
  void requestSettingsDiscard();
  void cycleStagedPrinterQueue();
  ftxui::Element renderOnboardingWordmark() const;
  bool wordmarkRevealRunning() const;
  ftxui::Element renderOnboardingFrame(ftxui::Element content) const;
  ftxui::Element renderOnboardingContent() const;
  ftxui::Element renderOnboardingUi() const;
  ftxui::Element renderWizardUi() const;
  ftxui::Element renderWizardContent() const;
  ftxui::Element renderUpdateUi() const;
  ftxui::Element renderUpdateContent() const;
  ftxui::Element renderInventatoryScanSetupContent() const;
  std::string settingsCategoryName(SettingsCategory category) const;
  std::string stockDateFilterName(StockDateFilter filter) const;
  bool stockDateFilterMatches(const InventoryItem& item) const;
  ftxui::Element renderSearchBarUi() const;
  ftxui::Element renderActionSheetUi() const;
  ftxui::Element renderMessageUi() const;
  ftxui::Element renderPageUi() const;

  // Action registry; defined in ActionRegistry.cpp.
  std::vector<Action> currentActions() const;
  bool triggerMatches(const KeyEvent& trigger, const KeyEvent& key) const;
  bool dispatchAction(const KeyEvent& key);
  void openActionSheet();
  void activateActionsControl();
  void handleActionSheetKey(const KeyEvent& key);
  ftxui::Element target(ftxui::Element element, std::string id, UiTargetKind kind,
                        std::function<void()> activate, bool enabled = true, bool focusable = true) const;
  // Reserve a Surface before registering its inner targets; hit testing is newest-first.
  // Apply ftxui::reflect() to the returned box.
  ftxui::Box& reserveSurfaceTarget(std::string id) const;
  bool handleMouse(const ftxui::Mouse& mouse);
  void moveUiFocus(int delta);
  bool activateFocusedTarget();

  void setMessage(std::string text, int seconds = 3);
  void setMessage(std::string text, int seconds, UiMessageSeverity severity);
  bool messageVisible() const;
  void clearMessageIfExpired();
  void requestUserExit();
  void completeSettingsExit(bool saveChanges);
  void releasePageState(Page leaving);
  bool workspaceBlockedByTerminalSize() const;
  DeviceServiceRestart restartDeviceService();
  void processBackgroundWork();
  void processPrinterWork();
  void processScanDigiKeyEnrichment();
  void beginDigiKeyRefresh();
  void processDigiKeyRefresh();
  // Starts a supplier's inventory refresh. makeClient returns the client, or null after showing why
  // the supplier cannot be used; lookupFor gives an item's lookup, or nothing to leave the item out.
  template <typename Run, typename MakeClient, typename LookupFor>
  void beginSupplierRefresh(Run& run, const std::string& supplier, MakeClient makeClient, LookupFor lookupFor,
                            const std::string& nothingToRefresh);
  // Merges one TME or Mouser lookup into its item, or counts why it could not be merged.
  template <typename Run, typename Result, typename Conflict, typename Merge>
  void applyCatalogueResult(Run& run, const Result& result, const std::string& supplier, Conflict conflict,
                            Merge merge);
  // Ends a run: saves the merged changes once and reports the summary.
  void finishSupplierRefresh(bool changed, std::string& lastError, const std::string& source,
                             const std::string& supplier, const std::string& summary);
  void beginUpdateCheckIfDue();
  void beginUpdateChecks();
  void processUpdateCheck();
  void beginSoftwareUpdate();
  void beginUpdatePreparation();
  void beginUpdateDownload();
  void beginUpdateVerification();
  void processSoftwareUpdate();
  void cancelSoftwareUpdate();
  void retrySoftwareUpdate();
  void dismissUpdateResult();
  void loadUpdateCompletionMarker();
  bool writeUpdateMarker(const std::string& state, const std::string& version,
                         const std::string& error = {});
  bool prepareUpdateHandoff();
  // Removes the update download folder unless the installer already owns it.
  void discardUpdateDownload();
  // Shutdown: stops update work, waiting until `deadline`. False if one outlived it.
  bool stopUpdateWorkUntil(std::chrono::steady_clock::time_point deadline);
  void beginScanFirmwareCheck();
  void processScanFirmwareCheck();
  void beginScanFirmwareDownload(const std::string& tag);
  void processScanFirmwareDownload();
  void processScanFirmwareTransfer();
  void prepareScanFirmwareCourier();
  void loadScanFirmwareFile();
  void loadScanFirmwareFrom(const std::filesystem::path& selectedPath);
  // Shows a finished credential test, unless the workspace changed while it ran.
  void finishSupplierTest(std::future<SupplierTestResult>& testFuture, const std::string& supplier);
  void beginTmeRefresh();
  // False when the lookup could not be queued (no TME credentials, or no workspace).
  bool enqueueTmeScanLookup(const std::string& itemId, const std::string& symbol);
  void processTmeRefresh();
  // False when the lookup could not be queued (no Mouser key, or no workspace).
  bool enqueueMouserScanLookup(const std::string& itemId, const std::string& partNumber,
                               const std::string& manufacturer);
  void beginMouserRefresh();
  void processMouserRefresh();
  // Prices for the selected stock item: asks every configured vendor the item has a number for, on a
  // worker, then saves the answers on the UI thread. The detail panel reads them through the cache.
  void beginOfferRefresh();
  // Saves the prices an enrichment lookup already returned, under the number the item is priced by.
  void saveItemOffers(const InventoryItem& item, const std::string& provider, const std::vector<VendorOffer>& offers);
  // The offers saved for a BOM line: its chosen stock part's, and its supplier suggestion's.
  std::vector<VendorOffer> offersForBomLine(const BomLine& line, const BomMatch& match) const;
  std::optional<PurchaseChoice> bestOfferForBomLine(const BomLine& line, const BomMatch& match, std::uint64_t toBuy) const;
  // Picking a DigiKey part for the selected BOM line by hand. The pick is kept for the line and reused
  // by every project with the same line.
  void startBomPartPickerSearch(const BomLine& line, const std::string& typed);
  void searchBomPartPicker(const std::string& words);
  void openBomPartPage();
  void processBomPartPicker();
  void moveBomPickerSelection(int delta);
  void useBomPickerSelection();
  void closeBomPartPicker();
  void beginBomPartSearchEdit();
  void handleBomPartSearchKey(const KeyEvent& key);
  void processOfferRefresh();
  const std::vector<VendorOffer>& selectedItemOffers() const;
  // Shows queued vendor warnings ("close to the limit") and limit-reached messages.
  void processVendorNotices();
  void runBackgroundLoop();
  void runInteractiveLoop();
  void stopWorkspaceBoundWork();
  // Shutdown variant: waits until `deadline`. False if a worker outlived it; state is untouched.
  bool stopWorkspaceBoundWorkUntil(std::optional<std::chrono::steady_clock::time_point> deadline);
  // Clears the queued device status requests.
  void cancelPendingDeviceRequests();
  void stopPrinterWork();
  // Records the durable effects of a print job that finished before stopPrinterWork() cancelled it.
  void recordStoppedPrinterWork(const PrinterWorkResult& result);
  std::shared_ptr<const WorkspaceContext> currentWorkspaceContext() const;
  void activateWorkspaceContext(const InventatoryDataPaths& paths);
  bool workspaceIsCurrent(WorkspaceGeneration generation) const;
  bool saveActivitiesChecked(bool notify = true);
  bool saveScannerCredentialChecked(bool notify = false);
  bool saveScannerConfigChecked(bool notify = false);
  bool savePendingAppSettings();
  bool hasPendingPersistence() const;
  static constexpr const char* kPrinterCheckMessage = "Checking printer queues...";
  void refreshPrinterState();
  void publishConfiguredPrinter();
  bool enqueuePrinterProbe(const std::string& printerName);
  bool enqueuePrinterWork(PrinterWork work);
  std::optional<PrinterWork> beginPrinterJob(PrinterWorkKind kind);
  bool queuePrinterJob(PrinterWork work);
  void refreshInventoryMovements();
  // afterOwnSave: skip re-validating history; only the newest commit is checked.
  void refreshInventoryCommits(bool afterOwnSave = false);
  void openPrinterSetup();
  bool printSelectedLabel();
  bool printWireLabel(const std::string& text);
  bool printDeviceQuickLabel(const DeviceQuickLabelPrintRequest& request, const std::string& deviceId,
                             WorkspaceGeneration workspaceGeneration, DeviceQuickLabelPrintResult& result);
  void storeQuickLabelPrintResult(const DeviceQuickLabelPrintResult& result,
                                  const QuickLabelPrintCacheIdentity& identity);
  void clearQuickLabelPrintCache();
  void addQuickLabelPreset();
  void deleteQuickLabelPreset();
  void moveQuickLabelPreset(int direction);
  void testQuickLabelPreset();
  bool printLabelForItem(const InventoryItem& item, const std::string& successPrefix, bool openSetupOnMissingPrinter);
  void toggleAutoPrintScannedLabels();
  // Labels for new parts print after the supplier lookup settles, so they carry merged details.
  void queueScanAutoPrint(const std::string& itemId);
  void finishScanAutoPrint(const std::string& itemId, bool detailsFound);
  void stageSelectedPrinterQueue();
  void toggleSymbolStandard();
  void openInventatoryScanSetup();
  void openVendorSetup(VendorSetupVendor vendor);
  void beginAllVendorRefresh();
  bool commitVendorCredentialField(VendorSetupVendor vendor, int local);
  void focusVendorRow(VendorSetupVendor vendor);
  void clearStagedVendorCredentials();
  void requestVendorKeyReveal(int keyField);
  void hideVendorKeys();
  void advanceOnboarding();
  void finishOnboarding();
  void beginWizardTransition(Page targetPage, OnboardingStep targetOnboardingStep,
                             ScanSetupStep targetScanSetupStep,
                             bool targetReturnToOnboardingAfterScan);
  void updateWizardTransition();
  void applyWizardTransitionTarget();
  bool regenerateInventatoryScanToken();
  bool clearInventatoryScanPairing();
  bool rotateInventatoryScanPairing(const std::string& tokenNotStoredMessage, const std::string& doneMessage);
  bool copyInventatoryScanToken();
  void refreshBleSetupDiscovery();
  bool provisionSelectedBleSetupDevice();
  void processBleProvisioning();
  void finishBleProvisioning(BleProvisionResult result);
  inline bool bleProvisionRunning() const { return bleProvisionFuture_.valid(); }
  void enqueueDeviceStatus(const DeviceStatusReport& report, WorkspaceGeneration workspaceGeneration);
  void processDeviceRequests();
  bool handleDeviceSync(const DeviceSyncRequest& request, DeviceSyncResponse& response, std::string& error);
  void processDeviceSyncEvents();
  void refreshDeviceEventRecords();
  // Names the scans not in stock yet, on the scanner or in the inbox. Empty when there are none.
  std::string outstandingScansText() const;
  void retryFailedDeviceEvents();
  void discardFailedDeviceEvents();
  // One held scan, or all of them when eventId is empty.
  void applyHeldScans(const std::string& eventId);
  void dropHeldScans(const std::string& eventId);
  void dropSelectedHeldScan();
  // Runs `change`, then puts the cursor back on the row it was on, which may have moved.
  void keepSettingsRow(const std::function<void()>& change);

  std::vector<size_t> filteredIndices() const;
  std::vector<InventorySearchMatch> stockSearchMatches() const;
  std::vector<InventorySearchMatch> computeStockSearchMatches() const;
  // Number of stock matches, reused between redraws while the search inputs are unchanged.
  size_t stockMatchCount() const;
  std::string stockMatchSignature() const;
  size_t selectedIndex() const;
  InventoryItem* selectedItem();
  const InventoryItem* selectedItem() const;
  PrinterQueueInfo* selectedPrinterQueue();
  const PrinterQueueInfo* selectedPrinterQueue() const;
  void syncSelectionToFilter();
  bool selectStockItemById(const std::string& itemId, bool keepView = false);
  void moveSelection(int delta);
  void changePage(Page page);
  static Page pageFor(app_navigation::PrimaryPage page);
  void chooseInventatoryFolder();
  bool openInventatoryFolder(const std::filesystem::path& selectedPath);
  void openSettings(SettingsCategory category = SettingsCategory::General);
  bool settingsDraftHasChanges() const;
  bool saveSettingsDraft();
  void cancelSettingsDraft();
  void stageInventatoryFolder(std::function<void()> staged = {});
  bool testStagedPrinter();
  bool testStagedDigiKey();
  bool testStagedTme();
  bool testStagedMouser();
  // Runs a credential test off the UI thread. test fills the error and returns whether the
  // credentials work; exceptionText, when set, rewrites an exception's text before it is shown.
  bool startSupplierTest(std::future<SupplierTestResult>& testFuture, const std::string& supplier,
                         std::function<bool(std::string&)> test,
                         std::function<std::string(const std::string&)> exceptionText = {});
  // The staged secret, or the saved one when none is staged. False, with a message, when the
  // credential store cannot be read.
  bool stagedOrStoredSecret(bool staged, const std::string& stagedValue, const std::string& credentialName,
                            const std::string& description, std::string& secret);
  // True when the field holds a secret: typed text is masked and wiped after editing.
  bool settingsFieldIsSecret() const;
  void clearStagedTmeCredentials();
  void clearStagedMouserCredentials();
  void beginSettingsFieldEdit(int field);
  void commitSettingsFieldEdit();
  void resetSelectedAppearanceColor();
  void setAppearanceTheme(AppearanceTheme theme);
  void toggleAppearanceTheme();
  void toggleAppearanceAdvanced();
  void openAppearancePicker();
  void moveAppearancePicker(int hueDelta, int valueDelta);
  void applyAppearancePickerColor();
  void closeAppearancePicker(bool accept);
  void armDeleteConfirmation();
  void cancelDeleteConfirmation();
  void clearDeleteConfirmationIfExpired();
  void confirmDeleteSelectedItem();
  bool deleteConfirmationActive() const;
  bool deleteConfirmationReady() const;
  int deleteConfirmationSecondsLeft() const;
  void openSelectedDetail();
  void openRackManagement();
  std::vector<size_t> sortedRackIndices() const;
  const InventatoryRack* selectedRack() const;
  InventatoryRack* selectedRack();
  std::string selectedRackSlot() const;
  InventoryItem* selectedRackItem();
  const InventoryItem* selectedRackItem() const;
  void syncRackSelection();
  void moveRackSlot(int rowDelta, int columnDelta);
  void moveRackPage(int delta);
  void selectRackAt(size_t position);
  void jumpToRackSlot(int letter, int number);
  void beginOrCompleteRackMove();
  void unassignSelectedRackItem();
  void autoAssignSelectedRackItem();
  void renameSelectedRack(const std::string& value);
  void changeSelectedRackType(const std::string& value);
  void createRackWithType(const std::string& value);
  void createOrganizerFromInput(const std::string& value);
  void createPendingOrganizer(const std::string& componentType);
  void beginStorageNew();
  void beginStorageForm();
  void handleStorageNewKey(const KeyEvent& key);
  void handleStorageFormKey(const KeyEvent& key);
  void submitStorageForm();
  std::vector<std::string> organizerTypeSuggestions(const std::string& typed) const;
  void deleteSelectedRack();
  bool rackDeleteConfirmationActive() const;
  bool rackDeleteConfirmationReady() const;
  int rackDeleteConfirmationSecondsLeft() const;
  void cancelRackDeletion();
  void confirmRackDeletion();
  void jumpToRack(const std::string& value);
  void beginRackFilter();
  bool printSelectedRackPartLabel();
  bool printSelectedRackLabel();
  void adjustSelectedRackItemQuantity(int delta);
  void openSelectedRackItemDetail();
  void openSelectedRackDatasheet();
  void openStockFilterPanel();
  void applyStockDateFilter(StockDateFilter filter);
  void applyStockSortOrder(StockSortOrder order);
  void resetStockFilters();
  void startSearch();
  void startClosestSearch();
  void handleClosestSearchKey(const KeyEvent& key);
  void clearClosestSearch();
  void cancelInput();
  void beginEditCurrentItem(bool createNew);
  // A new part started from the Racks page: storage starts as the selected slot, and the form returns there.
  void beginNewPartInRack();
  void leavePartFormPage(const InventoryItem* shown);
  void beginEditImportCandidate();
  bool commitEditField(const FieldOption& option, const std::string& value);
  void beginCopyCurrentItem();
  void refreshFieldOptions();
  void beginEditFieldAt(int index);
  bool workingCopyChanged() const;
  void closePartEditor();
  void finishEditValueMove(int move);
  void handleStorageChoiceKey(const KeyEvent& key);
  void saveWorkingCopy();
  void adjustQuantity(int delta);
  void setSelectedQuantityFromInput(const std::string& value);
  void beginStocktake();
  void cancelStocktake();
  void finishStocktake();
  void beginStocktakeCount();
  int stocktakeCountFor(const InventoryItem& item) const;
  size_t stocktakeCountedItems() const;
  void captureUndoSnapshot();
  bool undoLastInventoryChange();
  void logActivity(const std::string& kind, const std::string& message);
  void beginCsvImport();
  void beginCsvImportFile(const std::filesystem::path& selectedPath);
  // True when keys typed in one burst were a dropped file path and its import has started.
  bool importDroppedText(const std::string& text);
  void cancelImportSession();
  bool confirmImportDiscard();
  void requestImportDiscard();
  bool commitImportStage();
  void moveImportSelection(int delta);
  void acceptImportCandidate();
  void skipImportCandidate();
  void finishImportReview();
  void finishCsvImport(bool syncWithDigiKey);
  void beginImportSync(bool retryFailed = false);
  void processImportSync();
  void beginVendorLookup();
  void processVendorLookup();
  void chooseVendorCandidate(size_t index);
  void handleVendorPickKey(const KeyEvent& key);
  void retryImportSync();
  CsvImportCandidate* currentImportCandidate();
  const CsvImportCandidate* currentImportCandidate() const;
  std::string importCompletionMessage() const;

  // KiCad BOM workflow; analysis always runs against live stock.
  void beginBomProject(const std::string& bomText, const std::string& name,
                       const std::filesystem::path& sourcePath);
  void refreshBomAnalysis();
  static std::string bomComparisonCategory(const BomLine& line, const BomMatch& match,
                                           const std::vector<InventoryItem>& items);
  static void sortBomAnalysisForProject(BomAnalysis& analysis, const std::vector<InventoryItem>& items);
  void adjustBomBoards(int delta);
  void deleteSelectedBomProject();
  void openSelectedBomProject();
  void moveBomSelection(int delta);
  void beginBomBuild();
  void advanceBomBuild(int delta);
  void finishBomBuild(bool subtractFromStock);
  void exportBomShortages();
  bool writeBomShortages(const std::filesystem::path& target);
  static bool providerEnabled(const AppSettings& settings, const std::string& provider);
  // The vendors to offer in the picker: the enabled ones.
  std::vector<std::string> bomVendorChoices() const;
  bool saveBomProjects();
  void exportInventory();
  void backupData();
  bool backupDataTo(const std::filesystem::path& parent, bool confirmed);
  void restoreData();
  void stageRestore(const std::filesystem::path& selectedBackup);
  bool restoreDataFrom(const std::filesystem::path& selectedBackup);
  void retrySaveState();
  BomPickPlan bomPickPlan() const;
  // Pieces taken for one pick; defaults to the full committed amount.
  int bomPickTaken(const BomPick& pick) const;
  void adjustBomPickTaken(int delta);
  // Project page steps (AppBomSteps.cpp).
  struct BomPurchase;
  void refreshBomProgress();
  void applyBomChoicesFromOtherProjects();
  void openBomOverview();
  // 0 Confirm matches, 1 Choose parts to buy, 2 Order, 3 Receive; at a line when one is named.
  void openBomStep(size_t step, const std::string& atLineKey = {});
  void openBomLine(size_t matchIndex);
  // The first step with work left; the overview when none has.
  void openFirstOpenBomStep();
  void requestBomFindInRacks();
  void moveBomViewSelection(int delta);
  size_t bomMatchIndex(const std::string& lineKey) const;  // npos when the line is gone
  void showBomStepLine();
  void advanceBomStep(bool done);
  void openBomBrowse();
  void pickBomBrowseLine(size_t position);
  void useBomConfirmCandidate();
  void markBomLineNotInStock();
  std::string bomProjectStore() const;
  void cycleBomStore();
  std::vector<const BomPurchase*> bomPurchasesIn(BomLineState state) const;
  void saveBomCartFiles();
  struct BomCartFile {
    std::filesystem::path target;
    std::string store;
    std::string text;
  };
  // Saves files[next] and the ones after it; each may need its own typed path.
  void saveBomCartFile(std::vector<BomCartFile> files, size_t next, int leftOut);
  void openBomOrderPage(bool next);
  void markBomOrdered(bool confirmed);
  void beginBomReceive();
  void receiveAllBomOrders();
  // Adds a received order to `store` and confirms the stock part for the line in `overrides`. Returns the
  // part's place ("Rack 2  B4", a location, or empty), and its id in `itemId`.
  std::string applyBomReceipt(InventoryStore& store, std::map<std::string, std::string>& overrides,
                              const BomPurchase& purchase, int quantity, std::string* itemId) const;
  BomProject* activeBomProject();
  const BomProject* activeBomProject() const;

  void openCurrentUrl(const std::string& url, const std::string& label);
  std::string currentFieldValue(const FieldOption& option) const;
  std::vector<std::string> editFieldSuggestions() const;
  std::string editFieldSlotHint() const;
  std::string partFormFooterHint() const;
  std::vector<FieldOption> fieldOptions() const;
  std::string softwareVersion() const;
  std::string activePrompt() const;

  InventoryStore store_;
  InventoryStore persistedStore_;
  bool persistedStoreValid_ = false;
  // Snapshot at review start; once commit starts it holds the pre-commit store, restored on cancel.
  InventoryStore importOriginalStore_;
  InventoryStore importStagedStore_;
  // Conflicts from merging the staged import over scanner changes made during review.
  std::vector<std::string> importMergeNotices_;
  std::vector<ActivityEntry> activities_;
  LabelPrinterService printerService_;
  std::vector<PrinterQueueInfo> printerQueues_;
  PrinterCheckResult printerCheck_;
  // Declared before server_, so the courier outlives the server that reads it.
  ScanFirmwareCourier scanFirmware_;
  LocalHttpServer server_;
  BackgroundController& backgroundController_;
  bool startInBackground_ = false;
  BleProvisioningService bleProvisioning_;
  MdnsService mdnsService_;
  std::filesystem::path dataPath_;
  std::filesystem::path inventoryPath_;
  std::filesystem::path printerPath_;
  std::filesystem::path activityPath_;
  std::filesystem::path inventatoryScanConfigPath_;
  std::filesystem::path quickLabelsPath_;
  Page page_ = Page::Stock;
  OnboardingStep onboardingStep_ = OnboardingStep::Welcome;
  bool returnToOnboardingAfterScan_ = false;
  WizardTransition wizardTransition_;
  std::optional<KeyEvent> bufferedWizardKey_;
  std::optional<char> wizardSelectedOption_;
  InputMode inputMode_ = InputMode::None;
  std::string searchQuery_;
  std::string searchQueryBeforeEdit_;
  std::string closestSearchQuery_;
  std::string inputBuffer_;
  PathPrompt pathPrompt_;
  std::filesystem::path pathPromptConfirm_;  // waiting for a second Enter to create or replace it
  StockDateFilter stockDateFilter_ = StockDateFilter::All;
  StockSortOrder stockSortOrder_ = StockSortOrder::Az;
  bool stocktakeActive_ = false;
  bool stocktakeCommitPending_ = false;
  std::string stocktakeSessionId_;
  std::unordered_map<std::string, int> stocktakeCounts_;
  // Keyboard focus in the Sort / Filter panel: row and option.
  int stockFilterRow_ = 0;
  int stockFilterOption_ = 0;
  // Vendor identifiers are reference data, so the details block starts collapsed.
  bool stockDetailsExpanded_ = false;
  std::string message_;
  UiMessageSeverity messageSeverity_ = kLegacyMessageSeverity;
  std::string persistenceError_;
  InventoryRetry inventoryRetry_;
  bool inventoryWriteBlocked_ = false;
  bool scannerWaitingForSave_ = false;
  bool discardOnExit_ = false;
  std::string pendingMovementSource_;
  std::string pendingMovementReference_;
  InventoryCommitDraft pendingCommitDraft_;
  bool pendingCommitDraftValid_ = false;
  bool inventoryRecoveryRequired_ = false;
  std::string inventoryRecoveryDetail_;
  bool activitySavePending_ = false;
  bool scannerCredentialSavePending_ = false;
  bool scannerConfigSavePending_ = false;
  bool appSettingsSavePending_ = false;
  bool activityPersistenceBlocked_ = false;
  bool exitSavePending_ = false;
  time_t messageUntil_ = 0;
  long long messageFlashStartedAt_ = -1;
  size_t selectedPosition_ = 0;
  size_t closestSelectedPosition_ = 0;
  bool closestSearchActive_ = false;
  bool partFormFromRacks_ = false;
  size_t rackSelection_ = 0;
  mutable ftxui::Box rackListPanelBounds_;
  int rackRow_ = 0;
  int rackColumn_ = 0;
  // Rows of slots on screen in the last drawn grid, for PageUp and PageDown.
  mutable int rackVisibleNumbers_ = 5;
  mutable ftxui::Box rackGridPanelBounds_;
  // The last slot used in each rack or organizer, by id, so switching back returns there.
  std::unordered_map<std::string, std::pair<int, int>> rackCursorMemory_;
  std::string movingRackItemId_;
  std::string movingRackSource_;
  std::string rackFilter_;
  std::vector<CsvImportCandidate> importCandidates_;
  std::vector<std::string> importAcceptedItemIds_;
  std::filesystem::path importSourcePath_;
  bool importStageActive_ = false;
  std::time_t importDiscardArmedUntil_ = 0;
  bool importCommitPending_ = false;
  std::vector<InventoryMovement> inventoryMovements_;
  std::vector<InventoryCommit> inventoryCommits_;
  std::string historySearchQuery_;
  std::string historySearchBeforeEdit_;
  history_page_detail::HistorySourceFilter historySourceFilter_ =
      history_page_detail::HistorySourceFilter::All;
  size_t historySelection_ = 0;
  size_t historyRecordSelection_ = 0;
  bool historyRecordOpen_ = false;
  InventoryCommitDetail historyDetail_;
  bool historyDetailValid_ = false;
  mutable ftxui::Box historyListPanelBounds_;
  mutable ftxui::Box historyDetailPanelBounds_;
  InventoryRevertMode pendingHistoryRevertMode_ = InventoryRevertMode::Snapshot;
  InventatoryScanConfig inventatoryScanConfig_;
  std::mutex deviceQueueMutex_;
  std::vector<QueuedDeviceStatus> deviceStatusQueue_;
  std::vector<DeviceSyncEventRecord> deviceEventRecords_;
  time_t deviceLastSeen_ = 0;
  std::string deviceFirmwareVersion_;
  int deviceRssi_ = 0;
  int deviceQueueDepth_ = 0;  // scans the scanner still had to send at its last contact
  std::atomic<bool> running_{true};
  std::atomic<bool> backgroundQuitRequested_{false};
  std::atomic<bool> foregroundRequested_{false};
  bool workAbandoned_ = false;
  std::atomic<bool> deviceSyncEventsHint_{true};
  std::atomic<bool> deviceEventsArrived_{false};  // the shown scan list is out of date
  std::chrono::steady_clock::time_point lastDeviceSyncEventPoll_{};
  // UI thread only: back-off after the oldest device event could not be committed.
  ScannerRetryState deviceSyncRetry_;
  bool dirty_ = true;  // UI thread only: something on screen changed, draw it on the next tick
  WorkingCopy workingCopy_;
  UndoSnapshot undoSnapshot_;
  bool editingImportCandidate_ = false;
  bool editMoreDetails_ = false;   // the part form shows its less used fields
  bool editDiscardArmed_ = false;  // Esc was pressed once on a form with unsaved changes
  // The container form on the Racks page: name, rows (numbers down), columns (letters across), category.
  std::string storageFormValues_[4];
  int storageFormField_ = 0;
  std::string storagePendingName_;  // a new storage name waiting for "place or grid"
  int storagePendingMove_ = 0;      // where the form goes once it is answered: 0 Enter, -1 Up, +1 Down
  int storagePendingRows_ = 0;      // a new organizer's size, kept while its category is asked
  int storagePendingColumns_ = 0;
  std::string storagePendingSize_;  // the size as typed, for Esc back to it
  std::string storagePendingSlot_;  // a slot typed after the new name ("Tray2 A2"), or empty
  std::string suggestionBase_;      // what was typed before Tab started stepping through suggestions
  int suggestionIndex_ = -1;        // the suggestion Tab put in the field, or -1
  size_t importEditIndex_ = 0;
  size_t importSelection_ = 0;
  bool importSyncPrompt_ = false;
  int importCreatedCount_ = 0;
  int importMergedCount_ = 0;
  int importSkippedCount_ = 0;
  int importSyncedCount_ = 0;
  int importSyncFailedCount_ = 0;
  std::future<ImportSyncBatchResult> importSyncFuture_;
  std::future<VendorLookupBatch> vendorLookupFuture_;
  std::future<OfferRefreshResult> offerRefreshFuture_;
  // Saved offers of one item, read when the selection changes or a check finishes. UI thread only.
  // Matches computed once per redraw: nothing changes the store or filters while a frame renders.
  mutable std::optional<std::vector<InventorySearchMatch>> frameStockMatches_;
  mutable bool frameStockMatchesActive_ = false;
  // Match count of the last computation and the inputs it was computed for; lets scrolling skip a search.
  mutable std::string stockMatchCountSignature_;
  mutable size_t stockMatchCountCached_ = 0;
  mutable bool stockMatchCountValid_ = false;
  mutable std::string offerCacheItemId_;
  mutable std::vector<VendorOffer> offerCache_;
  mutable bool offerCacheValid_ = false;
  std::vector<VendorLookupCandidate> vendorCandidates_;
  std::vector<std::string> vendorLookupNotes_;
  std::string vendorLookupQuery_;
  size_t vendorCandidateIndex_ = 0;
  std::shared_ptr<std::atomic<bool>> importSyncCancelFlag_;
  std::vector<std::string> importSyncFailedItemIds_;
  size_t importSyncTotal_ = 0;
  size_t importSyncCompleted_ = 0;
  bool importSyncRunning_ = false;
  bool importSyncHasRun_ = false;
  bool importSyncCancelRequested_ = false;
  WorkspaceGeneration importSyncGeneration_ = 0;
  std::vector<BomProject> bomProjects_;
  std::string activeBomProjectId_;
  size_t bomProjectSelection_ = 0;
  BomView bomView_ = BomView::List;
  bool bomAnalysisValid_ = false;
  BomAnalysis bomAnalysis_;
  KicadBomFile bomFile_;
  size_t bomSplitSelection_ = 0;
  // The comparison table owns wheel/key navigation.
  mutable ftxui::Box bomTableBounds_;
  size_t bomBuildStep_ = 0;
  // Rows the Find in racks map is scrolled past the picks it centres on. Reset at each stop.
  mutable int bomMapScroll_ = 0;
  bool bomDeductPrompt_ = false;
  // One BOM line that stock does not cover: what is chosen or ordered for it, and what it costs now.
  struct BomPurchase {
    size_t matchIndex = 0;
    std::string lineKey;
    BomLineState state = BomLineState::ToChoose;
    std::string provider;  // the chosen or ordered part's store
    std::string part;
    std::uint64_t toBuy = 0;
    std::optional<VendorOffer> offer;  // the chosen part's offer that can be bought now
    std::optional<OfferCost> cost;
    std::optional<BomOrder> order;
    std::string stockPart;  // Receive: "adds to <name>" or "new: <name>"
    std::string goesTo;     // Receive: where the part will be put
  };
  BomProjectProgress bomProgress_;
  std::vector<BomPurchase> bomPurchases_;
  std::string bomOrderCost_;    // the chosen parts' total, "14.20 EUR"
  std::string bomOrderStores_;  // their stores, "TME"
  size_t bomOverviewSelection_ = 0;
  // The lines a Confirm or Choose step walks, fixed when it opens so answers do not reorder it.
  std::vector<std::string> bomStepKeys_;
  size_t bomStepPosition_ = 0;
  size_t bomStepDone_ = 0;
  size_t bomStepSkipped_ = 0;
  size_t bomConfirmSelection_ = 0;
  // The all-parts list opened from a Confirm or Choose step: the step it returns to and the row under the cursor.
  BomView bomBrowseReturn_ = BomView::Confirm;
  size_t bomBrowseSelection_ = 0;
  bool bomStepFromBrowse_ = false;  // the step was entered from the all-parts list, so Esc goes back to it
  size_t bomOrderSelection_ = 0;
  std::set<std::string> bomOrderOpened_;  // line keys whose store page was opened this session
  bool bomOrderConfirm_ = false;
  size_t bomReceiveSelection_ = 0;
  std::string bomReceiveLineKey_;
  // Picks frozen when the walkthrough began; finish deducts only if stock still matches.
  // Taken amounts are indexed by commit, so re-sorting the analysis cannot move them.
  std::vector<BomPickCommit> bomCommits_;
  std::vector<int> bomCommitTaken_;
  // Unconfirmed "next match" picks (bomLineKey -> item id); they never confirm on their own.
  std::map<std::string, std::string> bomSuggestions_;
  size_t bomFinishSelection_ = 0;
  std::string bomDeleteConfirmationProjectId_;
  time_t bomDeleteConfirmationUntil_ = 0;
  bool bomProjectsDirty_ = false;
  struct BomPartPicker {
    bool open = false;
    std::string projectId;
    std::string lineKey;
    std::string designation;
    std::string query;    // the words searched: the typed words, or the line's first search
    std::string reading;  // what the typed words name, "0.28 ohm"; empty when they name no value
    std::string store;    // the vendor key the picker searches: DigiKey or TME
    std::uint64_t quantity = 1;
    std::vector<BomPickerEntry> entries;
    size_t selection = 0;
    std::string status;        // an error, a summary of the answer, or empty
    bool statusWarns = false;  // the status says something went wrong or nothing was found
    std::shared_ptr<BomPickerProgress> progress;
    std::chrono::steady_clock::time_point searchStarted{};
    std::optional<std::string> pendingSearch;  // words to search once the search still running ends
  };
  BomPartPicker bomPicker_;
  std::future<BomPartPickerSearch> bomPickerFuture_;
  std::deque<std::pair<std::string, std::string>> scanDigiKeyEnrichmentQueue_;
  std::future<ScanDigiKeyEnrichmentResult> scanDigiKeyEnrichmentFuture_;
  // UI thread only: scans whose automatic label waits for their supplier lookup.
  std::vector<std::string> scanAutoPrintPending_;
  // Inventory-wide supplier refreshes. A DigiKey refresh never changes stock counts; it counts each
  // failed lookup as an error.
  SupplierRefresh<DigiKeyApiClient, std::string, DigiKeyRefreshResult> digiKeyRefresh_;
  SupplierRefresh<TmeApiClient, TmeIdentifier, TmeRefreshResult> tmeRefresh_;
  SupplierRefresh<MouserApiClient, MouserRefreshRequest, MouserRefreshResult> mouserRefresh_;
  int fieldMenuIndex_ = 0;
  std::vector<FieldOption> menuOptions_;
  std::vector<Action> sheetActions_;
  int sheetIndex_ = 0;
  std::string deleteConfirmationItemId_;
  time_t deleteConfirmationUntil_ = 0;
  std::string rackDeleteConfirmationRackId_;
  time_t rackDeleteConfirmationUntil_ = 0;
  size_t printerSelection_ = 0;
  std::deque<PrinterWork> printerWorkQueue_;
  mutable std::mutex printerWorkMutex_;
  std::shared_ptr<PrinterWorkCompletion> printerWorkCompletion_;
  std::optional<PrinterWorkKind> printerWorkActiveKind_;
  size_t bleSetupSelection_ = 0;
  std::string bleWifiSsid_;
  std::string bleWifiPassword_;
  std::string blePairingCode_;
  std::string bleSetupMessage_;
  bool bleSetupOutcomeUncertain_ = false;
  std::future<BleProvisionResult> bleProvisionFuture_;
  ScanSetupStep scanSetupStep_ = ScanSetupStep::Introduction;
  VendorSetupVendor vendorSetupVendor_ = VendorSetupVendor::DigiKey;
  int vendorSetupStep_ = 0;
  // The Vendors page shows keys as Hidden until the user confirms; the shown values are wiped when hidden.
  int revealedVendorField_ = -1;
  std::vector<std::pair<std::string, std::string>> revealedVendorValues_;
  std::string wireLabelText_;
  bool autoPrintScannedLabels_ = true;
  std::filesystem::path settingsPath_;
  AppSettings settings_;
  AppSettings settingsDraft_;
  SettingsCategory settingsCategory_ = SettingsCategory::General;
  int settingsField_ = 0;
  size_t settingsRow_ = 0;  // row cursor within the current category
  bool settingsDirty_ = false;
  bool settingsEditingField_ = false;
  bool appearancePickerOpen_ = false;
  int appearancePickerHue_ = 0;
  int appearancePickerValue_ = 0;
  std::uint32_t appearancePickerOriginalColor_ = 0;
  AppearanceTheme appearancePickerOriginalTheme_ = AppearanceTheme::Light;
  bool appearanceAdvancedOpen_ = false;  // the custom colour rows under Settings > Appearance
  std::string stagedDigiKeySecret_;
  bool stagedDigiKeySecretChanged_ = false;
  bool hasStoredDigiKeySecret_ = false;
  // TME token and secret, staged until settings are saved.
  std::string stagedTmeToken_;
  bool stagedTmeTokenChanged_ = false;
  std::string stagedTmeSecret_;
  bool stagedTmeSecretChanged_ = false;
  bool hasStoredTmeToken_ = false;
  bool hasStoredTmeSecret_ = false;
  // Mouser API key, staged until settings are saved.
  std::string stagedMouserKey_;
  bool stagedMouserKeyChanged_ = false;
  bool hasStoredMouserKey_ = false;
  // MOUSER_API_KEY overrides the stored key; read once at startup.
  bool mouserKeyFromEnvironment_ = false;
  std::unordered_map<std::string, QuickLabelPrintCacheEntry> quickLabelPrintResults_;
  std::deque<std::string> quickLabelPrintOrder_;
  // quickLabelMutex_ guards the quick-label presets, the print-result cache and
  // configuredPrinterSnapshot_, the only printer state device worker threads read.
  mutable std::mutex quickLabelMutex_;
  std::string configuredPrinterSnapshot_;
  std::string settingsConfirmAction_;
  std::filesystem::path pendingRestoreBackupPath_;
  std::filesystem::path pendingLargeBackupParent_;
  std::optional<Page> pendingPageAfterSettings_;
  time_t settingsConfirmUntil_ = 0;
  std::future<UpdateCheckResult> updateCheckFuture_;
  std::future<UpdateCheckResult> scanFirmwareFuture_;
  std::future<ScanFirmwareDownloadResult> scanFirmwareDownloadFuture_;
  std::shared_ptr<ScanFirmwareDownloadProgress> scanFirmwareDownloadProgress_;
  std::string scanFirmwareDownloadVersion_;  // The release being downloaded, for the bottom row.
  std::string scanFirmwareSeenState_;        // The last scanner state that was announced in a message.
  std::future<SupplierTestResult> digiKeyTestFuture_;
  std::future<SupplierTestResult> tmeTestFuture_;
  std::future<SupplierTestResult> mouserTestFuture_;
  mutable std::mutex workspaceMutex_;
  std::shared_ptr<const WorkspaceContext> workspaceContext_;
  bool updateCheckFailed_ = false;
  UpdateWizardStep updateStep_ = UpdateWizardStep::Preparing;
  std::future<UpdateOperationResult> updateOperationFuture_;
  std::shared_ptr<UpdateDownloadState> updateDownloadState_;
  std::optional<UpdatePackage> updatePackage_;
  std::string updateError_;
  std::string updateCompletionVersion_;
  std::string updateCompletionNotes_;
  std::size_t updateNotesScroll_ = 0;
  std::filesystem::path updateMarkerPath_;
  std::filesystem::path updateNotesPath_;
  ftxui::Box updateNotesBounds_;
  bool updateCompletionPending_ = false;
  // Start tick of the post-update wordmark reveal; -1 when idle. Atomic: read by the ticker.
  std::atomic<long long> wordmarkRevealStartedAt_{-1};
  bool updateInstallerLaunched_ = false;
  std::string scanFirmwareLatestVersion_;
  bool scanFirmwareChecked_ = false;
  bool scanFirmwareStartupCheckStarted_ = false;
  bool scanFirmwareCheckFailed_ = false;
  mutable std::deque<UiTarget> uiTargets_;  // deque: element addresses must stay stable
  mutable std::string hoveredTargetId_;
  // Keyboard focus by target id; set by Tab, cleared by other keys, clicks and page changes.
  std::string focusedTargetId_;
  // Pre-filled numeric prompt still holds its default; the first digit replaces it.
  bool inputReplaceOnType_ = false;
};

}  // namespace inventatory
