#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Check or add MPL-2.0 license headers across Mercury Engine source files.

For C/C++/Rust/JS/TS/AS files, expects ``//`` comment headers starting on line 1.
For Python and Bash files, expects ``#`` comment headers starting on line 1, or
immediately after a ``#!`` shebang on line 2 (with an optional blank line).

Usage:
  python3 scripts/addlicenses.py --check [path]   # verify only; exit 1 if missing
  python3 scripts/addlicenses.py [path]           # add missing headers in place
"""

from __future__ import annotations

import argparse
import os
import stat
import sys
import tempfile
from pathlib import Path

LICENSE_LINES = (
    "This Source Code Form is subject to the terms of the Mozilla Public",
    "License, v. 2.0. If a copy of the MPL was not distributed with this",
    "file, You can obtain one at https://mozilla.org/MPL/2.0/.",
)

SLASH_EXTENSIONS = {
    ".c",
    ".cc",
    ".cpp",
    ".cxx",
    ".h",
    ".hh",
    ".hpp",
    ".hxx",
    ".rs",
    ".as",
    ".js",
    ".ts",
}

HASH_EXTENSIONS = {
    ".py",
    ".sh",
    ".bash",
}

EXCLUDE_DIRS = {
    ".git",
    ".hg",
    ".svn",
    ".venv",
    "venv",
    ".mercury",
    ".ci-cache",
    ".ccache",
    "build",
    "generated",
    "third_party",
    "docs",
    "bin",
    "private",
    "dist",
    "target",
    "node_modules",
    "__pycache__",
}


def comment_prefix(path: Path) -> str | None:
    ext = path.suffix.lower()
    if ext == ".sh" and "shaders" in path.parts:
        return "//"
    if ext in SLASH_EXTENSIONS:
        return "//"
    if ext in HASH_EXTENSIONS:
        return "#"
    return None


def expected_header_lines(prefix: str) -> list[str]:
    return [f"{prefix} {line}" for line in LICENSE_LINES]


def has_license_header(content: str, prefix: str) -> bool:
    normalized = content.replace("\r\n", "\n")
    lines = normalized.split("\n")
    expected = expected_header_lines(prefix)
    n = len(expected)

    # Check line 1 directly.
    if lines[:n] == expected:
        return True

    # For Python/Bash (or any '#' script with a shebang), allow the header on
    # line 2 (immediately after '#!...') or line 3 after a single blank line.
    if prefix == "#" and lines and lines[0].startswith("#!"):
        start = 1
        if start < len(lines) and lines[start].strip() == "":
            start += 1
        if lines[start : start + n] == expected:
            return True

    return False


def insert_license_header(content: str, prefix: str) -> str:
    newline = "\r\n" if "\r\n" in content and "\n" not in content.replace("\r\n", "") else "\n"
    header_block = newline.join(expected_header_lines(prefix)) + newline

    if prefix == "#" and content.startswith("#!"):
        first_nl = content.find("\n")
        if first_nl == -1:
            return content + newline + header_block
        shebang = content[: first_nl + 1]
        rest = content[first_nl + 1 :]
        sep = "" if (not rest or rest.startswith(("#", "\n", "\r\n"))) else newline
        return shebang + header_block + sep + rest

    return header_block + newline + content


def iter_source_files(root: Path) -> list[Path]:
    if root.is_file():
        return [root] if (not root.is_symlink() and comment_prefix(root) is not None) else []

    results: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(d for d in dirnames if d not in EXCLUDE_DIRS)
        base = Path(dirpath)
        for name in sorted(filenames):
            path = base / name
            if path.is_symlink() or not path.is_file():
                continue
            if comment_prefix(path) is not None:
                results.append(path)
    return results


def atomic_write(path: Path, text: str) -> None:
    st = path.stat()
    orig_mode = stat.S_IMODE(st.st_mode)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.tmp.", dir=str(path.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="") as f:
            f.write(text)
        os.chmod(tmp_path, orig_mode)
        os.replace(tmp_path, path)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Check or add MPL-2.0 license headers in source files."
    )
    parser.add_argument(
        "path",
        nargs="?",
        default=".",
        help="File or root directory to scan (default: .)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify headers without modifying files; exit 1 if any are missing.",
    )
    args = parser.parse_args(argv)

    root = Path(args.path)
    if not root.exists():
        print(f"Path does not exist: {root}", file=sys.stderr)
        return 2

    missing: list[Path] = []
    for path in iter_source_files(root):
        prefix = comment_prefix(path)
        assert prefix is not None
        try:
            content = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as exc:
            print(f"Could not read '{path}': {exc}", file=sys.stderr)
            continue

        if has_license_header(content, prefix):
            continue

        missing.append(path)
        if not args.check:
            updated = insert_license_header(content, prefix)
            try:
                atomic_write(path, updated)
                print(f"Updated: {path}")
            except OSError as exc:
                print(f"Could not update '{path}': {exc}", file=sys.stderr)
                return 1

    if args.check and missing:
        print("Files missing MPL-2.0 license header:", file=sys.stderr)
        for path in missing:
            print(f"  {path}", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
