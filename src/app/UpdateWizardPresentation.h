// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "platform/system/Console.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace inventatory {

struct UpdatePreviewControlHints {
  const char* title = "Inventatory Update Available";
  const char* releaseNotesHeading = "Release notes";
  const char* start = "Enter";
  const char* cancel = "Esc";
  const char* readNotes = "Up/Down read notes";
};

inline UpdatePreviewControlHints updatePreviewControlHints() {
  return {};
}

inline std::string updatePreviewVersionLine(const std::string& installedVersion,
                                            const std::string& newVersion) {
  return installedVersion + " -> " + newVersion;
}

inline bool updatePreviewStartsOnKey(const KeyEvent& key) {
  return key.type == KeyType::Enter;
}

// "2m 5s remaining"
inline std::string formatEta(double seconds) {
  if (!(seconds > 0.0) || !std::isfinite(seconds)) return "calculating ETA";
  const auto rounded = static_cast<std::uint64_t>(std::max(1.0, std::ceil(seconds)));
  const auto minutes = rounded / 60U;
  const auto remaining = rounded % 60U;
  if (minutes == 0) return std::to_string(remaining) + "s remaining";
  return std::to_string(minutes) + "m " + std::to_string(remaining) + "s remaining";
}

inline std::string previewNotes(const std::string& notes) {
  if (notes.empty()) return "No release notes were provided for this release.";
  constexpr std::size_t kPreviewCharacters = 1800U;
  if (notes.size() <= kPreviewCharacters) return notes;
  // Back up to a UTF-8 character boundary so no multi-byte character is split.
  std::size_t cut = kPreviewCharacters;
  while (cut > 0 && (static_cast<unsigned char>(notes[cut]) & 0xC0U) == 0x80U) --cut;
  return notes.substr(0, cut) + "\n\n... release notes continue after the update";
}

enum class UpdateNoteLineKind {
  Heading,
  BulletStart,
  BulletContinuation,
  Paragraph,
  Empty,
};

struct UpdateNoteLine {
  UpdateNoteLineKind kind = UpdateNoteLineKind::Paragraph;
  std::string text;

  bool operator==(const UpdateNoteLine& other) const {
    return kind == other.kind && text == other.text;
  }
};

inline std::string cleanMarkdownInline(const std::string& input) {
  std::string output;
  output.reserve(input.size());
  for (size_t i = 0; i < input.size(); ++i) {
    if (input[i] == '[') {
      const auto closeBracket = input.find(']', i + 1);
      if (closeBracket != std::string::npos && closeBracket + 1 < input.size() && input[closeBracket + 1] == '(') {
        const auto closeParen = input.find(')', closeBracket + 2);
        if (closeParen != std::string::npos) {
          const auto label = input.substr(i + 1, closeBracket - (i + 1));
          output += cleanMarkdownInline(label);
          i = closeParen;
          continue;
        }
      }
    }
    if ((input[i] == '*' && i + 1 < input.size() && input[i + 1] == '*') ||
        (input[i] == '_' && i + 1 < input.size() && input[i + 1] == '_') ||
        (input[i] == '~' && i + 1 < input.size() && input[i + 1] == '~')) {
      ++i;
      continue;
    }
    if (input[i] == '`') {
      continue;
    }
    output.push_back(input[i]);
  }
  return output;
}

