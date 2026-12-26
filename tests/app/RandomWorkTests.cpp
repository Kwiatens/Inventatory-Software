// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Random work in the app next to a very simple copy of the inventory: three numbers. After every step
// the counts on the disk must be the three numbers, and history and movements must add up to them.
//
// A failure prints the seed and the steps. To run one seed again, or many of them:
//
//   INVENTATORY_RANDOM_SEEDS=17 inventatory_app_tests --filter RandomWork
//   INVENTATORY_RANDOM_SEEDS=1-500 inventatory_app_tests --filter RandomWork

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/ProjectFixtures.h"
#include "support/DatabaseCheck.h"
#include "support/DiskFaults.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include <optional>
#include <random>
#include <set>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

const vector<string> kParts = {"cap", "led", "res"};  // In the order of the Stock page.
using Counts = map<string, int>;

// What the inventory should be. Every change that is saved is one entry of the history.
struct Model {
  vector<Counts> history;    // The counts after each change, oldest first.
  vector<size_t> undoable;   // Which of them Ctrl+Z takes back next, last one first.
  optional<string> ordered;  // The order for resistors that is on its way.
  vector<string> deliveries;             // The orders that were received, oldest first,
  vector<set<size_t>> received = {{}};   // and which of them the stock holds after each change.

  const Counts& now() const { return history.back(); }
  void change(const Counts& counts) {
    if (counts != now()) save(counts);
  }
  void save(const Counts& counts) {
    history.push_back(counts);
    received.push_back(received.back());
    undoable.push_back(history.size() - 1);
  }
  void receive(const Counts& counts) {
    deliveries.push_back(*ordered);
    ordered.reset();
    save(counts);
    received.back().insert(deliveries.size() - 1);
  }
  void restore(size_t state) {
    save(history[state]);
    follow(received[state]);
  }
  void undo() {
    if (undoable.empty()) return;
    const auto before = undoable.back() - 1;
    undoable.pop_back();
    history.push_back(history[before]);
    received.push_back(received.back());
    follow(received[before]);
  }
  // The stock now holds these deliveries. The order of one that went is open again, and of one that came back
  // it is closed. The line has one order at a time.
  void follow(const set<size_t>& deliveriesNow) {
    const auto old = received.back();
    received.back() = deliveriesNow;
    for (const auto delivery : deliveriesNow) {
      if (old.count(delivery) == 0 && ordered == deliveries[delivery]) ordered.reset();
    }
    // An order that was received, taken back and received again is two deliveries. One of them is enough.
    const auto held = [&](const string& order) {
      return any_of(deliveriesNow.begin(), deliveriesNow.end(), [&](size_t delivery) { return deliveries[delivery] == order; });
    };
    for (const auto delivery : old) {
      if (deliveriesNow.count(delivery) == 0 && !ordered && !held(deliveries[delivery])) ordered = deliveries[delivery];
    }
  }
};

class RandomWork {
 public:
  explicit RandomWork(unsigned seed) : folder_("random-" + to_string(seed)), random_(seed) {
    auto capacitor = stockPart("cap", "A capacitor", 30, "CAP-100N");
    auto led = mergeTestItem("led", "B LED", 20);
    auto resistor = stockPart("res", "C resistor", 10, "RES-10K");
    folder_.save({capacitor, led, resistor});
    model_.history = {{{"cap", 30}, {"led", 20}, {"res", 10}}};
    Project project;
    project.confirm(folder_, "10K", "res");
    project.confirm(folder_, "100nF", "cap");
    project.choose(folder_, "10K", "RES-10K", 1, 1000000);
    project.save(folder_);
    app_ = make_unique<AppDriver>(folder_);
    note_ = "seed " + to_string(seed) + ":";
  }

