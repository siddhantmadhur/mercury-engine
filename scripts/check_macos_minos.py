#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Verify that all Mach-O binaries and dylibs target macOS <= max-version.

Scans files and directory trees, inspects every Mach-O executable or shared
library with ``otool -l``, parses ``LC_BUILD_VERSION`` (``minos``) and
``LC_VERSION_MIN_MACOSX`` (``version``), and exits non-zero if any binary
requires a newer macOS version than allowed.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

MACHO_MAGICS = {
    b"\xfe\xed\xfa\xce",  # MH_MAGIC
    b"\xce\xfa\xed\xfe",  # MH_CIGAM
    b"\xfe\xed\xfa\xcf",  # MH_MAGIC_64
    b"\xcf\xfa\xed\xfe",  # MH_CIGAM_64
    b"\xca\xfe\xba\xbe",  # FAT_MAGIC
    b"\xbe\xba\xfe\xca",  # FAT_CIGAM
    b"\xca\xfe\xba\xbf",  # FAT_MAGIC_64
    b"\xbf\xba\xfe\xca",  # FAT_CIGAM_64
}


def parse_version(text: str) -> tuple[int, ...]:
    parts = [int(p) for p in text.strip().split(".") if p.isdigit()]
    while len(parts) < 3:
        parts.append(0)
    return tuple(parts[:3])


def is_macho(path: Path) -> bool:
    if path.is_symlink() or not path.is_file():
        return False
    # Skip static archives (.a) and object files (.o); we check linked images.
    if path.suffix in {".a", ".o", ".pcm", ".pch"}:
        return False
    try:
        with path.open("rb") as fh:
            magic = fh.read(4)
    except OSError:
        return False
    return magic in MACHO_MAGICS


def extract_minos_versions(path: Path) -> list[str]:
    proc = subprocess.run(
        ["otool", "-l", str(path)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"otool -l failed for {path}: {proc.stderr.strip()}")

    versions: list[str] = []
    in_build_version = False
    in_version_min = False
    is_macos_platform = True

    for raw_line in proc.stdout.splitlines():
        line = raw_line.strip()
        if line.startswith("cmd "):
            in_build_version = line == "cmd LC_BUILD_VERSION"
            in_version_min = line == "cmd LC_VERSION_MIN_MACOSX"
            is_macos_platform = True
            continue
        if in_build_version:
            if line.startswith("platform "):
                plat = line.split()[1].upper()
                is_macos_platform = plat in {"1", "MACOS"}
            elif line.startswith("minos ") and is_macos_platform:
                m = re.match(r"minos\s+([0-9]+(?:\.[0-9]+)*)", line)
                if m:
                    versions.append(m.group(1))
        elif in_version_min:
            if line.startswith("version "):
                m = re.match(r"version\s+([0-9]+(?:\.[0-9]+)*)", line)
                if m:
                    versions.append(m.group(1))
    return versions


def iter_macho_files(roots: list[Path]) -> list[Path]:
    found: list[Path] = []
    for root in roots:
        if root.is_file():
            if is_macho(root):
                found.append(root)
        elif root.is_dir():
            for dirpath, _dirnames, filenames in os.walk(root):
                for name in sorted(filenames):
                    p = Path(dirpath) / name
                    if is_macho(p):
                        found.append(p)
        else:
            raise FileNotFoundError(f"Path not found: {root}")
    return found


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--max-version",
        default="26.0",
        help="Maximum allowed macOS minos version (default: 26.0)",
    )
    parser.add_argument(
        "paths",
        nargs="+",
        help="Files or directories to scan for Mach-O binaries",
    )
    args = parser.parse_args()

    max_ver = parse_version(args.max_version)
    roots = [Path(p) for p in args.paths]
    macho_files = iter_macho_files(roots)
    if not macho_files:
        print("error: no Mach-O binaries found to check", file=sys.stderr)
        return 1

    offenders: list[tuple[Path, str]] = []
    checked = 0
    for path in macho_files:
        versions = extract_minos_versions(path)
        checked += 1
        for ver_str in versions:
            if parse_version(ver_str) > max_ver:
                offenders.append((path, ver_str))
        ver_display = ", ".join(versions) if versions else "none"
        print(f"  [ok] {path} (minos: {ver_display})" if all(
            parse_version(v) <= max_ver for v in versions
        ) else f"  [FAIL] {path} (minos: {ver_display}, max allowed: {args.max_version})")

    print(f"Checked {checked} Mach-O image(s) against max macOS {args.max_version}.")
    if offenders:
        print(
            f"error: {len(offenders)} bundled Mach-O image(s) require macOS > {args.max_version}:",
            file=sys.stderr,
        )
        for path, ver_str in offenders:
            print(f"  - {path}: minos {ver_str}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
