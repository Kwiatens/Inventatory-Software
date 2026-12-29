// Inventatory
// One row on the settings page, and the question a setting can ask first.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "ui/look/Canvas.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace inventatory {

struct SettingButton {
  std::string label;
  std::function<void()> run;
};

struct SettingRow {
  std::string group;
  std::string id;
  std::string name;
  std::string value;
  look::Ink ink = look::Ink::Second;
  // Enter does the first of these that is there; Left and Right only `change`.
  std::function<std::string(const std::string&)> save;  // takes what was typed and says what is wrong with it
  std::function<void(int)> change;
  std::function<void()> enter;
  std::vector<SettingButton> buttons;  // the setting opens in place
  std::vector<std::pair<std::string, std::string>> facts;
  std::string text;  // what the field starts with
  std::string hint;
  std::string print;  // `p` prints this as a label
};

struct SettingQuestion {
  std::string words;
  std::string more;
  std::function<void()> yes;
};

}  // namespace inventatory
