// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The one place that sets the process locale.
//
// Inventatory needs exactly one thing from the user's locale: a UTF-8 character set, so the
// terminal shows "µ", "Ω" and "°C". Everything else stays in the "C" locale for every user, in
// every language: numbers keep a dot decimal (labels once printed "3V" for 3.3V under Polish),
// case rules stay ASCII (Turkish lower-cases 'I' to a dotless i), and dates and sort order are
// the same machine format everywhere.
//
// tools/check_locale_safety.py rejects setlocale and std::locale::global outside this file.

#pragma once

#include <clocale>
#include <string>

#ifndef _WIN32
#include <langinfo.h>
#endif

namespace inventatory {

#ifndef _WIN32
inline bool characterSetIsUtf8() {
  const char* codeset = nl_langinfo(CODESET);
  return codeset != nullptr && std::string(codeset) == "UTF-8";
}
#endif

// Returns false when no UTF-8 locale is available; the caller decides whether that is fatal.
inline bool applyProcessLocale() {
#ifdef _WIN32
  // The Windows C runtime starts in the "C" locale and the app never changes it.
  return true;
#else
  // The user's locale tells whether their terminal speaks UTF-8.
  bool utf8 = std::setlocale(LC_ALL, "") != nullptr && characterSetIsUtf8();
  if (!utf8) utf8 = std::setlocale(LC_ALL, "C.UTF-8") != nullptr && characterSetIsUtf8();
  if (utf8) {
    // C.UTF-8 has the same character set with ASCII case rules. Older systems without it keep
    // the user's character rules; the code itself uses ASCII case mapping (core/text/AsciiText.h).
    const std::string userCharacters = std::setlocale(LC_CTYPE, nullptr);
    if (std::setlocale(LC_CTYPE, "C.UTF-8") == nullptr || !characterSetIsUtf8()) {
      std::setlocale(LC_CTYPE, userCharacters.c_str());
    }
  }
  // Numbers, dates, sort order, money and system messages: machine format for everyone.
  for (const int category : {LC_NUMERIC, LC_TIME, LC_COLLATE, LC_MONETARY, LC_MESSAGES}) {
    std::setlocale(category, "C");
  }
  return utf8;
#endif
}

}  // namespace inventatory
