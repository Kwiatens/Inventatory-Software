// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The text and the cursor of a field that somebody types in.

#pragma once

#include "platform/system/Console.h"

#include <cstddef>
#include <string>

namespace inventatory::look {

struct TextEdit {
  std::string text;
  std::size_t at = 0;    // the byte that the cursor is in front of
  bool chosen = false;   // the whole text is selected: typing replaces it

  void set(const std::string& value, bool select = false);
};

// False when the key does nothing in a text field, so the form can use it.
bool editText(TextEdit& edit, const KeyEvent& key, std::size_t limit = 400);

}  // namespace inventatory::look
