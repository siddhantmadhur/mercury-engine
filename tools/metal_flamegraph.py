#!/usr/bin/env python3
"""Generate interactive SVG flamegraphs for Mercury Engine CPU & Metal GPU profiles.

Supported inputs:
  1. Folded stacks from MERCURY_FLAMEGRAPH_OUT (.folded):
       python3 tools/flamegraph.py --folded bench.folded --out cpu_flame.svg --title "CPU Frame"
  2. macOS Instruments Metal System Trace XML (xctrace export metal-gpu-intervals):
       python3 tools/flamegraph.py --metal-xml gpu.xml --process mercurybenchmarks --out gpu_flame.svg
  3. macOS Instruments Time Profiler XML (xctrace export time-profile):
       python3 tools/flamegraph.py --cpu-xml cpu.xml --process mercurybenchmarks --min-sec 2.0 --out cpu_flame.svg
"""

import argparse
from collections import defaultdict
import html
import sys
import xml.etree.ElementTree as ET


def write_flamegraph_svg(title, folded_counts, out_path, unit="ms", scale=1.0, width=1280):
    root = {"name": "all", "value": 0.0, "children": {}}
    for stack, val in folded_counts.items():
        v = val * scale
        if v <= 0.0:
            continue
        root["value"] += v
        node = root
        for part in stack.split(";"):
            ch = node["children"].get(part)
            if ch is None:
                ch = {"name": part, "value": 0.0, "children": {}}
                node["children"][part] = ch
            ch["value"] += v
            node = ch

    rects = []
    max_depth = 0

    def walk(node, depth, x0):
        nonlocal max_depth
        max_depth = max(max_depth, depth)
        cur = x0
        for name in sorted(node["children"].keys()):
            ch = node["children"][name]
            w = ch["value"]
            rects.append((depth, cur, cur + w, name, w))
            walk(ch, depth + 1, cur)
            cur += w

    walk(root, 1, 0.0)
    total = root["value"] or 1.0

    row_h = 20
    pad_top = 48
    pad_bot = 24
    height = pad_top + (max_depth + 1) * row_h + pad_bot
    margin = 16
    inner_w = width - 2 * margin

    def color_for(name):
        if "EVSM" in name:
            return "#d9483b"
        if "SSR" in name:
            return "#e67e22"
        if "Shadow" in name:
            return "#c0392b"
        if "Color" in name or "render_scene" in name:
            return "#2980b9"
        if "SSAO" in name or "Structure" in name or "Separable" in name:
            return "#16a085"
        if any(k in name for k in ("TAA", "Bloom", "FSR", "colorGrading", "Post")):
            return "#8e44ad"
        if "wait_for_gpu" in name:
            return "#7f8c8d"
        h = sum(ord(c) * (i + 1) for i, c in enumerate(name))
        r = 175 + (h % 65)
        g = 85 + ((h * 3) % 105)
        b = 45 + ((h * 7) % 65)
        return f"rgb({r},{g},{b})"

    lines = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}">',
        '<style>'
        'text { font-family: -apple-system, BlinkMacSystemFont, "SF Mono", Menlo, monospace; font-size: 11px; fill: #111; }'
        '.title { font-size: 15px; font-weight: 700; fill: #111; }'
        '.sub { font-size: 11px; fill: #555; }'
        'rect { stroke: #fff; stroke-width: 0.6; }'
        'rect:hover { opacity: 0.85; }'
        '</style>',
        f'<rect x="0" y="0" width="{width}" height="{height}" fill="#fafafa" stroke="none"/>',
        f'<text class="title" x="{margin}" y="24">{html.escape(title)}</text>',
        f'<text class="sub" x="{margin}" y="40">Total: {total:.2f} {unit} (hover any bar for exact breakdown)</text>',
    ]
    y_root = height - pad_bot - row_h
    lines.append(
        f'<g><title>Total ({total:.2f} {unit})</title>'
        f'<rect x="{margin}" y="{y_root}" width="{inner_w:.2f}" height="{row_h - 1}" fill="#34495e" rx="2"/>'
        f'<text x="{margin + 5}" y="{y_root + 14}" style="fill:#fff;font-weight:600">Total ({total:.2f} {unit})</text></g>'
    )

    for depth, x0, x1, name, val in rects:
        px0 = margin + (x0 / total) * inner_w
        pw = ((x1 - x0) / total) * inner_w
        if pw < 0.8:
            continue
        py = height - pad_bot - (depth + 1) * row_h
        pct = 100.0 * val / total
        tip = f"{name} — {val:.3f} {unit} ({pct:.1f}%)"
        col = color_for(name)
        lines.append(
            f'<g><title>{html.escape(tip)}</title>'
            f'<rect x="{px0:.2f}" y="{py}" width="{pw:.2f}" height="{row_h - 1}" fill="{col}" rx="2"/>'
        )
        if pw > 42:
            max_chars = max(3, int((pw - 8) / 6.6))
            lbl = f"{name} ({val:.2f}{unit})"
            if len(lbl) > max_chars:
                lbl = (name[: max_chars - 1] + "…") if len(name) > max_chars else name
            lines.append(f'<text x="{px0 + 4:.2f}" y="{py + 14}" style="fill:#fff">{html.escape(lbl)}</text>')
        lines.append("</g>")
    lines.append("</svg>")
    with open(out_path, "w") as f:
        f.write("\n".join(lines))


