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
#include "app/shell/PageState.h"
#include "app/bom/ProjectsPage.h"
#include "app/common/SupplierRefresh.h"
#include "app/import/ImportReview.h"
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
#include "ui/pages/SettingRow.h"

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

enum class UiMessageSeverity { Info, Success, Warning, Error };

// DisabledUntilPaired is expected, not a failure. With KeyringLocked there may be a pairing, but the app
// cannot read it.
enum class DeviceServiceRestart { Restarted, DisabledUntilPaired, KeyringLocked, Failed };
inline constexpr const char* kScannerKeyringLocked =
    "The keyring is locked or missing. Unlock it and restart Inventatory to use the Scan R1";

inline bool parseIntegerInRange(const std::string& text, int minimum, int maximum, int& value) {
  if (text.empty()) return false;
  int parsed = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed, 10);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || parsed < minimum || parsed > maximum) {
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
  std::string lineKey;  // the line and the store that were asked. If the user has moved on, the answer is dropped
  std::string store;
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

  enum class OnboardingStep { Welcome, DataFolder, Currency, BackgroundService, ScanR1 };

  enum class UpdateWizardStep {
    Preparing,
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

  // Something that can be clicked, in the last frame that was drawn.
  struct UiTarget {
    std::string id;
    ftxui::Box bounds;
    std::function<void()> activate;
  };

  enum class InputMode {
    None,
    PathEntry,         // a typed file or folder path, when no file dialog can open
    ExitConfirmation,  // something isn't saved and the user wants to close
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
    PerSlot,        // the user's own limit for one slot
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
    std::string copiedFrom;  // the name of the part that a copy started from
    bool fromRacks = false;                 // the Racks page opened the form, so it goes back there
    std::optional<std::size_t> importRow;  // the form edits a row of an order file, not a part in stock
    std::string forHistory;  // what the History page says about it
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

  // What to ask about one row of an order. Exactly one of the three is set.
  struct ImportLookupRequest {
    std::size_t sourceRow = 0;
    std::string digiKeyNumber;
    TmeIdentifier tme;
    MouserRefreshRequest mouser;
  };

  struct ImportLookupAnswer {
    std::size_t sourceRow = 0;
    std::optional<DigiKeyProductDetails> digiKey;
    std::optional<TmeProductDetails> tme;
    std::optional<MouserProductDetails> mouser;
    bool failed = true;  // the store didn't answer, or couldn't be asked
  };

  // Shared with the worker thread, which adds each answer as it comes.
  struct ImportLookupFeed {
    std::mutex lock;
    std::vector<ImportLookupAnswer> answers;  // not taken by the main loop yet
    std::atomic<bool> cancel{false};
    std::uint64_t review = 0;
    WorkspaceGeneration workspaceGeneration = 0;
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
    std::string itemId;  // the part whose form asked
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
  bool saveState(const std::string& movementSource = "manual", const std::string& movementReference = {},
                 const std::string& commitMessage = {});
  bool saveInventoryState(const InventoryCommitDraft& draft);
  struct SlotState {
    int quantity = 0;
    std::vector<ExtraSlot> slots;
  };
  std::unordered_map<std::string, SlotState> slotStates() const;
  void noteSlotChanges(const std::unordered_map<std::string, SlotState>& before);
  void showSlotNews();
  // Saves what is not on disk yet, before the app quits, updates, or opens or restores an inventory. A change
  // that waits keeps its kind: an undo saved as an ordinary edit would be undone by the next Ctrl+Z.
  bool saveWhatWaits();
  // Before another folder opens: ends a restore into it that was cut off. False when it cannot be opened. The
  // notice is for the user, once the folder is open.
  bool finishRestoreInto(const filesystem::path& folder, string& notice);
  bool takeBackCommit(const std::string& commitId, bool everything);
  void handleInventatoryScanSetupKey(const KeyEvent& key);
  void leaveScanSetup();
  bool retryScanSetupSave(const KeyEvent& key);
  bool typeScanSetupAnswer(const KeyEvent& key);
  bool handleFindScannerKey(const KeyEvent& key);
  void openScanSetupStep(ScanSetupStep step);
  void finishScanSetupStep();
  void handleVendorSetupKey(const KeyEvent& key);
  void handleOnboardingKey(const KeyEvent& key);
  void handleUpdateKey(const KeyEvent& key);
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
  void handleExitConfirmationKey(const KeyEvent& key);

  // The pages (src/ui/pages/look): what they draw, and what their keys do.
  bool lightTheme() const;
  void quitOrAsk();
  void handlePageKey(const KeyEvent& key);
  bool handleModeKey(const KeyEvent& key);
  void handleSettingsPageKey(const KeyEvent& key, bool retry);
  bool handleSharedKey(char letter, bool retry);
  void beginSearch();
  void handleSearchKey(const KeyEvent& key);
  void searchChanged();
  void moveCursor(int delta);
  void openPage(int number);  // the user wants to
  void goToPage(int number);
  // True, with a message, while the user walks past the racks.
  bool pagesAreBusy();
  void updatePages();
  struct PageAction {
    std::string group;
    std::string label;
    std::string key;
    std::function<void()> run;
  };
  std::vector<PageAction> pageActions() const;
  std::function<void()> pressing(const char* key) const;
  void addPartActions(std::vector<PageAction>& actions, const InventoryItem& item) const;
  void addRackActions(std::vector<PageAction>& actions) const;
  void addProjectActions(std::vector<PageAction>& actions) const;
  void addCountActions(std::vector<PageAction>& actions) const;
  void addRareActions(std::vector<PageAction>& actions) const;
  // Closes the list or prompt that is open, and presses this key on the page.
  void pressKey(const std::string& key);
  void drawActions(look::PageCanvas& page, look::FrameText& about) const;
  void handleActionKey(const KeyEvent& key);
  look::FrameText frameText(int number) const;
  std::pair<std::string, look::Ink> noticeWords() const;
  std::string backgroundWork() const;
  void sayDone(const std::string& words, bool canUndo = true);
  void undoLast();
  void showResult();
  bool handleLine(const KeyEvent& key, std::string& typed);

  // Changes with everything that the pages show about the parts.
  std::string contentStamp() const;
  // Why the count changed, in a few words.
  std::string movementWords(const InventoryMovement& movement) const;
  const PageState::Found& searchResult() const;
  PageState::Found findParts(const std::string& typed) const;
  std::vector<std::size_t> partOrder() const;
  const InventoryItem* chosenPart() const;
  look::PartRow rowOf(std::size_t itemIndex) const;
  look::PartFacts factsOf(const std::string& itemId, const std::string& nameThen) const;
  std::string projectsUsing(const InventoryItem& item) const;
  void drawParts(look::PageCanvas& page, look::FrameText& about) const;
  std::vector<look::KeyHint> partsKeys(const InventoryItem* chosen) const;
  struct PartRowKind {
    bool chosen = false;
    bool open = false;
    bool faint = false;     // only close to what was searched
    bool roomy = false;     // with a second line for the maker
    bool repeated = false;  // the row above has the same value
  };
  PartRowKind partRowKind(std::size_t index, const InventoryItem* chosen) const;
  void addPartRow(look::PageCanvas& page, look::Flow& flow, std::size_t index, const PartRowKind& kind,
                  int headingAbove) const;
  void addAllParts(look::PageCanvas& page, look::Flow& flow, const InventoryItem* chosen) const;
  void addFoundParts(look::PageCanvas& page, look::Flow& flow, const InventoryItem* chosen) const;
  void drawOpenPart(look::PageCanvas& page, int y, const InventoryItem& item) const;
  void drawPartTabs(look::PageCanvas& page, int y) const;
  void drawPartSpecs(look::PageCanvas& page, int y, int linksAt, const InventoryItem& item) const;
  void drawPartOffers(look::PageCanvas& page, int y, const InventoryItem& item, const std::string& partNumber) const;
  void drawPartHistory(look::PageCanvas& page, int y, const InventoryItem& item) const;
  void drawPartNotes(look::PageCanvas& page, int y, const InventoryItem& item) const;
  void drawPartPlace(look::PageCanvas& page, int y, const InventoryItem& item) const;
  // The rack a part is in with every slot that is taken, or nothing when the part has no slot.
  std::optional<look::StoreFace> rackOf(const InventoryItem& item) const;
  int openPartRows(bool small) const;
  void drawAmount(look::PageCanvas& page, int x, int y, bool buttonRight) const;
  void handlePartsKey(const KeyEvent& key);
  bool handlePartKey(const KeyEvent& key);
  void selectPart(const std::string& itemId, bool opened);
  void beginAmount(PageState::Amount kind);
  int amountResult(bool& valid) const;
  void handleAmountKey(const KeyEvent& key);
  void handleReceiveKey(const KeyEvent& key);
  bool saveCountOf(const std::string& itemId, int count, const std::string& said, const std::string& forHistory);
  void beginAdd();
  const InventoryItem* partToAddTo() const;
  void drawAdd(look::PageCanvas& page, look::FrameText& about) const;
  // The form for a part, in PartFormPage.cpp. It edits workingCopy_, and menuOptions_ are its fields.
  void beginPartForm();
  void beginNewPartNamed(const std::string& typed);
  void fillFormFromName();
  const InventoryItem* partLike(const InventoryItem& item) const;
  std::string piecesAndPlace(const InventoryItem& item) const;
  void readForm();
  std::vector<FieldOption> formOptions() const;
  PageState::Form::Field formField(std::size_t option) const;
  bool asksForSlots(const std::string& place) const;
  bool formOpen() const { return ui_.mode == PageState::Mode::Form; }
  bool formChanged() const;
  int formChanges() const;
  InventoryItem formItem() const;
  std::vector<std::string> formSuggestions() const;
  bool leaveField();
  void enterField(size_t index);
  void moveField(int delta);
  bool makeStorage();
  void saveForm();
  void closeForm();
  void handleFormKey(const KeyEvent& key);
  void drawForm(look::PageCanvas& page, look::FrameText& about) const;
  std::vector<look::KeyHint> formKeys() const;
  void drawFormField(look::PageCanvas& page, int y, std::size_t index, const InventoryItem& item) const;
  void clickField(std::size_t index);
  struct FieldHint {
    std::string words;
    look::Ink ink = look::Ink::Muted;
  };
  FieldHint fieldHint(const PageState::Form::Field& field, bool here, const InventoryItem& item) const;
  void drawFormSide(look::PageCanvas& page, int top, int bottom, const InventoryItem& item) const;
  void drawStoreAnswers(look::PageCanvas& page, look::FrameText& about) const;
  // Counting, in CountPage.cpp: a rack on the Racks page, or the parts outside racks on the Parts page.
  bool isInSlot(const InventoryItem& item) const;
  std::vector<size_t> countList() const;
  const InventoryItem* countedPart() const;
  void beginCount(bool inRacks);
  void leaveCount();
  void reviewCounts();
  void replaceCount(const std::string& itemId, int count);
  bool nextCount();
  void keepCount();
  void saveCounts();
  void handleCountKey(const KeyEvent& key);
  void drawCount(look::PageCanvas& page, look::FrameText& about) const;
  void drawCountRack(look::PageCanvas& page, look::FrameText& about) const;
  void drawCountList(look::PageCanvas& page, look::FrameText& about) const;
  std::size_t markCounted(look::StoreFace& store, const std::string& rackId) const;
  void drawCountLine(look::PageCanvas& page, int x, int y, const InventoryItem& item) const;
  void drawCountReview(look::PageCanvas& page, look::FrameText& about) const;
  // Racks and organizers, and deleting, in StoragePage.cpp.
  std::string nextRackCode() const;
  std::vector<std::string> kindsLike(const std::string& typed) const;
  void beginStorage(const InventatoryRack* existing);
  std::vector<int> storageFields() const;
  std::string storageProblem(int field) const;
  void saveStorage();
  void handleStorageKey(const KeyEvent& key);
  void drawStorage(look::PageCanvas& page, look::FrameText& about) const;
  std::optional<std::pair<int, int>> storageSize() const;
  std::string storageName() const;
  std::vector<look::KeyHint> storageKeys() const;
  void drawStoragePicture(look::PageCanvas& page, int formAt) const;
  void drawStorageFields(look::PageCanvas& page, int y) const;
  void drawStorageKind(look::PageCanvas& page, int x, int y) const;
  void drawStorageLabel(look::PageCanvas& page, int x, int y, int field, const std::string& words) const;
  void drawStorageHint(look::PageCanvas& page, int x, int y, int field, const std::string& words) const;
  void drawStorageButtons(look::PageCanvas& page, int y) const;
  void askDelete(const std::string& id);
  // Shows what taking back this change would do. A change of only one part is taken back at once.
  void askTakeBack(const std::string& commitId, const std::string& what, bool everything = false);
  void beginCheckpoint();
  void handleCheckpointKey(const KeyEvent& key);
  const InventoryCommit* checkpointOf(const PageState::Story& story) const;
  void handleTakeBackKey(const KeyEvent& key);
  void drawTakeBack(look::PageCanvas& page, look::FrameText& about) const;
  void askRackDelete();
  void handleDeleteKey(const KeyEvent& key);
  // Getting the parts for a project, in BuyingPages.cpp.
  bool buyingPage() const;
  // A store counts as switched on before it has a key, so ask for both.
  bool storeConnected(const std::string& provider) const;
  bool anyStoreConnected() const;
  void askBuying(PageState::Buying::Asking question);
  void beginOwnPart(const std::string& lineKey);
  std::vector<std::size_t> ownParts() const;
  std::size_t ownPartAt(const std::vector<std::size_t>& parts) const;
  void useOwnPart();
  std::optional<std::size_t> arrivingRow() const;
  void refreshWaitingOrders();
  void receiveOrder();
  void sayReceived(const std::string& what, const std::string& where);
  void dropChoice();
  void dropOrder(const std::string& lineKey);
  void handleBuyingAnswer(const KeyEvent& key);
  void handleBuyingKey(const KeyEvent& key);
  void handleLinesKey(const KeyEvent& key);
  void drawBuying(look::PageCanvas& page, look::FrameText& about) const;
  void drawChoose(look::PageCanvas& page, look::FrameText& about) const;
  std::vector<look::KeyHint> chooseKeys(const std::string& store, bool keeps) const;
  void drawNoAnswers(look::PageCanvas& page, const std::string& store, const std::string& kept) const;
  void drawClosedAnswer(look::PageCanvas& page, int y, std::size_t index) const;
  void drawOpenAnswer(look::PageCanvas& page, int y, int height, const BomPickerEntry& entry) const;
  void drawWaysOut(look::PageCanvas& page, int y, std::vector<look::Button> first) const;
  void drawOwnPart(look::PageCanvas& page, look::FrameText& about) const;
  void drawOrder(look::PageCanvas& page, look::FrameText& about) const;
  int drawYesNo(look::PageCanvas& page, int top, const std::string& question, const std::string& more,
                const std::string& yes) const;
  void drawReceive(look::PageCanvas& page, look::FrameText& about) const;
  void drawLines(look::PageCanvas& page, look::FrameText& about) const;
  // The settings, in SettingsPage.cpp, and the list of them in SettingsList.cpp.
  bool changeSetting(const std::function<void(AppSettings&)>& change, const std::string& said);
  void dropSettingDraft();
  std::vector<SettingRow> settingRows() const;
  struct StoreSetting;
  void addHeldScans(std::vector<SettingRow>& rows) const;
  void addFailedScans(std::vector<SettingRow>& rows) const;
  std::string scanWords(const DeviceSyncEventRecord& record) const;
  void addLookSettings(std::vector<SettingRow>& rows) const;
  void addStoreSettings(std::vector<SettingRow>& rows) const;
  void addStore(std::vector<SettingRow>& rows, const StoreSetting& store) const;
  void addPriceSettings(std::vector<SettingRow>& rows) const;
  void addStoreRefresh(std::vector<SettingRow>& rows) const;
  void addScannerSettings(std::vector<SettingRow>& rows) const;
  void addPrinterSettings(std::vector<SettingRow>& rows) const;
  void addQuickLabelSettings(std::vector<SettingRow>& rows) const;
  void addDataSettings(std::vector<SettingRow>& rows) const;
  void addVersionSettings(std::vector<SettingRow>& rows) const;
  void addToggle(std::vector<SettingRow>& rows, const char* group, const char* id, const std::string& name,
                 bool AppSettings::* member) const;
  std::string saveQuickLabel(std::size_t index, const std::string& typed);
  std::optional<SettingQuestion> settingQuestion() const;
  // The first call puts the question on the page and returns false. After a yes the action runs again and gets true.
  bool saidYes(const std::string& question);
  void answerYes(const std::function<void()>& action);
  void openSettingRow(const std::string& id);
  void moveSetting(int by);
  void handleSettingsKey(const KeyEvent& key);
  void answerSettingQuestion(const SettingQuestion& question, const KeyEvent& key);
  void typeSettingSearch(const KeyEvent& key);
  void editSetting(const SettingRow& setting, const KeyEvent& key);
  bool handleOpenSettingKey(const SettingRow& setting, std::size_t row, const KeyEvent& key);
  void enterSetting(const SettingRow& setting);
  void clickSetting(const std::string& id, bool chosen);
  std::vector<look::KeyHint> settingKeys(const SettingRow& chosen, bool open) const;
  void drawSettingLine(look::PageCanvas& page, int y, const SettingRow& setting, bool first, bool here) const;
  void drawSettingButtons(look::PageCanvas& page, int y, const SettingRow& setting) const;
  void drawOpenSetting(look::PageCanvas& page, int y, const SettingRow& setting, bool first) const;
  void drawSettings(look::PageCanvas& page, look::FrameText& about) const;
  // One question at a time, in GuidePage.cpp.
  struct GuidePage {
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
  std::optional<GuidePage> guidePage() const;
  GuidePage firstStartGuide() const;
  GuidePage scannerGuide() const;
  GuidePage storeGuide() const;
  GuidePage updateGuide() const;
  GuidePage recoveryGuide() const;
  void drawGuide(look::PageCanvas& page, look::FrameText& about, const GuidePage& guide) const;
  // An order file, in ImportPage.cpp.
  const std::vector<std::string>& placesForArrivals() const;
  void sortImport();
  void startImportReview(const CsvImportResult& result, const std::filesystem::path& path);
  void beginColumns(const std::string& text, const std::filesystem::path& path);
  void handleColumnsKey(const KeyEvent& key);
  void drawColumns(look::PageCanvas& page, look::FrameText& about) const;
  void addImport();
  void endImport();
  void countBackorder(bool in);
  void handleImportKey(const KeyEvent& key);
  void drawImport(look::PageCanvas& page, look::FrameText& about) const;
  void drawUnsavedImport(look::PageCanvas& page, look::FrameText& about) const;
  void drawRepeatedImport(look::PageCanvas& page, look::FrameText& about) const;
  void drawImportRows(look::PageCanvas& page, look::FrameText& about) const;
  std::string importRowNote(const CsvImportCandidate& row) const;
  void drawImportRow(look::PageCanvas& page, int y, int height, std::size_t index, const std::string& place,
                     const std::string& note) const;
  void drawImportFoot(look::PageCanvas& page) const;
  void drawArrivals(look::PageCanvas& page, look::FrameText& about) const;
  std::string putImportRow(InventoryStore& store, const CsvImportCandidate& row, bool& merged) const;
  void handleAddKey(const KeyEvent& key);

  std::vector<look::StoreFace> storeFaces(bool withHits) const;
  void drawRacks(look::PageCanvas& page, look::FrameText& about) const;
  std::vector<look::KeyHint> racksKeys(bool otherRacks) const;
  std::string wrongKindOfRack(const InventatoryRack& target, const InventoryItem& moving,
                              const InventoryItem* other) const;
  void drawMoveHere(look::PageCanvas& page, int y, const InventoryItem& moving) const;
  void drawChosenSlot(look::PageCanvas& page, int y) const;
  bool leaveSlotQuestion();
  void clickRackSlot(const look::SlotAt& slot, const look::SlotAt& chosen);
  void handleRacksKey(const KeyEvent& key);
  void showPlace(const InventoryItem& item);
  void jumpToFirstHit();
  void beginMove(bool fromParts);
  // Moving it to a place that is typed: a drawer, a new organizer, or none.
  void beginPlaceForm(const std::string& itemId);
  void finishMove();
  void leaveMove();

  std::vector<std::string> openLines() const;
  std::size_t candidateAt(const BomMatch& match) const;
  void keepProjectCursor();
  const PageState::ProjectFacts& projectFacts(const BomProject& project) const;
  std::vector<std::size_t> projectOrder() const;
  const BomProject* chosenProject() const;  // the opened one of the list
  void askProjectDelete(const std::string& id);
  void drawProjects(look::PageCanvas& page, look::FrameText& about) const;
  void drawProject(look::PageCanvas& page, look::FrameText& about) const;
  int drawProjectSteps(look::PageCanvas& page) const;
  void addUnclearRows(look::PageCanvas& page, look::Flow& flow) const;
  void addOpenLines(look::PageCanvas& page, look::Flow& flow, const std::vector<std::string>& keys,
                    std::size_t chosen) const;
  void drawClosedLine(look::PageCanvas& page, int y, const BomMatch& match, const std::string& key, bool confirm) const;
  void drawLineToChoose(look::PageCanvas& page, int y, int height, const BomMatch& match) const;
  std::vector<std::string> whyToConfirm(const BomMatch& match) const;
  void drawLineToConfirm(look::PageCanvas& page, int y, int height, const BomMatch& match) const;
  void drawCollect(look::PageCanvas& page, look::FrameText& about) const;
  void drawLooseStop(look::PageCanvas& page, const BomPickStop& stop, bool last) const;
  void drawRackStop(look::PageCanvas& page, const BomPickPlan& plan, std::size_t index) const;
  void drawSlotToCollect(look::PageCanvas& page, const BomPickStop& stop, const look::SlotAt& slot, int take) const;
  void drawCollected(look::PageCanvas& page, look::FrameText& about) const;
  void handleProjectsKey(const KeyEvent& key);
  void handleProjectKey(const KeyEvent& key);
  void handleCollectKey(const KeyEvent& key);
  void answerLine(bool useIt);
  void beginCollect();
  std::pair<int, int> slotOfStop(std::size_t stop) const;

  const std::vector<PageState::Story>& partStories() const;
  std::string wordsOfCommit(const std::string& commitId) const;
  void drawHistory(look::PageCanvas& page, look::FrameText& about) const;
  std::vector<look::KeyHint> historyKeys(const PageState::Story* opened) const;
  void drawStoryLine(look::PageCanvas& page, int y, const PageState::Story& story, bool chosen) const;
  void drawClosedStory(look::PageCanvas& page, int y, const PageState::Story& story, std::size_t index,
                       bool chosen) const;
  void addOpenStory(look::PageCanvas& page, look::Flow& flow, const PageState::Story& story, int headingAbove) const;
  void drawStoryStep(look::PageCanvas& page, int y, const PageState::Story& story, std::size_t step, bool chosen) const;
  void handleHistoryKey(const KeyEvent& key);
  std::string keyOfStory(const PageState::Story& story) const;
  std::size_t storyAt() const;
  void chooseStory(std::size_t index);
  std::size_t stepAt(const PageState::Story& story) const;
  void chooseStep(const PageState::Story& story, std::size_t step);
  void goBackToStep();
  void takeBackShownCommit(const std::string& commitId, bool everything = false);
  const PageState::WholeChange& wholeChange(const InventoryMovement& movement) const;
  void addWholeChange(std::vector<PageAction>& actions) const;

  void setMessage(std::string text, int seconds = 3);
  void setMessage(std::string text, int seconds, UiMessageSeverity severity);
  bool messageVisible() const;
  void clearMessageIfExpired();
  void requestUserExit();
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
  // The user has just given the part this number. Drops what a store has sent for the old one.
  template <typename Run>
  bool dropOldAnswer(Run& run, const std::string& itemId, const std::string& number);
  static const std::string& askedNumber(const std::string& lookup) { return lookup; }
  static const std::string& askedNumber(std::string&& lookup) = delete;
  static const std::string& askedNumber(const TmeIdentifier& lookup) { return lookup.value; }
  static const std::string& askedNumber(const MouserRefreshRequest& lookup) { return lookup.partNumber; }
  void writeDigiKeyAnswers();
  void writeTmeAnswers();
  void writeMouserAnswers();
  void writeStoreAnswers();  // what all stores have sent so far, before the app closes or opens another folder
  template <typename Run>
  void saveStoreAnswers(Run& run, const std::string& source, const std::string& supplier);
  void finishSupplierRefresh(const std::string& summary);
  void stockHasChanged();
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
  bool writeUpdateMarker(const std::string& state, const std::string& version, const std::string& error = {});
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
  // Shows a finished credential test, unless the workspace or the key changed while it ran.
  void finishSupplierTest(VendorSetupVendor store, const std::string& supplier);
  std::future<SupplierTestResult>& storeTest(VendorSetupVendor store);
  void testSavedKey(VendorSetupVendor store);
  void beginTmeRefresh();
  // False when the lookup could not be queued (no TME credentials, or no workspace).
  bool enqueueTmeScanLookup(const std::string& itemId, const std::string& symbol);
  void processTmeRefresh();
  // False when the lookup could not be queued (no Mouser key, or no workspace).
  bool enqueueMouserScanLookup(const std::string& itemId, const std::string& partNumber,
                               const std::string& manufacturer);
  void beginMouserRefresh();
  void processMouserRefresh();
  // Asks every configured store that the part has a number for, on a worker, then saves the answers on the UI
  // thread. The opened part reads them through the cache.
  void beginOfferRefresh(const InventoryItem& item);
  // Saves the prices an enrichment lookup already returned, under the number the item is priced by.
  // Keeps a store's answer: on disk, and Mouser's prices only here, until the app closes.
  bool keepOffers(const std::string& provider, const std::string& number, const std::vector<VendorOffer>& offers,
                  std::string* error = nullptr);
  std::vector<VendorOffer> knownOffers(const std::string& provider, const std::string& number) const;
  void saveItemOffers(const InventoryItem& item, const std::string& provider, const std::vector<VendorOffer>& offers);
  // The offers saved for a BOM line: its chosen stock part's, and its supplier suggestion's.
  std::vector<VendorOffer> offersForBomLine(const BomLine& line, const BomMatch& match) const;
  std::optional<PurchaseChoice> bestOfferForBomLine(const BomLine& line, const BomMatch& match,
                                                    std::uint64_t toBuy) const;
  // Picking a DigiKey part for the selected BOM line by hand. The pick is kept for the line and reused
  // by every project with the same line.
  void startBomPartPickerSearch(const BomLine& line, const std::string& typed);
  void searchBomPartPicker(const std::string& words);
  void openBomPartPage();
  void processBomPartPicker();
  void moveBomPickerSelection(int delta);
  void useBomPickerSelection();
  void closeBomPartPicker();
  void processOfferRefresh();
  const std::vector<VendorOffer>& itemOffers(const InventoryItem& item) const;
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
  void refreshPrinterState();
  void publishConfiguredPrinter();
  bool enqueuePrinterJob(PrinterJobKind kind, const std::string& printerName);
  bool enqueuePrinterProbe(const std::string& printerName);
  std::optional<PrinterJob> beginPrinterJob(PrinterJobKind kind);
  bool queuePrinterJob(PrinterJob job);
  bool keepsWarning(const PrinterJob& job) const;
  void refreshInventoryMovements();
  // afterOwnSave: skip re-validating history; only the newest commit is checked.
  void refreshInventoryCommits(bool afterOwnSave = false);
  void openPrinterSetup();
  bool printWireLabel(const std::string& text);
  bool printLabelForItem(const InventoryItem& item, const std::string& successPrefix, bool openSetupOnMissingPrinter,
                         bool byItself = false, std::size_t slot = 0);
  // The same by itself, for a part that gets its first labels.
  void queueSlotLabels(const InventoryItem& item);
  // One label for each slot the part has.
  void printAllLabels(const InventoryItem& item, bool openSetupOnMissingPrinter);
  // Labels for new parts print after the supplier lookup settles, so they carry merged details.
  void queueScanAutoPrint(const std::string& itemId);
  void finishScanAutoPrint(const std::string& itemId, bool detailsFound);
  void openInventatoryScanSetup();
  void openVendorSetup(VendorSetupVendor vendor);
  void beginAllVendorRefresh();
  bool commitVendorCredentialField(VendorSetupVendor vendor, int local);
  void clearStagedVendorCredentials();
  void requestVendorKeyReveal(VendorSetupVendor vendor);
  void hideVendorKeys();
  void advanceOnboarding();
  void finishOnboarding();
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
  std::string waitingCountsText() const;
  void retryFailedDeviceEvents();
  void discardFailedDeviceEvents();
  // One held scan, or all of them when eventId is empty.
  void applyHeldScans(const std::string& eventId);
  void dropHeldScans(const std::string& eventId);
  void changePage(Page page);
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
  void offerBackup(const std::filesystem::path& backup);
  // The damaged folder is left alone, in case something can still be saved from it.
  bool restoreIntoNewFolder(const std::filesystem::path& backup, const std::filesystem::path& folder);
  // What the user hears when another inventory is open.
  std::string openedText(bool wasNew) const;
  std::string restoredText(std::size_t parts, bool pairAgain) const;
  // The setting, by its id on the page, is open right away.
  void openSettings(const std::string& setting = {});
  bool saveSettingsDraft();
  class SystemChanges;
  enum class BackgroundChange { Done, NotStarted, NotStartedNotSaved };
  bool canOpenFolderOfDraft(bool labelsChanged);
  std::string saveKeysAndStart(SystemChanges& changes, bool backgroundChanged);
  bool openFolderOfDraft(bool labelsChanged);
  void useSavedSettings();
  BackgroundChange applyBackgroundSetting();
  bool usePrinterSetting(const std::string& printerBefore);
  void stageInventatoryFolder(std::function<void()> staged = {});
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
  void deletePart(const std::string& itemId);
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
  void selectRackById(const std::string& id);
  bool addPrintedRack(const std::string& type);
  bool addOrganizer(const std::string& name, int across, int down, const std::string& type,
                    const std::array<int, 3>& slotSize);
  void deleteRack(const std::string& id);
  bool printSelectedRackLabel();
  bool printRackLabel(const InventatoryRack& rack, bool byItself = false);
  void beginNewPart();
  void beginEditPart(const InventoryItem& item);
  void beginCopyOfPart(const InventoryItem& source);
  void beginNewPartInRack();
  void beginEditImportCandidate();
  void saveWorkingCopy();
  void saveImportRow(CsvImportCandidate& row);
  void leavePartFormPage(const InventoryItem* shown);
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
  void logActivity(const std::string& kind, const std::string& message);
  void beginCsvImport();
  // True, with a message, if another import or a stocktake has to be finished first.
  bool finishBeforeImport();
  void beginCsvImportFile(const std::filesystem::path& selectedPath);
  // True when keys typed in one burst were a dropped file path and its import has started.
  // Forgets the import. False if a save has put it on disk by now, so that it can no longer be cancelled.
  bool cancelImportSession();
  void leaveCancelledImport();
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
  void queueImportLabels();
  void printNewRackLabels();
  void finishCsvImport();
  std::optional<ImportLookupRequest> lookupFor(const CsvImportCandidate& row) const;
  void beginImportLookup();
  static void askStores(const std::vector<ImportLookupRequest>& requests, ImportLookupFeed& feed);
  void processImportLookup();
  void takeImportLookup();
  void finishImportLookup();
  void askAboutRowAgain(CsvImportCandidate& row);
  void stopImportLookup();
  void beginVendorLookup();
  std::string storeQuery() const;
  // Shows the answers that are here already, else asks the stores.
  void openStoreAnswers();
  void processVendorLookup();
  void chooseVendorCandidate(size_t index);
  CsvImportCandidate* currentImportCandidate();
  const CsvImportCandidate* currentImportCandidate() const;
  std::string importCompletionMessage() const;
  // On, with its keys saved, so a question to DigiKey can be answered.
  bool digiKeyReady() const;

  // KiCad BOM workflow; analysis always runs against live stock.
  void beginBomProject(const std::string& bomText, const std::string& name, const std::filesystem::path& sourcePath);
  void refreshBomAnalysis();
  static std::string bomComparisonCategory(const BomLine& line, const BomMatch& match,
                                           const std::vector<InventoryItem>& items);
  static void sortBomAnalysisForProject(BomAnalysis& analysis, const std::vector<InventoryItem>& items,
                                        const std::map<std::string, std::string>& enrichment);
  void adjustBomBoards(int delta);
  void deleteBomProject(const std::string& id);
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
  bool backupDataTo(const std::filesystem::path& parent);
  void restoreData();
  void stageRestore(const std::filesystem::path& selectedBackup);
  bool restoreDataFrom(const std::filesystem::path& selectedBackup);
  // The app itself retries only what needs no answer: the keyring may ask for its password.
  void retrySaveState(bool byItself = false);
  void loadChangedInventory();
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
  // The first step with work left; the overview when none has.
  void moveBomViewSelection(int delta);
  size_t bomMatchIndex(const std::string& lineKey) const;  // npos when the line is gone
  void showBomStepLine();
  void advanceBomStep(bool done);
  void useBomConfirmCandidate();
  void refuseBomCandidate();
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
  // Nothing if it could not be saved, or where the parts go.
  std::optional<std::string> receiveBomOrder(const std::string& lineKey, int pieces);
  std::optional<std::string> receiveAllBomOrders();
  std::string whereToPut(const std::vector<std::string>& itemIds) const;
  // Adds a received order to `store` and confirms the stock part for the line in `overrides`. Returns the
  // part's place ("Rack 2  B4", a location, or empty), and its id in `itemId`.
  std::string applyBomReceipt(InventoryStore& store, std::map<std::string, std::string>& overrides,
                              const BomPurchase& purchase, int quantity, std::string* itemId) const;
  BomProject* activeBomProject();
  const BomProject* activeBomProject() const;

  void openCurrentUrl(const std::string& url, const std::string& label);
  // The website answers these short addresses for every released app, so a topic is never renamed.
  void openHelp(const std::string& topic);
  std::string currentFieldValue(const FieldOption& option) const;
  std::string partFieldValue(const InventoryItem& item, const FieldOption& option) const;
  bool setPartField(InventoryItem& item, const FieldOption& option, const std::string& value, std::string& error,
                    std::string& notice) const;
  std::vector<FieldOption> fieldOptions() const;
  std::string softwareVersion() const;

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
  PageState ui_;
  OnboardingStep onboardingStep_ = OnboardingStep::Welcome;
  bool returnToOnboardingAfterScan_ = false;
  InputMode inputMode_ = InputMode::None;
  std::string inputBuffer_;
  PathPrompt pathPrompt_;
  // While a file window is open the app stands still, and keys pressed then wait. They were not meant for
  // the page that comes back, so they are dropped: discardTypedInput() for those in the terminal, and this for
  // those that the event loop has read already. Above zero while such keys can still arrive.
  std::function<void(std::function<void()>)> afterWaitingInput_;
  int droppingInput_ = 0;
  std::filesystem::path pathPromptConfirm_;  // waiting for a second Enter to create or replace it
  std::string message_;
  UiMessageSeverity messageSeverity_ = UiMessageSeverity::Info;
  std::string persistenceError_;
  std::string slotNews_;  // waits for showSlotNews()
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
  // Call it after a key was read, because the user may have unlocked the keyring for that.
  void lookAtKeyringAgain(const std::string& key, const char* credential);
  void reportScanWithoutDetails();
  bool keyringRefused_ = false;  // the user said no to its password, so the app does not ask by itself again
  bool appSettingsSavePending_ = false;
  bool activityPersistenceBlocked_ = false;
  time_t messageUntil_ = 0;
  size_t rackSelection_ = 0;
  int rackRow_ = 0;
  int rackColumn_ = 0;
  // The last slot used in each rack or organizer, by id, so switching back returns there.
  std::unordered_map<std::string, std::pair<int, int>> rackCursorMemory_;
  std::string oldUndoAsked_;  // the commit that the question of asksAboutOldUndo() is about
  std::chrono::steady_clock::time_point oldUndoUntil_{};
  ImportReview import_;
  std::vector<InventoryMovement> inventoryMovements_;
  std::vector<InventoryCommit> inventoryCommits_;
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
  std::future<void> importLookupFuture_;
  std::shared_ptr<ImportLookupFeed> importLookupFeed_;
  std::uint64_t importReviews_ = 0;  // how many orders were opened
  std::future<VendorLookupBatch> vendorLookupFuture_;
  std::future<OfferRefreshResult> offerRefreshFuture_;
  // Saved offers of the opened part, read when another one is opened or a check finishes. UI thread only.
  mutable std::string offerCacheItemId_;
  std::map<std::string, std::vector<VendorOffer>> mouserAnswers_;  // by the number that was asked for
  mutable std::vector<VendorOffer> offerCache_;
  mutable bool offerCacheValid_ = false;
  std::vector<VendorLookupCandidate> vendorCandidates_;
  std::vector<std::string> vendorLookupNotes_;
  std::string vendorLookupQuery_;
  size_t vendorCandidateIndex_ = 0;
  // The saved projects, loaded with the inventory. What the page shows of them is in projects_.
  std::vector<BomProject> bomProjects_;
  std::set<std::string> unsavedBomProjects_;  // ids whose last save failed; R saves them again
  ProjectsPage projects_;
  std::future<BomPartPickerSearch> bomPickerFuture_;
  std::deque<std::pair<std::string, std::string>> scanDigiKeyEnrichmentQueue_;
  std::future<ScanDigiKeyEnrichmentResult> scanDigiKeyEnrichmentFuture_;
  // UI thread only: scans whose automatic label waits for their supplier lookup.
  std::vector<std::string> scanAutoPrintPending_;
  // Labels that wait for the printer: bags can be scanned, and an order added, faster than it prints.
  struct WaitingLabel {
    std::string partId;
    std::size_t slot = 0;  // which of the part's slots the label names, 0 being the first
    bool byItself = true;  // dropped when labels no longer print by themselves
  };
  std::vector<WaitingLabel> waitingLabels_;
  std::vector<std::pair<std::string, bool>> waitingRackLabels_;  // rack id, and whether it prints by itself
  // Inventory-wide supplier refreshes. A DigiKey refresh never changes stock counts; it counts each
  // failed lookup as an error.
  SupplierRefresh<DigiKeyApiClient, std::string, DigiKeyRefreshResult> digiKeyRefresh_;
  SupplierRefresh<TmeApiClient, TmeIdentifier, TmeRefreshResult> tmeRefresh_;
  SupplierRefresh<MouserApiClient, MouserRefreshRequest, MouserRefreshResult> mouserRefresh_;
  std::vector<FieldOption> menuOptions_;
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
  std::optional<VendorSetupVendor> revealedVendor_;
  std::vector<std::pair<std::string, std::string>> revealedVendorValues_;
  std::string wireLabelText_;
  std::filesystem::path settingsPath_;
  AppSettings settings_;
  AppSettings settingsDraft_;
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
  std::string question_;
  bool answeredYes_ = false;
  std::filesystem::path pendingRestoreBackupPath_;
  std::filesystem::path pendingLargeBackupParent_;
  uintmax_t pendingLargeBackupBytes_ = 0;
  std::future<UpdateCheckResult> updateCheckFuture_;
  std::future<UpdateCheckResult> scanFirmwareFuture_;
  std::future<ScanFirmwareDownloadResult> scanFirmwareDownloadFuture_;
  std::shared_ptr<ScanFirmwareDownloadProgress> scanFirmwareDownloadProgress_;
  std::string scanFirmwareDownloadVersion_;  // The release being downloaded, for the bottom row.
  std::string scanFirmwareSeenState_;        // The last scanner state that was announced in a message.
  std::future<SupplierTestResult> digiKeyTestFuture_;
  std::future<SupplierTestResult> tmeTestFuture_;
  std::future<SupplierTestResult> mouserTestFuture_;
  std::set<VendorSetupVendor> testAgain_;  // The key was replaced while the store looked at the old one.
  std::shared_ptr<const WorkspaceContext> workspaceContext_;
  bool updateCheckFailed_ = false;
  // The daily check stays quiet without internet. Somebody who asked for it gets an answer.
  bool updateCheckAsked_ = false;
  UpdateWizardStep updateStep_ = UpdateWizardStep::Preparing;
  std::future<UpdateOperationResult> updateOperationFuture_;
  std::shared_ptr<UpdateDownloadState> updateDownloadState_;
  std::optional<UpdatePackage> updatePackage_;
  std::string updateError_;
  std::string updateCompletionVersion_;
  std::string updateCompletionNotes_;
  std::size_t updateNotesScroll_ = 0;
  mutable std::size_t updateNotesEnd_ = 0;  // how far they scroll in this window, known after drawing
  std::filesystem::path updateMarkerPath_;
  std::filesystem::path updateNotesPath_;
  bool updateCompletionPending_ = false;
  bool updateInstallerLaunched_ = false;
  std::string scanFirmwareLatestVersion_;
  mutable std::vector<UiTarget> uiTargets_;
  mutable std::string hoveredTargetId_;
};

}  // namespace inventatory