  void step() {
    const auto part = kParts[pick(3)];
    auto next = model_.now();
    switch (pick(10)) {
      case 0:
      case 1: {
        const bool more = pick(2) == 0 || next[part] == 0;
        say(part + (more ? "+1" : "-1"));
        next[part] += more ? 1 : -1;
        select(part);
        app_->press(more ? "+" : "-");
        model_.change(next);
        break;
      }
      case 2: {
        next[part] = pick(50);
        say(part + "=" + to_string(next[part]));
        select(part);
        setCount(next[part]);
        model_.change(next);
        break;
      }
      case 3: {  // The disk is full, and the user tries again later.
        next[part] = pick(50);
        say(part + "=" + to_string(next[part]) + " on a full disk");
        select(part);
        {
          const DiskFaults faults(DiskFaults::Kind::DiskFull);
          setCount(next[part]);
        }
        app_->press("R");
        model_.change(next);
        break;
      }
      case 4: {
        const int delta = pick(2) == 0 ? 1 + pick(9) : -min(next[part], 1 + pick(9));
        if (delta == 0) break;
        say("scan " + part + (delta > 0 ? "+" : "") + to_string(delta));
        next[part] += delta;
        folder_.scan(part, delta);
        assert(app_->waitUntil([&] { return folder_.count(part) == next[part]; }));
        model_.change(next);
        break;
      }
      case 5:
        say("undo");
        app_->press("1");
        app_->press(KeyType::CtrlZ);
        model_.undo();
        break;
      case 6: {  // Any state of the history can come back.
        const int back = pick(static_cast<int>(min<size_t>(model_.history.size(), 6)));
        say("restore the state " + to_string(back) + " changes ago");
        app_->press("5");
        app_->press(KeyType::Up, 100);
        app_->press(KeyType::Down, back);
        app_->press("s");
        app_->press(KeyType::Enter);
        app_->press(KeyType::Escape);  // When nothing would change, the question is still open.
        // The counts may be the same as now and only a date differ. That is saved as a change as well.
        const auto target = model_.history[model_.history.size() - 1 - static_cast<size_t>(back)];
        if (target != model_.now() || commitsOnDisk() > model_.history.size()) {
          model_.restore(model_.history.size() - 1 - static_cast<size_t>(back));
        }
        break;
      }
      case 7:
        // An order is not on the page while the stock covers the line without it.
        if (next["res"] >= 3) break;
        if (model_.ordered.has_value()) {
          say("receive");
          openStep(*app_, Step::Receive);
          app_->press("a");
          next["res"] += static_cast<int>(decodeBomOrder(*model_.ordered)->quantity);
          model_.receive(next);
        } else {
          say("order");
          openStep(*app_, Step::Order);
          app_->press("my");
          model_.ordered = orderText();
          assert(decodeBomOrder(*model_.ordered)->quantity == static_cast<uint64_t>(3 - next["res"]));
          app_->press(KeyType::Escape);
        }
        break;
      case 8:
        if (next["res"] < 3 || next["cap"] < 2) break;
        say("build");
        walkToTheEndOfTheBuild(*app_);
        app_->press("y");
        next["res"] -= 3;
        next["cap"] -= 2;
        model_.change(next);
        break;
      default:
        say("reopen");
        assert(app_->quit());
        app_.reset();
        app_ = make_unique<AppDriver>(folder_);
        break;
    }
    check();
  }

 private:
  int pick(int count) { return static_cast<int>(random_() % static_cast<unsigned>(count)); }
  void say(const string& step) {
    note_ += " " + step + ",";
    setTestNote(note_);
  }
  void select(const string& part) {
    app_->press("1");
    app_->press(KeyType::Up, 3);
    app_->press(KeyType::Down, static_cast<int>(find(kParts.begin(), kParts.end(), part) - kParts.begin()));
  }
  void setCount(int count) {
    app_->press("a" + to_string(count));
    app_->press(KeyType::Enter);
  }
  // The open order for the resistors as it is stored, with the time of it.
  optional<string> orderText() const {
    const auto project = projectsOnDisk(folder_).front();
    const auto order = project.enrichment.find(bomOrderKey(lineKey("10K")));
    return order == project.enrichment.end() ? nullopt : optional<string>(order->second);
  }
  size_t commitsOnDisk() const {
    vector<InventoryCommit> commits;
    assert(loadInventoryCommits(folder_.database(), commits));
    return commits.size();
  }
  void check() {
    const auto store = folder_.load();
    for (const auto& [part, count] : model_.now()) assert(store.findById(part)->quantity == count);
    assert(commitsOnDisk() == model_.history.size());
    assert(orderText() == model_.ordered);
    databaseSummary(folder_.database());
  }

  AppFolder folder_;
  mt19937 random_;  // The same numbers on every computer.
  Model model_;
  unique_ptr<AppDriver> app_;
  string note_;
};

void testRandomWork() {
  unsigned first = 1;
  unsigned last = 6;
  if (const char* seeds = getenv("INVENTATORY_RANDOM_SEEDS")) {
    const string text = seeds;
    const auto dash = text.find('-');
    first = static_cast<unsigned>(stoul(text.substr(0, dash)));
    last = dash == string::npos ? first : static_cast<unsigned>(stoul(text.substr(dash + 1)));
  }
  for (unsigned seed = first; seed <= last; ++seed) {
    RandomWork work(seed);
    for (int step = 0; step < 60; ++step) work.step();
  }
}

}  // namespace

void inventatory_test::registerAppRandomWorkTests(TestList& tests) { tests.add("app", "RandomWork", testRandomWork); }
