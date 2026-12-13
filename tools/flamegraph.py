#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Generate interactive HTML/SVG flamegraphs and benchmark reports for Mercury Engine.

Supported inputs:
  - A Mercury MERCURY_BENCH_JSON_OUT JSON file (engine scope flamegraph + GPU/CPU summary)
  - A macOS `sample` output file (OS-level CPU call-stack flamegraph)
  - A Brendan Gregg folded-stack file (`frame1;frame2;frame3 42`)
  - A benchmark output directory (combined dashboard report.html + per-map flamegraphs)

Examples:
  tools/flamegraph.py bench_dir/sponza.json -o sponza_flamegraph.html
  tools/flamegraph.py bench_dir/sponza.json --svg sponza.svg
  tools/flamegraph.py /tmp/sample_exterior.txt -o exterior_cpu.html
  tools/flamegraph.py bench_dir/ --compare baseline_dir/ -o bench_dir/report.html
"""

import argparse
import html
import json
import os
import re
import sys
from pathlib import Path

IDLE_PATTERNS = (
    "__psynch_cvwait",
    "semaphore_wait_trap",
    "semaphore_timedwait_trap",
    "semaphore_wait_signal_trap",
    "__workq_kernreturn",
    "mach_msg2_trap",
    "mach_msg_trap",
    "__semwait_signal",
    "kevent",
    "kevent_id",
    "kevent64",
    "poll",
    "__select",
    "std::this_thread::sleep_for",
    "nanosleep",
    "__ulock_wait",
)

CATEGORY_COLORS = {
    "render": "#4f8ef7",
    "gpu": "#e85d75",
    "sync": "#e5a93c",
    "physics": "#50c878",
    "script": "#a77bfa",
    "ui": "#36c2cf",
    "input": "#f08c42",
    "cpu": "#7a8da8",
}


def color_for_name(name: str, category: str = "") -> str:
    if category in CATEGORY_COLORS:
        return CATEGORY_COLORS[category]
    low = name.lower()
    if "moltenvk" in low or "mvk" in low or "vk" in low:
        return "#e06c75"
    if "agx" in low or "metal" in low or "iogpu" in low:
        return "#d19a66"
    if "filament" in low:
        return "#61afef"
    if "mercury" in low:
        return "#98c379"
    if "vma" in low or "malloc" in low or "alloc" in low:
        return "#c678dd"
    h = 0
    for ch in name:
        h = (h * 31 + ord(ch)) & 0xFFFFFFFF
    hue = (h % 360)
    return f"hsl({hue}, 58%, 54%)"


def parse_macos_sample(path: Path, include_idle: bool = False) -> dict[str, int]:
    """Parse macOS `sample` Call graph text into folded stacks {stack_str: self_samples}."""
    text = path.read_text(errors="replace")
    lines = text.splitlines()
    in_graph = False
    # stack of (indent_col, label, total_count, children_sum)
    stack: list[list] = []
    folded: dict[str, int] = {}

    line_re = re.compile(r"^([\s|+!:]*?)(\d+)\s+(.*)$")
    thread_re = re.compile(r"^\s*(\d+)\s+Thread_(\S+)(.*)$")

    def flush_down_to(target_indent: int):
        while stack and stack[-1][0] >= target_indent:
            col, label, total, child_sum = stack.pop()
            self_cnt = max(0, total - child_sum)
            if self_cnt > 0:
                if include_idle or not any(p in label for p in IDLE_PATTERNS):
                    key = ";".join(item[1] for item in stack) + (";" if stack else "") + label
                    folded[key] = folded.get(key, 0) + self_cnt

    for raw in lines:
        if raw.startswith("Call graph:"):
            in_graph = True
            continue
        if not in_graph:
            continue
        if raw.startswith("Total number in stack") or raw.startswith("Sort by top of stack"):
            flush_down_to(-1)
            break
        if not raw.strip():
            continue

        tm = thread_re.match(raw)
        if tm:
            flush_down_to(-1)
            cnt = int(tm.group(1))
            tname = f"Thread_{tm.group(2)}{tm.group(3).strip()}"
            if len(tname) > 80:
                tname = tname[:77] + "..."
            stack.append([0, tname, cnt, 0])
            continue

        m = line_re.match(raw)
        if not m:
            continue
        prefix, cnt_s, rest = m.group(1), m.group(2), m.group(3).strip()
        indent = len(prefix)
        cnt = int(cnt_s)
        # Strip memory address / offset noise for cleaner stack grouping
        label = re.sub(r"\s+\+\s+\d+\s+\[0x[0-9a-fA-F,]+\].*$", "", rest)
        label = re.sub(r"\s+\[0x[0-9a-fA-F,]+\].*$", "", label)
        label = label.replace(";", ",")
        if len(label) > 140:
            label = label[:137] + "..."

        flush_down_to(indent)
        if stack:
            stack[-1][3] += cnt
        stack.append([indent, label, cnt, 0])

    flush_down_to(-1)
    return folded


def parse_folded_file(path: Path) -> dict[str, int]:
    folded: dict[str, int] = {}
    for line in path.read_text(errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.rsplit(" ", 1)
        if len(parts) != 2:
            continue
        try:
            cnt = int(float(parts[1]))
        except ValueError:
            continue
        if cnt > 0:
            folded[parts[0]] = folded.get(parts[0], 0) + cnt
    return folded


def folded_to_rects(folded: dict[str, int]):
    """Convert folded stacks into flamegraph rectangles: (depth, x0, x1, name, value)."""
    class Node:
        __slots__ = ("name", "value", "children")
        def __init__(self, name: str):
            self.name = name
            self.value = 0
            self.children: dict[str, "Node"] = {}

    root = Node("all")
    for stack_str, cnt in folded.items():
        if cnt <= 0:
            continue
        cur = root
        cur.value += cnt
        for frame in stack_str.split(";"):
            frame = frame.strip() or "?"
            nxt = cur.children.get(frame)
            if nxt is None:
                nxt = Node(frame)
                cur.children[frame] = nxt
            nxt.value += cnt
            cur = nxt

    rects = []
    max_depth = 0

    def walk(node: Node, depth: int, x: int):
        nonlocal max_depth
        max_depth = max(max_depth, depth)
        rects.append((depth, x, x + node.value, node.name, node.value))
        cx = x
        for child in sorted(node.children.values(), key=lambda c: (-c.value, c.name)):
            walk(child, depth + 1, cx)
            cx += child.value

    if root.value > 0:
        walk(root, 0, 0)
    return rects, root.value, max_depth


def render_svg_from_folded(folded: dict[str, int], title: str, width: int = 1280) -> str:
    rects, total, max_depth = folded_to_rects(folded)
    if total <= 0:
        return (
            f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="120">'
            f'<rect width="100%" height="100%" fill="#131722"/>'
            f'<text x="20" y="60" fill="#cdd6f4" font-family="monospace" font-size="16">'
            f'{html.escape(title)} (no active samples)</text></svg>'
        )
    row_h = 20
    pad_top = 44
    pad_bot = 24
    height = pad_top + (max_depth + 1) * row_h + pad_bot
    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" width="{width}" height="{height}">',
        '<style>text{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:11px;pointer-events:none} rect.f:hover{stroke:#fff;stroke-width:1.2}</style>',
        f'<rect width="{width}" height="{height}" fill="#0f1420"/>',
        f'<text x="14" y="26" fill="#e6edf7" font-size="15" font-weight="bold">{html.escape(title)} — {total:,} samples</text>',
    ]
    inner_w = width - 24
    for depth, x0, x1, name, val in rects:
        rx = 12.0 + (x0 / total) * inner_w
        rw = ((x1 - x0) / total) * inner_w
        if rw < 0.7:
            continue
        ry = height - pad_bot - (depth + 1) * row_h
        pct = 100.0 * val / total
        col = color_for_name(name)
        tip = f"{name} ({val:,} samples, {pct:.2f}%)"
        out.append(
            f'<g><title>{html.escape(tip)}</title>'
            f'<rect class="f" x="{rx:.2f}" y="{ry:.1f}" width="{max(rw - 0.5, 0.5):.2f}" height="{row_h - 2}" rx="2" fill="{col}"/>'
        )
        if rw > 42:
            max_chars = max(3, int((rw - 8) / 6.7))
            label = name if len(name) <= max_chars else name[: max_chars - 1] + "…"
            out.append(
                f'<text x="{rx + 4:.2f}" y="{ry + 13:.1f}" fill="#0b0f18">{html.escape(label)}</text>'
            )
        out.append("</g>")
    out.append("</svg>")
    return "\n".join(out)


def render_svg_from_bench_json(data: dict, title: str, which: str = "slowest_frame", width: int = 1280) -> str:
    fr = data.get(which) or data.get("latest_frame") or {}
    spans = fr.get("spans") or []
    total_us = max((fr.get("total_ms", 0.0) * 1000.0), 1.0)
    for sp in spans:
        total_us = max(total_us, sp.get("start_us", 0.0) + sp.get("duration_us", 0.0))
    max_depth = max((sp.get("depth", 0) for sp in spans), default=0)
    row_h = 24
    pad_top = 48
    pad_bot = 24
    height = pad_top + (max_depth + 2) * row_h + pad_bot
    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" width="{width}" height="{height}">',
        '<style>text{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:11px;pointer-events:none} rect.f:hover{stroke:#fff;stroke-width:1.2}</style>',
        f'<rect width="{width}" height="{height}" fill="#0f1420"/>',
        f'<text x="14" y="28" fill="#e6edf7" font-size="15" font-weight="bold">'
        f'{html.escape(title)} ({which}: frame #{fr.get("frame_index", 0)}, {fr.get("total_ms", 0.0):.3f} ms, avg {data.get("fps", 0.0):.1f} fps)</text>',
    ]
    inner_w = width - 24
    # Root frame bar at depth 0
    out.append(
        f'<g><title>Frame total: {total_us/1000.0:.3f} ms</title>'
        f'<rect class="f" x="12" y="{pad_top}" width="{inner_w}" height="{row_h - 2}" rx="3" fill="#2b354f"/>'
        f'<text x="18" y="{pad_top + 15}" fill="#e6edf7">Frame #{fr.get("frame_index", 0)} ({total_us/1000.0:.3f} ms)</text></g>'
    )
    for sp in spans:
        start = sp.get("start_us", 0.0)
        dur = sp.get("duration_us", 0.0)
        depth = sp.get("depth", 0) + 1
        rx = 12.0 + (start / total_us) * inner_w
        rw = (dur / total_us) * inner_w
        if rw < 0.8:
            continue
        ry = pad_top + depth * row_h
        name = sp.get("name", "?")
        cat = sp.get("category", "cpu")
        col = color_for_name(name, cat)
        pct = 100.0 * dur / total_us
        tip = f"{name} [{cat}] — {dur/1000.0:.3f} ms ({pct:.1f}%)"
        out.append(
            f'<g><title>{html.escape(tip)}</title>'
            f'<rect class="f" x="{rx:.2f}" y="{ry:.1f}" width="{max(rw - 0.6, 0.8):.2f}" height="{row_h - 2}" rx="2" fill="{col}"/>'
        )
        if rw > 44:
            max_chars = max(3, int((rw - 8) / 6.7))
            text = f"{name} ({dur/1000.0:.2f}ms)"
            if len(text) > max_chars:
                text = name if len(name) <= max_chars else name[: max_chars - 1] + "…"
            out.append(
                f'<text x="{rx + 4:.2f}" y="{ry + 15:.1f}" fill="#0b0f18">{html.escape(text)}</text>'
            )
        out.append("</g>")
    out.append("</svg>")
    return "\n".join(out)


def render_interactive_html_single(title: str, bench_data: dict | None = None, folded: dict[str, int] | None = None) -> str:
    payload = {"title": title, "bench": bench_data, "folded": folded or {}}
    payload_json = json.dumps(payload).replace("</", "<\\/")
    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8"/>
<title>{html.escape(title)} — Mercury Flamegraph</title>
<style>
  * {{ box-sizing: border-box; }}
  body {{ margin: 0; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; background: #0c101a; color: #e2e8f0; }}
  header {{ padding: 16px 24px; background: #131929; border-bottom: 1px solid #232d45; display: flex; flex-wrap: wrap; gap: 12px; align-items: center; justify-content: space-between; }}
  h1 {{ margin: 0; font-size: 18px; }}
  .controls {{ display: flex; gap: 8px; align-items: center; }}
  input, button, select {{ background: #1b2438; color: #e2e8f0; border: 1px solid #303d5c; border-radius: 6px; padding: 6px 10px; font-size: 13px; }}
  button {{ cursor: pointer; }} button:hover {{ background: #26334f; }}
  main {{ padding: 18px 24px; max-width: 1600px; margin: 0 auto; }}
  .cards {{ display: grid; grid-template-columns: repeat(auto-fit, minmax(150px, 1fr)); gap: 10px; margin-bottom: 18px; }}
  .card {{ background: #131929; border: 1px solid #232d45; border-radius: 8px; padding: 10px 14px; }}
  .card .label {{ font-size: 11px; color: #8c9bb8; text-transform: uppercase; letter-spacing: 0.05em; }}
  .card .val {{ font-size: 20px; font-weight: 700; margin-top: 2px; font-variant-numeric: tabular-nums; }}
  .panel {{ background: #131929; border: 1px solid #232d45; border-radius: 10px; padding: 14px; margin-bottom: 18px; }}
  .panel h2 {{ margin: 0 0 10px 0; font-size: 14px; color: #9db2d4; text-transform: uppercase; letter-spacing: 0.05em; }}
  #tooltip {{ position: fixed; pointer-events: none; background: rgba(10,14,24,0.95); border: 1px solid #4f8ef7; border-radius: 6px; padding: 6px 10px; font-size: 12px; font-family: ui-monospace, monospace; display: none; z-index: 999; max-width: 560px; word-break: break-word; }}
  canvas {{ width: 100%; display: block; border-radius: 6px; cursor: pointer; }}
  table {{ width: 100%; border-collapse: collapse; font-size: 13px; font-variant-numeric: tabular-nums; }}
  th, td {{ padding: 6px 10px; border-bottom: 1px solid #1e2840; text-align: left; }}
  th {{ color: #8c9bb8; font-weight: 600; }}
  td.num, th.num {{ text-align: right; }}
  .bar-bg {{ width: 140px; height: 8px; background: #1e2840; border-radius: 4px; overflow: hidden; display: inline-block; vertical-align: middle; }}
  .bar-fg {{ height: 100%; border-radius: 4px; }}
</style>
</head>
<body>
<header>
  <h1>{html.escape(title)}</h1>
  <div class="controls">
    <input id="search" type="text" placeholder="Search scope / symbol..."/>
    <button id="resetZoom">Reset Zoom</button>
  </div>
</header>
<main id="app"></main>
<div id="tooltip"></div>
<script>
const DATA = {payload_json};
const CAT_COLORS = {json.dumps(CATEGORY_COLORS)};
const tip = document.getElementById('tooltip');
let searchQuery = '';
const flameCharts = [];

function escHtml(s) {{
  return String(s)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}}

document.getElementById('resetZoom').addEventListener('click', () => {{
  for (const chart of flameCharts) chart.reset();
}});
document.getElementById('search').addEventListener('input', (e) => {{
  searchQuery = e.target.value.trim().toLowerCase();
  for (const chart of flameCharts) chart.render();
}});

function hashColor(name, cat) {{
  if (cat && CAT_COLORS[cat]) return CAT_COLORS[cat];
  const l = name.toLowerCase();
  if (l.includes('moltenvk') || l.includes('mvk') || l.includes('vk')) return '#e06c75';
  if (l.includes('agx') || l.includes('metal') || l.includes('iogpu')) return '#d19a66';
  if (l.includes('filament')) return '#61afef';
  if (l.includes('mercury')) return '#98c379';
  if (l.includes('vma') || l.includes('malloc')) return '#c678dd';
  let h = 0; for (let i=0;i<name.length;i++) h = (h*31 + name.charCodeAt(i))|0;
  return `hsl(${{Math.abs(h)%360}}, 58%, 54%)`;
}}

function drawFlameCanvas(canvas, items, total, unitLabel, bottomUp) {{
  const dpr = window.devicePixelRatio || 1;
  const maxDepth = items.reduce((m, r) => Math.max(m, r.depth), 0);
  const rowH = 22;
  const cssH = Math.max(120, (maxDepth + 2) * rowH + 16);
  const cssW = canvas.parentElement.clientWidth - 28;
  canvas.style.width = cssW + 'px';
  canvas.style.height = cssH + 'px';
  canvas.width = Math.floor(cssW * dpr);
  canvas.height = Math.floor(cssH * dpr);
  const ctx = canvas.getContext('2d');
  ctx.scale(dpr, dpr);

  let viewStart = 0, viewEnd = total;
  let renderedRects = [];

  function render() {{
    ctx.fillStyle = '#0f1420';
    ctx.fillRect(0, 0, cssW, cssH);
    const span = Math.max(viewEnd - viewStart, 1e-9);
    renderedRects = [];
    ctx.font = '11px ui-monospace, SFMono-Regular, Menlo, monospace';
    for (const r of items) {{
      if (r.x1 <= viewStart || r.x0 >= viewEnd) continue;
      const x = Math.max(0, (r.x0 - viewStart) / span * cssW);
      const x2 = Math.min(cssW, (r.x1 - viewStart) / span * cssW);
      const w = x2 - x;
      if (w < 0.7) continue;
      const y = bottomUp ? (cssH - 8 - (r.depth + 1) * rowH) : (8 + r.depth * rowH);
      const matched = searchQuery && r.name.toLowerCase().includes(searchQuery);
      ctx.fillStyle = matched ? '#ff38b8' : (searchQuery ? '#2d374e' : hashColor(r.name, r.cat));
      ctx.fillRect(x, y, Math.max(w - 0.8, 0.8), rowH - 2);
      if (w > 42) {{
        ctx.fillStyle = matched ? '#fff' : (searchQuery ? '#8a99b8' : '#0a0f1a');
        const maxChars = Math.floor((w - 8) / 6.7);
        let label = r.name;
        if (label.length > maxChars) label = label.slice(0, Math.max(1, maxChars - 1)) + '…';
        ctx.fillText(label, x + 4, y + 14);
      }}
      renderedRects.push({{ x, y, w, h: rowH - 2, r }});
    }}
  }}

  canvas.addEventListener('mousemove', (e) => {{
    const rect = canvas.getBoundingClientRect();
    const mx = e.clientX - rect.left, my = e.clientY - rect.top;
    const hit = renderedRects.find(b => mx >= b.x && mx <= b.x + b.w && my >= b.y && my <= b.y + b.h);
    if (!hit) {{ tip.style.display = 'none'; return; }}
    const val = hit.r.x1 - hit.r.x0;
    const pct = (100 * val / total).toFixed(2);
    tip.textContent = `${{hit.r.name}}${{hit.r.cat ? ' ['+hit.r.cat+']' : ''}} — ${{unitLabel(val)}} (${{pct}}%)`;
    tip.style.display = 'block';
    tip.style.left = Math.min(window.innerWidth - 360, e.clientX + 14) + 'px';
    tip.style.top = (e.clientY + 14) + 'px';
  }});
  canvas.addEventListener('mouseleave', () => tip.style.display = 'none');
  canvas.addEventListener('click', (e) => {{
    const rect = canvas.getBoundingClientRect();
    const mx = e.clientX - rect.left, my = e.clientY - rect.top;
    const hit = renderedRects.find(b => mx >= b.x && mx <= b.x + b.w && my >= b.y && my <= b.y + b.h);
    if (hit) {{ viewStart = hit.r.x0; viewEnd = hit.r.x1; render(); }}
  }});
  flameCharts.push({{
    reset: () => {{ viewStart = 0; viewEnd = total; render(); }},
    render,
  }});
  render();
}}

const app = document.getElementById('app');

if (DATA.bench) {{
  const b = DATA.bench;
  const gpu = (b.gpu_scopes && b.gpu_scopes.gpu_frame) ? b.gpu_scopes.gpu_frame.avg_ms : 0;
  const bknd = (b.cpu_scopes && b.cpu_scopes.backend_thread) ? b.cpu_scopes.backend_thread.avg_ms : 0;
  const cards = [
    ['FPS', (b.fps || 0).toFixed(1)],
    ['Avg Frame', (b.avg_ms || 0).toFixed(2) + ' ms'],
    ['P95 / Max', `${{(b.p95_ms||0).toFixed(2)}} / ${{(b.max_ms||0).toFixed(2)}} ms`],
    ['GPU Frame', gpu.toFixed(2) + ' ms'],
    ['Backend Thread', bknd.toFixed(2) + ' ms'],
    ['Draw Calls', Math.round((b.counters||{{}}).draw_calls || 0)],
    ['Meshes / Tex', `${{Math.round((b.counters||{{}}).meshes||0)}} / ${{Math.round((b.counters||{{}}).textures||0)}}`],
    ['Load Time', Math.round(b.load_ms || 0) + ' ms'],
  ];
  const cardEl = document.createElement('div');
  cardEl.className = 'cards';
  cardEl.innerHTML = cards.map(([l,v]) => `<div class="card"><div class="label">${{escHtml(l)}}</div><div class="val">${{escHtml(v)}}</div></div>`).join('');
  app.appendChild(cardEl);

  for (const key of ['slowest_frame', 'latest_frame']) {{
    const fr = b[key];
    if (!fr || !fr.spans || !fr.spans.length) continue;
    const p = document.createElement('div'); p.className = 'panel';
    p.innerHTML = `<h2>Engine Span Flamegraph — ${{escHtml(key.replace('_',' '))}} (Frame #${{escHtml(fr.frame_index)}}, ${{escHtml(fr.total_ms.toFixed(3))}} ms) — click any bar to zoom</h2><canvas></canvas>`;
    app.appendChild(p);
    let total = Math.max(fr.total_ms * 1000, 1);
    for (const s of fr.spans) total = Math.max(total, s.start_us + s.duration_us);
    const items = [{{ depth: 0, x0: 0, x1: total, name: `Frame #${{fr.frame_index}}`, cat: 'cpu' }}];
    for (const s of fr.spans) items.push({{ depth: s.depth + 1, x0: s.start_us, x1: s.start_us + s.duration_us, name: s.name, cat: s.category }});
    drawFlameCanvas(p.querySelector('canvas'), items, total, v => (v/1000).toFixed(3) + ' ms', false);
  }}

  const rows = [];
  for (const [k,v] of Object.entries(b.gpu_scopes || {{}})) rows.push(['gpu', k, v.avg_ms, v.max_ms]);
  for (const [k,v] of Object.entries(b.cpu_scopes || {{}})) rows.push(['cpu', k, v.avg_ms, v.max_ms]);
  rows.sort((a,c) => c[2] - a[2]);
  const maxAvg = Math.max(...rows.map(r => r[2]), 0.001);
  const tp = document.createElement('div'); tp.className = 'panel';
  tp.innerHTML = `<h2>Per-Scope Timings</h2><table><thead><tr><th>Kind</th><th>Scope</th><th class="num">Avg ms</th><th class="num">Max ms</th><th>Share</th></tr></thead><tbody>` +
    rows.map(([kind,name,avg,mx]) => `<tr><td>${{escHtml(kind)}}</td><td>${{escHtml(name)}}</td><td class="num">${{escHtml(avg.toFixed(3))}}</td><td class="num">${{escHtml(mx.toFixed(3))}}</td><td><span class="bar-bg"><span class="bar-fg" style="width:${{Math.min(100,100*avg/maxAvg).toFixed(1)}}%;background:${{kind==='gpu'?'#e85d75':'#4f8ef7'}}"></span></span></td></tr>`).join('') +
    `</tbody></table>`;
  app.appendChild(tp);
}}

if (DATA.folded && Object.keys(DATA.folded).length > 0) {{
  const root = {{ name: 'all', value: 0, children: new Map() }};
  for (const [stack, cnt] of Object.entries(DATA.folded)) {{
    root.value += cnt;
    let cur = root;
    for (const f of stack.split(';')) {{
      let ch = cur.children.get(f);
      if (!ch) {{ ch = {{ name: f, value: 0, children: new Map() }}; cur.children.set(f, ch); }}
      ch.value += cnt; cur = ch;
    }}
  }}
  const items = [];
  function walk(node, depth, x) {{
    items.push({{ depth, x0: x, x1: x + node.value, name: node.name, cat: '' }});
    let cx = x;
    const kids = [...node.children.values()].sort((a,b) => b.value - a.value);
    for (const k of kids) {{ walk(k, depth + 1, cx); cx += k.value; }}
  }}
  walk(root, 0, 0);
  const p = document.createElement('div'); p.className = 'panel';
  p.innerHTML = `<h2>CPU Call-Stack Sampling Flamegraph (${{escHtml(root.value.toLocaleString())}} active samples) — click any bar to zoom</h2><canvas></canvas>`;
  app.appendChild(p);
  drawFlameCanvas(p.querySelector('canvas'), items, root.value, v => `${{Math.round(v).toLocaleString()}} samples`, true);
}}
</script>
</body>
</html>
"""


