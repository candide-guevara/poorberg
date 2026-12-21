"""Fails if a line is longer than the column limit, clang-format does not rewrap our comments.

Usage: python3 line_length_checker.py FILE...
Prints every offending line as `path:line`, then exits with 1.
"""

import sys

WIDTH = 100


def main(paths):
    ok = True
    for path in paths:
        with open(path, encoding="utf-8") as f:
            for number, line in enumerate(f, start=1):
                if len(line.rstrip("\n")) > WIDTH:
                    print(f"{path}:{number}: longer than {WIDTH} columns")
                    ok = False
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
