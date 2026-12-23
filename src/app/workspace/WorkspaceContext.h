// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// Inventatory - which data folder is open.
//
// Work that runs on another thread takes the generation with it. When it comes back, a different
// generation means the user has opened another folder or restored a backup in the meantime, and
// the result is dropped.

#include "app/shell/AppBootstrap.h"

#include <cstdint>
#include <limits>

namespace inventatory {

using WorkspaceGeneration = std::uint64_t;

// Generation zero is never valid, so an uninitialized result fails closed.
inline WorkspaceGeneration advanceWorkspaceGeneration(WorkspaceGeneration current) {
  return current == std::numeric_limits<WorkspaceGeneration>::max() ? 1 : current + 1;
}

inline bool workspaceGenerationMatches(WorkspaceGeneration current, WorkspaceGeneration captured) {
  return current != 0 && current == captured;
}

// Immutable once published, so background work keeps its database across a folder change.
struct WorkspaceContext {
  InventatoryDataPaths paths;
  WorkspaceGeneration generation = 0;
};

}  // namespace inventatory
