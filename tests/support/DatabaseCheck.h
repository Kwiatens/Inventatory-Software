// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Looks at an inventory database from the outside, after the app has closed it.
#pragma once

#include <filesystem>
#include <string>

namespace inventatory_test {

// Opens the database, fails the test unless it is healthy, and describes what is in it:
//
//   led=5 (Red LED, A1) | 4 commits | 3 movements +7 | scans: 1 completed | projects: psu (1 boards,
//   2 confirmed, not built, 100 ordered)
//
// Healthy means that SQLite finds no damage, the app can load everything, the newest commit holds
// the same stock as the tables, and every count is what its movements add up to since the first one.
// Two databases with the same description hold the same parts, history, scans and projects.
std::string databaseSummary(const std::filesystem::path& path);

}  // namespace inventatory_test
