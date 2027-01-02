// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Where the user is in the app: the page, what is open on it and what is typed so far.

#pragma once

#include "app/inventory/Stocktake.h"
#include "core/bom/BomProjectProgress.h"
#include "core/inventory/Inventory.h"
#include "import/stock/StockCsvImport.h"
#include "ui/look/PartFacts.h"
#include "ui/look/TextEdit.h"

#include <cstddef>
#include <ctime>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace inventatory {

struct PageState {
  enum class Mode {
    Browse,
    Typing,   // the cursor is in the line on top
    Amount,   // a number of pieces is being typed, in the opened part or below the rack
    Moving,   // choosing a slot for movingId
    Actions,  // the list behind Space
    Adding,
    Form,
    Counting,
    Storage,   // adding a rack or an organizer, or changing its name
    Deleting,  // asking about `deleting`: a rack on the Racks page, else a part
    Buying,    // text or an answer on one of the pages where a project gets its parts
    TakingBack,  // asking about a change of many parts, with the list of what that would do
    Naming,      // the name of a new checkpoint is being typed
    Receiving,   // asking whether the pieces on the way of `amountFor` have arrived
  };
  enum class Amount { Take, Count };

  // The parts that a search found. Indices are into the inventory's items.
  struct Found {
    std::vector<look::PartFacts> facts;  // of every item
    std::vector<std::size_t> parts;
    std::vector<std::size_t> closeTo;
    std::string value;  // "330 nF", when the search is for a value
  };

  // Changes of one part that follow each other on one day, or one change that is not about a count.
  struct Story {
    std::vector<std::size_t> steps;  // into movements, the newest first
    std::string commitId;            // set when it is not about a count
    std::time_t when = 0;
  };

  // The change that a movement belongs to, with everything else that was saved together with it.
  struct WholeChange {
    std::string commitId;
    int parts = 0;
    int racks = 0;
  };

  // The form for a part. Only the field with the cursor can hold something that workingCopy_ doesn't have yet.
  struct Form {
    struct Field {
      std::string label;
      std::size_t option = 0;  // into menuOptions_, or kSlots
      look::TextEdit edit;
      std::string kept;  // what workingCopy_ has, as the field shows it
      std::string problem;
      bool wide = false;
      bool button = false;  // Enter does something here instead of saving
    };
    static constexpr std::size_t kSlots = static_cast<std::size_t>(-1);

    std::vector<Field> fields;
    std::size_t active = 0;
    int suggestion = -1;
    std::string suggestedFor;  // what was typed before a suggestion took its place
    std::string slots;         // for a place that is new: "4x6", or empty for one without slots
    bool counted = false;      // the count of a new part was typed
    bool asking = false;       // "Save the change?"
    bool answers = false;      // the stores have answered, and one of them is being chosen
    bool placeOnly = false;    // moving a part to a place that is typed
  };

  struct ProjectFacts {
    BomProjectProgress progress;
    std::set<std::string> itemIds;  // the parts in stock that it uses
  };

  Mode mode = Mode::Browse;

  bool lineChosen = false;  // the next letter replaces the old search, so nobody has to delete it first

  // Parts and Racks share the search, so it stays when you change between them.
  std::string query;
  std::string partId;
  bool open = false;
  int tab = 0;
  bool cameFromRacks = false;

  Amount amountKind = Amount::Take;
  std::string amountText;
  bool amountUntouched = false;  // the next digit replaces the number that is there
  int amountFrom = 0;            // the count when the user started to type
  std::string amountFor;         // the part it is about, because the cursor can end up on another one

  std::string movingId;
  bool movingFromParts = false;
  size_t movingIndex = 0;  // which of the part's slots moves, 0 being the first
  std::string movingWarned;  // the slot where Enter moves a part although the rack is for another kind

  std::string actionText;
  std::size_t actionCursor = 0;

  std::string addText;
  std::string addAmount;
  bool addAmountActive = false;
  std::size_t addWay = 1;  // the first one that a key can start: scanning a bag needs none

  std::time_t loadAskedUntil = 0;  // R was pressed once to load a file that another program has changed

  // What was just done, at the top right.
  std::string result;
  std::time_t resultUntil = 0;
  std::string resultCommit;  // the change that `u` takes back while this is shown
  std::string undoAsked;

  Form form;

