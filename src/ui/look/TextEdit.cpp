// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "ui/look/TextEdit.h"

#include "ui/shared/AppUiShared.h"

#include <algorithm>

namespace inventatory::look {

using namespace std;

namespace {

bool insideCharacter(const string& text, size_t at) {
  return at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0U) == 0x80U;
}

size_t before(const string& text, size_t at) {
  if (at == 0) return 0;
  --at;
  while (at > 0 && insideCharacter(text, at)) --at;
  return at;
}

size_t after(const string& text, size_t at) {
  if (at >= text.size()) return text.size();
  ++at;
  while (insideCharacter(text, at)) ++at;
  return at;
}

size_t wordBefore(const string& text, size_t at) {
  while (at > 0 && text[at - 1] == ' ') --at;
  while (at > 0 && text[at - 1] != ' ') --at;
  return at;
}

}  // namespace

void TextEdit::set(const string& value, bool select) {
  text = value;
  at = text.size();
  chosen = select && !text.empty();
}

bool editText(TextEdit& edit, const KeyEvent& key, size_t limit) {
  auto& text = edit.text;
  edit.at = min(edit.at, text.size());
  const bool chosen = edit.chosen;
  const auto cut = [&](size_t from, size_t to) {
    text.erase(from, to - from);
    edit.at = from;
  };
  switch (key.type) {
    case KeyType::Character: {
      string typed;
      appendKeyText(typed, key);
      if (typed.empty()) return false;
      if (chosen) cut(0, text.size());
      edit.chosen = false;
      if (text.size() + typed.size() > limit) return true;
      text.insert(edit.at, typed);
      edit.at += typed.size();
      return true;
    }
    case KeyType::Backspace:
    case KeyType::CtrlBackspace:
      if (chosen) cut(0, text.size());
      else cut(key.type == KeyType::Backspace ? before(text, edit.at) : wordBefore(text, edit.at), edit.at);
      break;
    case KeyType::Delete:
      if (chosen) cut(0, text.size());
      else cut(edit.at, after(text, edit.at));
      break;
    case KeyType::Left: edit.at = chosen ? 0 : before(text, edit.at); break;
    case KeyType::Right: edit.at = chosen ? text.size() : after(text, edit.at); break;
    case KeyType::Home: edit.at = 0; break;
    case KeyType::End: edit.at = text.size(); break;
    default: return false;
  }
  edit.chosen = false;
  return true;
}

}  // namespace inventatory::look
