// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <string>

namespace inventatory {

// Overwrites a password, key or token before letting it go, so it does not stay readable in memory.
inline void wipeSecret(std::string& secret) {
  secret.assign(secret.size(), '\0');
  secret.clear();
}

}  // namespace inventatory
