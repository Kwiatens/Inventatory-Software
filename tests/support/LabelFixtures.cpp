// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/LabelFixtures.h"

using namespace std;

namespace inventatory_test {

using namespace inventatory;

string labelTile(const InventatoryLabelPlan& plan, const string& caption) {
  for (const auto& tile : plan.parameters) {
    if (tile.caption == caption) return tile.value;
  }
  return {};
}

}  // namespace inventatory_test
