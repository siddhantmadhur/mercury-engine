#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Run Mercury Engine benchmarks with profiling, captures, OS sampling, and flamegraphs.

Works on any Mercury project (.mproj file or project directory). Automatically
discovers maps, locates the project's built executable (or mercury_player),
collects structured JSON frame/GPU/CPU profiles, optionally samples OS CPU
call stacks (macOS `sample`), compares against a baseline run, and generates
interactive HTML/SVG flamegraphs via tools/flamegraph.py.

Examples:
  tools/benchmark.py ../MercuryBenchmarks
  tools/benchmark.py ../MercuryBenchmarks --maps sponza,exterior,san_miguel_full --sample
  tools/benchmark.py ../MercuryBenchmarks --compare ../MercuryBenchmarks/.mercury/bench/baseline
"""

import argparse
import datetime
import json
import os
import platform
import shutil
import subprocess
import sys
import time
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
ENGINE_ROOT = SCRIPT_DIR.parent


def resolve_project(project_arg: Path) -> tuple[Path, Path]:
    p = project_arg.resolve()
    if p.is_file() and p.suffix == ".mproj":
        return p.parent, p
    if p.is_dir():
        mprojs = sorted(p.glob("*.mproj"))
        if not mprojs:
            raise SystemExit(f"No .mproj file found in {p}")
        return p, mprojs[0]
    raise SystemExit(f"Project not found: {project_arg}")


def resolve_executable(project_root: Path, explicit_exe: str | None) -> Path:
    if explicit_exe:
        exe = Path(explicit_exe).resolve()
        if not exe.is_file():
            raise SystemExit(f"Executable not found: {exe}")
        return exe

    # Prefer the project's own built binary (includes project C++ scripts).
    for cfg in ("release", "relwithdebinfo", "debug"):
        bin_dir = project_root / ".mercury" / "build" / cfg / "bin"
        if bin_dir.is_dir():
            candidates = [
                f for f in sorted(bin_dir.iterdir())
                if f.is_file() and os.access(f, os.X_OK) and not f.name.endswith(".dSYM")
            ]
            if candidates:
                return candidates[0]

    # Fall back to engine's mercury_player.
    for cfg in ("release", "relwithdebinfo", "debug"):
        player = ENGINE_ROOT / "build" / cfg / "bin" / "mercury_player"
        if player.is_file() and os.access(player, os.X_OK):
            return player

    raise SystemExit(
        f"Could not find game binary in {project_root}/.mercury/build/*/bin or mercury_player in {ENGINE_ROOT}/build/*/bin.\n"
        f"Build the project first or pass --exe <path>."
    )


def discover_maps(project_root: Path, requested: list[str] | None) -> list[tuple[str, str]]:
    """Return list of (map_name, res://path)."""
    map_dirs = [
        (project_root / "Content" / "Maps", "res://Content/Maps"),
        (project_root / "maps", "res://maps"),
    ]
    found: dict[str, str] = {}
    for d, res_prefix in map_dirs:
        if d.is_dir():
            for mf in sorted(d.glob("*.mmap")):
                found.setdefault(mf.stem, f"{res_prefix}/{mf.name}")

    if not requested:
        # Put main menu last if present
        names = [n for n in sorted(found.keys()) if n != "main"]
        if "main" in found:
            names.append("main")
        return [(n, found[n]) for n in names]

    result = []
    for item in requested:
        if item.startswith("res://"):
            stem = Path(item.replace("res://", "")).stem
            result.append((stem, item))
        elif item in found:
            result.append((item, found[item]))
        elif item.endswith(".mmap") and Path(item).stem in found:
            stem = Path(item).stem
            result.append((stem, found[stem]))
        else:
            raise SystemExit(f"Map {item!r} not found. Available: {', '.join(sorted(found.keys()))}")
    return result


def run_map(
    exe: Path,
    mproj: Path,
    project_root: Path,
    map_name: str,
    map_res: str,
    run_dir: Path,
    warmup: int,
    frames: int,
    capture: bool,
    headless: bool,
    sample: bool,
    sample_seconds: int,
) -> dict | None:
    # Profiler constrains output paths inside project_root, so pass relative paths.
    rel_dir = run_dir.relative_to(project_root)
    txt_rel = rel_dir / f"{map_name}.txt"
    json_rel = rel_dir / f"{map_name}.json"
    png_rel = rel_dir / f"{map_name}.png"
    log_path = run_dir / f"{map_name}.log"

    env = os.environ.copy()
    env["MERCURY_FIXED_DT"] = "1"
    env["MERCURY_VSYNC"] = "0"
    env["MERCURY_BENCH_WARMUP"] = str(warmup)
    env["MERCURY_BENCH_FRAMES"] = str(frames)
    env["MERCURY_BENCH_OUT"] = str(txt_rel)
    env["MERCURY_BENCH_JSON_OUT"] = str(json_rel)
    if capture:
        env["MERCURY_BENCH_CAPTURE"] = str(png_rel)

    cmd = [str(exe), str(mproj), "--map", map_res, "--no-crash-reporting"]
    if headless:
        cmd.append("--headless")

    sample_proc = None
    with open(log_path, "w") as logf:
        proc = subprocess.Popen(cmd, env=env, stdout=logf, stderr=subprocess.STDOUT)
        if sample and platform.system() == "Darwin" and shutil.which("sample"):
            time.sleep(1.0)
            if proc.poll() is None:
                sample_out = run_dir / f"{map_name}.sample.txt"
                sample_proc = subprocess.Popen(
                    ["sample", str(proc.pid), str(sample_seconds), "-f", str(sample_out)],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
        rc = proc.wait()
        if sample_proc is not None:
            sample_proc.wait()

    json_abs = run_dir / f"{map_name}.json"
    if rc != 0 or not json_abs.exists():
        print(f"  [FAILED rc={rc}] see {log_path}")
        return None
    return json.loads(json_abs.read_text())


def print_table(results: list[tuple[str, dict]], compare_dir: Path | None):
    hdr = f"{'MAP':<18} {'FPS':>7} {'AVG ms':>8} {'P95 ms':>8} {'GPU ms':>8} {'BKND ms':>8} {'REND ms':>8} {'DRAWS':>6} {'LOAD ms':>8}"
    if compare_dir:
        hdr += f"  {'VS BASELINE':<18}"
    print()
    print(hdr)
    print("-" * len(hdr))
    for name, d in results:
        gpu = d.get("gpu_scopes", {}).get("gpu_frame", {}).get("avg_ms", 0.0)
        bknd = d.get("cpu_scopes", {}).get("backend_thread", {}).get("avg_ms", 0.0)
        rend = d.get("cpu_scopes", {}).get("render_scene", {}).get("avg_ms", 0.0)
        draws = int(d.get("counters", {}).get("draw_calls", 0))
        line = (
            f"{name:<18} {d.get('fps', 0.0):>7.1f} {d.get('avg_ms', 0.0):>8.2f} "
            f"{d.get('p95_ms', 0.0):>8.2f} {gpu:>8.2f} {bknd:>8.2f} {rend:>8.2f} "
            f"{draws:>6} {d.get('load_ms', 0.0):>8.0f}"
        )
        if compare_dir and (compare_dir / f"{name}.json").exists():
            base = json.loads((compare_dir / f"{name}.json").read_text())
            bfps = base.get("fps", 0.0)
            bgpu = base.get("gpu_scopes", {}).get("gpu_frame", {}).get("avg_ms", 0.0)
            parts = []
            if bfps > 0:
                parts.append(f"{d['fps']/bfps:.2f}x FPS")
            if bgpu > 0 and gpu > 0:
                parts.append(f"{bgpu/gpu:.2f}x GPU")
            line += "  " + ", ".join(parts)
        print(line)
    print()


def main():
    ap = argparse.ArgumentParser(description="Run Mercury Engine benchmarks with profiling and flamegraph generation.")
    ap.add_argument("project", type=Path, nargs="?", default=ENGINE_ROOT.parent / "MercuryBenchmarks",
                    help="Path to Mercury project directory or .mproj file (default: ../MercuryBenchmarks)")
    ap.add_argument("--exe", help="Explicit game executable or mercury_player path")
    ap.add_argument("--maps", help="Comma-separated list of map names or res:// paths (default: all maps)")
    ap.add_argument("--warmup", type=int, default=60, help="Warmup frames skipped after map load (default: 60)")
    ap.add_argument("--frames", type=int, default=240, help="Measured frames per map (default: 240)")
    ap.add_argument("--out", type=Path, help="Output directory (must be inside project or will be copied there)")
    ap.add_argument("--compare", type=Path, help="Baseline benchmark directory to compare against")
    ap.add_argument("--sample", action="store_true", help="Also capture OS CPU call-stack samples (macOS `sample`) for CPU flamegraphs")
    ap.add_argument("--sample-seconds", type=int, default=3, help="Duration in seconds for OS CPU sampling (default: 3)")
    ap.add_argument("--headless", action="store_true", help="Pass --headless to the player")
    ap.add_argument("--no-capture", action="store_true", help="Skip saving a screenshot PNG per map")
    args = ap.parse_args()

    project_root, mproj = resolve_project(args.project)
    exe = resolve_executable(project_root, args.exe)
    requested = [m.strip() for m in args.maps.split(",") if m.strip()] if args.maps else None
    maps = discover_maps(project_root, requested)
    if not maps:
        raise SystemExit(f"No maps found in {project_root}")

    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    internal_dir = project_root / ".mercury" / "bench" / stamp
    if args.out:
        out_resolved = args.out.resolve()
        try:
            out_resolved.relative_to(project_root)
            internal_dir = out_resolved
        except ValueError:
            pass
    internal_dir.mkdir(parents=True, exist_ok=True)

    print(f"Project:    {mproj}")
    print(f"Executable: {exe}")
    print(f"Maps:       {', '.join(n for n, _ in maps)}")
    print(f"Settings:   warmup={args.warmup} frames={args.frames} sample={args.sample}")
    print(f"Output:     {internal_dir}")
    print()

    results: list[tuple[str, dict]] = []
    for name, res_path in maps:
        print(f"==> {name} ({res_path}) ...", flush=True)
        d = run_map(
            exe=exe,
            mproj=mproj,
            project_root=project_root,
            map_name=name,
            map_res=res_path,
            run_dir=internal_dir,
            warmup=args.warmup,
            frames=args.frames,
            capture=not args.no_capture,
            headless=args.headless,
            sample=args.sample,
            sample_seconds=args.sample_seconds,
        )
        if d:
            results.append((name, d))
            gpu = d.get("gpu_scopes", {}).get("gpu_frame", {}).get("avg_ms", 0.0)
            print(f"    {d['fps']:.1f} fps | avg {d['avg_ms']:.2f} ms | gpu {gpu:.2f} ms | draws {int(d.get('counters', {}).get('draw_calls', 0))}")

    if not results:
        raise SystemExit("No maps produced benchmark output.")

    print_table(results, args.compare.resolve() if args.compare else None)

    # Generate interactive report & flamegraphs
    fg_cmd = [sys.executable, str(SCRIPT_DIR / "flamegraph.py"), str(internal_dir)]
    if args.compare:
        fg_cmd += ["--compare", str(args.compare.resolve())]
    subprocess.run(fg_cmd, check=True)

    # If user requested an external --out directory outside project_root, copy artifacts there.
    if args.out:
        out_resolved = args.out.resolve()
        if out_resolved != internal_dir:
            if out_resolved.exists():
                shutil.rmtree(out_resolved)
            shutil.copytree(internal_dir, out_resolved)
            print(f"Copied benchmark artifacts to: {out_resolved}")


if __name__ == "__main__":
    main()
