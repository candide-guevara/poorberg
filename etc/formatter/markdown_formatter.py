"""Rewraps the paragraphs and list items of markdown files, everything else is left untouched.

Usage: python3 markdown_formatter.py [--check] [FILE...]
Hard line breaks are not supported.
Without files, formats the markdown files of the git repository (ignored files excluded).
With --check, nothing is written: exits with 1 if a file is not formatted.
"""

import re
import subprocess
import sys
import textwrap

WIDTH = 100
LIST_ITEM = re.compile(r"(\s*)([*+-]|\d+[.)])\s+")
# Lines that are never rewrapped: headings, tables, block quotes, html and horizontal rules.
VERBATIM = re.compile(r"\s*(#|\||>|<|([*_-]\s*){3,}$)")
FENCE = re.compile(r"\s*(```|~~~)")


def wrap(first_prefix, words):
    return textwrap.wrap(" ".join(words), WIDTH, initial_indent=first_prefix,
                         subsequent_indent=" " * len(first_prefix),
                         break_long_words=False, break_on_hyphens=False)


def format_markdown(text):
    out = []
    block = None  # [prefix, words] of the paragraph or list item being joined.
    in_fence = False

    def flush():
        nonlocal block
        if block is not None:
            out.extend(wrap(*block))
            block = None

    for line in text.splitlines():
        if FENCE.match(line):
            flush()
            in_fence = not in_fence
            out.append(line)
        elif in_fence or not line.strip() or VERBATIM.match(line):
            flush()
            out.append(line)
        elif item := LIST_ITEM.match(line):
            flush()
            block = [item.group(0).rstrip() + " ", line[item.end():].split()]
        elif block is not None:
            block[1].extend(line.split())
        else:
            indent = line[:len(line) - len(line.lstrip())]
            block = [indent, line.split()]
    flush()
    return "\n".join(out) + "\n"


def main():
    args = sys.argv[1:]
    check = "--check" in args
    files = [arg for arg in args if arg != "--check"]
    if not files:
        files = subprocess.run(
            ["git", "ls-files", "--cached", "--others", "--exclude-standard", "*.md"],
            check=True, capture_output=True, text=True).stdout.split()
    unformatted = []
    for path in files:
        with open(path) as f:
            text = f.read()
        formatted = format_markdown(text)
        if formatted == text:
            continue
        unformatted.append(path)
        if not check:
            with open(path, "w") as f:
                f.write(formatted)
    if check and unformatted:
        print("not formatted:", *unformatted, sep="\n  ")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
