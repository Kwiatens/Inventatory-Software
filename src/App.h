// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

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
#include "app/shell/NewLook.h"
#include "app/bom/ProjectsPage.h"
#include "app/common/SupplierRefresh.h"
#include "app/import/ImportReview.h"
#include "app/inventory/Stocktake.h"
#include "app/labels/PrinterJobs.h"
#include "app/labels/QuickLabelPrint.h"
#include "app/scanner/ScannerEventStep.h"
#include "app/scanner/ScannerLink.h"
#include "app/persistence/InventorySaver.h"
#include "app/workspace/FolderAccess.h"
#include "app/workspace/WorkspaceContext.h"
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
#include "ui/look/Pieces.h"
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
#include <map>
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

enum class UiMessageSeverity { Info, Success, Warning, Error };

// DisabledUntilPaired is expected, not a failure. With KeyringLocked there may be a pairing, but the app
// cannot read it.
enum class DeviceServiceRestart { Restarted, DisabledUntilPaired, KeyringLocked, Failed };
inline constexpr const char* kScannerKeyringLocked =
    "The keyring is locked or missing. Unlock it and restart Inventatory to use the Scan R1";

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

  // What the main loop does for a key, for the mouse, for a file dropped on the terminal, ten times a
  // second, for a frame and at the end. The tests of App (tests/app/AppDriver.h) call the same functions,
  // without a terminal.
  void handleKey(const KeyEvent& key);
  bool handleMouse(const ftxui::Mouse& mouse);
  bool importDroppedText(const std::string& text);
  // How to run something after the input that already waits. The event loop sets it.
  void setAfterWaitingInput(std::function<void(std::function<void()>)> post) { afterWaitingInput_ = std::move(post); }
  void processBackgroundWork();
  ftxui::Element renderUi() const;
  bool running() const { return running_; }
  // Stops the work of other threads, then saves. False if something could not be saved.
  bool stopAndSave();
  // What the scanner's server calls when a scanner reports in.
  ScannerLink& scannerLink() { return scannerLink_; }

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

  // A Surface takes clicks and does nothing with them, so they do not reach what lies under it.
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

  // A command in the action bar and the action sheet. `trigger` is its key; Unknown means it has none.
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
    std::string forHistory;  // what the History page says about it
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
    bool keyringRefused = false;
    WorkspaceGeneration workspaceGeneration = 0;
  };

  struct BleProvisionResult {
    BleProvisioningOutcome outcome = BleProvisioningOutcome::Failed;
    std::string error;
    std::string candidateToken;
    WorkspaceGeneration workspaceGeneration = 0;
  };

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

  // Loads the inventory in the open data folder: at startup, after a restore and after a change of
  // folder. When it cannot be read, the inventory in memory and its pages stay as they were. With
  // `sameInventory` the pages stay too: a change of folder failed, and the old folder is read again.
  void loadState(bool sameInventory = false);
  // Every page forgets the inventory it was showing. Only loadState() calls it, once another inventory is
  // in store_, and no other place resets pages for that reason. A new field that names items, racks or
  // projects belongs in it. Search text and filters stay.
  void startPagesOver();
  // Saves inventory.db (InventorySaver::save()), then printer, scanner and application settings
  // and activity history. True only when all of them were saved. False does not by itself mean
  // the stock change is unsaved: when only a later file failed, inventory.db already holds it,
  // and R skips the unchanged inventory.
  bool saveState(const std::string& movementSource = "manual",
                 const std::string& movementReference = {}, const std::string& commitMessage = {});
  bool reloadInventoryState();
  bool saveInventoryState(const InventoryCommitDraft& draft);
  // Saves what is not on disk yet, before the app quits, updates, or opens or restores an inventory. A change
  // that waits keeps its kind: an undo saved as an ordinary edit would be undone by the next Ctrl+Z.
  bool saveWhatWaits();
  // Before another folder opens: ends a restore into it that was cut off. False when it cannot be opened. The
  // notice is for the user, once the folder is open.
  bool finishRestoreInto(const filesystem::path& folder, string& notice);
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

  // The redesigned pages (src/ui/pages/look). They draw and take the keys while lookShown() is true. What has no
  // new page yet opens in the old look and comes back here when it is closed.
  bool lookShown() const;
  ftxui::Element renderLook() const;
  void handleLookKey(const KeyEvent& key);
  void moveLookCursor(int delta);
  void openLookPage(int number);
  // True, with a message, while the user walks past the racks.
  bool lookIsBusy();
  void processLook();
  void resetLook();
  struct LookAction {
    std::string group;
    std::string label;
    std::string key;
    std::function<void()> run;
  };
  std::vector<LookAction> lookActions() const;
  // Closes the list or prompt that is open, and presses this key on the page.
  void lookPress(const std::string& key);
  void drawLookActions(look::PageCanvas& page, look::FrameText& about) const;
  void handleLookActionKey(const KeyEvent& key);
  look::FrameText lookFrameText(int number) const;
  void lookSaid(const std::string& words, bool canUndo = true);
  void lookUndo();
  bool handleLookLine(const KeyEvent& key, std::string& typed);
  void leaveToOldPage(const std::function<void()>& open);

  // Changes with everything that the redesigned pages show about the parts.
  std::string lookStamp() const;
  const NewLook::Found& lookFound() const;
  NewLook::Found findLookParts(const std::string& query) const;
  std::vector<std::size_t> lookPartOrder() const;
  const InventoryItem* lookPart() const;
  look::PartRow lookRow(std::size_t itemIndex) const;
  look::PartFacts lookFactsOf(const std::string& itemId, const std::string& nameThen) const;
  std::string lookUsedIn(const InventoryItem& item) const;
  void drawLookParts(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookOpenPart(look::PageCanvas& page, int y, const InventoryItem& item) const;
  int lookOpenPartRows(bool small) const;
  void drawLookAmount(look::PageCanvas& page, int x, int y, bool buttonRight) const;
  void handleLookPartsKey(const KeyEvent& key);
  bool handleLookPartKey(const KeyEvent& key);
  void selectLookPart(const std::string& itemId, bool opened);
  void beginLookAmount(NewLook::Amount kind);
  int lookAmountResult(bool& valid) const;
  void handleLookAmountKey(const KeyEvent& key);
  bool setLookCount(const std::string& itemId, int count, const std::string& said, const std::string& forHistory);
  void beginLookAdd();
  const InventoryItem* lookPartToAddTo() const;
  void drawLookAdd(look::PageCanvas& page, look::FrameText& about) const;
  // The form for a part, in LookForm.cpp. It edits workingCopy_, and menuOptions_ are its fields.
  void beginLookPartForm();
  void beginLookNewPart(const std::string& typed);
  void readLookForm();
  bool lookFormOpen() const { return look_.on && look_.mode == NewLook::Mode::Form; }
  bool lookFormChanged() const;
  int lookFormChanges() const;
  InventoryItem lookFormItem() const;
  std::vector<std::string> lookFormSuggestions() const;
  bool leaveLookField();
  void enterLookField(size_t index);
  void moveLookField(int delta);
  bool makeLookStorage();
  void saveLookForm();
  void closeLookForm();
  void handleLookFormKey(const KeyEvent& key);
  void drawLookForm(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookFormSide(look::PageCanvas& page, int top, int bottom, const InventoryItem& item) const;
  void drawLookStoreAnswers(look::PageCanvas& page, look::FrameText& about) const;
  // Counting, in LookCount.cpp: a rack on the Racks page, or the parts outside racks on the Parts page.
  bool lookHasSlot(const InventoryItem& item) const;
  std::vector<size_t> lookCountList() const;
  const InventoryItem* lookCountedPart() const;
  void beginLookCount(bool inRacks);
  void leaveLookCount();
  bool nextLookCount();
  void keepLookCount();
  void saveLookCounts();
  void handleLookCountKey(const KeyEvent& key);
  void drawLookCount(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookCountLine(look::PageCanvas& page, int x, int y, const InventoryItem& item) const;
  void drawLookCountReview(look::PageCanvas& page, look::FrameText& about) const;
  // Racks and organizers, and deleting, in LookStorage.cpp.
  std::string nextRackCode() const;
  std::vector<std::string> lookKinds(const std::string& typed) const;
  void beginLookStorage(const InventatoryRack* existing);
  std::vector<int> lookStorageFields() const;
  std::string lookStorageProblem(int field) const;
  void saveLookStorage();
  void handleLookStorageKey(const KeyEvent& key);
  void drawLookStorage(look::PageCanvas& page, look::FrameText& about) const;
  void askLookDelete(const std::string& id);
  void askLookRackDelete();
  void handleLookDeleteKey(const KeyEvent& key);
  // Getting the parts for a project, in LookBuy.cpp.
  bool lookBuyingPage() const;
  // A store counts as switched on before it has a key, so ask for both.
  bool lookStoreConnected(const std::string& provider) const;
  bool lookAnyStoreConnected() const;
  void askLookBuying(NewLook::Buying::Asking question);
  void beginLookOwnPart(const std::string& lineKey);
  std::vector<std::size_t> lookOwnParts() const;
  void useLookOwnPart();
  void receiveLookOrder();
  void dropLookChoice();
  void handleLookBuyingAnswer(const KeyEvent& key);
  void handleLookBuyingKey(const KeyEvent& key);
  void handleLookLinesKey(const KeyEvent& key);
  void drawLookBuying(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookChoose(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookOwnPart(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookOrder(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookReceive(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookLines(look::PageCanvas& page, look::FrameText& about) const;
  // The settings, in LookSettings.cpp.
  struct LookSettingButton {
    std::string label;
    std::function<void()> run;
  };
  struct LookSetting {
    std::string group;
    std::string id;
    std::string name;
    std::string value;
    look::Ink ink = look::Ink::Second;
    // Enter does the first of these that is there; Left and Right only `change`.
    std::function<std::string(const std::string&)> save;  // takes what was typed and says what is wrong with it
    std::function<void(int)> change;
    std::function<void()> enter;
    std::vector<LookSettingButton> buttons;  // the setting opens in place
    std::vector<std::pair<std::string, std::string>> facts;
    std::string text;   // what the field starts with
    std::string hint;
    std::string print;  // `p` prints this as a label
  };
  struct LookQuestion {
    std::string words;
    std::string more;
    std::function<void()> yes;
  };
  bool changeLookSetting(const std::function<void(AppSettings&)>& change, const std::string& said);
  void dropLookSettingDraft();
  std::vector<LookSetting> lookSettings() const;
  std::string saveLookQuickLabel(std::size_t index, const std::string& typed);
  std::optional<LookQuestion> lookSettingQuestion() const;
  void openLookSetting(const std::string& id);
  void moveLookSetting(int by);
  void handleLookSettingsKey(const KeyEvent& key);
  void drawLookSettings(look::PageCanvas& page, look::FrameText& about) const;
  // One question at a time, in LookGuide.cpp.
  struct LookGuide {
    std::string job;    // in the line on top
    std::string note;   // "2 of 5"
    std::string title;
    bool warns = false;
    std::vector<std::pair<std::string, look::Ink>> lines;
    std::vector<std::pair<std::string, std::string>> rows;
    int row = -1;       // the chosen one, when the user chooses
    std::string label;  // of the field, when there is one
    std::string typed;
    bool typing = false;
    std::optional<double> progress;
    std::vector<look::Button> buttons;
    std::string notes;  // of a release
    std::string leave;  // what Esc does
  };
  std::optional<LookGuide> lookGuide() const;
  LookGuide firstStartLookGuide() const;
  LookGuide scannerLookGuide() const;
  LookGuide storeLookGuide() const;
  LookGuide updateLookGuide() const;
  LookGuide recoveryLookGuide() const;
  void drawLookGuide(look::PageCanvas& page, look::FrameText& about, const LookGuide& guide) const;
  // An order file, in LookImport.cpp.
  const std::vector<std::string>& lookArrivalPlaces() const;
  void sortLookImport();
  void startImportReview(const CsvImportResult& result, const std::filesystem::path& path);
  void beginLookColumns(const std::string& text, const std::filesystem::path& path);
  void handleLookColumnsKey(const KeyEvent& key);
  void drawLookColumns(look::PageCanvas& page, look::FrameText& about) const;
  void addLookImport();
  void endLookImport();
  void handleLookImportKey(const KeyEvent& key);
  void drawLookImport(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookArrivals(look::PageCanvas& page, look::FrameText& about) const;
  std::string putImportRow(InventoryStore& store, const CsvImportCandidate& row, bool& merged) const;
  void handleLookAddKey(const KeyEvent& key);

  std::vector<look::StoreFace> lookStores(bool withHits) const;
  void drawLookRacks(look::PageCanvas& page, look::FrameText& about) const;
  void handleLookRacksKey(const KeyEvent& key);
  void showLookPlace(const InventoryItem& item);
  void jumpToFirstLookHit();
  void beginLookMove(bool fromParts);
  void finishLookMove();
  void leaveLookMove();

  std::vector<std::string> lookOpenLines() const;
  const NewLook::ProjectFacts& lookProjectFacts(const BomProject& project) const;
  std::vector<std::size_t> lookProjectOrder() const;
  void drawLookProjects(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookProject(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookCollect(look::PageCanvas& page, look::FrameText& about) const;
  void drawLookCollected(look::PageCanvas& page, look::FrameText& about) const;
  void handleLookProjectsKey(const KeyEvent& key);
  void handleLookProjectKey(const KeyEvent& key);
  void handleLookCollectKey(const KeyEvent& key);
  void answerLookLine(bool useIt);
  void beginLookCollect();
  std::pair<int, int> lookCollectSlot(std::size_t stop) const;

  const std::vector<NewLook::Story>& lookStories() const;
  std::string lookCommitWords(const std::string& commitId) const;
  void drawLookHistory(look::PageCanvas& page, look::FrameText& about) const;
  void handleLookHistoryKey(const KeyEvent& key);
  void goBackToLookStep();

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
  bool startScannerServer();
  DeviceServiceRestart restartDeviceService();
  // Tells why the service does not run, for a workspace whose token is missing or not saved.
  DeviceServiceRestart reportScannerServiceOff();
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
  // Keeps a store's answer: on disk, and Mouser's prices only here, until the app closes.
  bool keepOffers(const std::string& provider, const std::string& number, const std::vector<VendorOffer>& offers,
                  std::string* error = nullptr);
  std::vector<VendorOffer> knownOffers(const std::string& provider, const std::string& number) const;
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
  void stopPrinterWork();
  void finishPrinterJob(const PrinterJobResult& result);
  // Records the durable effects of a print job that finished before stopPrinterWork() cancelled it.
  void recordStoppedPrinterJob(const PrinterJobResult& result);
  // The open data folder. Pass its generation to background work, and check the result with
  // workspaceIsCurrent().
  const std::shared_ptr<const WorkspaceContext>& currentWorkspaceContext() const { return workspaceContext_; }
  void activateWorkspaceContext(const InventatoryDataPaths& paths);
  bool workspaceIsCurrent(WorkspaceGeneration generation) const;
  bool saveActivitiesChecked(bool notify = true);
  bool saveScannerCredentialChecked(bool notify = false);
  bool saveScannerConfigChecked(bool notify = false);
  bool savePendingAppSettings();
  bool hasPendingPersistence() const;
  // Names the folder as the reason when it is the reason: write-protected, full or gone.
  std::string saveFailureText(const std::vector<std::string>& notSaved) const;
  static constexpr const char* kPrinterCheckMessage = "Checking the printer...";
  void refreshPrinterState();
  void publishConfiguredPrinter();
  bool enqueuePrinterJob(PrinterJobKind kind, const std::string& printerName);
  bool enqueuePrinterProbe(const std::string& printerName);
  std::optional<PrinterJob> beginPrinterJob(PrinterJobKind kind);
  bool queuePrinterJob(PrinterJob job);
  void refreshInventoryMovements();
  // afterOwnSave: skip re-validating history; only the newest commit is checked.
  void refreshInventoryCommits(bool afterOwnSave = false);
  void openPrinterSetup();
  bool printSelectedLabel();
  bool printWireLabel(const std::string& text);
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
  bool saveScannerPairing();
  bool copyInventatoryScanToken();
  void refreshBleSetupDiscovery();
  bool provisionSelectedBleSetupDevice();
  void processBleProvisioning();
  void finishBleProvisioning(BleProvisionResult result);
  inline bool bleProvisionRunning() const { return bleProvisionFuture_.valid(); }
  void processDeviceRequests();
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
  // For a change that the user did not make: a scan, or the answer of a store. The selection stays on its
  // part, also when a new part now stands above it in the list.
  void keepStockSelection(const std::function<void()>& change);
  void moveSelection(int delta);
  void changePage(Page page);
  static Page pageFor(app_navigation::PrimaryPage page);
  void chooseInventatoryFolder();
  // On the recovery screen it asks before it starts a new inventory, unless newIsFine.
  bool openInventatoryFolder(const std::filesystem::path& selectedPath, bool newIsFine = false);
  // The recovery screen. lockForFolder() opens it, and openFolderWhenItIsBack() looks for the folder now and then.
  void lockForFolder(FolderTrouble trouble);
  // Locks if the folder in use cannot be opened, or has lost its inventory. False if it is all right.
  bool lockIfFolderIsGone();
  // After another folder could not be opened. The settings and the paths are the old ones again.
  void reloadOldFolder();
  void openFolderWhenItIsBack();
  void handleRecoveryKey(const KeyEvent& key);
  ftxui::Element renderRecoveryUi() const;
  void offerBackup(const std::filesystem::path& backup);
  // The damaged folder is left alone, in case something can still be saved from it.
  bool restoreIntoNewFolder(const std::filesystem::path& backup, const std::filesystem::path& folder);
  // What the user hears when another inventory is open.
  std::string openedText(bool wasNew) const;
  std::string restoredText(std::size_t parts, bool pairAgain) const;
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
  void refreshStoredCredentials();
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
  void confirmDeleteSelectedItem();
  bool deleteConfirmationActive() const;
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
  void beginQuantityPrompt();
  void setQuantityFromInput(const std::string& value);
  void beginStocktake();
  // Asks first when something was counted.
  void leaveStocktake();
  void keepCounting();
  void cancelStocktake();
  bool selectNextUncounted();
  void finishStocktake();
  void beginStocktakeCount();
  int stocktakeCountFor(const InventoryItem& item) const;
  size_t stocktakeCountedItems() const;
  bool undoLastInventoryChange();
  // True if the change is so old that the first Ctrl+Z only asks.
  bool asksAboutOldUndo(const InventoryCommitDetail& detail);
  // Call it with an undo, a reversal or a restore that is about to be saved. Opens the orders again whose delivery
  // it takes out of the stock, and closes those it puts back in. Returns how many it opened.
  // Returns what a message about the draft has to say about them, or nothing.
  std::string ordersFollow(const InventoryCommitDraft& draft);
  // Puts a state of the history into the stock and saves it. If that fails, nothing has changed: a half undo that
  // waits in memory would be saved together with the next edit, and then nobody knows that it was one.
  bool saveOldState(InventoryStore state, const InventoryCommitDraft& draft, std::string& aboutOrders);
  // One line of "Recent movements": when, how many, and why.
  std::string movementText(const InventoryMovement& movement) const;
  void logActivity(const std::string& kind, const std::string& message);
  void beginCsvImport();
  // True, with a message, if another import or a stocktake has to be finished first.
  bool finishBeforeImport();
  void beginCsvImportFile(const std::filesystem::path& selectedPath);
  // True when keys typed in one burst were a dropped file path and its import has started.
  // Forgets the import. False if a save has put it on disk by now, so that it can no longer be cancelled.
  bool cancelImportSession();
  void leaveCancelledImport();
  bool confirmImportDiscard();
  void requestImportDiscard();
  enum class RepeatedImport { All, OnlyTheRest, None };
  void answerRepeatedImport(RepeatedImport answer);
  // The rows without the pieces that these commits have brought. Empty if that cannot be said for sure.
  std::vector<CsvImportCandidate> rowsWithoutPieces(std::vector<CsvImportCandidate> rows,
                                                    const std::vector<const InventoryCommit*>& imports) const;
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
  std::string backorderText() const;
  // On, with its keys saved, so a question to DigiKey can be answered.
  bool digiKeyReady() const;

  // KiCad BOM workflow; analysis always runs against live stock.
  void beginBomProject(const std::string& bomText, const std::string& name,
                       const std::filesystem::path& sourcePath);
  void refreshBomAnalysis();
  static std::string bomComparisonCategory(const BomLine& line, const BomMatch& match,
                                           const std::vector<InventoryItem>& items);
  static void sortBomAnalysisForProject(BomAnalysis& analysis, const std::vector<InventoryItem>& items,
                                        const std::map<std::string, std::string>& enrichment);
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
  // Saves the project with this id, or its removal once it has left bomProjects_, together with every
  // project an earlier save could not write. While a stock change waits to be saved, the projects wait too.
  bool saveBomProject(const std::string& id);
  bool saveUnsavedBomProjects();
  void exportInventory();
  void backupData();
  bool backupDataTo(const std::filesystem::path& parent, bool confirmed);
  void restoreData();
  void stageRestore(const std::filesystem::path& selectedBackup);
  bool restoreDataFrom(const std::filesystem::path& selectedBackup);
  // The app itself retries only what needs no answer: the keyring may ask for its password.
  void retrySaveState(bool byItself = false);
  BomPickPlan bomPickPlan() const;
  // Pieces taken for one pick; defaults to the full committed amount.
  int bomPickTaken(const BomPick& pick) const;
  void adjustBomPickTaken(int delta);
  // Project page steps (AppBomSteps.cpp).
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
  std::string partFieldValue(const InventoryItem& item, const FieldOption& option) const;
  bool setPartField(InventoryItem& item, const FieldOption& option, const std::string& value, std::string& error,
                    std::string& notice) const;
  std::vector<std::string> editFieldSuggestions() const;
  std::string editFieldSlotHint() const;
  std::string partFormFooterHint() const;
  std::vector<FieldOption> fieldOptions() const;
  std::string softwareVersion() const;
  std::string activePrompt() const;

  // The live inventory: what the user sees and edits. inventorySaver_ gets it to disk.
  InventoryStore store_;
  InventorySaver inventorySaver_;
  std::vector<ActivityEntry> activities_;
  LabelPrinterService printerService_;
  std::vector<PrinterQueueInfo> printerQueues_;
  PrinterCheckResult printerCheck_;
  // Declared before server_, so they outlive the server threads that use them.
  PrinterJobs printerJobs_;
  ScanFirmwareCourier scanFirmware_;
  ScannerLink scannerLink_{printerJobs_, scanFirmware_};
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
  NewLook look_;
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
  // While a file window is open the app stands still, and keys pressed then wait. They were not meant for
  // the page that comes back, so they are dropped: discardTypedInput() for those in the terminal, and this for
  // those that the event loop has read already. Above zero while such keys can still arrive.
  std::function<void(std::function<void()>)> afterWaitingInput_;
  int droppingInput_ = 0;
  std::filesystem::path pathPromptConfirm_;  // waiting for a second Enter to create or replace it
  StockDateFilter stockDateFilter_ = StockDateFilter::All;
  StockSortOrder stockSortOrder_ = StockSortOrder::Az;
  Stocktake stocktake_;
  // The part whose count is being typed, and how many the app had when the user started. Scans go on.
  struct CountPrompt {
    std::string itemId;
    int inStock = 0;
  };
  CountPrompt countPrompt_;
  // Keyboard focus in the Sort / Filter panel: row and option.
  int stockFilterRow_ = 0;
  int stockFilterOption_ = 0;
  // Vendor identifiers are reference data, so the details block starts collapsed.
  bool stockDetailsExpanded_ = false;
  std::string message_;
  UiMessageSeverity messageSeverity_ = kLegacyMessageSeverity;
  std::string persistenceError_;
  bool discardOnExit_ = false;
  bool inventoryRecoveryRequired_ = false;
  std::string inventoryRecoveryDetail_;
  // Set while the recovery screen waits for the folder. None for any other reason to be there.
  FolderTrouble folderTrouble_ = FolderTrouble::None;
  std::chrono::steady_clock::time_point nextFolderLook_{};
  struct RecoveryQuestion {
    std::filesystem::path folder;  // for a new inventory, or the backup
    std::filesystem::path target;  // where the backup goes; empty for a new inventory
    int parts = -1;                // in the backup, or -1 if unknown
  };
  std::optional<RecoveryQuestion> recoveryQuestion_;
  bool activitySavePending_ = false;
  bool scannerCredentialSavePending_ = false;
  bool scannerConfigSavePending_ = false;
  // An R1 has been given the token in inventatoryScanConfig_, but saveScannerPairing() has not finished.
  bool scannerPairingUnsaved_ = false;
  bool scannerKeyringLocked_ = false;
  // For the bags that the scanner sends: false after the first refusal, and then without another question.
  bool keyringAnswers(const char* credential);
  void reportScanWithoutDetails();
  bool keyringRefused_ = false;  // the user said no to its password, so the app does not ask by itself again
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
  std::string oldUndoAsked_;  // the commit that the question of asksAboutOldUndo() is about
  std::chrono::steady_clock::time_point oldUndoUntil_{};
  std::string movingRackSource_;
  std::string rackFilter_;
  ImportReview import_;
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
  std::vector<DeviceSyncEventRecord> deviceEventRecords_;
  time_t deviceLastSeen_ = 0;
  std::string deviceFirmwareVersion_;
  int deviceRssi_ = 0;
  int deviceQueueDepth_ = 0;  // scans the scanner still had to send at its last contact
  std::atomic<bool> running_{true};
  std::atomic<bool> backgroundQuitRequested_{false};
  std::atomic<bool> foregroundRequested_{false};
  bool workAbandoned_ = false;
  std::chrono::steady_clock::time_point lastDeviceSyncEventPoll_{};
  // UI thread only: back-off after the oldest device event could not be committed.
  ScannerRetryState deviceSyncRetry_;
  bool dirty_ = true;  // UI thread only: something on screen changed, draw it on the next tick
  WorkingCopy workingCopy_;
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
  std::future<ImportSyncBatchResult> importSyncFuture_;
  std::future<VendorLookupBatch> vendorLookupFuture_;
  std::future<OfferRefreshResult> offerRefreshFuture_;
  // Matches computed once per redraw: nothing changes the store or filters while a frame renders.
  mutable std::optional<std::vector<InventorySearchMatch>> frameStockMatches_;
  mutable bool frameStockMatchesActive_ = false;
  // Match count of the last computation and the inputs it was computed for; lets scrolling skip a search.
  mutable std::string stockMatchCountSignature_;
  mutable size_t stockMatchCountCached_ = 0;
  mutable bool stockMatchCountValid_ = false;
  // Saved offers of one item, read when the selection changes or a check finishes. UI thread only.
  mutable std::string offerCacheItemId_;
  std::map<std::string, std::vector<VendorOffer>> mouserAnswers_;  // by the number that was asked for
  mutable std::vector<VendorOffer> offerCache_;
  mutable bool offerCacheValid_ = false;
  std::vector<VendorLookupCandidate> vendorCandidates_;
  std::vector<std::string> vendorLookupNotes_;
  std::string vendorLookupQuery_;
  size_t vendorCandidateIndex_ = 0;
  std::shared_ptr<std::atomic<bool>> importSyncCancelFlag_;
  bool importSyncRunning_ = false;
  bool importSyncCancelRequested_ = false;
  WorkspaceGeneration importSyncGeneration_ = 0;
  // The saved projects, loaded with the inventory. What the page shows of them is in projects_.
  std::vector<BomProject> bomProjects_;
  std::set<std::string> unsavedBomProjects_;  // ids whose last save failed; R saves them again
  ProjectsPage projects_;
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
  std::string rackDeleteConfirmationRackId_;
  time_t rackDeleteConfirmationUntil_ = 0;
  size_t printerSelection_ = 0;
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
  bool updateInstallerLaunched_ = false;
  std::string scanFirmwareLatestVersion_;
  bool scanFirmwareChecked_ = false;
  bool scanFirmwareCheckFailed_ = false;
  mutable std::deque<UiTarget> uiTargets_;  // deque: element addresses must stay stable
  mutable std::string hoveredTargetId_;
  // Keyboard focus by target id; set by Tab, cleared by other keys, clicks and page changes.
  std::string focusedTargetId_;
  // Pre-filled numeric prompt still holds its default; the first digit replaces it.
  bool inputReplaceOnType_ = false;
};

}  // namespace inventatory