def build_directory_report(bench_dir: Path, out_html: Path, compare_dir: Path | None = None, include_idle: bool = False):
    json_files = sorted(bench_dir.glob("*.json"))
    if not json_files:
        raise SystemExit(f"No benchmark .json files found in {bench_dir}")

    rows_html = []
    cards_html = []
    for jf in json_files:
        name = jf.stem
        data = json.loads(jf.read_text())
        sample_file = bench_dir / f"{name}.sample.txt"
        folded = parse_macos_sample(sample_file, include_idle=include_idle) if sample_file.exists() else None

        # Emit per-map interactive HTML + SVG flamegraphs next to report
        fg_html_path = bench_dir / f"{name}_flamegraph.html"
        fg_html_path.write_text(render_interactive_html_single(name, data, folded))
        fg_svg_path = bench_dir / f"{name}_flamegraph.svg"
        fg_svg_path.write_text(render_svg_from_bench_json(data, name))
        if folded:
            (bench_dir / f"{name}_cpu_flamegraph.svg").write_text(
                render_svg_from_folded(folded, f"{name} CPU Call-Stack Flamegraph")
            )

        fps = data.get("fps", 0.0)
        avg_ms = data.get("avg_ms", 0.0)
        p95_ms = data.get("p95_ms", 0.0)
        gpu_ms = data.get("gpu_scopes", {}).get("gpu_frame", {}).get("avg_ms", 0.0)
        bknd_ms = data.get("cpu_scopes", {}).get("backend_thread", {}).get("avg_ms", 0.0)
        rend_ms = data.get("cpu_scopes", {}).get("render_scene", {}).get("avg_ms", 0.0)
        draws = int(data.get("counters", {}).get("draw_calls", 0))
        load_ms = data.get("load_ms", 0.0)

        delta_html = ""
        if compare_dir and (compare_dir / f"{name}.json").exists():
            base = json.loads((compare_dir / f"{name}.json").read_text())
            base_fps = base.get("fps", 0.0)
            base_gpu = base.get("gpu_scopes", {}).get("gpu_frame", {}).get("avg_ms", 0.0)
            if base_fps > 0:
                ratio = fps / base_fps
                cls = "good" if ratio >= 1.05 else ("bad" if ratio <= 0.95 else "neutral")
                delta_html = f'<span class="badge {cls}">{ratio:.2f}x FPS</span>'
            if base_gpu > 0 and gpu_ms > 0:
                gratio = base_gpu / gpu_ms
                gcls = "good" if gratio >= 1.05 else ("bad" if gratio <= 0.95 else "neutral")
                delta_html += f' <span class="badge {gcls}">{gratio:.2f}x GPU</span>'

        rows_html.append(
            f"<tr><td><b>{html.escape(name)}</b> {delta_html}</td>"
            f"<td class='num'>{fps:.1f}</td>"
            f"<td class='num'>{avg_ms:.2f}</td>"
            f"<td class='num'>{p95_ms:.2f}</td>"
            f"<td class='num'>{gpu_ms:.2f}</td>"
            f"<td class='num'>{bknd_ms:.2f}</td>"
            f"<td class='num'>{rend_ms:.2f}</td>"
            f"<td class='num'>{draws:,}</td>"
            f"<td class='num'>{load_ms:.0f}</td>"
            f"<td><a href='{html.escape(fg_html_path.name)}'>Interactive</a> · "
            f"<a href='{html.escape(fg_svg_path.name)}'>SVG</a>"
            + (f" · <a href='{html.escape(name)}_cpu_flamegraph.svg'>CPU SVG</a>" if folded else "")
            + "</td></tr>"
        )

        png = bench_dir / f"{name}.png"
        if png.exists():
            cards_html.append(
                f"<div class='shot'><a href='{html.escape(fg_html_path.name)}'>"
                f"<img src='{html.escape(png.name)}' alt='{html.escape(name)}'/></a>"
                f"<div class='meta'><b>{html.escape(name)}</b> · {fps:.1f} FPS · GPU {gpu_ms:.2f} ms · {draws:,} draws</div></div>"
            )

    report = f"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"/>
