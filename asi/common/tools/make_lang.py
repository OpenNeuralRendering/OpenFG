#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# From OpenRR-ASI (asi/build/make_lang.py, TheAutomatic, MIT), adapted to the onr_asi shell.
"""The sidebar's English language file, from the code (src/lang.hpp reads it):
    make_lang.py <out English.txt> <source files...>

Every text the sidebar translates: the string literals inside tr(...) and ONR_T(...). Adjacent literals are joined as
the compiler joins them. Each text once, in the order found; msgstr is the English text itself, so a copy of the file is
a complete language to translate in place. lang/English.txt is made from the shell and both plugins:
    python -I tools/make_lang.py lang/English.txt src/sidebar.cpp src/overlay.cpp \\
        <OpenSR>/asi/opensr/opensr_asi.cpp <OpenFG>/asi/openfg/openfg_asi.cpp
"""
import sys
from pathlib import Path

ESC = {"n": "\n", "t": "\t", "0": "\0", "\\": "\\", '"': '"', "'": "'", "r": "\r"}
MARKS = ("tr", "ONR_T")


def tokens(src):
    """(kind, text, pos): kind 's' a string literal (its value), 'i' an identifier, 'p' punctuation; comments and
    preprocessor lines skipped."""
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c in " \t\r\n":
            i += 1
        elif src.startswith("//", i):
            i = src.find("\n", i)
            i = n if i < 0 else i
        elif src.startswith("/*", i):
            i = src.find("*/", i) + 2
        elif c == "#" and (i == 0 or src[src.rfind("\n", 0, i) + 1:i].strip() == ""):
            while True:   # a preprocessor line, with its continuations
                j = src.find("\n", i)
                if j < 0:
                    i = n
                    break
                if src[j - 1] != "\\":
                    i = j
                    break
                i = j + 1
        elif src.startswith('R"', i):   # a raw string (shader text): skipped whole
            d = src[i + 2:src.index("(", i)]
            i = src.index(")" + d + '"', i) + len(d) + 2
        elif c == "'":   # a character literal
            i = src.index("'", i + 2 if src[i + 1] == "\\" else i + 1) + 1
        elif c == '"' or (c in "uUL" and src[i + 1:i + 2] == '"') or (src.startswith("u8", i) and src[i + 2:i + 3] == '"'):
            i = src.index('"', i) + 1
            v = ""
            while i < n and src[i] != '"':
                if src[i] == "\\" and i + 1 < n and src[i + 1] in ESC:
                    v += ESC[src[i + 1]]
                    i += 2
                else:
                    v += src[i]
                    i += 1
            i += 1
            yield "s", v, i
        elif c.isalpha() or c == "_":
            j = i
            while j < n and (src[j].isalnum() or src[j] == "_"):
                j += 1
            yield "i", src[i:j], i
            i = j
        else:
            yield "p", c, i
            i += 1


def texts_of(src):
    """The literals inside tr(...) and ONR_T(...): adjacent literals joined as the compiler joins them."""
    out = []
    toks = list(tokens(src))
    i = 0
    while i < len(toks):
        kind, v, _ = toks[i]
        if kind != "i" or v not in MARKS or i + 1 >= len(toks) or toks[i + 1][:2] != ("p", "("):
            i += 1
            continue
        depth, k, lit, started = 0, i + 1, "", False
        while k < len(toks):
            kind, v2, _ = toks[k]
            if kind == "p":
                if v2 == "(":
                    depth += 1
                elif v2 == ")":
                    depth -= 1
                    if depth == 0:
                        break
                elif v2 == "," and depth == 1:
                    break   # only the first argument
            elif kind == "s" and depth == 1:
                lit += v2   # adjacent literals join
                started = True
            k += 1
        if started and lit:
            out.append(lit)
        i += 1
    return out


def main():
    if len(sys.argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    out, texts = Path(sys.argv[1]), []
    for arg in sys.argv[2:]:
        texts += texts_of(Path(arg).read_text(encoding="utf-8"))
    seen = set()
    with out.open("w", encoding="utf-8", newline="\n") as f:
        f.write("# OpenSR / OpenFG sidebar: its texts in English, made from the code by asi/common/tools/make_lang.py.\n"
                "# A copy with its msgstr lines translated is a new language (<plugin data folder>\\lang\\<name>.txt, picked\n"
                "# in the sidebar or by [Overlay] Language); msgid \"@language\" names it in the sidebar, msgid \"@font\" a\n"
                "# font file for its letters (else Segoe UI, then the Windows CJK fonts, else English stays).\n\n"
                'msgid "@language"\nmsgstr "English"\n\n')
        for t in texts:
            if t in seen:
                continue
            seen.add(t)
            esc = t.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\t", "\\t")
            f.write(f'msgid "{esc}"\nmsgstr "{esc}"\n\n')
    print(f"{out}: {len(seen)} texts")
    return 0


if __name__ == "__main__":
    sys.exit(main())
