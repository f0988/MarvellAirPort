#!/usr/bin/env python3
"""Static consistency checks for the driver sources.

None of this substitutes for a compiler. It exists because the kext layer can
only be compiled on macOS against the Apple SDK, so the classes of mistake that
a compiler would catch *cheapest* -- a misspelled core symbol, a call with the
wrong number of arguments, a log format string that disagrees with its
arguments -- are checked here instead, on any host.

What it checks
  1. Every identifier the kext layer uses from the portable core (mv_*) is
     declared in include/marvell/*.h.
  2. Every call to a declared core function passes the declared number of
     arguments (variadic functions are counted up to the ellipsis).
  3. Every MV_LOGE/W/I/D call's format string has as many conversions as the
     call has arguments (%% does not count), which would otherwise be undefined
     behaviour at run time.
  4. Every IO80211*/apple80211* identifier used by the kext layer appears in a
     vendored header under include/Airport/.

String and character literals are masked out before searching, so a function
name mentioned in a log message is not mistaken for a call.

What it does not check: types, overload resolution, Apple's IOKit/BSD symbols
(no headers for them here), or anything about runtime behaviour.

Exit status: 0 clean, 1 findings, 2 usage error.
"""

import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

CORE_HEADERS = sorted(glob.glob(os.path.join(ROOT, "include", "marvell", "*.h")))
AIRPORT_HEADERS = sorted(glob.glob(os.path.join(ROOT, "include", "Airport", "*.h")))
KEXT_SOURCES = sorted(glob.glob(os.path.join(ROOT, "src", "kext", "*.cpp")) +
                      glob.glob(os.path.join(ROOT, "src", "kext", "*.hpp")))


def mask(text):
    """Blank comments and literal contents, keeping offsets and newlines."""
    out = list(text)
    i, n = 0, len(text)

    def blank(a, b):
        for k in range(a, b):
            if out[k] != "\n":
                out[k] = " "

    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            blank(i, j)
            i = j
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            blank(i, j)
            i = j
        elif c in "\"'":
            quote = c
            j = i + 1
            while j < n and text[j] != quote:
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            # Keep the quotes so the code still parses as an expression.
            blank(i + 1, j - 1)
            i = j
        else:
            i += 1
    return "".join(out)


def line_of(text, pos):
    return text.count("\n", 0, pos) + 1


def parse_prototypes():
    """name -> (param_count or None if variadic)."""
    protos = {}
    for path in CORE_HEADERS:
        text = mask(open(path, encoding="utf-8").read())
        for m in re.finditer(r"([A-Za-z_][\w \t\*]*?)\b(\w+)\s*\(([^;{}]*?)\)\s*;",
                             text, re.S):
            name = m.group(2)
            params = " ".join(m.group(3).split())
            if name in ("return", "if", "while", "for", "switch", "sizeof"):
                continue
            if params in ("", "void"):
                protos[name] = 0
            elif "..." in params:
                protos[name] = params.count(",")
            else:
                protos[name] = params.count(",") + 1
    return protos


def call_args(masked, open_paren):
    """Return [(start, end)] spans of the top-level arguments of a call."""
    i = open_paren + 1
    depth = 1
    args, start = [], i
    while i < len(masked) and depth:
        c = masked[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                break
        elif c == "," and depth == 1:
            args.append((start, i))
            start = i + 1
        i += 1
    if masked[start:i].strip():
        args.append((start, i))
    return args


def format_conversions(fmt):
    count, i = 0, 0
    while i < len(fmt):
        if fmt[i] == "%":
            if i + 1 < len(fmt) and fmt[i + 1] == "%":
                i += 2
                continue
            count += 1
        i += 1
    return count


def main():
    findings = []
    protos = parse_prototypes()
    airport_text = "\n".join(mask(open(p, encoding="utf-8").read())
                             for p in AIRPORT_HEADERS)
    airport_symbols = set(re.findall(r"\b(IO80211\w+|apple80211\w+|APPLE80211_\w+|"
                                     r"RSNSupplicant\w*)\b", airport_text))

    for path in KEXT_SOURCES:
        raw = open(path, encoding="utf-8").read()
        text = mask(raw)
        rel = os.path.relpath(path, ROOT).replace("\\", "/")

        for m in re.finditer(r"\b(mv_[a-z0-9_]+)\s*\(", text):
            name = m.group(1)
            line = line_of(text, m.start())
            if name not in protos:
                findings.append("%s:%d: %s is not declared in include/marvell"
                                % (rel, line, name))
                continue
            want = protos[name]
            if want is None:
                continue
            got = len(call_args(text, m.end() - 1))
            if got != want:
                findings.append("%s:%d: %s called with %d argument(s), declared "
                                "with %d" % (rel, line, name, got, want))

        for m in re.finditer(r"\bMV_LOG[EWID]\s*\(", text):
            line = line_of(text, m.start())
            args = call_args(text, m.end() - 1)
            if not args:
                continue
            a, b = args[0]
            literal = raw[a:b]
            pieces = re.findall(r'"((?:\\.|[^"\\])*)"', literal)
            if not pieces:
                continue
            fmt = "".join(pieces)
            # "%%" survives masking as two spaces, so recover it from the raw
            # text: any literal text is untouched except inside quotes.
            conversions = format_conversions(fmt)
            given = len(args) - 1
            if conversions != given:
                findings.append("%s:%d: log format has %d conversion(s) but %d "
                                "argument(s)" % (rel, line, conversions, given))

        for m in re.finditer(r"\b((?:IO80211|apple80211)\w+)\b", text):
            name = m.group(1)
            if name not in airport_symbols:
                findings.append("%s:%d: %s is not in any include/Airport header"
                                % (rel, line_of(text, m.start()), name))

    for f in findings:
        print(f)
    print("%d finding(s) over %d source(s), %d core prototype(s), %d Apple symbols"
          % (len(findings), len(KEXT_SOURCES), len(protos), len(airport_symbols)))
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
