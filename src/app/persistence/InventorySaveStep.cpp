// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - writing the live inventory to inventory.db, without the App.

#include "app/persistence/InventorySaveStep.h"

#include <vector>

namespace inventatory {

using namespace std;

InventorySaveStep saveInventoryChanges(const filesystem::path& inventoryPath, InventoryStore& live,
                                       const InventoryStore& saved, bool savedValid,
                                       const InventoryCommitDraft& draft) {
  ensureInventoryIdentifiers(live.items());
  reconcileRackAssignments(live);
  InventorySaveStep step;
  step.draft = draft;
  const auto movements = savedValid ? inventoryMovementDiff(saved, live, step.draft.source, step.draft.reference)
                                    : vector<InventoryMovement>();
  const auto changes = savedValid ? inventoryCommitDiff(saved, live) : vector<InventoryFieldChange>();
  if (trim(step.draft.message).empty()) {
    size_t changedItems = 0;
    size_t changedRacks = 0;
    countChangedEntities(changes, changedItems, changedRacks);
    step.draft.message =
        defaultInventoryCommitMessage(step.draft.source, step.draft.reference, changedItems, changedRacks);
  }
  step.needsCommit = step.draft.checkpoint || !changes.empty();
  step.inventorySaved = step.needsCommit
                            ? live.saveWithCommit(inventoryPath, saved, step.draft, movements)
                            : (movements.empty() ? live.save(inventoryPath)
                                                 : live.saveWithMovements(inventoryPath, movements));
  return step;
}

}  // namespace inventatory