<title>Mercury Benchmark Report — {html.escape(bench_dir.name)}</title>
<style>
  body {{ margin:0; font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif; background:#0c101a; color:#e2e8f0; }}
  header {{ padding:18px 28px; background:#131929; border-bottom:1px solid #232d45; }}
  h1 {{ margin:0; font-size:20px; }}
  main {{ padding:20px 28px; max-width:1500px; margin:0 auto; }}
  table {{ width:100%; border-collapse:collapse; background:#131929; border-radius:10px; overflow:hidden; font-size:13px; font-variant-numeric:tabular-nums; margin-bottom:24px; }}
  th, td {{ padding:9px 12px; border-bottom:1px solid #1f2942; text-align:left; }}
  th {{ background:#182138; color:#9db2d4; }}
  td.num, th.num {{ text-align:right; }}
  a {{ color:#6aa6ff; text-decoration:none; }} a:hover {{ text-decoration:underline; }}
  .badge {{ font-size:11px; padding:2px 6px; border-radius:4px; margin-left:4px; font-weight:600; }}
  .badge.good {{ background:#143d2b; color:#5ef0a5; }}
  .badge.bad {{ background:#421822; color:#ff7b8a; }}
  .badge.neutral {{ background:#222c45; color:#a8b5d1; }}
  .grid {{ display:grid; grid-template-columns:repeat(auto-fill, minmax(360px, 1fr)); gap:16px; }}
  .shot {{ background:#131929; border:1px solid #232d45; border-radius:10px; overflow:hidden; }}
  .shot img {{ width:100%; display:block; }}
  .shot .meta {{ padding:10px 12px; font-size:13px; color:#c8d3ea; }}
</style></head><body>
<header><h1>Mercury Benchmark &amp; Flamegraph Report — {html.escape(bench_dir.name)}</h1></header>
<main>
<table>
  <thead><tr><th>Map</th><th class="num">FPS</th><th class="num">Avg ms</th><th class="num">P95 ms</th><th class="num">GPU ms</th><th class="num">Backend ms</th><th class="num">Render CPU ms</th><th class="num">Draws</th><th class="num">Load ms</th><th>Flamegraphs</th></tr></thead>
  <tbody>{''.join(rows_html)}</tbody>
</table>
<div class="grid">{''.join(cards_html)}</div>
</main></body></html>
"""
    out_html.write_text(report)
    print(f"Wrote benchmark report: {out_html}")


def main():
    ap = argparse.ArgumentParser(description="Generate interactive HTML/SVG flamegraphs for Mercury Engine.")
    ap.add_argument("input", type=Path, help="Benchmark .json file, macOS sample .txt file, folded stacks file, or benchmark directory")
    ap.add_argument("-o", "--output", type=Path, help="Output HTML path (default: <input>_flamegraph.html or <dir>/report.html)")
    ap.add_argument("--svg", type=Path, help="Also write a standalone SVG flamegraph to this path")
    ap.add_argument("--folded", type=Path, help="Also write Brendan Gregg folded stacks to this path (for sample inputs)")
    ap.add_argument("--compare", type=Path, help="Baseline benchmark directory to compare against (directory mode)")
    ap.add_argument("--title", default="", help="Custom title for the flamegraph")
    ap.add_argument("--include-idle", action="store_true", help="Include idle/wait syscalls when parsing OS samples")
    args = ap.parse_args()

    inp: Path = args.input
    if not inp.exists():
        raise SystemExit(f"Input not found: {inp}")

    if inp.is_dir():
        out_html = args.output or (inp / "report.html")
        build_directory_report(inp, out_html, args.compare, include_idle=args.include_idle)
        return

    title = args.title or inp.stem
    bench_data = None
    folded = None

    if inp.suffix.lower() == ".json":
        bench_data = json.loads(inp.read_text())
        if args.svg:
            args.svg.write_text(render_svg_from_bench_json(bench_data, title))
            print(f"Wrote SVG flamegraph: {args.svg}")
    else:
        with inp.open(encoding="utf-8", errors="replace") as f:
            head = f.read(4096)
        if "Sampling process" in head[:512] or "Call graph:" in head:
            folded = parse_macos_sample(inp, include_idle=args.include_idle)
        else:
            folded = parse_folded_file(inp)
        if args.folded:
            lines = [f"{k} {v}" for k, v in sorted(folded.items(), key=lambda kv: -kv[1])]
            args.folded.write_text("\n".join(lines) + "\n")
            print(f"Wrote folded stacks: {args.folded}")
        if args.svg:
            args.svg.write_text(render_svg_from_folded(folded, title))
            print(f"Wrote SVG flamegraph: {args.svg}")

    out_html = args.output or inp.with_name(inp.stem + "_flamegraph.html")
    out_html.write_text(render_interactive_html_single(title, bench_data, folded))
    print(f"Wrote interactive flamegraph: {out_html}")


if __name__ == "__main__":
    main()