def parse_xctrace_table(path):
    tree = ET.parse(path)
    root = tree.getroot()
    id_map = {}

    def index(el):
        if "id" in el.attrib:
            id_map[el.attrib["id"]] = el
        for ch in el:
            index(ch)

    index(root)

    def resolve(el):
        return id_map.get(el.attrib["ref"], el) if "ref" in el.attrib else el

    schema = root.find(".//schema")
    cols = [c.find("mnemonic").text for c in schema.findall("col")]
    rows = []
    for row in root.findall(".//row"):
        rows.append({col: resolve(ch) for col, ch in zip(cols, list(row))})
    return rows


def categorize_gpu_pass(pname):
    if "EVSM" in pname:
        return "Shadows;EVSM Gaussian Mipmap Pass"
    if "Shadow Pass" in pname:
        return "Shadows;Shadow Pass (Rasterize)"
    if "SSR Pass" in pname:
        return "Reflections (SSR);SSR Pass (Raymarch)"
    if "Gaussian Blur Pass" in pname:
        return "Reflections (SSR);SSR Roughness Mip Blur"
    if "Color Pass" in pname:
        return f"Main Shading;{pname}"
    if "SSAO" in pname or "Separable Blur" in pname:
        return f"Ambient Occlusion (GTAO);{pname}"
    if "Structure" in pname:
        return f"Depth Prepass (Structure);{pname}"
    if any(k in pname for k in ("TAA", "FSR", "colorGrading", "Bloom")):
        return f"Post-Processing;{pname}"
    if "blit" in pname.lower():
        return f"Transfers/Blits;{pname[:40]}"
    return f"Other;{pname[:40]}"


def load_folded(path):
    counts = defaultdict(float)
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or " " not in line:
                continue
            stack, val = line.rsplit(" ", 1)
            counts[stack] += float(val)
    return counts


def load_metal_xml(path, process_filter, min_frame, max_frame):
    rows = parse_xctrace_table(path)
    by_frame = defaultdict(list)
    for r in rows:
        proc = r.get("process")
        if proc is None or process_filter not in proc.attrib.get("fmt", ""):
            continue
        fr = r["frame-number"].attrib.get("fmt", "")
        if not fr.startswith("Frame "):
            continue
        by_frame[fr].append(r)

    steady = []
    for fr, frows in by_frame.items():
        n = int(fr.replace("Frame ", ""))
        if n < min_frame or (max_frame > 0 and n > max_frame):
            continue
        t0 = min(int(r["start"].text or 0) for r in frows)
        t1 = max(int(r["start"].text or 0) + int(r["duration"].text or 0) for r in frows)
        if (t1 - t0) / 1e6 > 200.0:
            continue
        steady.append(frows)

    nf = max(len(steady), 1)
    folded = defaultdict(float)
    for frows in steady:
        for r in frows:
            chan = r["channel-name"].attrib.get("fmt", "Other")
            dur_ms = int(r["duration"].text or 0) / 1e6
            lbl = r["event-label"].attrib.get("fmt", "").split(f"  ({process_filter}")[0].strip()
            pname = lbl.split(":", 1)[1] if ":" in lbl else lbl
            folded[f"{categorize_gpu_pass(pname)};{chan}"] += dur_ms / nf
    return folded, nf


def load_cpu_xml(path, process_filter, min_sec):
    rows = parse_xctrace_table(path)
    folded = defaultdict(float)
    min_ns = int(min_sec * 1e9)
    for r in rows:
        t_ns = int(r["time"].text or 0) if "time" in r and r["time"].text else 0
        if t_ns < min_ns:
            continue
        proc = r.get("process")
        if proc is None or process_filter not in proc.attrib.get("fmt", ""):
            continue
        bt = r.get("stack")
        if bt is None:
            continue
        thr = r["thread"].attrib.get("fmt", "").split(" (0x")[0]
        frames = [fr.attrib.get("name", "?") for fr in bt.findall("frame") if "name" in fr.attrib]
        if not frames:
            continue
        stack = ";".join([thr] + list(reversed(frames)))
        folded[stack] += 1.0
    return folded


def main():
    ap = argparse.ArgumentParser(description="Mercury Engine SVG Flamegraph Generator")
    ap.add_argument("--folded", help="Input folded stacks file (MERCURY_FLAMEGRAPH_OUT)")
    ap.add_argument("--metal-xml", help="Input xctrace metal-gpu-intervals XML")
    ap.add_argument("--cpu-xml", help="Input xctrace time-profile XML")
    ap.add_argument("--process", default="mercury", help="Process name substring filter")
    ap.add_argument("--min-frame", type=int, default=20)
    ap.add_argument("--max-frame", type=int, default=0)
    ap.add_argument("--min-sec", type=float, default=1.5)
    ap.add_argument("--title", default="Mercury Engine Flamegraph")
    ap.add_argument("--unit", default="ms")
    ap.add_argument("--scale", type=float, default=1.0)
    ap.add_argument("--out", required=True, help="Output SVG path")
    args = ap.parse_args()

    if args.folded:
        counts = load_folded(args.folded)
        write_flamegraph_svg(args.title, counts, args.out, unit=args.unit, scale=args.scale)
    elif args.metal_xml:
        counts, nf = load_metal_xml(args.metal_xml, args.process, args.min_frame, args.max_frame)
        write_flamegraph_svg(f"{args.title} ({nf} frames avg)", counts, args.out, unit="ms")
    elif args.cpu_xml:
        counts = load_cpu_xml(args.cpu_xml, args.process, args.min_sec)
        write_flamegraph_svg(args.title, counts, args.out, unit="samples")
    else:
        ap.error("Specify one of --folded, --metal-xml, or --cpu-xml")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