inline std::vector<UpdateNoteLine> formatUpdateNotes(const std::string& notes, int width) {
  std::vector<UpdateNoteLine> result;
  if (notes.empty()) {
    result.push_back({UpdateNoteLineKind::Paragraph, "No release notes were provided for this release."});
    return result;
  }
  const int safeWidth = std::max(20, width);
  std::istringstream input(notes);
  std::string sourceLine;
  bool previousWasEmpty = false;

  while (std::getline(input, sourceLine)) {
    if (!sourceLine.empty() && sourceLine.back() == '\r') sourceLine.pop_back();

    size_t firstNonSpace = 0;
    while (firstNonSpace < sourceLine.size() &&
           std::isspace(static_cast<unsigned char>(sourceLine[firstNonSpace])) != 0) {
      ++firstNonSpace;
    }

    if (firstNonSpace >= sourceLine.size()) {
      if (!previousWasEmpty && !result.empty()) {
        result.push_back({UpdateNoteLineKind::Empty, ""});
        previousWasEmpty = true;
      }
      continue;
    }

    previousWasEmpty = false;

    if (sourceLine[firstNonSpace] == '#') {
      size_t hashCount = 0;
      while (firstNonSpace + hashCount < sourceLine.size() &&
             sourceLine[firstNonSpace + hashCount] == '#') {
        ++hashCount;
      }
      if (hashCount >= 1 && hashCount <= 6 &&
          firstNonSpace + hashCount < sourceLine.size() &&
          sourceLine[firstNonSpace + hashCount] == ' ') {
        size_t textStart = firstNonSpace + hashCount;
        while (textStart < sourceLine.size() && sourceLine[textStart] == ' ') {
          ++textStart;
        }
        std::string heading = sourceLine.substr(textStart);
        while (!heading.empty() && std::isspace(static_cast<unsigned char>(heading.back())) != 0) {
          heading.pop_back();
        }
        const auto cleaned = cleanMarkdownInline(heading);
        const auto wrapped = wrapText(cleaned, std::max(10, safeWidth - 4));
        for (const auto& w : wrapped) {
          result.push_back({UpdateNoteLineKind::Heading, w});
        }
        continue;
      }
    }

    const char marker = sourceLine[firstNonSpace];
    if ((marker == '-' || marker == '*' || marker == '+') &&
        firstNonSpace + 1 < sourceLine.size() &&
        sourceLine[firstNonSpace + 1] == ' ') {
      size_t textStart = firstNonSpace + 2;
      while (textStart < sourceLine.size() && sourceLine[textStart] == ' ') {
        ++textStart;
      }
      std::string item = sourceLine.substr(textStart);
      while (!item.empty() && std::isspace(static_cast<unsigned char>(item.back())) != 0) {
        item.pop_back();
      }
      const auto cleaned = cleanMarkdownInline(item);
      const auto wrapped = wrapText(cleaned, std::max(10, safeWidth - 6));
      for (size_t i = 0; i < wrapped.size(); ++i) {
        if (i == 0) {
          result.push_back({UpdateNoteLineKind::BulletStart, wrapped[i]});
        } else {
          result.push_back({UpdateNoteLineKind::BulletContinuation, wrapped[i]});
        }
      }
      continue;
    }

    std::string text = sourceLine.substr(firstNonSpace);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
      text.pop_back();
    }
    const auto cleaned = cleanMarkdownInline(text);
    const auto wrapped = wrapText(cleaned, std::max(10, safeWidth - 4));
    for (const auto& w : wrapped) {
      result.push_back({UpdateNoteLineKind::Paragraph, w});
    }
  }

  while (!result.empty() && result.back().kind == UpdateNoteLineKind::Empty) {
    result.pop_back();
  }

  if (result.empty()) {
    result.push_back({UpdateNoteLineKind::Paragraph, ""});
  }

  return result;
}

inline int updateNotesLineWidth(const UpdateNoteLine& line) {
  switch (line.kind) {
    case UpdateNoteLineKind::Heading:
      return 2 + static_cast<int>(displayWidth(line.text)) + 2;
    case UpdateNoteLineKind::BulletStart:
      return 4 + static_cast<int>(displayWidth(line.text)) + 2;
    case UpdateNoteLineKind::BulletContinuation:
      return 4 + static_cast<int>(displayWidth(line.text)) + 2;
    case UpdateNoteLineKind::Paragraph:
      return 2 + static_cast<int>(displayWidth(line.text)) + 2;
    case UpdateNoteLineKind::Empty:
      return 0;
  }
  return 0;
}

inline int updateNotesPanelWidth(const std::vector<UpdateNoteLine>& lines, int availableWidth, int minWidth = 56) {
  int maxLineWidth = 0;
  for (const auto& line : lines) {
    maxLineWidth = std::max(maxLineWidth, updateNotesLineWidth(line));
  }
  const int safeAvailable = std::max(20, availableWidth);
  const int safeMin = std::min(minWidth, safeAvailable);
  return std::clamp(maxLineWidth, safeMin, safeAvailable);
}

}  // namespace inventatory
