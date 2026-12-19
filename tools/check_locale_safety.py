#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
# SPDX-License-Identifier: GPL-3.0-only
"""Fails when src/ uses a C or C++ function whose result depends on the user's language.

Under a comma-decimal locale strtod reads "3.3" as 3 and snprintf("%g") prints "3,3"; labels
printed 3V for 3.3V that way. Under Turkish, tolower('I') is not 'i'. Use instead:
  numbers      parseClassicDecimal, formatClassicDecimal, formatClassicFixed (core/parts/DecimalParse.h)
  case         asciiToLower, asciiToUpper, asciiLower, asciiUpper (core/text/AsciiText.h)
  the locale   applyProcessLocale (platform/system/ProcessLocale.h) is the only place that sets it

A line that is safe for a reason the check cannot see may end with  // locale-safe: <reason>
"""

import re
import sys
from pathlib import Path

RULES = [
    (re.compile(r"(?<![\w.])(?:std::)?(?:strtod|strtof|strtold|atof|stod|stof|stold)\s*\("),
     "locale-dependent number parsing; use parseClassicDecimal"),
    # A printf-family call whose format has a floating conversion such as %f, %.6g or %Lg.
    (re.compile(r"\b(?:s?n?printf|fprintf|vsnprintf)\s*\(.*\"[^\"]*%[-+ #0]*\d*(?:\.\d+)?L?[eEfFgGaA]"),
     "locale-dependent number printing; use formatClassicDecimal or formatClassicFixed"),
    (re.compile(r"\b(?:s|f)?scanf\s*\(.*%[\d.]*L?[eEfFgGaA]"),
     "locale-dependent number parsing; use parseClassicDecimal"),
    (re.compile(r"(?<![\w.])(?:std::|::)?(?:tolower|toupper|towlower|towupper)\s*\("),
     "locale-dependent case mapping; use asciiToLower or asciiToUpper"),
    (re.compile(r"\blocale::global\s*\(|\bstd::locale\s*\(\s*\"\""),
     "changes the C++ locale; the process locale is set only in ProcessLocale.h"),
    (re.compile(r"(?<![\w.])(?:std::)?setlocale\s*\("),
     "sets the process locale; only ProcessLocale.h may"),
]

ALLOWED = {
    # The one file that owns the process locale.
    Path("src/platform/system/ProcessLocale.h"): {"sets the process locale; only ProcessLocale.h may"},
}

COMMENT = re.compile(r"//.*$")


def check(root: Path) -> list[str]:
    problems = []
    for path in sorted((root / "src").rglob("*")):
        if path.suffix not in {".c", ".cc", ".cpp", ".h", ".hpp"}:
            continue
        relative = path.relative_to(root)
        allowed = ALLOWED.get(relative, set())
        for number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if "locale-safe:" in line:
                continue
            code = COMMENT.sub("", line)
            for pattern, message in RULES:
                if message not in allowed and pattern.search(code):
                    problems.append(f"{relative}:{number}: {message}\n    {line.strip()}")
    return problems


def main() -> int:
    root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent
    problems = check(root)
    for problem in problems:
        print(problem)
    if problems:
        print(f"\n{len(problems)} locale-dependent call(s) in src/. See tools/check_locale_safety.py.")
        return 1
    print("Locale safety: no locale-dependent calls in src/.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
