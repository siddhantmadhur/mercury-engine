#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Merge LLVM source-based coverage profiles and generate CI coverage reports.

Merges raw ``*.profraw`` files under ``<build-dir>/coverage/`` via
``llvm-profdata``, runs ``llvm-cov report`` restricted to ``mercury/`` and
``editor/``, prints ``C++ TOTAL COVERAGE: <XX.XX>%`` for GitLab CI parsing,
and optionally exports a Cobertura XML report for MR diff coverage highlights.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
from pathlib import Path

COVERAGE_BINARIES = (
    "mercury_test",
    "cooked_fbs_readers_test",
    "runtime_host_test",
    "mercury_model_cook_test",
    "example_projects_test",
    "renderer_smoke_test",
    "mercury_player",
    "mercury_runtime_host",
    "roll_a_ball",
)

ALLOWED_SOURCE_SUBDIRS = ("mercury", "runtime_host")
IGNORE_FILENAME_REGEX = r"(third_party|tests|build|_deps)/"


def find_llvm_tool(name: str) -> str:
    """Locate an LLVM binary on PATH or via ``xcrun --find`` on macOS."""
    found = shutil.which(name)
    if found:
        return found
    if sys.platform == "darwin" and shutil.which("xcrun"):
        proc = subprocess.run(
            ["xcrun", "--find", name],
            capture_output=True,
            text=True,
            check=False,
        )
        candidate = proc.stdout.strip()
        if proc.returncode == 0 and candidate and Path(candidate).is_file():
            return candidate
    raise FileNotFoundError(
        f"Could not locate '{name}' on PATH"
        + (" or via xcrun" if sys.platform == "darwin" else "")
    )


def collect_binaries(build_dir: Path) -> list[Path]:
    """Return existing built test/runtime binaries under ``<build-dir>/bin``."""
    bin_dir = build_dir / "bin"
    found: list[Path] = []
    for name in COVERAGE_BINARIES:
        for candidate in (bin_dir / name, bin_dir / f"{name}.exe"):
            if candidate.is_file():
                found.append(candidate)
                break
    return found


def collect_profraw_files(coverage_dir: Path) -> list[Path]:
    """Collect non-empty ``*.profraw`` files under ``coverage_dir``."""
    if not coverage_dir.is_dir():
        return []
    files: list[Path] = []
    for path in sorted(coverage_dir.rglob("*.profraw")):
        if not path.is_file():
            continue
        if path.stat().st_size == 0:
            print(f"Skipping empty profraw file: {path}", file=sys.stderr)
            continue
        files.append(path)
    return files


