// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// One supplier's inventory refresh. Lookups run one at a time on a worker thread and are merged on
// the UI thread. The worker reads the client through a raw pointer; the client is declared before
// the future, so a running lookup is always waited for before the client is destroyed.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace inventatory {

template <typename Client, typename Request, typename Result>
struct SupplierRefresh {
  std::deque<std::pair<std::string, Request>> queue;  // Item id, and what to look the item up by.
  std::unique_ptr<Client> client;
  std::future<Result> future;
  std::uint64_t generation = 0;  // The workspace the run belongs to.
  std::size_t total = 0;
  std::size_t completed = 0;
  std::size_t succeeded = 0;
  std::size_t notFound = 0;
  std::size_t ambiguous = 0;
  std::size_t errors = 0;
  std::size_t leftAlone = 0;  // The answer was about another part than the one in the inventory.
  bool changed = false;
  std::string lastError;
  std::vector<Result> found;                // Answers that aren't in the inventory yet.
  std::unordered_set<std::string> scanned;  // Parts from a scan, their label waits for the answer.
  bool all = false;                         // It asks about all parts, and not only about what was scanned.
  std::unordered_map<std::string, std::string>
      askedFor;  // Item id, and the number it had when all parts were asked for.

  // The user can correct a number while the store looks for the old one.
  bool numberHasChanged(const std::string& itemId, const std::string& number) const {
    const auto asked = askedFor.find(itemId);
    return asked != askedFor.end() && asked->second != number;
  }

  bool running() const { return !queue.empty() || future.valid(); }

  // Waits for a running lookup, then clears the run.
  void stop() {
    queue.clear();
    found.clear();
    scanned.clear();
    askedFor.clear();
    all = false;
    if (future.valid()) {
      future.wait();
      future = {};
    }
    client.reset();
    total = completed = succeeded = notFound = ambiguous = errors = leftAlone = 0;
    changed = false;
    generation = 0;
    lastError.clear();
  }

  // Each time the answers are written is one entry in the history, so some of them are collected first. They stay
  // out of the inventory until then, because a scan waits while the inventory has changes that aren't saved.
  bool timeToWrite() {
    constexpr std::size_t kTogether = 25;
    const bool fromScan = !found.empty() && scanned.erase(found.back().itemId) > 0;
    return queue.empty() || fromScan || found.size() >= kTogether;
  }

  // The started lookup's result once it is ready.
  std::optional<Result> takeResult() {
    if (!future.valid() || future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
      return std::nullopt;
    }
    return future.get();
  }

  // Starts the next queued lookup; lookup(client, request, result) runs on the worker. False when
  // nothing is queued or the run has no client.
  template <typename Lookup>
  bool startNext(Lookup lookup) {
    if (queue.empty() || client == nullptr) return false;
    const auto entry = queue.front();
    queue.pop_front();
    future = std::async(std::launch::async, [client = client.get(), entry, generation = generation, lookup] {
      Result result;
      result.itemId = entry.first;
      result.workspaceGeneration = generation;
      lookup(*client, entry.second, result);
      return result;
    });
    return true;
  }
};

// Tells the user how asking a store about all parts went.
inline std::string refreshWords(const std::string& store, std::size_t updated, std::size_t notFound, std::size_t failed,
                                std::size_t leftAlone) {
  auto words = store + " updated " + std::to_string(updated) + (updated == 1 ? " part" : " parts");
  if (notFound > 0) words += ", " + std::to_string(notFound) + " not found";
  if (failed > 0) words += ", " + std::to_string(failed) + " without an answer";
  if (leftAlone > 0)
    words += ", " + std::to_string(leftAlone) + " left as " + (leftAlone == 1 ? "it was" : "they were");
  return words;
}

}  // namespace inventatory