  struct Storage {
    std::string rackId;  // empty for a new one
    bool organizer = true;
    look::TextEdit name;
    look::TextEdit across;
    look::TextEdit down;
    look::TextEdit type;
    look::TextEdit width;  // inside of one slot of an organizer, in mm
    look::TextEdit depth;
    look::TextEdit height;
    int active = 0;
    int suggestion = -1;
    std::string suggestedFor;
    bool asked = false;  // Enter was pressed, so what is missing is shown too
  };
  Storage storage;
  std::string deleting;

  // Counts that wait to be saved. They stay when the user does something else in between.
  struct Counting {
    std::unordered_map<std::string, StocktakeCount> counts;  // by item id
    std::string typed;    // empty: the field shows what should be there
    int inStock = 0;      // what the app had when the user started to type
    bool review = false;  // the list of what would change
    int cursor = 0;
    mutable int scroll = 0;
  };
  Counting counting;

  // Somebody's own parts list: which of its columns is what.
  struct Columns {
    bool active = false;
    std::string text;
    std::filesystem::path path;
    StockCsvColumns found;
    std::vector<StockCsvField> fields;  // one for each column
    std::size_t cursor = 0;
  };
  Columns columns;

  std::vector<std::pair<std::string, int>> arrived;  // the parts of an order that was just added, and their pieces
  std::size_t arrivedCursor = 0;
  mutable int importScroll = 0;
  mutable std::string arrivalsFor;
  mutable std::vector<std::string> arrivalPlaces;
  mutable std::vector<std::string> arrivalRacks;  // the ones that don't exist yet
  std::time_t quitAskedUntil = 0;  // a second q before this closes the app and drops the counts

  bool scannerOnline = false;

  struct Settings {
    std::string id;     // the setting with the cursor
    bool open = false;  // its buttons are shown
    int button = 0;
    bool editing = false;
    look::TextEdit edit;
    std::string problem;
    std::string query;
    bool typing = false;  // the cursor is in the line on top
    mutable int scroll = 0;
  };
  Settings settings;

  struct Buying {
    enum class Asking { None, Words, Own, Ordered, Arrived, AllArrived, NotOrdered };
    Asking asking = Asking::None;
    std::string words;    // the search, or how many pieces arrived
    std::string problem;  // with the count that was typed
    std::string lineKey;  // the line that gets a part from the stock
    std::string partId;   // the chosen part from the stock, empty for the first one
    bool untouched = false;  // the next digit replaces the number that is there
  };
  Buying buying;

  std::string projectQuery;
  std::string lineKey;
  std::string candidateId;  // the part that the line with the cursor could use. Empty for the first one
  std::pair<int, int> collectSlot{0, 0};
  std::optional<std::size_t> collectStop;  // the stop that collectSlot belongs to

  struct TakingBack {
    struct Row {
      look::PartFacts facts;  // of a part that is gone now, too
      std::string rack;       // its name, if this is a rack
      std::string change;     // "141 to 41"
    };
    std::string commitId;
    std::string what;         // "delivery", or for everything the name or time of that point
    bool everything = false;  // the whole inventory goes back to how it was after the change
    std::string stamp;  // the stock that the rows were made from
    std::vector<Row> rows;
    int scroll = 0;
  };
  TakingBack takingBack;

  std::string checkpointName;
  std::string historyQuery;
  // The chosen change by what it is and not by its row, because a scan can put a new one above it.
  static constexpr const char* kBeforeAll = "before";
  std::string storyKey;   // the commit, or the oldest movement of the story
  std::string storyStep;  // the movement in it, or kBeforeAll. Empty for the newest
  bool storyOpen = false;

  mutable int partScroll = 0;
  mutable int projectScroll = 0;
  mutable int historyScroll = 0;

  // Made again when the inventory or the search has changed.
  mutable std::string frameStamp;  // set while a frame is drawn
  mutable std::string foundFor;
  mutable std::string foundQuery;
  mutable Found found;
  mutable std::string historyFor;
  mutable std::vector<InventoryMovement> movements;
  mutable std::vector<Story> stories;
  mutable std::unordered_map<std::string, std::string> commitWords;
  mutable std::map<std::string, WholeChange> wholeChanges;  // by the id of the movement
  mutable std::string projectsFor;
  mutable std::map<std::string, ProjectFacts> projects;  // by id
};

}  // namespace inventatory