def merge_profraw_files(
    llvm_profdata: str, profraw_files: list[Path], output_path: Path
) -> None:
    """Merge profraw files into ``output_path``, skipping any corrupted inputs."""
    cmd = [llvm_profdata, "merge", "-sparse", "-o", str(output_path)] + [
        str(p) for p in profraw_files
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode == 0:
        return

    # Fall back to validating individual profraw files in case a subprocess
    # exited abruptly (e.g., SIGKILL during a test) and left a truncated file.
    print(
        f"Initial llvm-profdata merge failed ({proc.stderr.strip()}); "
        "filtering out invalid profraw files...",
        file=sys.stderr,
    )
    valid: list[Path] = []
    for path in profraw_files:
        check = subprocess.run(
            [llvm_profdata, "show", str(path)],
            capture_output=True,
            text=True,
            check=False,
        )
        if check.returncode == 0:
            valid.append(path)
        else:
            print(f"Skipping invalid profraw file: {path}", file=sys.stderr)

    if not valid:
        raise RuntimeError(
            f"llvm-profdata merge failed and no valid profraw files remained:\n{proc.stderr}"
        )

    retry_cmd = [llvm_profdata, "merge", "-sparse", "-o", str(output_path)] + [
        str(p) for p in valid
    ]
    subprocess.run(retry_cmd, check=True)


def build_object_args(binaries: list[Path]) -> list[str]:
    """Format positional + ``-object`` arguments expected by ``llvm-cov``."""
    args = [str(binaries[0])]
    for binary in binaries[1:]:
        args.extend(["-object", str(binary)])
    return args


def extract_total_line_coverage(report_text: str) -> float:
    """Extract the TOTAL line-coverage percentage from ``llvm-cov report``."""
    for raw_line in reversed(report_text.splitlines()):
        stripped = raw_line.strip()
        if not stripped.startswith("TOTAL"):
            continue
        parts = stripped.split()
        # Columns: TOTAL, Regions, Missed, Cover, Functions, Missed, Executed,
        #          Lines, Missed, Cover[, Branches, Missed, Cover]
        if len(parts) >= 10:
            line_cover_token = parts[9]
            if line_cover_token == "-":
                return 0.0
            match = re.fullmatch(r"(\d+(?:\.\d+)?)%", line_cover_token)
            if match:
                return float(match.group(1))
        percentages = re.findall(r"(\d+(?:\.\d+)?)%", stripped)
        if len(percentages) >= 3:
            return float(percentages[2])
        raise ValueError(f"Could not parse line coverage from TOTAL row: {stripped}")
    raise ValueError("Could not find TOTAL row in llvm-cov report output")


def normalize_relative_source_path(
    sf_path: str, source_root: Path, allowed_subdirs: tuple[str, ...]
) -> str | None:
    """Resolve ``sf_path`` relative to ``source_root`` if inside ``allowed_subdirs``."""
    raw = Path(sf_path)
    if not raw.is_absolute():
        raw = source_root / raw
    try:
        resolved = raw.resolve()
        rel = resolved.relative_to(source_root.resolve())
    except ValueError:
        return None
    if not rel.parts or rel.parts[0] not in allowed_subdirs:
        return None
    return rel.as_posix()


def parse_lcov(
    lcov_text: str,
    source_root: Path,
    allowed_subdirs: tuple[str, ...] = ALLOWED_SOURCE_SUBDIRS,
) -> dict[str, dict[int, int]]:
    """Parse LCOV ``SF:``/``DA:`` records into ``{rel_path: {line: hits}}``."""
    coverage: dict[str, dict[int, int]] = {}
    current_file: str | None = None

    for raw_line in lcov_text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        if line.startswith("SF:"):
            sf = line[3:].strip()
            current_file = normalize_relative_source_path(
                sf, source_root, allowed_subdirs
            )
            if current_file is not None and current_file not in coverage:
                coverage[current_file] = {}
        elif line == "end_of_record":
            current_file = None
        elif current_file is not None and line.startswith("DA:"):
            payload = line[3:].split(",")
            if len(payload) < 2:
                continue
            try:
                line_no = int(payload[0])
                hits = int(payload[1])
            except ValueError:
                continue
            if line_no <= 0:
                continue
            file_lines = coverage[current_file]
            file_lines[line_no] = file_lines.get(line_no, 0) + max(hits, 0)

    return {k: v for k, v in coverage.items() if v}


def build_cobertura_xml(
    file_coverage: dict[str, dict[int, int]], timestamp: int | None = None
) -> str:
    """Serialize ``{rel_path: {line: hits}}`` into a valid Cobertura XML document."""
    packages_map: dict[str, list[tuple[str, dict[int, int]]]] = {}
    total_valid = 0
    total_covered = 0

    for rel_path in sorted(file_coverage):
        lines_map = file_coverage[rel_path]
        pkg_name = os.path.dirname(rel_path) or "."
        packages_map.setdefault(pkg_name, []).append((rel_path, lines_map))
        total_valid += len(lines_map)
        total_covered += sum(1 for hits in lines_map.values() if hits > 0)

    overall_rate = (total_covered / total_valid) if total_valid > 0 else 0.0
    ts = int(time.time()) if timestamp is None else timestamp

    root = ET.Element(
        "coverage",
        {
            "line-rate": f"{overall_rate:.6f}",
            "branch-rate": "0.000000",
            "lines-covered": str(total_covered),
            "lines-valid": str(total_valid),
            "branches-covered": "0",
            "branches-valid": "0",
            "complexity": "0",
            "version": "1.9",
            "timestamp": str(ts),
        },
    )

    sources_el = ET.SubElement(root, "sources")
    source_el = ET.SubElement(sources_el, "source")
    source_el.text = "."

    packages_el = ET.SubElement(root, "packages")
    for pkg_name in sorted(packages_map):
        pkg_files = packages_map[pkg_name]
        pkg_valid = sum(len(lines) for _, lines in pkg_files)
        pkg_covered = sum(
            sum(1 for hits in lines.values() if hits > 0) for _, lines in pkg_files
        )
        pkg_rate = (pkg_covered / pkg_valid) if pkg_valid > 0 else 0.0

        pkg_el = ET.SubElement(
            packages_el,
            "package",
            {
                "name": pkg_name.replace("/", "."),
                "line-rate": f"{pkg_rate:.6f}",
                "branch-rate": "0.000000",
                "complexity": "0",
            },
        )
        classes_el = ET.SubElement(pkg_el, "classes")
        for rel_path, lines_map in pkg_files:
            cls_valid = len(lines_map)
            cls_covered = sum(1 for hits in lines_map.values() if hits > 0)
            cls_rate = (cls_covered / cls_valid) if cls_valid > 0 else 0.0

            cls_el = ET.SubElement(
                classes_el,
                "class",
                {
                    "name": os.path.basename(rel_path),
                    "filename": rel_path,
                    "line-rate": f"{cls_rate:.6f}",
                    "branch-rate": "0.000000",
                    "complexity": "0",
                },
            )
            ET.SubElement(cls_el, "methods")
            lines_el = ET.SubElement(cls_el, "lines")
            for line_no in sorted(lines_map):
                ET.SubElement(
                    lines_el,
                    "line",
                    {
                        "number": str(line_no),
                        "hits": str(lines_map[line_no]),
                        "branch": "false",
                    },
                )

    ET.indent(root, space="  ")
    body = ET.tostring(root, encoding="unicode")
    return (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        '<!DOCTYPE coverage SYSTEM "http://cobertura.sourceforge.net/xml/coverage-04.dtd">\n'
        f"{body}\n"
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Merge LLVM profraw profiles and generate C++ coverage reports."
    )
    parser.add_argument(
        "--build-dir",
        required=True,
        type=Path,
        help="CMake build directory (containing bin/ and coverage/).",
    )
    parser.add_argument(
        "--source-root",
        required=True,
        type=Path,
        help="Repository root directory (containing mercury/ and editor/).",
    )
    parser.add_argument(
        "--cobertura",
        type=Path,
        default=None,
        help="Optional output path for Cobertura XML coverage report.",
    )
    args = parser.parse_args(argv)

    build_dir = args.build_dir.resolve()
    source_root = args.source_root.resolve()
    coverage_dir = build_dir / "coverage"

    llvm_profdata = find_llvm_tool("llvm-profdata")
    llvm_cov = find_llvm_tool("llvm-cov")

    profraw_files = collect_profraw_files(coverage_dir)
    if not profraw_files:
        print(
            f"Error: no non-empty .profraw files found under {coverage_dir}",
            file=sys.stderr,
        )
        return 1

    binaries = collect_binaries(build_dir)
    if not binaries:
        print(
            f"Error: no Mercury coverage binaries found under {build_dir / 'bin'}",
            file=sys.stderr,
        )
        return 1

    source_dirs = [
        str(source_root / subdir)
        for subdir in ALLOWED_SOURCE_SUBDIRS
        if (source_root / subdir).is_dir()
    ]
    if not source_dirs:
        print(
            f"Error: none of {ALLOWED_SOURCE_SUBDIRS} found under {source_root}",
            file=sys.stderr,
        )
        return 1

    merged_profdata = coverage_dir / "merged.profdata"
    merge_profraw_files(llvm_profdata, profraw_files, merged_profdata)

    object_args = build_object_args(binaries)
    common_cov_args = [
        f"-instr-profile={merged_profdata}",
        f"-ignore-filename-regex={IGNORE_FILENAME_REGEX}",
        *object_args,
        "--",
        *source_dirs,
    ]

    report_proc = subprocess.run(
        [llvm_cov, "report", *common_cov_args],
        capture_output=True,
        text=True,
        check=True,
    )
    print(report_proc.stdout, end="")
    if report_proc.stderr:
        print(report_proc.stderr, end="", file=sys.stderr)

    total_pct = extract_total_line_coverage(report_proc.stdout)
    print(f"C++ TOTAL COVERAGE: {total_pct:.2f}%")

    if args.cobertura is not None:
        lcov_proc = subprocess.run(
            [llvm_cov, "export", "-format=lcov", *common_cov_args],
            capture_output=True,
            text=True,
            check=True,
        )
        if lcov_proc.stderr:
            print(lcov_proc.stderr, end="", file=sys.stderr)
        parsed = parse_lcov(lcov_proc.stdout, source_root)
        xml_text = build_cobertura_xml(parsed)
        out_path = args.cobertura
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(xml_text, encoding="utf-8")
        print(
            f"Wrote Cobertura XML ({len(parsed)} files) to {out_path}",
            file=sys.stderr,
        )

    return 0


if __name__ == "__main__":
    sys.exit(main())
