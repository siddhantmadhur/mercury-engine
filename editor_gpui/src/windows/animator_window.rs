// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Separate native OS window for the Animator Controller (.manim) visual state
//! machine editor (Unity-style graph navigation, nodes, transitions, parameters,
//! layers, and Inspector).

use std::cell::Cell;
use std::collections::HashMap;
use std::rc::Rc;

use crate::ffi::{AnimTransition, AnimatorState};
use crate::store::EditorStore;
use crate::theme::{
    self, accent_badge, badge, ghost_btn, icon, icon_btn, icons, meta_text, switch, vdivider,
};
use gpui::{
    App, AppContext, Bounds, Context, Entity, FocusHandle, Focusable, FontWeight, Hsla,
    InteractiveElement, IntoElement, KeyDownEvent, KeyUpEvent, MouseButton, MouseDownEvent,
    MouseMoveEvent, MouseUpEvent, ParentElement, PathBuilder, Pixels, Render, ScrollDelta,
    ScrollWheelEvent, StatefulInteractiveElement, Styled, Window, WindowBounds, WindowOptions,
    canvas, div, point, prelude::FluentBuilder as _, px, rgb, rgba, size,
};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::menu::{ContextMenuExt as _, DropdownMenu as _, PopupMenuItem};
use gpui_component::{Root, Sizable as _, TitleBar};

// ------------------------------------------------------------------ Constants

pub(crate) const NODE_W: f32 = 168.0;
pub(crate) const NODE_H: f32 = 48.0;
const NODE_RADIUS: f32 = 7.0;
const PORT_SIZE: f32 = 10.0;

pub(crate) const MIN_ZOOM: f32 = 0.25;
pub(crate) const MAX_ZOOM: f32 = 2.5;
pub(crate) const GRID_SPACING: f32 = 20.0;
const GRID_MAJOR_EVERY: i32 = 5;
pub(crate) const EDGE_PARALLEL_OFFSET: f32 = 16.0;
pub(crate) const EDGE_HIT_TOLERANCE_PX: f32 = 10.0;
const ARROW_LEN: f32 = 9.0;
const ARROW_HALF_W: f32 = 4.75;
const SELF_LOOP_OFFSET: f32 = 34.0;
const DRAG_CLICK_SLOP_PX: f32 = 4.0;

// ------------------------------------------------------ Condition Mode Helper

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ConditionMode {
    If,
    IfNot,
    Greater,
    Less,
    Equals,
    NotEqual,
}

impl ConditionMode {
    /// Parses both C++ `AnimatorWindow::ConditionModeLabel()` values
    /// (e.g. `"If (true)"`, `"Greater (>)"`) and short labels (`"If"`, `"Greater"`).
    pub(crate) fn from_label(s: &str) -> Self {
        match s.trim() {
            "If (true)" | "If" | "if" => Self::If,
            "If Not (false)" | "IfNot" | "If Not" | "ifnot" => Self::IfNot,
            "Greater (>)" | "Greater" | "greater" => Self::Greater,
            "Less (<)" | "Less" | "less" => Self::Less,
            "Equals (==)" | "Equals" | "equals" => Self::Equals,
            "Not Equal (!=)" | "NotEqual" | "Not Equal" | "notequal" => Self::NotEqual,
            _ => Self::If,
        }
    }

    pub(crate) const fn mode_id(self) -> i32 {
        match self {
            Self::If => 0,
            Self::IfNot => 1,
            Self::Greater => 2,
            Self::Less => 3,
            Self::Equals => 4,
            Self::NotEqual => 5,
        }
    }

    pub(crate) const fn label(self) -> &'static str {
        match self {
            Self::If => "If (true)",
            Self::IfNot => "If Not (false)",
            Self::Greater => "Greater (>)",
            Self::Less => "Less (<)",
            Self::Equals => "Equals (==)",
            Self::NotEqual => "Not Equal (!=)",
        }
    }

    pub(crate) fn valid_for_param_type(param_type: &str) -> &'static [Self] {
        match param_type {
            "Bool" | "Trigger" => &[Self::If, Self::IfNot],
            "Float" => &[Self::Greater, Self::Less],
            "Int" => &[Self::Greater, Self::Less, Self::Equals, Self::NotEqual],
            _ => &[
                Self::If,
                Self::IfNot,
                Self::Greater,
                Self::Less,
                Self::Equals,
                Self::NotEqual,
            ],
        }
    }

    pub(crate) const fn uses_threshold(self) -> bool {
        matches!(
            self,
            Self::Greater | Self::Less | Self::Equals | Self::NotEqual
        )
    }
}

fn param_type_id(param_type: &str) -> i32 {
    match param_type {
        "Int" => 1,
        "Bool" => 2,
        "Trigger" => 3,
        _ => 0,
    }
}

fn param_type_short(param_type: &str) -> &'static str {
    match param_type {
        "Int" => "I",
        "Bool" => "B",
        "Trigger" => "T",
        _ => "F",
    }
}

fn param_type_color(param_type: &str) -> Hsla {
    match param_type {
        "Int" => theme::info_tint(),
        "Bool" => theme::warn_tint(),
        "Trigger" => theme::success(),
        _ => theme::accent_text(),
    }
}

// --------------------------------------------------- Pure Graph Geometry Math

#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) enum EdgeGeometry {
    Line {
        start: (f32, f32),
        end: (f32, f32),
        mid: (f32, f32),
        arrow_dir: (f32, f32),
    },
    Quad {
        start: (f32, f32),
        control: (f32, f32),
        end: (f32, f32),
        mid: (f32, f32),
        arrow_dir: (f32, f32),
    },
    SelfLoop {
        p0: (f32, f32),
        c1: (f32, f32),
        c2: (f32, f32),
        p3: (f32, f32),
        mid: (f32, f32),
        arrow_dir: (f32, f32),
    },
}

impl EdgeGeometry {
    pub(crate) fn mid(self) -> (f32, f32) {
        match self {
            Self::Line { mid, .. } | Self::Quad { mid, .. } | Self::SelfLoop { mid, .. } => mid,
        }
    }

    pub(crate) fn end_and_dir(self) -> ((f32, f32), (f32, f32)) {
        match self {
            Self::Line { end, arrow_dir, .. } | Self::Quad { end, arrow_dir, .. } => {
                (end, arrow_dir)
            }
            Self::SelfLoop { p3, arrow_dir, .. } => (p3, arrow_dir),
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct EdgeSlot {
    /// Perpendicular offset in graph space (positive/negative).
    pub offset: f32,
    /// Slot index among self-loops on the same node.
    pub self_slot: usize,
}

#[inline]
pub(crate) fn screen_to_graph(
    sx: f32,
    sy: f32,
    origin: (f32, f32),
    pan: (f32, f32),
    zoom: f32,
) -> (f32, f32) {
    let z = zoom.max(1e-4);
    ((sx - origin.0 - pan.0) / z, (sy - origin.1 - pan.1) / z)
}

#[inline]
pub(crate) fn graph_to_screen(
    gx: f32,
    gy: f32,
    origin: (f32, f32),
    pan: (f32, f32),
    zoom: f32,
) -> (f32, f32) {
    (origin.0 + pan.0 + gx * zoom, origin.1 + pan.1 + gy * zoom)
}

/// Adjusts pan so the graph point under `cursor_local` (relative to canvas
/// origin) stays pinned at the same screen pixel when zooming.
pub(crate) fn zoom_at_point(
    pan: (f32, f32),
    old_zoom: f32,
    cursor_local: (f32, f32),
    new_zoom: f32,
) -> ((f32, f32), f32) {
    let nz = new_zoom.clamp(MIN_ZOOM, MAX_ZOOM);
    let oz = old_zoom.max(1e-4);
    let gx = (cursor_local.0 - pan.0) / oz;
    let gy = (cursor_local.1 - pan.1) / oz;
    ((cursor_local.0 - gx * nz, cursor_local.1 - gy * nz), nz)
}

#[inline]
pub(crate) fn snap_pos(x: f32, y: f32, enabled: bool) -> (f32, f32) {
    if !enabled {
        return (x, y);
    }
    (
        (x / GRID_SPACING).round() * GRID_SPACING,
        (y / GRID_SPACING).round() * GRID_SPACING,
    )
}

/// Computes `(pan, zoom)` to frame all given top-left node positions inside
/// a canvas viewport with comfortable padding.
pub(crate) fn frame_all_view(
    node_positions: &[(f32, f32)],
    viewport_w: f32,
    viewport_h: f32,
) -> ((f32, f32), f32) {
    if node_positions.is_empty() || viewport_w <= 1.0 || viewport_h <= 1.0 {
        return ((40.0, 40.0), 1.0);
    }
    let mut min_x = f32::INFINITY;
    let mut min_y = f32::INFINITY;
    let mut max_x = f32::NEG_INFINITY;
    let mut max_y = f32::NEG_INFINITY;
    for &(x, y) in node_positions {
        min_x = min_x.min(x);
        min_y = min_y.min(y);
        max_x = max_x.max(x + NODE_W);
        max_y = max_y.max(y + NODE_H);
    }
    let pad = 64.0;
    let content_w = (max_x - min_x).max(NODE_W);
    let content_h = (max_y - min_y).max(NODE_H);
    let zx = (viewport_w - pad * 2.0).max(64.0) / content_w;
    let zy = (viewport_h - pad * 2.0).max(64.0) / content_h;
    let zoom = zx.min(zy).clamp(MIN_ZOOM, 1.15);
    let cx = (min_x + max_x) * 0.5;
    let cy = (min_y + max_y) * 0.5;
    let pan_x = viewport_w * 0.5 - cx * zoom;
    let pan_y = viewport_h * 0.5 - cy * zoom;
    ((pan_x, pan_y), zoom)
}

fn normalize(dx: f32, dy: f32) -> (f32, f32) {
    let len = (dx * dx + dy * dy).sqrt();
    if len <= 1e-5 {
        (1.0, 0.0)
    } else {
        (dx / len, dy / len)
    }
}

/// Intersects a ray starting at rectangle center `(cx, cy)` along unit vector
/// `(dx, dy)` with the axis-aligned rectangle of half-extents `(half_w, half_h)`.
pub(crate) fn clip_ray_to_rect(
    cx: f32,
    cy: f32,
    dx: f32,
    dy: f32,
    half_w: f32,
    half_h: f32,
) -> (f32, f32) {
    let (ux, uy) = normalize(dx, dy);
    let tx = if ux.abs() > 1e-5 {
        half_w / ux.abs()
    } else {
        f32::INFINITY
    };
    let ty = if uy.abs() > 1e-5 {
        half_h / uy.abs()
    } else {
        f32::INFINITY
    };
    let t = tx.min(ty);
    (cx + ux * t, cy + uy * t)
}

/// Computes distinct perpendicular offsets so bidirectional (`A->B` and `B->A`)
/// and parallel (`A->B` #1, #2) transitions never stack on top of each other.
pub(crate) fn compute_edge_slots(transitions: &[AnimTransition]) -> Vec<EdgeSlot> {
    let mut pair_dirs: HashMap<(i32, i32), (Vec<usize>, Vec<usize>)> = HashMap::new();
    let mut self_counts: HashMap<i32, usize> = HashMap::new();
    let mut slots = vec![
        EdgeSlot {
            offset: 0.0,
            self_slot: 0,
        };
        transitions.len()
    ];

    for (idx, tr) in transitions.iter().enumerate() {
        if tr.from == tr.to {
            let slot = self_counts.entry(tr.from).or_insert(0);
            slots[idx].self_slot = *slot;
            *slot += 1;
            continue;
        }
        let key = (tr.from.min(tr.to), tr.from.max(tr.to));
        let entry = pair_dirs.entry(key).or_default();
        if tr.from < tr.to {
            entry.0.push(idx);
        } else {
            entry.1.push(idx);
        }
    }

    for (fwd, rev) in pair_dirs.values() {
        let bidir = !fwd.is_empty() && !rev.is_empty();
        if !bidir {
            let list = if !fwd.is_empty() { fwd } else { rev };
            let n = list.len();
            if n == 1 {
                slots[list[0]].offset = 0.0;
            } else {
                let half = (n as f32 - 1.0) * 0.5;
                for (i, &ti) in list.iter().enumerate() {
                    slots[ti].offset = (i as f32 - half) * EDGE_PARALLEL_OFFSET;
                }
            }
        } else {
            // Forward (from < to) bows to one side (+), reverse (from > to) bows
            // to the opposite side (-) relative to the canonical (min -> max) normal.
            for (i, &ti) in fwd.iter().enumerate() {
                slots[ti].offset = (i as f32 + 0.75) * EDGE_PARALLEL_OFFSET;
            }
            for (i, &ti) in rev.iter().enumerate() {
                slots[ti].offset = -((i as f32 + 0.75) * EDGE_PARALLEL_OFFSET);
            }
        }
    }

    slots
}

pub(crate) fn compute_edge_geometry(
    from: i32,
    to: i32,
    from_center: (f32, f32),
    to_center: (f32, f32),
    slot: EdgeSlot,
) -> EdgeGeometry {
    if from == to {
        let extra = slot.self_slot as f32 * 18.0;
        let top = from_center.1 - NODE_H * 0.5;
        let p0 = (from_center.0 + 18.0, top);
        let p3 = (from_center.0 + 52.0, top);
        let loop_h = SELF_LOOP_OFFSET + extra;
        let c1 = (p0.0, top - loop_h);
        let c2 = (p3.0 + 18.0 + extra * 0.4, top - loop_h);
        // Cubic Bezier midpoint at t = 0.5
        let mid = eval_cubic(p0, c1, c2, p3, 0.5);
        // Incoming tangent at t = 1 is p3 - c2
        let arrow_dir = normalize(p3.0 - c2.0, p3.1 - c2.1);
        return EdgeGeometry::SelfLoop {
            p0,
            c1,
            c2,
            p3,
            mid,
            arrow_dir,
        };
    }

    let hw = NODE_W * 0.5 + 1.5;
    let hh = NODE_H * 0.5 + 1.5;

    if slot.offset.abs() < 0.01 {
        let dir = normalize(to_center.0 - from_center.0, to_center.1 - from_center.1);
        let start = clip_ray_to_rect(from_center.0, from_center.1, dir.0, dir.1, hw, hh);
        let end = clip_ray_to_rect(to_center.0, to_center.1, -dir.0, -dir.1, hw, hh);
        let mid = ((start.0 + end.0) * 0.5, (start.1 + end.1) * 0.5);
        return EdgeGeometry::Line {
            start,
            end,
            mid,
            arrow_dir: dir,
        };
    }

    // Use canonical normal directed from min(from, to) -> max(from, to) so
    // opposite directions deterministically separate on opposite sides.
    let (canon_dx, canon_dy) = if from < to {
        (to_center.0 - from_center.0, to_center.1 - from_center.1)
    } else {
        (from_center.0 - to_center.0, from_center.1 - to_center.1)
    };
    let (cux, cuy) = normalize(canon_dx, canon_dy);
    let nx = -cuy;
    let ny = cux;

    // Slight endpoint shift perpendicular to the edge keeps arrowheads clearly
    // separated on node borders too.
    let end_shift = slot.offset * 0.45;
    let ctrl_shift = slot.offset * 1.9;
    let raw_mid = (
        (from_center.0 + to_center.0) * 0.5 + nx * ctrl_shift,
        (from_center.1 + to_center.1) * 0.5 + ny * ctrl_shift,
    );
    let start_aim = normalize(
        raw_mid.0 - (from_center.0 + nx * end_shift),
        raw_mid.1 - (from_center.1 + ny * end_shift),
    );
    let end_aim = normalize(
        raw_mid.0 - (to_center.0 + nx * end_shift),
        raw_mid.1 - (to_center.1 + ny * end_shift),
    );
    let start = clip_ray_to_rect(
        from_center.0,
        from_center.1,
        start_aim.0 + nx * (end_shift / NODE_W),
        start_aim.1 + ny * (end_shift / NODE_W),
        hw,
        hh,
    );
    let end = clip_ray_to_rect(
        to_center.0,
        to_center.1,
        end_aim.0 + nx * (end_shift / NODE_W),
        end_aim.1 + ny * (end_shift / NODE_W),
        hw,
        hh,
    );
    let control = (
        (start.0 + end.0) * 0.5 + nx * ctrl_shift,
        (start.1 + end.1) * 0.5 + ny * ctrl_shift,
    );
    let mid = eval_quad(start, control, end, 0.5);
    let arrow_dir = normalize(end.0 - control.0, end.1 - control.1);
    EdgeGeometry::Quad {
        start,
        control,
        end,
        mid,
        arrow_dir,
    }
}

fn eval_quad(p0: (f32, f32), p1: (f32, f32), p2: (f32, f32), t: f32) -> (f32, f32) {
    let u = 1.0 - t;
    (
        u * u * p0.0 + 2.0 * u * t * p1.0 + t * t * p2.0,
        u * u * p0.1 + 2.0 * u * t * p1.1 + t * t * p2.1,
    )
}

fn eval_cubic(
    p0: (f32, f32),
    p1: (f32, f32),
    p2: (f32, f32),
    p3: (f32, f32),
    t: f32,
) -> (f32, f32) {
    let u = 1.0 - t;
    let uu = u * u;
    let tt = t * t;
    (
        uu * u * p0.0 + 3.0 * uu * t * p1.0 + 3.0 * u * tt * p2.0 + tt * t * p3.0,
        uu * u * p0.1 + 3.0 * uu * t * p1.1 + 3.0 * u * tt * p2.1 + tt * t * p3.1,
    )
}

pub(crate) fn sample_edge_polyline(geom: EdgeGeometry, steps: usize) -> Vec<(f32, f32)> {
    match geom {
        EdgeGeometry::Line { start, end, .. } => vec![start, end],
        EdgeGeometry::Quad {
            start,
            control,
            end,
            ..
        } => {
            let n = steps.max(4);
            (0..=n)
                .map(|i| eval_quad(start, control, end, i as f32 / n as f32))
                .collect()
        }
        EdgeGeometry::SelfLoop { p0, c1, c2, p3, .. } => {
            let n = steps.max(8);
            (0..=n)
                .map(|i| eval_cubic(p0, c1, c2, p3, i as f32 / n as f32))
                .collect()
        }
    }
}

pub(crate) fn point_to_segment_dist(
    px: f32,
    py: f32,
    ax: f32,
    ay: f32,
    bx: f32,
    by: f32,
) -> f32 {
    let abx = bx - ax;
    let aby = by - ay;
    let ab_len_sq = abx * abx + aby * aby;
    if ab_len_sq <= 1e-6 {
        return ((px - ax).powi(2) + (py - ay).powi(2)).sqrt();
    }
    let t = (((px - ax) * abx + (py - ay) * aby) / ab_len_sq).clamp(0.0, 1.0);
    let qx = ax + t * abx;
    let qy = ay + t * aby;
    ((px - qx).powi(2) + (py - qy).powi(2)).sqrt()
}

pub(crate) fn point_to_edge_dist(px: f32, py: f32, geom: EdgeGeometry) -> f32 {
    let pts = sample_edge_polyline(geom, 18);
    let mut best = f32::INFINITY;
    for w in pts.windows(2) {
        let d = point_to_segment_dist(px, py, w[0].0, w[0].1, w[1].0, w[1].1);
        if d < best {
            best = d;
        }
    }
    best
}

pub(crate) fn hit_test_transitions<F>(
    cursor_graph: (f32, f32),
    transitions: &[AnimTransition],
    center_of: F,
    zoom: f32,
) -> Option<usize>
where
    F: Fn(i32) -> Option<(f32, f32)>,
{
    let slots = compute_edge_slots(transitions);
    let tol_graph = EDGE_HIT_TOLERANCE_PX / zoom.max(MIN_ZOOM);
    let mut best: Option<(usize, f32)> = None;
    for (i, tr) in transitions.iter().enumerate() {
        let (Some(fc), Some(tc)) = (center_of(tr.from), center_of(tr.to)) else {
            continue;
        };
        let geom = compute_edge_geometry(tr.from, tr.to, fc, tc, slots[i]);
        let d = point_to_edge_dist(cursor_graph.0, cursor_graph.1, geom);
        if d <= tol_graph && best.is_none_or(|(_, bd)| d < bd) {
            best = Some((i, d));
        }
    }
    best.map(|(idx, _)| idx)
}

fn node_center_from_anim(anim: &AnimatorState, idx: i32) -> Option<(f32, f32)> {
    if idx == -1 {
        Some((
            anim.any_state_pos[0] + NODE_W * 0.5,
            anim.any_state_pos[1] + NODE_H * 0.5,
        ))
    } else if idx == -2 {
        Some((
            anim.entry_pos[0] + NODE_W * 0.5,
            anim.entry_pos[1] + NODE_H * 0.5,
        ))
    } else {
        anim.states
            .get(idx as usize)
            .map(|s| (s.x + NODE_W * 0.5, s.y + NODE_H * 0.5))
    }
}

fn hit_test_state_node(anim: &AnimatorState, gx: f32, gy: f32) -> Option<i32> {
    // Check in reverse render order so topmost node wins.
    for st in anim.states.iter().rev() {
        if gx >= st.x && gx <= st.x + NODE_W && gy >= st.y && gy <= st.y + NODE_H {
            return Some(st.index as i32);
        }
    }
    None
}

fn state_display_name(anim: &AnimatorState, idx: i32) -> String {
    if idx == -1 {
        "Any State".to_string()
    } else if idx == -2 {
        "Entry".to_string()
    } else {
        anim.states
            .get(idx as usize)
            .map(|s| s.name.clone())
            .unwrap_or_else(|| "?".to_string())
    }
}

fn paint_arrowhead(
    window: &mut Window,
    tip: (f32, f32),
    dir: (f32, f32),
    scale: f32,
    color: Hsla,
) {
    let (ux, uy) = normalize(dir.0, dir.1);
    let nx = -uy;
    let ny = ux;
    let len = (ARROW_LEN * scale).max(6.5).min(13.0);
    let hw = (ARROW_HALF_W * scale).max(3.5).min(7.5);
    let base_x = tip.0 - ux * len;
    let base_y = tip.1 - uy * len;
    let mut pb = PathBuilder::fill();
    pb.move_to(point(px(tip.0), px(tip.1)));
    pb.line_to(point(px(base_x + nx * hw), px(base_y + ny * hw)));
    pb.line_to(point(px(base_x - nx * hw), px(base_y - ny * hw)));
    pb.close();
    if let Ok(path) = pb.build() {
        window.paint_path(path, color);
    }
}

fn paint_polyline(window: &mut Window, pts: &[(f32, f32)], width: f32, color: Hsla) {
    if pts.len() < 2 {
        return;
    }
    let mut pb = PathBuilder::stroke(px(width));
    pb.move_to(point(px(pts[0].0), px(pts[0].1)));
    for &(x, y) in &pts[1..] {
        pb.line_to(point(px(x), px(y)));
    }
    if let Ok(path) = pb.build() {
        window.paint_path(path, color);
    }
}

// ------------------------------------------------------------------ Drag Mode

#[derive(Clone, Copy, Debug)]
enum DragTarget {
    /// Normal state index (`>= 0`), Entry (`-2`), or Any State (`-1`).
    Node {
        id: i32,
        start_screen: (f32, f32),
        orig_pos: (f32, f32),
        moved: bool,
    },
    Pan {
        start_screen: (f32, f32),
        orig_pan: (f32, f32),
        moved: bool,
        clear_on_click: bool,
    },
}

#[derive(Clone, Debug, PartialEq, Eq)]
enum TextEditTarget {
    StateName(i32),
    StateSpeed(i32),
    ParamName(i32),
    ParamDefault(i32, String),
    LayerName(i32),
    LayerWeight(i32),
    TransitionDuration(i32),
    TransitionExitTime(i32),
    TransitionOffset(i32),
    ConditionThreshold(i32, i32, String, i32, String),
}

// --------------------------------------------------------------- AnimatorView

pub struct AnimatorView {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,

    // Canvas camera state
    pan: (f32, f32),
    zoom: f32,
    snap_to_grid: bool,
    canvas_bounds: Rc<Cell<Bounds<Pixels>>>,
    last_opened_path: String,
    needs_initial_frame: bool,

    // Interaction state
    drag: Option<DragTarget>,
    connecting_from: Option<i32>,
    last_mouse_screen: (f32, f32),
    last_mouse_graph: (f32, f32),
    hovered_transition: Option<usize>,
    hovered_target_state: Option<i32>,
    hovered_node: Option<i32>,
    space_down: bool,
    alt_down: bool,

    // Inline text editing
    text_input: Entity<InputState>,
    editing: Option<TextEditTarget>,
    suppress_blur_commit: bool,

    // Cached revision
    last_rev: u64,
}

impl Focusable for AnimatorView {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl AnimatorView {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        let focus_handle = cx.focus_handle();
        cx.observe(&store, |this, store, cx| {
            let s = store.read(cx);
            let rev = s.state.animator_rev;
            let path = s.animator.path.clone();
            if path != this.last_opened_path {
                this.last_opened_path = path;
                this.needs_initial_frame = !this.last_opened_path.is_empty();
                this.connecting_from = None;
                this.drag = None;
                this.hovered_transition = None;
                this.editing = None;
            }
            if rev != this.last_rev {
                this.last_rev = rev;
                cx.notify();
            }
        })
        .detach();

        let text_input = cx.new(|cx| InputState::new(window, cx).placeholder("Value…"));
        cx.subscribe_in(&text_input, window, |this, _, ev: &InputEvent, window, cx| {
            match ev {
                InputEvent::PressEnter { .. } => {
                    this.commit_text_edit(window, cx);
                }
                InputEvent::Blur => {
                    if this.suppress_blur_commit {
                        this.suppress_blur_commit = false;
                        return;
                    }
                    this.commit_text_edit(window, cx);
                }
                _ => {}
            }
        })
        .detach();

        let initial_path = store.read(cx).animator.path.clone();
        Self {
            store,
            focus_handle,
            pan: (40.0, 40.0),
            zoom: 1.0,
            snap_to_grid: true,
            canvas_bounds: Rc::new(Cell::new(Bounds::default())),
            needs_initial_frame: !initial_path.is_empty(),
            last_opened_path: initial_path,
            drag: None,
            connecting_from: None,
            last_mouse_screen: (0.0, 0.0),
            last_mouse_graph: (0.0, 0.0),
            hovered_transition: None,
            hovered_target_state: None,
            hovered_node: None,
            space_down: false,
            alt_down: false,
            text_input,
            editing: None,
            suppress_blur_commit: false,
            last_rev: u64::MAX,
        }
    }

    fn canvas_origin(&self) -> (f32, f32) {
        let b = self.canvas_bounds.get();
        (f32::from(b.origin.x), f32::from(b.origin.y))
    }

    fn canvas_size(&self) -> (f32, f32) {
        let b = self.canvas_bounds.get();
        (f32::from(b.size.width), f32::from(b.size.height))
    }

    fn frame_all(&mut self, cx: &mut Context<Self>) {
        let anim = self.store.read(cx).animator.clone();
        let mut positions = vec![
            (anim.entry_pos[0], anim.entry_pos[1]),
            (anim.any_state_pos[0], anim.any_state_pos[1]),
        ];
        for st in &anim.states {
            positions.push((st.x, st.y));
        }
        let (vw, vh) = self.canvas_size();
        if vw > 10.0 && vh > 10.0 {
            let (pan, zoom) = frame_all_view(&positions, vw, vh);
            self.pan = pan;
            self.zoom = zoom;
            self.needs_initial_frame = false;
            cx.notify();
        }
    }

    fn frame_node(&mut self, pos: (f32, f32), cx: &mut Context<Self>) {
        let (vw, vh) = self.canvas_size();
        if vw <= 10.0 || vh <= 10.0 {
            return;
        }
        let cx_g = pos.0 + NODE_W * 0.5;
        let cy_g = pos.1 + NODE_H * 0.5;
        self.pan = (vw * 0.5 - cx_g * self.zoom, vh * 0.5 - cy_g * self.zoom);
        cx.notify();
    }

    fn reset_zoom(&mut self, cx: &mut Context<Self>) {
        let (vw, vh) = self.canvas_size();
        let center_local = (vw * 0.5, vh * 0.5);
        let (pan, zoom) = zoom_at_point(self.pan, self.zoom, center_local, 1.0);
        self.pan = pan;
        self.zoom = zoom;
        cx.notify();
    }

    fn zoom_by(&mut self, factor: f32, cursor_local: Option<(f32, f32)>, cx: &mut Context<Self>) {
        let (vw, vh) = self.canvas_size();
        let anchor = cursor_local.unwrap_or((vw * 0.5, vh * 0.5));
        let (pan, zoom) = zoom_at_point(self.pan, self.zoom, anchor, self.zoom * factor);
        self.pan = pan;
        self.zoom = zoom;
        cx.notify();
    }

    fn start_text_edit(
        &mut self,
        target: TextEditTarget,
        initial: &str,
        placeholder: &str,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.editing = Some(target);
        self.suppress_blur_commit = false;
        let val = initial.to_string();
        let ph = placeholder.to_string();
        self.text_input.update(cx, |s, cx| {
            s.set_placeholder(&ph, window, cx);
            s.set_value(&val, window, cx);
            s.focus(window, cx);
        });
        cx.notify();
    }

    fn cancel_text_edit(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.editing.take().is_some() {
            self.suppress_blur_commit = true;
            window.focus(&self.focus_handle);
            cx.notify();
        }
    }

    fn commit_text_edit(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(target) = self.editing.take() else {
            return;
        };
        let raw = self.text_input.read(cx).value().trim().to_string();
        window.focus(&self.focus_handle);
        if raw.is_empty() {
            cx.notify();
            return;
        }
        self.store.update(cx, |s, cx| {
            let eng = s.engine_mut();
            match target {
                TextEditTarget::StateName(si) => eng.anim_rename_state(si, &raw),
                TextEditTarget::StateSpeed(si) => {
                    if let Ok(v) = raw.parse::<f32>() {
                        if v.is_finite() {
                            eng.anim_set_state_speed(si, v.clamp(-10.0, 10.0));
                        }
                    }
                }
                TextEditTarget::ParamName(pi) => eng.anim_rename_param(pi, &raw),
                TextEditTarget::ParamDefault(pi, ptype) => {
                    if let Ok(v) = raw.parse::<f32>() {
                        if v.is_finite() {
                            let val = if ptype == "Int" { v.round() } else { v };
                            eng.anim_set_param_default(pi, val);
                        }
                    }
                }
                TextEditTarget::LayerName(li) => eng.anim_rename_layer(li, &raw),
                TextEditTarget::LayerWeight(li) => {
                    if let Ok(v) = raw.parse::<f32>() {
                        if v.is_finite() {
                            eng.anim_set_layer_weight(li, v.clamp(0.0, 1.0));
                        }
                    }
                }
                TextEditTarget::TransitionDuration(ti) => {
                    if let Ok(v) = raw.parse::<f32>() {
                        if v.is_finite() {
                            eng.anim_set_transition_duration(ti, v.max(0.0));
                        }
                    }
                }
                TextEditTarget::TransitionExitTime(ti) => {
                    if let Ok(v) = raw.parse::<f32>() {
                        if v.is_finite() {
                            eng.anim_set_transition_exit_time(ti, true, v.max(0.0));
                        }
                    }
                }
                TextEditTarget::TransitionOffset(ti) => {
                    if let Ok(v) = raw.parse::<f32>() {
                        if v.is_finite() {
                            eng.anim_set_transition_offset(ti, v.clamp(0.0, 1.0));
                        }
                    }
                }
                TextEditTarget::ConditionThreshold(ti, ci, param, mode_id, ptype) => {
                    if let Ok(v) = raw.parse::<f32>() {
                        if v.is_finite() {
                            let val = if ptype == "Int" { v.round() } else { v };
                            eng.anim_set_condition(ti, ci, &param, mode_id, val);
                        }
                    }
                }
            }
            s.refresh_animator(cx);
        });
        cx.notify();
    }

    fn begin_node_drag(
        &mut self,
        node_id: i32,
        orig_pos: (f32, f32),
        ev: &MouseDownEvent,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        window.focus(&self.focus_handle);
        self.drag = Some(DragTarget::Node {
            id: node_id,
            start_screen: (f32::from(ev.position.x), f32::from(ev.position.y)),
            orig_pos,
            moved: false,
        });
        self.store.update(cx, |s, cx| {
            let kind = match node_id {
                -2 => 3, // Entry
                -1 => 4, // Any State
                _ => 1,  // State
            };
            let idx = if node_id >= 0 { node_id } else { 0 };
            s.engine_mut().anim_select(kind, idx);
            s.engine_mut().anim_begin_edit();
            s.refresh_animator(cx);
        });
    }

    fn finish_transition_to(&mut self, to_state: i32, cx: &mut Context<Self>) {
        if let Some(from) = self.connecting_from.take() {
            // Disallow Any State -> Entry or negative targets.
            if to_state >= 0 {
                self.store.update(cx, |s, cx| {
                    s.engine_mut().anim_add_transition(from, to_state);
                    s.refresh_animator(cx);
                });
            }
            self.hovered_target_state = None;
            cx.notify();
        }
    }

    fn on_key_down(&mut self, ev: &KeyDownEvent, window: &mut Window, cx: &mut Context<Self>) {
        let key = ev.keystroke.key.as_str();
        let mods = &ev.keystroke.modifiers;
        self.alt_down = mods.alt;

        if key == "escape" {
            if self.editing.is_some() {
                window.prevent_default();
                cx.stop_propagation();
                self.cancel_text_edit(window, cx);
                return;
            }
            if self.connecting_from.take().is_some() {
                window.prevent_default();
                cx.stop_propagation();
                self.hovered_target_state = None;
                cx.notify();
                return;
            }
            self.store.update(cx, |s, cx| {
                s.engine_mut().anim_select(0, -1);
                s.refresh_animator(cx);
            });
            return;
        }

        // Ignore canvas shortcuts while typing inside an inline InputState.
        if self.editing.is_some() {
            return;
        }

        let cmd = mods.platform || mods.control;
        if cmd {
            match key {
                "s" | "S" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().anim_save();
                        s.refresh_animator(cx);
                    });
                    return;
                }
                "z" | "Z" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    let redo = mods.shift;
                    self.store.update(cx, |s, cx| {
                        if redo {
                            s.engine_mut().anim_redo();
                        } else {
                            s.engine_mut().anim_undo();
                        }
                        s.refresh_animator(cx);
                    });
                    return;
                }
                "y" | "Y" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().anim_redo();
                        s.refresh_animator(cx);
                    });
                    return;
                }
                "d" | "D" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().anim_duplicate_selected();
                        s.refresh_animator(cx);
                    });
                    return;
                }
                "0" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.reset_zoom(cx);
                    return;
                }
                "=" | "+" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.zoom_by(1.15, None, cx);
                    return;
                }
                "-" | "_" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.zoom_by(1.0 / 1.15, None, cx);
                    return;
                }
                _ => {}
            }
        }

        match key {
            "space" => {
                if !self.space_down {
                    self.space_down = true;
                    cx.notify();
                }
            }
            "delete" | "backspace" => {
                window.prevent_default();
                cx.stop_propagation();
                self.store.update(cx, |s, cx| {
                    s.engine_mut().anim_delete_selected();
                    s.refresh_animator(cx);
                });
            }
            "f" | "F" => {
                window.prevent_default();
                cx.stop_propagation();
                self.frame_all(cx);
            }
            "0" => {
                self.reset_zoom(cx);
            }
            "=" | "+" => {
                self.zoom_by(1.15, None, cx);
            }
            "-" | "_" => {
                self.zoom_by(1.0 / 1.15, None, cx);
            }
            _ => {}
        }
    }

    fn on_key_up(&mut self, ev: &KeyUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        self.alt_down = ev.keystroke.modifiers.alt;
        if ev.keystroke.key.as_str() == "space" && self.space_down {
            self.space_down = false;
            cx.notify();
        }
    }

    fn on_canvas_down_left(
        &mut self,
        ev: &MouseDownEvent,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        window.focus(&self.focus_handle);
        let sx = f32::from(ev.position.x);
        let sy = f32::from(ev.position.y);
        self.last_mouse_screen = (sx, sy);
        let origin = self.canvas_origin();
        let (gx, gy) = screen_to_graph(sx, sy, origin, self.pan, self.zoom);
        self.last_mouse_graph = (gx, gy);

        // Alt+drag or Space+drag always pans.
        if ev.modifiers.alt || self.space_down {
            self.drag = Some(DragTarget::Pan {
                start_screen: (sx, sy),
                orig_pan: self.pan,
                moved: false,
                clear_on_click: false,
            });
            return;
        }

        // Clicking empty canvas while connecting cancels transition creation.
        if self.connecting_from.is_some() {
            self.connecting_from = None;
            self.hovered_target_state = None;
            cx.notify();
            return;
        }

        // Hit-test transitions on the graph canvas.
        let anim = self.store.read(cx).animator.clone();
        if let Some(ti) = hit_test_transitions(
            (gx, gy),
            &anim.transitions,
            |idx| node_center_from_anim(&anim, idx),
            self.zoom,
        ) {
            self.store.update(cx, |s, cx| {
                s.engine_mut().anim_select(2, ti as i32);
                s.refresh_animator(cx);
            });
            cx.notify();
            return;
        }

        // Otherwise begin panning empty canvas; if released without dragging, deselect.
        self.drag = Some(DragTarget::Pan {
            start_screen: (sx, sy),
            orig_pan: self.pan,
            moved: false,
            clear_on_click: true,
        });
    }

    fn on_canvas_down_middle(
        &mut self,
        ev: &MouseDownEvent,
        window: &mut Window,
        _cx: &mut Context<Self>,
    ) {
        window.focus(&self.focus_handle);
        let sx = f32::from(ev.position.x);
        let sy = f32::from(ev.position.y);
        self.drag = Some(DragTarget::Pan {
            start_screen: (sx, sy),
            orig_pan: self.pan,
            moved: false,
            clear_on_click: false,
        });
    }

    fn on_canvas_down_right(
        &mut self,
        ev: &MouseDownEvent,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        window.focus(&self.focus_handle);
        let sx = f32::from(ev.position.x);
        let sy = f32::from(ev.position.y);
        self.last_mouse_screen = (sx, sy);
        let origin = self.canvas_origin();
        let (gx, gy) = screen_to_graph(sx, sy, origin, self.pan, self.zoom);
        self.last_mouse_graph = (gx, gy);

        // Right-click while creating a transition cancels cleanly without opening a menu.
        if self.connecting_from.take().is_some() {
            self.hovered_target_state = None;
            cx.stop_propagation();
            cx.notify();
            return;
        }

        // Pre-select transition under right-click so the context menu targets it.
        let anim = self.store.read(cx).animator.clone();
        if let Some(ti) = hit_test_transitions(
            (gx, gy),
            &anim.transitions,
            |idx| node_center_from_anim(&anim, idx),
            self.zoom,
        ) {
            self.hovered_transition = Some(ti);
            self.store.update(cx, |s, cx| {
                s.engine_mut().anim_select(2, ti as i32);
                s.refresh_animator(cx);
            });
        } else {
            self.hovered_transition = None;
        }
    }

    fn on_graph_move(&mut self, ev: &MouseMoveEvent, _window: &mut Window, cx: &mut Context<Self>) {
        let sx = f32::from(ev.position.x);
        let sy = f32::from(ev.position.y);
        self.last_mouse_screen = (sx, sy);
        self.alt_down = ev.modifiers.alt;
        let origin = self.canvas_origin();
        let (gx, gy) = screen_to_graph(sx, sy, origin, self.pan, self.zoom);
        self.last_mouse_graph = (gx, gy);

        if let Some(drag) = self.drag.as_mut() {
            if ev.pressed_button.is_none() {
                if let DragTarget::Node { .. } = *drag {
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().anim_commit_edit();
                        s.refresh_animator(cx);
                    });
                }
                self.drag = None;
                return;
            }
            match drag {
                DragTarget::Node {
                    id,
                    start_screen,
                    orig_pos,
                    moved,
                } => {
                    let dx_s = sx - start_screen.0;
                    let dy_s = sy - start_screen.1;
                    if !*moved && (dx_s.abs() > 1.5 || dy_s.abs() > 1.5) {
                        *moved = true;
                    }
                    if *moved {
                        let raw_x = orig_pos.0 + dx_s / self.zoom;
                        let raw_y = orig_pos.1 + dy_s / self.zoom;
                        // Hold Shift to temporarily invert snap setting.
                        let snap = self.snap_to_grid ^ ev.modifiers.shift;
                        let (nx, ny) = snap_pos(raw_x, raw_y, snap);
                        let nid = *id;
                        self.store.update(cx, |s, cx| {
                            match nid {
                                -2 => s.engine_mut().anim_set_entry_pos(nx, ny, true),
                                -1 => s.engine_mut().anim_set_any_state_pos(nx, ny, true),
                                _ => s.engine_mut().anim_set_state_pos(nid, nx, ny, true),
                            }
                            s.refresh_animator(cx);
                        });
                    }
                }
                DragTarget::Pan {
                    start_screen,
                    orig_pan,
                    moved,
                    ..
                } => {
                    let dx = sx - start_screen.0;
                    let dy = sy - start_screen.1;
                    if !*moved && dx.hypot(dy) > DRAG_CLICK_SLOP_PX {
                        *moved = true;
                    }
                    if *moved {
                        self.pan = (orig_pan.0 + dx, orig_pan.1 + dy);
                        cx.notify();
                    }
                }
            }
            return;
        }

        let anim = self.store.read(cx).animator.clone();
        if self.connecting_from.is_some() {
            let hit = hit_test_state_node(&anim, gx, gy);
            self.hovered_target_state = hit;
            cx.notify();
            return;
        }

        let new_hover_tr = if hit_test_state_node(&anim, gx, gy).is_some() {
            None
        } else {
            hit_test_transitions(
                (gx, gy),
                &anim.transitions,
                |idx| node_center_from_anim(&anim, idx),
                self.zoom,
            )
        };
        if new_hover_tr != self.hovered_transition {
            self.hovered_transition = new_hover_tr;
            cx.notify();
        }
    }

    fn on_graph_up(&mut self, _ev: &MouseUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        if let Some(drag) = self.drag.take() {
            match drag {
                DragTarget::Node { .. } => {
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().anim_commit_edit();
                        s.refresh_animator(cx);
                    });
                }
                DragTarget::Pan {
                    moved,
                    clear_on_click,
                    ..
                } => {
                    if clear_on_click && !moved {
                        self.store.update(cx, |s, cx| {
                            s.engine_mut().anim_select(0, -1);
                            s.refresh_animator(cx);
                        });
                    }
                }
            }
        }
    }

    fn on_graph_wheel(
        &mut self,
        ev: &ScrollWheelEvent,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let delta_y = match ev.delta {
            ScrollDelta::Lines(d) => d.y,
            ScrollDelta::Pixels(d) => f32::from(d.y) / 40.0,
        };
        if delta_y.abs() <= 1e-4 {
            return;
        }
        let origin = self.canvas_origin();
        let cursor_local = (
            f32::from(ev.position.x) - origin.0,
            f32::from(ev.position.y) - origin.1,
        );
        let factor = (1.12_f32).powf(delta_y.clamp(-4.0, 4.0));
        let (pan, zoom) = zoom_at_point(self.pan, self.zoom, cursor_local, self.zoom * factor);
        self.pan = pan;
        self.zoom = zoom;
        cx.notify();
    }

    fn add_state_at_center(&mut self, cx: &mut Context<Self>) {
        let (vw, vh) = self.canvas_size();
        let (gx, gy) = screen_to_graph(
            self.canvas_origin().0 + vw * 0.5,
            self.canvas_origin().1 + vh * 0.5,
            self.canvas_origin(),
            self.pan,
            self.zoom,
        );
        let count = self.store.read(cx).animator.states.len();
        let stagger = (count % 5) as f32 * 24.0;
        let (x, y) = snap_pos(
            gx - NODE_W * 0.5 + stagger,
            gy - NODE_H * 0.5 + stagger,
            self.snap_to_grid,
        );
        self.store.update(cx, |s, cx| {
            s.engine_mut().anim_add_state("New State", x, y);
            s.refresh_animator(cx);
        });
    }

    fn add_state_at(&mut self, gx: f32, gy: f32, cx: &mut Context<Self>) {
        let (x, y) = snap_pos(gx - NODE_W * 0.5, gy - NODE_H * 0.5, self.snap_to_grid);
        self.store.update(cx, |s, cx| {
            s.engine_mut().anim_add_state("New State", x, y);
            s.refresh_animator(cx);
        });
    }
}

impl Render for AnimatorView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let anim = self.store.read(cx).animator.clone();
        if anim.open && self.needs_initial_frame {
            let (vw, vh) = self.canvas_size();
            if vw > 10.0 && vh > 10.0 {
                let mut positions = vec![
                    (anim.entry_pos[0], anim.entry_pos[1]),
                    (anim.any_state_pos[0], anim.any_state_pos[1]),
                ];
                for st in &anim.states {
                    positions.push((st.x, st.y));
                }
                let (pan, zoom) = frame_all_view(&positions, vw, vh);
                self.pan = pan;
                self.zoom = zoom;
                self.needs_initial_frame = false;
            }
        }

        let filename = if anim.path.is_empty() {
            "No controller".to_string()
        } else {
            anim.path
                .rsplit('/')
                .next()
                .unwrap_or(&anim.path)
                .to_string()
        };

        let can_delete = matches!(anim.selection.kind.as_str(), "state" | "transition");
        let warning_count = anim.warnings.len();

        let title_bar = TitleBar::new().child(
            div()
                .size_full()
                .pr(px(10.0))
                .flex()
                .items_center()
                .justify_between()
                .child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(6.0))
                        .child(icon(icons::WORKFLOW, 14.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text_primary())
                                .child("Animator"),
                        )
                        .child(icon(icons::CHEVRON_RIGHT, 11.0, theme::text_disabled()))
                        .child(
                            div()
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::text_secondary())
                                .child(filename),
                        )
                        .when(anim.dirty, |s| {
                            s.child(div().size(px(6.0)).rounded_full().bg(theme::warn_tint()))
                        })
                        .when(warning_count > 0, |s| {
                            s.child(
                                div()
                                    .id("an-warn-pill")
                                    .ml(px(6.0))
                                    .h(px(18.0))
                                    .px(px(6.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .bg(rgba(0xe2b05a28))
                                    .flex()
                                    .items_center()
                                    .gap(px(4.0))
                                    .cursor_pointer()
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_select(0, -1);
                                            s.refresh_animator(cx);
                                        });
                                    }))
                                    .child(icon(icons::TRIANGLE_ALERT, 11.0, theme::warn_tint()))
                                    .child(
                                        div()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS))
                                            .text_color(theme::warn_tint())
                                            .child(format!("{warning_count}")),
                                    ),
                            )
                        }),
                )
                .when(anim.open, |el| {
                    el.child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(3.0))
                            .child(
                                icon_btn("an-save", icons::SAVE, "Save controller (Cmd+S)")
                                    .when(!anim.dirty, |s| s.opacity(0.45))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_save();
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("an-undo", icons::UNDO, "Undo (Cmd+Z)")
                                    .when(!anim.can_undo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_undo();
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("an-redo", icons::REDO, "Redo (Cmd+Shift+Z)")
                                    .when(!anim.can_redo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_redo();
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            )
                            .child(vdivider())
                            .child(
                                ghost_btn("an-add-state", Some(icons::PLUS), "State", false)
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.add_state_at_center(cx);
                                    })),
                            )
                            .child(
                                ghost_btn(
                                    "an-layout",
                                    Some(icons::LAYOUT_GRID),
                                    "Auto Layout",
                                    false,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().anim_auto_layout();
                                        s.refresh_animator(cx);
                                    });
                                    this.frame_all(cx);
                                })),
                            )
                            .child(
                                icon_btn("an-frame", icons::FOCUS, "Frame all nodes (F)")
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.frame_all(cx);
                                    })),
                            )
                            .child(
                                icon_btn(
                                    "an-snap",
                                    icons::LAYOUT_GRID,
                                    "Toggle grid snap (hold Shift to invert while dragging)",
                                )
                                .when(self.snap_to_grid, |s| s.bg(theme::accent_bg()))
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.snap_to_grid = !this.snap_to_grid;
                                    cx.notify();
                                })),
                            )
                            .child(vdivider())
                            .child(
                                icon_btn(
                                    "an-del",
                                    icons::TRASH,
                                    if can_delete {
                                        "Delete selected (Del)"
                                    } else {
                                        "Select a state or transition to delete"
                                    },
                                )
                                .when(!can_delete, |s| s.opacity(0.35))
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().anim_delete_selected();
                                        s.refresh_animator(cx);
                                    });
                                })),
                            ),
                    )
                }),
        );

        if !anim.open {
            return div()
                .id("an-root-empty")
                .size_full()
                .flex()
                .flex_col()
                .bg(theme::bg_panel())
                .text_color(theme::text_primary())
                .font_family(theme::font_sans())
                .child(title_bar)
                .child(if anim.files.is_empty() {
                    theme::empty_state(
                        icons::WORKFLOW,
                        "No Animator Controllers",
                        "Create a .manim file in the Project Browser (+ New -> Animator Controller).",
                    )
                    .into_any_element()
                } else {
                    div()
                        .flex_1()
                        .flex()
                        .flex_col()
                        .items_center()
                        .justify_center()
                        .gap(px(12.0))
                        .child(
                            div()
                                .text_size(px(14.0))
                                .font_weight(FontWeight::SEMIBOLD)
                                .child("Open an Animator Controller (.manim)"),
                        )
                        .child(
                            div()
                                .w(px(400.0))
                                .rounded(px(theme::RADIUS + 2.0))
                                .border_1()
                                .border_color(theme::border())
                                .bg(theme::bg_chrome())
                                .p(px(6.0))
                                .flex()
                                .flex_col()
                                .gap(px(2.0))
                                .children(anim.files.into_iter().enumerate().map(|(i, f)| {
                                    let p = f.clone();
                                    div()
                                        .id(("an-pick", i))
                                        .h(px(30.0))
                                        .px(px(10.0))
                                        .rounded(px(theme::RADIUS_SM))
                                        .flex()
                                        .items_center()
                                        .gap(px(8.0))
                                        .hover(|s| s.bg(theme::bg_hover()))
                                        .cursor_pointer()
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().anim_open(&p);
                                                s.refresh_animator(cx);
                                            });
                                        }))
                                        .child(icon(icons::WORKFLOW, 14.0, theme::accent_text()))
                                        .child(
                                            div()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_SM + 0.5))
                                                .child(f),
                                        )
                                })),
                        )
                        .into_any_element()
                });
        }

        // --------------------------------------------- Left pane: Layers + Params
        let left_pane = self.render_left_pane(&anim, cx);

        // --------------------------------------------- Center pane: Graph Canvas
        let graph_pane = self.render_graph_pane(&anim, cx);

        // --------------------------------------------- Right pane: Inspector
        let right_pane = self.render_inspector(&anim, cx);

        div()
            .id("an-root")
            .key_context("AnimatorWindow")
            .track_focus(&self.focus_handle)
            .on_key_down(cx.listener(Self::on_key_down))
            .on_key_up(cx.listener(Self::on_key_up))
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_chrome())
            .text_color(theme::text_primary())
            .font_family(theme::font_sans())
            .child(title_bar)
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .w_full()
                    .flex()
                    .child(left_pane)
                    .child(graph_pane)
                    .child(right_pane),
            )
    }
}

// ------------------------------------------------------------------ Sub-Views

impl AnimatorView {
    fn render_left_pane(&self, anim: &AnimatorState, cx: &mut Context<Self>) -> gpui::AnyElement {
        let layer_count = anim.layers.len();
        let selected_layer_info = anim
            .layers
            .iter()
            .find(|l| l.index as i32 == anim.selected_layer)
            .cloned();

        let layers_section = div()
            .flex_none()
            .border_b_1()
            .border_color(theme::border_subtle())
            .p(px(8.0))
            .flex()
            .flex_col()
            .gap(px(5.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(5.0))
                            .child(icon(icons::LAYERS, 12.0, theme::text_muted()))
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_secondary())
                                    .child("Layers"),
                            ),
                    )
                    .child(icon_btn("an-add-layer", icons::PLUS, "Add layer").on_click(
                        cx.listener(|this, _, _, cx| {
                            this.store.update(cx, |s, cx| {
                                s.engine_mut().anim_add_layer("");
                                s.refresh_animator(cx);
                            });
                        }),
                    )),
            )
            .child(
                div()
                    .id("an-layers-scroll")
                    .flex()
                    .flex_col()
                    .gap(px(2.0))
                    .max_h(px(150.0))
                    .overflow_y_scroll()
                    .children(anim.layers.iter().map(|l| {
                        let li = l.index as i32;
                        let is_sel = li == anim.selected_layer;
                        let editing_name = self.editing == Some(TextEditTarget::LayerName(li));
                        let name_for_edit = l.name.clone();
                        div()
                            .id(("an-layer", l.index))
                            .h(px(26.0))
                            .px(px(6.0))
                            .rounded(px(theme::RADIUS_SM))
                            .flex()
                            .items_center()
                            .justify_between()
                            .gap(px(4.0))
                            .when(is_sel, |s| s.bg(theme::bg_selected()))
                            .hover(|s| s.bg(theme::bg_hover()))
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().anim_select_layer(li);
                                    s.refresh_animator(cx);
                                });
                            }))
                            .child(if editing_name {
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .child(Input::new(&self.text_input).small().h(px(22.0)))
                                    .into_any_element()
                            } else {
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(5.0))
                                    .min_w_0()
                                    .child(
                                        div()
                                            .truncate()
                                            .text_size(px(theme::TEXT_SM + 0.5))
                                            .text_color(theme::text_primary())
                                            .child(l.name.clone()),
                                    )
                                    .when(l.additive, |el| el.child(accent_badge("Add")))
                                    .into_any_element()
                            })
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(2.0))
                                    .child(badge(format!("{:.0}%", l.weight * 100.0)))
                                    .when(is_sel && !editing_name, |el| {
                                        el.child(
                                            icon_btn(
                                                ("an-lr-ren", l.index),
                                                icons::PENCIL,
                                                "Rename layer",
                                            )
                                            .on_click(cx.listener(
                                                move |this, _, window, cx| {
                                                    cx.stop_propagation();
                                                    this.start_text_edit(
                                                        TextEditTarget::LayerName(li),
                                                        &name_for_edit,
                                                        "Layer name…",
                                                        window,
                                                        cx,
                                                    );
                                                },
                                            )),
                                        )
                                    }),
                            )
                    })),
            )
            .when_some(selected_layer_info, |el, l| {
                let li = l.index as i32;
                let w = l.weight;
                let add = l.additive;
                let editing_w = self.editing == Some(TextEditTarget::LayerWeight(li));
                let can_up = l.index > 0;
                let can_down = l.index + 1 < layer_count;
                let can_del = layer_count > 1;
                el.child(
                    div()
                        .mt(px(2.0))
                        .p(px(6.0))
                        .rounded(px(theme::RADIUS_SM))
                        .bg(theme::bg_chrome())
                        .border_1()
                        .border_color(theme::border_subtle())
                        .flex()
                        .flex_col()
                        .gap(px(5.0))
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .justify_between()
                                .child(meta_text("Weight"))
                                .child(
                                    div()
                                        .flex()
                                        .items_center()
                                        .gap(px(3.0))
                                        .child(
                                            icon_btn(("an-lw-d", l.index), icons::MINUS, "-0.1")
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    let next = ((w - 0.1) * 100.0).round() / 100.0;
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut()
                                                            .anim_set_layer_weight(li, next.max(0.0));
                                                        s.refresh_animator(cx);
                                                    });
                                                })),
                                        )
                                        .child(if editing_w {
                                            div()
                                                .w(px(52.0))
                                                .child(Input::new(&self.text_input).small().h(px(22.0)))
                                                .into_any_element()
                                        } else {
                                            div()
                                                .id(("an-lw-v", l.index))
                                                .min_w(px(40.0))
                                                .h(px(20.0))
                                                .px(px(4.0))
                                                .rounded(px(theme::RADIUS_SM))
                                                .bg(theme::bg_input())
                                                .flex()
                                                .items_center()
                                                .justify_center()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_XS))
                                                .cursor_text()
                                                .on_click(cx.listener(
                                                    move |this, _, window, cx| {
                                                        this.start_text_edit(
                                                            TextEditTarget::LayerWeight(li),
                                                            &format!("{w:.2}"),
                                                            "0.0 - 1.0",
                                                            window,
                                                            cx,
                                                        );
                                                    },
                                                ))
                                                .child(format!("{w:.2}"))
                                                .into_any_element()
                                        })
                                        .child(
                                            icon_btn(("an-lw-i", l.index), icons::PLUS, "+0.1")
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    let next = ((w + 0.1) * 100.0).round() / 100.0;
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut()
                                                            .anim_set_layer_weight(li, next.min(1.0));
                                                        s.refresh_animator(cx);
                                                    });
                                                })),
                                        ),
                                ),
                        )
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .justify_between()
                                .child(
                                    div()
                                        .flex()
                                        .items_center()
                                        .gap(px(6.0))
                                        .child(meta_text("Additive"))
                                        .child(switch(("an-la", l.index), add).on_click(
                                            cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut()
                                                        .anim_set_layer_additive(li, !add);
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                        )),
                                )
                                .child(
                                    div()
                                        .flex()
                                        .items_center()
                                        .gap(px(1.0))
                                        .child(
                                            icon_btn(
                                                ("an-l-up", l.index),
                                                icons::ARROW_UP,
                                                "Move layer up",
                                            )
                                            .when(!can_up, |s| s.opacity(0.3))
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                if can_up {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().anim_move_layer(li, -1);
                                                        s.refresh_animator(cx);
                                                    });
                                                }
                                            })),
                                        )
                                        .child(
                                            icon_btn(
                                                ("an-l-dn", l.index),
                                                icons::ARROW_DOWN,
                                                "Move layer down",
                                            )
                                            .when(!can_down, |s| s.opacity(0.3))
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                if can_down {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().anim_move_layer(li, 1);
                                                        s.refresh_animator(cx);
                                                    });
                                                }
                                            })),
                                        )
                                        .child(
                                            icon_btn(
                                                ("an-l-rm", l.index),
                                                icons::TRASH,
                                                "Delete layer",
                                            )
                                            .when(!can_del, |s| s.opacity(0.3))
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                if can_del {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().anim_remove_layer(li);
                                                        s.refresh_animator(cx);
                                                    });
                                                }
                                            })),
                                        ),
                                ),
                        ),
                )
            });

        // Parameters
        let store_for_add_param = self.store.clone();
        let param_count = anim.parameters.len();

        let params_section = div()
            .flex_1()
            .min_h_0()
            .p(px(8.0))
            .flex()
            .flex_col()
            .gap(px(6.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(5.0))
                            .child(icon(icons::SLIDERS, 12.0, theme::text_muted()))
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_secondary())
                                    .child("Parameters"),
                            ),
                    )
                    .child(
                        gpui_component::button::Button::new("an-add-param")
                            .xsmall()
                            .label("+ Add")
                            .dropdown_caret(true)
                            .dropdown_menu(move |menu, _, _| {
                                let st_f = store_for_add_param.clone();
                                let st_i = store_for_add_param.clone();
                                let st_b = store_for_add_param.clone();
                                let st_t = store_for_add_param.clone();
                                menu.item(PopupMenuItem::new("Float").on_click(move |_, _, cx| {
                                    st_f.update(cx, |s, cx| {
                                        s.engine_mut().anim_add_param(0, "Float");
                                        s.refresh_animator(cx);
                                    });
                                }))
                                .item(PopupMenuItem::new("Int").on_click(move |_, _, cx| {
                                    st_i.update(cx, |s, cx| {
                                        s.engine_mut().anim_add_param(1, "Int");
                                        s.refresh_animator(cx);
                                    });
                                }))
                                .item(PopupMenuItem::new("Bool").on_click(move |_, _, cx| {
                                    st_b.update(cx, |s, cx| {
                                        s.engine_mut().anim_add_param(2, "Bool");
                                        s.refresh_animator(cx);
                                    });
                                }))
                                .item(PopupMenuItem::new("Trigger").on_click(move |_, _, cx| {
                                    st_t.update(cx, |s, cx| {
                                        s.engine_mut().anim_add_param(3, "Trigger");
                                        s.refresh_animator(cx);
                                    });
                                }))
                            }),
                    ),
            )
            .child(
                div()
                    .id("an-params-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .when(anim.parameters.is_empty(), |el| {
                        el.child(
                            div()
                                .p(px(8.0))
                                .text_size(px(theme::TEXT_XS))
                                .text_color(theme::text_muted())
                                .child("No parameters yet. Click + Add to create Float, Int, Bool, or Trigger parameters."),
                        )
                    })
                    .children(anim.parameters.iter().map(|p| {
                        let pi = p.index as i32;
                        let ptype = p.param_type.clone();
                        let pname = p.name.clone();
                        let pdef = p.default;
                        let editing_name = self.editing == Some(TextEditTarget::ParamName(pi));
                        let editing_def = matches!(
                            &self.editing,
                            Some(TextEditTarget::ParamDefault(idx, _)) if *idx == pi
                        );
                        let can_up = p.index > 0;
                        let can_down = p.index + 1 < param_count;
                        let pname_for_ren = pname.clone();
                        let ptype_for_def = ptype.clone();
                        let store_for_type = self.store.clone();
                        let type_col = param_type_color(&ptype);

                        div()
                            .id(("an-param", p.index))
                            .p(px(5.0))
                            .rounded(px(theme::RADIUS_SM))
                            .bg(theme::bg_chrome())
                            .border_1()
                            .border_color(theme::border_subtle())
                            .flex()
                            .flex_col()
                            .gap(px(4.0))
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .gap(px(4.0))
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(5.0))
                                            .min_w_0()
                                            .flex_1()
                                            .child(
                                                div()
                                                    .id(("an-pt", p.index))
                                                    .flex_none()
                                                    .w(px(18.0))
                                                    .h(px(18.0))
                                                    .rounded(px(theme::RADIUS_SM))
                                                    .bg(theme::bg_elevated())
                                                    .flex()
                                                    .items_center()
                                                    .justify_center()
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_XS))
                                                    .font_weight(FontWeight::BOLD)
                                                    .text_color(type_col)
                                                    .child(param_type_short(&ptype))
                                                    .context_menu(move |menu, _, _| {
                                                        let s0 = store_for_type.clone();
                                                        let s1 = store_for_type.clone();
                                                        let s2 = store_for_type.clone();
                                                        let s3 = store_for_type.clone();
                                                        let cur_t = param_type_id(&ptype);
                                                        menu.item(
                                                            PopupMenuItem::new("Float")
                                                                .checked(cur_t == 0)
                                                                .on_click(move |_, _, cx| {
                                                                    s0.update(cx, |s, cx| {
                                                                        s.engine_mut()
                                                                            .anim_set_param_type(
                                                                                pi, 0,
                                                                            );
                                                                        s.refresh_animator(cx);
                                                                    });
                                                                }),
                                                        )
                                                        .item(
                                                            PopupMenuItem::new("Int")
                                                                .checked(cur_t == 1)
                                                                .on_click(move |_, _, cx| {
                                                                    s1.update(cx, |s, cx| {
                                                                        s.engine_mut()
                                                                            .anim_set_param_type(
                                                                                pi, 1,
                                                                            );
                                                                        s.refresh_animator(cx);
                                                                    });
                                                                }),
                                                        )
                                                        .item(
                                                            PopupMenuItem::new("Bool")
                                                                .checked(cur_t == 2)
                                                                .on_click(move |_, _, cx| {
                                                                    s2.update(cx, |s, cx| {
                                                                        s.engine_mut()
                                                                            .anim_set_param_type(
                                                                                pi, 2,
                                                                            );
                                                                        s.refresh_animator(cx);
                                                                    });
                                                                }),
                                                        )
                                                        .item(
                                                            PopupMenuItem::new("Trigger")
                                                                .checked(cur_t == 3)
                                                                .on_click(move |_, _, cx| {
                                                                    s3.update(cx, |s, cx| {
                                                                        s.engine_mut()
                                                                            .anim_set_param_type(
                                                                                pi, 3,
                                                                            );
                                                                        s.refresh_animator(cx);
                                                                    });
                                                                }),
                                                        )
                                                    }),
                                            )
                                            .child(if editing_name {
                                                div()
                                                    .flex_1()
                                                    .min_w_0()
                                                    .child(
                                                        Input::new(&self.text_input)
                                                            .small()
                                                            .h(px(22.0)),
                                                    )
                                                    .into_any_element()
                                            } else {
                                                div()
                                                    .id(("an-pn", p.index))
                                                    .flex_1()
                                                    .min_w_0()
                                                    .truncate()
                                                    .text_size(px(theme::TEXT_SM))
                                                    .text_color(theme::text_primary())
                                                    .cursor_text()
                                                    .on_click(cx.listener(
                                                        move |this, _, window, cx| {
                                                            this.start_text_edit(
                                                                TextEditTarget::ParamName(pi),
                                                                &pname_for_ren,
                                                                "Parameter name…",
                                                                window,
                                                                cx,
                                                            );
                                                        },
                                                    ))
                                                    .child(pname.clone())
                                                    .into_any_element()
                                            }),
                                    )
                                    .child(
                                        div()
                                            .flex()
                                            .flex_none()
                                            .items_center()
                                            .child(
                                                icon_btn(
                                                    ("an-p-up", p.index),
                                                    icons::ARROW_UP,
                                                    "Move up",
                                                )
                                                .when(!can_up, |s| s.opacity(0.25))
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    if can_up {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().anim_move_param(pi, -1);
                                                            s.refresh_animator(cx);
                                                        });
                                                    }
                                                })),
                                            )
                                            .child(
                                                icon_btn(
                                                    ("an-p-dn", p.index),
                                                    icons::ARROW_DOWN,
                                                    "Move down",
                                                )
                                                .when(!can_down, |s| s.opacity(0.25))
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    if can_down {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut().anim_move_param(pi, 1);
                                                            s.refresh_animator(cx);
                                                        });
                                                    }
                                                })),
                                            )
                                            .child(
                                                icon_btn(
                                                    ("an-rm-p", p.index),
                                                    icons::TRASH,
                                                    "Remove parameter",
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().anim_remove_param(pi);
                                                        s.refresh_animator(cx);
                                                    });
                                                })),
                                            ),
                                    ),
                            )
                            // Default value row
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .justify_between()
                                    .pl(px(23.0))
                                    .child(meta_text(match p.param_type.as_str() {
                                        "Trigger" => "Trigger",
                                        _ => "Default",
                                    }))
                                    .child(match p.param_type.as_str() {
                                        "Trigger" => div()
                                            .size(px(8.0))
                                            .rounded_full()
                                            .border_1()
                                            .border_color(theme::success())
                                            .into_any_element(),
                                        "Bool" => {
                                            let on = pdef != 0.0;
                                            switch(("an-pb", p.index), on)
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().anim_set_param_default(
                                                            pi,
                                                            if on { 0.0 } else { 1.0 },
                                                        );
                                                        s.refresh_animator(cx);
                                                    });
                                                }))
                                                .into_any_element()
                                        }
                                        _ => {
                                            let is_int = p.param_type == "Int";
                                            let step = if is_int { 1.0 } else { 0.5 };
                                            let display = if is_int {
                                                format!("{}", pdef.round() as i32)
                                            } else {
                                                format!("{pdef:.2}")
                                            };
                                            div()
                                                .flex()
                                                .items_center()
                                                .gap(px(2.0))
                                                .child(
                                                    icon_btn(
                                                        ("an-pd-d", p.index),
                                                        icons::MINUS,
                                                        "Decrease default",
                                                    )
                                                    .on_click(cx.listener(
                                                        move |this, _, _, cx| {
                                                            let next = pdef - step;
                                                            this.store.update(cx, |s, cx| {
                                                                s.engine_mut()
                                                                    .anim_set_param_default(
                                                                        pi, next,
                                                                    );
                                                                s.refresh_animator(cx);
                                                            });
                                                        },
                                                    )),
                                                )
                                                .child(if editing_def {
                                                    div()
                                                        .w(px(56.0))
                                                        .child(
                                                            Input::new(&self.text_input)
                                                                .small()
                                                                .h(px(20.0)),
                                                        )
                                                        .into_any_element()
                                                } else {
                                                    div()
                                                        .id(("an-pd-v", p.index))
                                                        .min_w(px(42.0))
                                                        .h(px(20.0))
                                                        .px(px(4.0))
                                                        .rounded(px(theme::RADIUS_SM))
                                                        .bg(theme::bg_input())
                                                        .flex()
                                                        .items_center()
                                                        .justify_center()
                                                        .font_family(theme::font_mono())
                                                        .text_size(px(theme::TEXT_XS))
                                                        .cursor_text()
                                                        .on_click(cx.listener(
                                                            move |this, _, window, cx| {
                                                                let init = if is_int {
                                                                    format!("{}", pdef.round() as i32)
                                                                } else {
                                                                    format!("{pdef:.2}")
                                                                };
                                                                this.start_text_edit(
                                                                    TextEditTarget::ParamDefault(
                                                                        pi,
                                                                        ptype_for_def.clone(),
                                                                    ),
                                                                    &init,
                                                                    "0",
                                                                    window,
                                                                    cx,
                                                                );
                                                            },
                                                        ))
                                                        .child(display)
                                                        .into_any_element()
                                                })
                                                .child(
                                                    icon_btn(
                                                        ("an-pd-i", p.index),
                                                        icons::PLUS,
                                                        "Increase default",
                                                    )
                                                    .on_click(cx.listener(
                                                        move |this, _, _, cx| {
                                                            let next = pdef + step;
                                                            this.store.update(cx, |s, cx| {
                                                                s.engine_mut()
                                                                    .anim_set_param_default(
                                                                        pi, next,
                                                                    );
                                                                s.refresh_animator(cx);
                                                            });
                                                        },
                                                    )),
                                                )
                                                .into_any_element()
                                        }
                                    }),
                            )
                    })),
            );

        div()
            .flex_none()
            .w(px(252.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_r_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            .child(layers_section)
            .child(params_section)
            .into_any_element()
    }

    fn render_graph_pane(&self, anim: &AnimatorState, cx: &mut Context<Self>) -> gpui::AnyElement {
        let pan = self.pan;
        let zoom = self.zoom;
        let canvas_bounds_cell = self.canvas_bounds.clone();
        let states_for_edges = anim.states.clone();
        let transitions_for_edges = anim.transitions.clone();
        let entry_pos = anim.entry_pos;
        let any_pos = anim.any_state_pos;
        let def_state = anim.default_state;
        let sel_kind = anim.selection.kind.clone();
        let sel_kind_canvas = sel_kind.clone();
        let sel_idx = anim.selection.index;
        let hovered_tr = self.hovered_transition;
        let connecting_from = self.connecting_from;
        let hovered_target = self.hovered_target_state;
        let cursor_graph = self.last_mouse_graph;
        let is_dark = theme::current_theme().palette().is_dark;

        // Precompute edge slots & midpoints for condition badges
        let edge_slots = compute_edge_slots(&anim.transitions);
        let mut badge_items: Vec<(usize, (f32, f32), usize, bool, bool)> = Vec::new();
        for (i, tr) in anim.transitions.iter().enumerate() {
            if let (Some(fc), Some(tc)) = (
                node_center_from_anim(anim, tr.from),
                node_center_from_anim(anim, tr.to),
            ) {
                let geom = compute_edge_geometry(tr.from, tr.to, fc, tc, edge_slots[i]);
                let is_sel = sel_kind == "transition" && sel_idx == tr.index as i32;
                if !tr.conditions.is_empty() || tr.has_exit_time || is_sel {
                    badge_items.push((
                        tr.index,
                        geom.mid(),
                        tr.conditions.len(),
                        tr.has_exit_time,
                        is_sel,
                    ));
                }
            }
        }

        let is_panning = matches!(self.drag, Some(DragTarget::Pan { moved: true, .. }));
        let snap_on = self.snap_to_grid;
        let menu_store = self.store.clone();
        let menu_view = cx.entity().clone();
        let menu_hovered_tr = self.hovered_transition;
        let menu_cursor_graph = self.last_mouse_graph;

        let nw = NODE_W * zoom;
        let nh = NODE_H * zoom;
        let nr = (NODE_RADIUS * zoom).max(3.0);
        let port_sz = (PORT_SIZE * zoom).clamp(7.0, 14.0);
        let font_title = (theme::TEXT_MD * zoom).clamp(8.5, 16.0);
        let font_sub = (theme::TEXT_XS * zoom).clamp(7.0, 12.5);
        let pad_x = (10.0 * zoom).clamp(5.0, 16.0);

        let entry_screen = (pan.0 + entry_pos[0] * zoom, pan.1 + entry_pos[1] * zoom);
        let any_screen = (pan.0 + any_pos[0] * zoom, pan.1 + any_pos[1] * zoom);

        let connect_source_name = connecting_from.map(|f| state_display_name(anim, f));

        let graph_div = div()
            .id("an-graph-canvas")
            .flex_1()
            .h_full()
            .relative()
            .bg(theme::bg_canvas())
            .overflow_hidden()
            .when(is_panning || self.space_down || self.alt_down, |s| {
                s.cursor_grab()
            })
            .when(connecting_from.is_some(), |s| s.cursor_crosshair())
            .on_mouse_down(MouseButton::Left, cx.listener(Self::on_canvas_down_left))
            .on_mouse_down(
                MouseButton::Middle,
                cx.listener(Self::on_canvas_down_middle),
            )
            .on_mouse_down(MouseButton::Right, cx.listener(Self::on_canvas_down_right))
            .on_mouse_move(cx.listener(Self::on_graph_move))
            .on_mouse_up(MouseButton::Left, cx.listener(Self::on_graph_up))
            .on_mouse_up(MouseButton::Middle, cx.listener(Self::on_graph_up))
            .on_mouse_up_out(MouseButton::Left, cx.listener(Self::on_graph_up))
            .on_mouse_up_out(MouseButton::Middle, cx.listener(Self::on_graph_up))
            .on_scroll_wheel(cx.listener(Self::on_graph_wheel))
            .context_menu(move |menu, _, _| {
                if let Some(ti) = menu_hovered_tr {
                    let st_sel = menu_store.clone();
                    let st_del = menu_store.clone();
                    let ti_i32 = ti as i32;
                    return menu
                        .item(PopupMenuItem::new("Inspect Transition").on_click(move |_, _, cx| {
                            st_sel.update(cx, |s, cx| {
                                s.engine_mut().anim_select(2, ti_i32);
                                s.refresh_animator(cx);
                            });
                        }))
                        .separator()
                        .item(PopupMenuItem::new("Delete Transition").on_click(move |_, _, cx| {
                            st_del.update(cx, |s, cx| {
                                s.engine_mut().anim_remove_transition(ti_i32);
                                s.refresh_animator(cx);
                            });
                        }));
                }

                let v_add = menu_view.clone();
                let v_fit = menu_view.clone();
                let v_rst = menu_view.clone();
                let v_snap = menu_view.clone();
                let st_layout = menu_store.clone();
                let v_layout = menu_view.clone();
                let (gx, gy) = menu_cursor_graph;
                menu.item(PopupMenuItem::new("Create State").on_click(move |_, _, cx| {
                    v_add.update(cx, |v, cx| v.add_state_at(gx, gy, cx));
                }))
                .separator()
                .item(PopupMenuItem::new("Auto Layout").on_click(move |_, _, cx| {
                    st_layout.update(cx, |s, cx| {
                        s.engine_mut().anim_auto_layout();
                        s.refresh_animator(cx);
                    });
                    v_layout.update(cx, |v, cx| v.frame_all(cx));
                }))
                .item(PopupMenuItem::new("Frame All (F)").on_click(move |_, _, cx| {
                    v_fit.update(cx, |v, cx| v.frame_all(cx));
                }))
                .item(
                    PopupMenuItem::new("Reset Zoom (100%)").on_click(move |_, _, cx| {
                        v_rst.update(cx, |v, cx| v.reset_zoom(cx));
                    }),
                )
                .separator()
                .item(
                    PopupMenuItem::new("Grid Snap")
                        .checked(snap_on)
                        .on_click(move |_, _, cx| {
                            v_snap.update(cx, |v, cx| {
                                v.snap_to_grid = !v.snap_to_grid;
                                cx.notify();
                            });
                        }),
                )
            })
            // Grid + transitions + arrowheads + live preview arrow painted via canvas
            .child(
                canvas(
                    move |bounds, _, _| {
                        canvas_bounds_cell.set(bounds);
                        bounds
                    },
                    move |bounds, _, window, _| {
                        let ox = f32::from(bounds.origin.x);
                        let oy = f32::from(bounds.origin.y);
                        let bw = f32::from(bounds.size.width);
                        let bh = f32::from(bounds.size.height);

                        // Dual-level crisp grid
                        let step_screen = GRID_SPACING * zoom;
                        let draw_minor = step_screen >= 8.0;
                        let minor_col = if is_dark {
                            rgba(0xffffff09)
                        } else {
                            rgba(0x0000000a)
                        };
                        let major_col = if is_dark {
                            rgba(0xffffff14)
                        } else {
                            rgba(0x00000016)
                        };

                        let g_left = -pan.0 / zoom;
                        let g_top = -pan.1 / zoom;
                        let g_right = (bw - pan.0) / zoom;
                        let g_bottom = (bh - pan.1) / zoom;

                        let x_start = (g_left / GRID_SPACING).floor() as i32;
                        let x_end = (g_right / GRID_SPACING).ceil() as i32;
                        let y_start = (g_top / GRID_SPACING).floor() as i32;
                        let y_end = (g_bottom / GRID_SPACING).ceil() as i32;

                        for gx_i in x_start..=x_end {
                            let is_major = gx_i.rem_euclid(GRID_MAJOR_EVERY) == 0;
                            if !is_major && !draw_minor {
                                continue;
                            }
                            let sx = ox + pan.0 + (gx_i as f32 * GRID_SPACING) * zoom;
                            let mut pb = PathBuilder::stroke(px(1.0));
                            pb.move_to(point(px(sx), px(oy)));
                            pb.line_to(point(px(sx), px(oy + bh)));
                            if let Ok(path) = pb.build() {
                                window.paint_path(path, if is_major { major_col } else { minor_col });
                            }
                        }
                        for gy_i in y_start..=y_end {
                            let is_major = gy_i.rem_euclid(GRID_MAJOR_EVERY) == 0;
                            if !is_major && !draw_minor {
                                continue;
                            }
                            let sy = oy + pan.1 + (gy_i as f32 * GRID_SPACING) * zoom;
                            let mut pb = PathBuilder::stroke(px(1.0));
                            pb.move_to(point(px(ox), px(sy)));
                            pb.line_to(point(px(ox + bw), px(sy)));
                            if let Ok(path) = pb.build() {
                                window.paint_path(path, if is_major { major_col } else { minor_col });
                            }
                        }

                        let center_of = |idx: i32| -> Option<(f32, f32)> {
                            if idx == -1 {
                                Some((any_pos[0] + NODE_W * 0.5, any_pos[1] + NODE_H * 0.5))
                            } else if idx == -2 {
                                Some((entry_pos[0] + NODE_W * 0.5, entry_pos[1] + NODE_H * 0.5))
                            } else {
                                states_for_edges
                                    .get(idx as usize)
                                    .map(|s| (s.x + NODE_W * 0.5, s.y + NODE_H * 0.5))
                            }
                        };
                        let to_s = |p: (f32, f32)| graph_to_screen(p.0, p.1, (ox, oy), pan, zoom);

                        // Entry -> Default State arrow
                        if let Some(tc) = center_of(def_state) {
                            let ec = (entry_pos[0] + NODE_W * 0.5, entry_pos[1] + NODE_H * 0.5);
                            let geom = compute_edge_geometry(
                                -2,
                                def_state,
                                ec,
                                tc,
                                EdgeSlot {
                                    offset: 0.0,
                                    self_slot: 0,
                                },
                            );
                            let pts: Vec<_> = sample_edge_polyline(geom, 16)
                                .into_iter()
                                .map(to_s)
                                .collect();
                            paint_polyline(window, &pts, (2.2 * zoom).max(1.6), theme::success());
                            let (end, dir) = geom.end_and_dir();
                            paint_arrowhead(window, to_s(end), dir, zoom, theme::success());
                        }

                        // State & Any-State transitions
                        let slots = compute_edge_slots(&transitions_for_edges);
                        for (i, tr) in transitions_for_edges.iter().enumerate() {
                            let (Some(fc), Some(tc)) = (center_of(tr.from), center_of(tr.to)) else {
                                continue;
                            };
                            let geom = compute_edge_geometry(tr.from, tr.to, fc, tc, slots[i]);
                            let is_sel = sel_kind_canvas == "transition" && sel_idx == tr.index as i32;
                            let is_hov = hovered_tr == Some(i);
                            let is_any = tr.from == -1;
                            let base_col: Hsla = if is_sel {
                                theme::accent()
                            } else if is_hov {
                                theme::accent_text()
                            } else if is_any {
                                theme::info_tint()
                            } else {
                                theme::text_muted()
                            };
                            let stroke_w = if is_sel {
                                (2.8 * zoom).max(2.2)
                            } else if is_hov {
                                (2.4 * zoom).max(1.9)
                            } else {
                                (1.7 * zoom).max(1.25)
                            };
                            let pts: Vec<_> = sample_edge_polyline(geom, 20)
                                .into_iter()
                                .map(to_s)
                                .collect();
                            if is_sel {
                                paint_polyline(
                                    window,
                                    &pts,
                                    stroke_w + 4.0,
                                    rgba(0x4d8ff535).into(),
                                );
                            }
                            paint_polyline(window, &pts, stroke_w, base_col);
                            let (end, dir) = geom.end_and_dir();
                            paint_arrowhead(window, to_s(end), dir, zoom, base_col);
                        }

                        // Live transition creation preview arrow
                        if let Some(from) = connecting_from {
                            if let Some(fc) = center_of(from) {
                                let hw = NODE_W * 0.5 + 1.5;
                                let hh = NODE_H * 0.5 + 1.5;
                                let target_pt = hovered_target
                                    .and_then(|t| if t >= 0 { center_of(t) } else { None })
                                    .unwrap_or(cursor_graph);
                                let dir = normalize(target_pt.0 - fc.0, target_pt.1 - fc.1);
                                let start = clip_ray_to_rect(fc.0, fc.1, dir.0, dir.1, hw, hh);
                                let end = if let Some(t) = hovered_target {
                                    if t >= 0 {
                                        if let Some(tc) = center_of(t) {
                                            clip_ray_to_rect(tc.0, tc.1, -dir.0, -dir.1, hw, hh)
                                        } else {
                                            cursor_graph
                                        }
                                    } else {
                                        cursor_graph
                                    }
                                } else {
                                    cursor_graph
                                };
                                let p_col = if hovered_target.is_some() {
                                    theme::success()
                                } else {
                                    theme::accent()
                                };
                                let pts = [to_s(start), to_s(end)];
                                paint_polyline(window, &pts, 2.2, p_col);
                                paint_arrowhead(window, to_s(end), dir, zoom.max(0.85), p_col);
                            }
                        }
                    },
                )
                .absolute()
                .size_full(),
            )
            // Transition midpoint badges (condition count / exit time)
            .children(badge_items.into_iter().map(|(ti, mid, c_count, has_et, is_sel)| {
                let (mx, my) = (pan.0 + mid.0 * zoom, pan.1 + mid.1 * zoom);
                let label = if c_count > 0 && has_et {
                    format!("{c_count}c·ET")
                } else if c_count > 0 {
                    format!("{c_count}")
                } else if has_et {
                    "ET".to_string()
                } else {
                    "•".to_string()
                };
                div()
                    .id(("an-tr-bdg", ti))
                    .absolute()
                    .left(px(mx - 16.0))
                    .top(px(my - 9.0))
                    .min_w(px(20.0))
                    .h(px(17.0))
                    .px(px(5.0))
                    .rounded_full()
                    .bg(if is_sel {
                        theme::accent()
                    } else {
                        theme::bg_elevated()
                    })
                    .border_1()
                    .border_color(if is_sel {
                        theme::accent_hover()
                    } else {
                        theme::border_strong()
                    })
                    .flex()
                    .items_center()
                    .justify_center()
                    .font_family(theme::font_mono())
                    .text_size(px(9.5))
                    .text_color(if is_sel {
                        rgb(0xffffff).into()
                    } else {
                        theme::text_secondary()
                    })
                    .cursor_pointer()
                    .on_mouse_down(
                        MouseButton::Left,
                        cx.listener(move |this, _, window, cx| {
                            cx.stop_propagation();
                            window.focus(&this.focus_handle);
                            this.store.update(cx, |s, cx| {
                                s.engine_mut().anim_select(2, ti as i32);
                                s.refresh_animator(cx);
                            });
                        }),
                    )
                    .child(label)
            }))
            // Entry Node (selectable + draggable, protected from deletion)
            .child({
                let is_sel = sel_kind == "entry";
                let def_pos = anim
                    .states
                    .get(def_state.max(0) as usize)
                    .map(|s| (s.x, s.y));
                let v_frame = cx.entity().clone();
                div()
                    .id("an-entry-wrap")
                    .absolute()
                    .left(px(entry_screen.0))
                    .top(px(entry_screen.1))
                    .w(px(nw))
                    .h(px(nh))
                    .child(
                        div()
                            .id("an-entry-node")
                            .size_full()
                            .rounded(px(nr))
                            .bg(theme::bg_elevated())
                            .border_2()
                            .border_color(if is_sel {
                                theme::accent()
                            } else {
                                theme::success()
                            })
                            .shadow_sm()
                            .px(px(pad_x))
                            .flex()
                            .items_center()
                            .justify_between()
                            .cursor_pointer()
                            .on_mouse_down(
                                MouseButton::Left,
                                cx.listener(move |this, ev: &MouseDownEvent, window, cx| {
                                    cx.stop_propagation();
                                    this.begin_node_drag(
                                        -2,
                                        (entry_pos[0], entry_pos[1]),
                                        ev,
                                        window,
                                        cx,
                                    );
                                }),
                            )
                            .context_menu(move |menu, _, _| {
                                let vf = v_frame.clone();
                                menu.item(
                                    PopupMenuItem::new("Frame Default State")
                                        .disabled(def_pos.is_none())
                                        .on_click(move |_, _, cx| {
                                            if let Some(p) = def_pos {
                                                vf.update(cx, |v, cx| v.frame_node(p, cx));
                                            }
                                        }),
                                )
                            })
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px((7.0 * zoom).clamp(4.0, 10.0)))
                                    .child(
                                        div()
                                            .size(px((8.0 * zoom).clamp(5.0, 12.0)))
                                            .rounded_full()
                                            .bg(theme::success()),
                                    )
                                    .child(
                                        div()
                                            .text_size(px(font_title))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text_primary())
                                            .child("Entry"),
                                    ),
                            )
                            .when(zoom >= 0.65, |el| el.child(meta_text("START"))),
                    )
            })
            // Any State Node (selectable + draggable + port handle + right-click Make Transition)
            .child({
                let is_sel = sel_kind == "any_state";
                let is_conn = connecting_from == Some(-1);
                let v_mk = cx.entity().clone();
                let st_rst = self.store.clone();
                div()
                    .id("an-any-wrap")
                    .absolute()
                    .left(px(any_screen.0))
                    .top(px(any_screen.1))
                    .w(px(nw))
                    .h(px(nh))
                    .child(
                        div()
                            .id("an-any-state")
                            .size_full()
                            .relative()
                            .rounded(px(nr))
                            .bg(theme::bg_elevated())
                            .border_2()
                            .border_color(if is_conn || is_sel {
                                theme::accent()
                            } else {
                                theme::info_tint()
                            })
                            .shadow_sm()
                            .px(px(pad_x))
                            .flex()
                            .items_center()
                            .justify_between()
                            .cursor_pointer()
                            .on_mouse_down(
                                MouseButton::Left,
                                cx.listener(move |this, ev: &MouseDownEvent, window, cx| {
                                    cx.stop_propagation();
                                    if this.connecting_from.is_some() {
                                        this.connecting_from = None;
                                        cx.notify();
                                        return;
                                    }
                                    this.begin_node_drag(
                                        -1,
                                        (any_pos[0], any_pos[1]),
                                        ev,
                                        window,
                                        cx,
                                    );
                                }),
                            )
                            .context_menu(move |menu, _, _| {
                                let vm = v_mk.clone();
                                let sr = st_rst.clone();
                                menu.item(PopupMenuItem::new("Make Transition").on_click(
                                    move |_, _, cx| {
                                        vm.update(cx, |v, cx| {
                                            v.connecting_from = Some(-1);
                                            cx.notify();
                                        });
                                    },
                                ))
                                .separator()
                                .item(PopupMenuItem::new("Reset Position").on_click(
                                    move |_, _, cx| {
                                        sr.update(cx, |s, cx| {
                                            s.engine_mut().anim_set_any_state_pos(60.0, 260.0, false);
                                            s.refresh_animator(cx);
                                        });
                                    },
                                ))
                            })
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px((7.0 * zoom).clamp(4.0, 10.0)))
                                    .child(
                                        div()
                                            .size(px((8.0 * zoom).clamp(5.0, 12.0)))
                                            .rounded_full()
                                            .bg(theme::info_tint()),
                                    )
                                    .child(
                                        div()
                                            .text_size(px(font_title))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text_primary())
                                            .child("Any State"),
                                    ),
                            )
                            .when(zoom >= 0.65, |el| el.child(meta_text("ANY")))
                            // Connection output port on right edge
                            .child(
                                div()
                                    .id("an-any-port")
                                    .absolute()
                                    .right(px(-port_sz * 0.5))
                                    .top(px((nh - port_sz) * 0.5))
                                    .size(px(port_sz))
                                    .rounded_full()
                                    .bg(theme::info_tint())
                                    .border_1()
                                    .border_color(theme::bg_canvas())
                                    .cursor_crosshair()
                                    .on_mouse_down(
                                        MouseButton::Left,
                                        cx.listener(|this, _, _, cx| {
                                            cx.stop_propagation();
                                            this.connecting_from = Some(-1);
                                            cx.notify();
                                        }),
                                    ),
                            ),
                    )
            })
            // State Nodes
            .children(anim.states.iter().map(|st| {
                let si = st.index as i32;
                let is_sel = sel_kind == "state" && sel_idx == si;
                let is_def = st.is_default;
                let is_src = connecting_from == Some(si);
                let is_target_hov = connecting_from.is_some() && hovered_target == Some(si);
                let is_blend = st.blend != "Single Clip";
                let (sx, sy) = (pan.0 + st.x * zoom, pan.1 + st.y * zoom);
                let (gx, gy) = (st.x, st.y);
                let name_for_ren = st.name.clone();
                let name_for_menu = st.name.clone();

                let border_col = if is_target_hov {
                    theme::success()
                } else if is_src || is_sel {
                    theme::accent()
                } else if is_def {
                    theme::warn_tint()
                } else {
                    theme::border_strong()
                };
                let accent_stripe = if is_def {
                    theme::warn_tint()
                } else if is_blend {
                    theme::info_tint()
                } else {
                    theme::border_strong()
                };

                let show_port = is_sel || self.hovered_node == Some(si) || connecting_from.is_some();
                let v_mk = cx.entity().clone();
                let v_ren = cx.entity().clone();
                let st_def = self.store.clone();
                let st_dup = self.store.clone();
                let st_del = self.store.clone();

                div()
                    .id(("an-st-wrap", st.index))
                    .absolute()
                    .left(px(sx))
                    .top(px(sy))
                    .w(px(nw))
                    .h(px(nh))
                    .child(
                        div()
                            .id(("an-st", st.index))
                            .size_full()
                            .relative()
                            .rounded(px(nr))
                            .bg(if is_sel {
                                theme::bg_elevated()
                            } else {
                                theme::bg_panel()
                            })
                            .border_2()
                            .border_color(border_col)
                            .shadow_sm()
                            .flex()
                            .items_center()
                            .cursor_pointer()
                            .on_hover(cx.listener(move |this, hovered: &bool, _, cx| {
                                if *hovered {
                                    this.hovered_node = Some(si);
                                } else if this.hovered_node == Some(si) {
                                    this.hovered_node = None;
                                }
                                cx.notify();
                            }))
                            .on_mouse_down(
                                MouseButton::Left,
                                cx.listener(move |this, ev: &MouseDownEvent, window, cx| {
                                    cx.stop_propagation();
                                    if this.connecting_from.is_some() {
                                        this.finish_transition_to(si, cx);
                                        return;
                                    }
                                    if ev.click_count >= 2 {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_select(1, si);
                                            s.refresh_animator(cx);
                                        });
                                        this.start_text_edit(
                                            TextEditTarget::StateName(si),
                                            &name_for_ren,
                                            "State name…",
                                            window,
                                            cx,
                                        );
                                        return;
                                    }
                                    this.begin_node_drag(si, (gx, gy), ev, window, cx);
                                }),
                            )
                            .context_menu(move |menu, _, _| {
                                let vm = v_mk.clone();
                                let vr = v_ren.clone();
                                let sd = st_def.clone();
                                let sdup = st_dup.clone();
                                let sdel = st_del.clone();
                                let nm = name_for_menu.clone();
                                menu.item(PopupMenuItem::new("Make Transition").on_click(
                                    move |_, _, cx| {
                                        vm.update(cx, |v, cx| {
                                            v.connecting_from = Some(si);
                                            cx.notify();
                                        });
                                    },
                                ))
                                .item(
                                    PopupMenuItem::new("Set as Layer Default State")
                                        .disabled(is_def)
                                        .on_click(move |_, _, cx| {
                                            sd.update(cx, |s, cx| {
                                                s.engine_mut().anim_set_default_state(si);
                                                s.refresh_animator(cx);
                                            });
                                        }),
                                )
                                .separator()
                                .item(PopupMenuItem::new("Rename").on_click(
                                    move |_, window, cx| {
                                        vr.update(cx, |v, cx| {
                                            v.store.update(cx, |s, cx| {
                                                s.engine_mut().anim_select(1, si);
                                                s.refresh_animator(cx);
                                            });
                                            v.start_text_edit(
                                                TextEditTarget::StateName(si),
                                                &nm,
                                                "State name…",
                                                window,
                                                cx,
                                            );
                                        });
                                    },
                                ))
                                .item(PopupMenuItem::new("Duplicate").on_click(move |_, _, cx| {
                                    sdup.update(cx, |s, cx| {
                                        s.engine_mut().anim_duplicate_state(si);
                                        s.refresh_animator(cx);
                                    });
                                }))
                                .separator()
                                .item(PopupMenuItem::new("Delete").on_click(move |_, _, cx| {
                                    sdel.update(cx, |s, cx| {
                                        s.engine_mut().anim_remove_state(si);
                                        s.refresh_animator(cx);
                                    });
                                }))
                            })
                            // Left color stripe indicating Default / Blend / Normal state
                            .child(
                                div()
                                    .flex_none()
                                    .w(px((4.0 * zoom).clamp(2.5, 6.0)))
                                    .h_full()
                                    .rounded_l(px((nr - 1.5).max(1.0)))
                                    .bg(accent_stripe),
                            )
                            // State content
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .px(px((8.0 * zoom).clamp(4.0, 12.0)))
                                    .flex()
                                    .flex_col()
                                    .justify_center()
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .gap(px(4.0))
                                            .child(
                                                div()
                                                    .truncate()
                                                    .text_size(px(font_title))
                                                    .font_weight(FontWeight::SEMIBOLD)
                                                    .text_color(theme::text_primary())
                                                    .child(st.name.clone()),
                                            )
                                            .when(is_def && zoom >= 0.7, |el| {
                                                el.child(
                                                    div()
                                                        .flex_none()
                                                        .px(px(4.0))
                                                        .rounded(px(3.0))
                                                        .bg(rgba(0xe2b05a2e))
                                                        .font_family(theme::font_mono())
                                                        .text_size(px(8.5))
                                                        .text_color(theme::warn_tint())
                                                        .child("DEF"),
                                                )
                                            }),
                                    )
                                    .when(zoom >= 0.48, |el| {
                                        el.child(
                                            div()
                                                .flex()
                                                .items_center()
                                                .justify_between()
                                                .gap(px(4.0))
                                                .child(
                                                    div()
                                                        .truncate()
                                                        .font_family(theme::font_mono())
                                                        .text_size(px(font_sub))
                                                        .text_color(theme::text_muted())
                                                        .child(if is_blend {
                                                            st.blend.clone()
                                                        } else if st.clip.is_empty() {
                                                            "(no clip)".to_string()
                                                        } else {
                                                            st.clip.clone()
                                                        }),
                                                )
                                                .when(
                                                    (st.speed - 1.0).abs() > 0.01 && zoom >= 0.75,
                                                    |el| {
                                                        el.child(
                                                            div()
                                                                .flex_none()
                                                                .font_family(theme::font_mono())
                                                                .text_size(px(9.0))
                                                                .text_color(theme::accent_text())
                                                                .child(format!("{:.1}x", st.speed)),
                                                        )
                                                    },
                                                ),
                                        )
                                    }),
                            )
                            // Connection output port on right edge
                            .when(show_port && connecting_from.is_none(), |el| {
                                el.child(
                                    div()
                                        .id(("an-st-port", st.index))
                                        .absolute()
                                        .right(px(-port_sz * 0.5))
                                        .top(px((nh - port_sz) * 0.5))
                                        .size(px(port_sz))
                                        .rounded_full()
                                        .bg(theme::accent())
                                        .border_1()
                                        .border_color(theme::bg_canvas())
                                        .cursor_crosshair()
                                        .on_mouse_down(
                                            MouseButton::Left,
                                            cx.listener(move |this, _, _, cx| {
                                                cx.stop_propagation();
                                                this.connecting_from = Some(si);
                                                cx.notify();
                                            }),
                                        ),
                                )
                            }),
                    )
            }))
            // Connecting mode banner (top-left)
            .when_some(connect_source_name, |el, src_name| {
                el.child(
                    div()
                        .absolute()
                        .left(px(12.0))
                        .top(px(12.0))
                        .px(px(10.0))
                        .py(px(6.0))
                        .rounded(px(theme::RADIUS))
                        .bg(theme::accent())
                        .shadow_md()
                        .flex()
                        .items_center()
                        .gap(px(8.0))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_SM))
                                .font_weight(FontWeight::MEDIUM)
                                .text_color(rgb(0xffffff))
                                .child(format!(
                                    "Transition from \"{src_name}\" → click a target state (Esc / right-click cancels)"
                                )),
                        )
                        .child(
                            div()
                                .id("an-cancel-tr")
                                .px(px(6.0))
                                .py(px(2.0))
                                .rounded(px(theme::RADIUS_SM))
                                .bg(rgba(0xffffff26))
                                .text_size(px(theme::TEXT_XS))
                                .text_color(rgb(0xffffff))
                                .cursor_pointer()
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.connecting_from = None;
                                    this.hovered_target_state = None;
                                    cx.notify();
                                }))
                                .child("Cancel"),
                        ),
                )
            })
            // Bottom-left control hint bar
            .child(
                div()
                    .absolute()
                    .left(px(10.0))
                    .bottom(px(10.0))
                    .px(px(8.0))
                    .py(px(4.0))
                    .rounded(px(theme::RADIUS_SM))
                    .bg(if is_dark {
                        rgba(0x1a1c20cc)
                    } else {
                        rgba(0xffffffcc)
                    })
                    .border_1()
                    .border_color(theme::border_subtle())
                    .text_size(px(10.0))
                    .text_color(theme::text_muted())
                    .child("Drag node · Right-click menu · Drag empty/Alt/Middle pan · Scroll zoom · F fit · Del delete"),
            )
            // Bottom-right zoom controls pill
            .child(
                div()
                    .absolute()
                    .right(px(10.0))
                    .bottom(px(10.0))
                    .h(px(26.0))
                    .px(px(4.0))
                    .rounded(px(theme::RADIUS))
                    .bg(if is_dark {
                        rgba(0x1a1c20e6)
                    } else {
                        rgba(0xffffffe6)
                    })
                    .border_1()
                    .border_color(theme::border())
                    .flex()
                    .items_center()
                    .gap(px(2.0))
                    .child(
                        icon_btn("an-zoom-out", icons::MINUS, "Zoom out (-)")
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.zoom_by(1.0 / 1.2, None, cx);
                            })),
                    )
                    .child(
                        div()
                            .id("an-zoom-reset")
                            .min_w(px(42.0))
                            .h(px(20.0))
                            .px(px(4.0))
                            .rounded(px(theme::RADIUS_SM))
                            .hover(|s| s.bg(theme::bg_hover()))
                            .flex()
                            .items_center()
                            .justify_center()
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_XS))
                            .text_color(theme::text_secondary())
                            .cursor_pointer()
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.reset_zoom(cx);
                            }))
                            .child(format!("{:.0}%", zoom * 100.0)),
                    )
                    .child(
                        icon_btn("an-zoom-in", icons::PLUS, "Zoom in (+)")
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.zoom_by(1.2, None, cx);
                            })),
                    )
                    .child(vdivider())
                    .child(
                        ghost_btn("an-zoom-fit", None, "Fit", false)
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.frame_all(cx);
                            })),
                    ),
            );

        graph_div.into_any_element()
    }

    fn render_inspector(&self, anim: &AnimatorState, cx: &mut Context<Self>) -> gpui::AnyElement {
        div()
            .flex_none()
            .w(px(316.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_l_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            .child(
                div()
                    .h(px(32.0))
                    .px(px(12.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM + 0.5))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_secondary())
                            .child(match anim.selection.kind.as_str() {
                                "state" => "State Inspector",
                                "transition" => "Transition Inspector",
                                "entry" => "Entry Node",
                                "any_state" => "Any State Node",
                                _ => "Controller Inspector",
                            }),
                    )
                    .when(!anim.model.is_empty(), |s| {
                        s.child(badge(
                            anim.model
                                .rsplit('/')
                                .next()
                                .unwrap_or(&anim.model)
                                .to_string(),
                        ))
                    }),
            )
            .child(
                div()
                    .id("an-insp-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .p(px(12.0))
                    .flex()
                    .flex_col()
                    .gap(px(12.0))
                    .child(match anim.selection.kind.as_str() {
                        "state" => self.render_state_inspector(anim, cx).into_any_element(),
                        "transition" => self
                            .render_transition_inspector(anim, cx)
                            .into_any_element(),
                        "entry" => self.render_entry_inspector(anim, cx).into_any_element(),
                        "any_state" => self
                            .render_any_state_inspector(anim, cx)
                            .into_any_element(),
                        _ => self
                            .render_controller_inspector(anim, cx)
                            .into_any_element(),
                    }),
            )
            .into_any_element()
    }

    fn render_state_inspector(
        &self,
        anim: &AnimatorState,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let Some(st) = anim
            .states
            .get(anim.selection.index.max(0) as usize)
            .cloned()
        else {
            return div().child(meta_text("No state selected")).into_any_element();
        };
        let si = st.index as i32;
        let editing_name = self.editing == Some(TextEditTarget::StateName(si));
        let editing_speed = self.editing == Some(TextEditTarget::StateSpeed(si));
        let cur_name = st.name.clone();
        let cname = cur_name.clone();
        let speed = st.speed;

        let outgoing: Vec<_> = anim
            .transitions
            .iter()
            .filter(|t| t.from == si)
            .cloned()
            .collect();
        let incoming: Vec<_> = anim
            .transitions
            .iter()
            .filter(|t| t.to == si)
            .cloned()
            .collect();

        div()
            .flex()
            .flex_col()
            .gap(px(10.0))
            .child(meta_text("State Name"))
            .child(if editing_name {
                Input::new(&self.text_input)
                    .small()
                    .h(px(28.0))
                    .into_any_element()
            } else {
                div()
                    .id("an-st-rename")
                    .h(px(28.0))
                    .px(px(8.0))
                    .rounded(px(theme::RADIUS_SM))
                    .bg(theme::bg_input())
                    .border_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .text_size(px(theme::TEXT_MD))
                    .cursor_text()
                    .on_click(cx.listener(move |this, _, window, cx| {
                        this.start_text_edit(
                            TextEditTarget::StateName(si),
                            &cname,
                            "State name…",
                            window,
                            cx,
                        );
                    }))
                    .child(cur_name)
                    .child(icon(icons::PENCIL, 11.0, theme::text_muted()))
                    .into_any_element()
            })
            .when(st.blend != "Single Clip", |el| {
                el.child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(6.0))
                        .child(meta_text("Blend"))
                        .child(accent_badge(st.blend.clone())),
                )
            })
            .child(
                div()
                    .flex()
                    .flex_wrap()
                    .gap(px(6.0))
                    .child(
                        ghost_btn(
                            "an-mk-def",
                            Some(icons::CHECK),
                            if st.is_default {
                                "Default State"
                            } else {
                                "Set Default"
                            },
                            st.is_default,
                        )
                        .on_click(cx.listener(move |this, _, _, cx| {
                            this.store.update(cx, |s, cx| {
                                s.engine_mut().anim_set_default_state(si);
                                s.refresh_animator(cx);
                            });
                        })),
                    )
                    .child(
                        ghost_btn(
                            "an-mk-tr",
                            Some(icons::PLUS),
                            "Make Transition",
                            self.connecting_from == Some(si),
                        )
                        .on_click(cx.listener(move |this, _, _, cx| {
                            this.connecting_from = Some(si);
                            cx.notify();
                        })),
                    )
                    .child(
                        ghost_btn("an-st-dup", Some(icons::COPY), "Duplicate", false).on_click(
                            cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().anim_duplicate_state(si);
                                    s.refresh_animator(cx);
                                });
                            }),
                        ),
                    )
                    .child(
                        ghost_btn("an-st-del", Some(icons::TRASH), "Delete", false).on_click(
                            cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().anim_remove_state(si);
                                    s.refresh_animator(cx);
                                });
                            }),
                        ),
                    ),
            )
            // Speed
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(meta_text("Speed"))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(3.0))
                            .child(
                                ghost_btn("an-spd-dec", Some(icons::MINUS), "", false).on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        let next = ((speed - 0.1) * 100.0).round() / 100.0;
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut()
                                                .anim_set_state_speed(si, next.max(-10.0));
                                            s.refresh_animator(cx);
                                        });
                                    }),
                                ),
                            )
                            .child(if editing_speed {
                                div()
                                    .w(px(60.0))
                                    .child(Input::new(&self.text_input).small().h(px(22.0)))
                                    .into_any_element()
                            } else {
                                div()
                                    .id("an-spd-val")
                                    .min_w(px(52.0))
                                    .h(px(22.0))
                                    .px(px(6.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .bg(theme::bg_input())
                                    .border_1()
                                    .border_color(theme::border_subtle())
                                    .flex()
                                    .items_center()
                                    .justify_center()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS))
                                    .cursor_text()
                                    .on_click(cx.listener(move |this, _, window, cx| {
                                        this.start_text_edit(
                                            TextEditTarget::StateSpeed(si),
                                            &format!("{speed:.2}"),
                                            "1.0",
                                            window,
                                            cx,
                                        );
                                    }))
                                    .child(format!("{speed:.2}x"))
                                    .into_any_element()
                            })
                            .child(
                                ghost_btn("an-spd-1", None, "1x", false).on_click(cx.listener(
                                    move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_set_state_speed(si, 1.0);
                                            s.refresh_animator(cx);
                                        });
                                    },
                                )),
                            )
                            .child(
                                ghost_btn("an-spd-inc", Some(icons::PLUS), "", false).on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        let next = ((speed + 0.1) * 100.0).round() / 100.0;
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut()
                                                .anim_set_state_speed(si, next.min(10.0));
                                            s.refresh_animator(cx);
                                        });
                                    }),
                                ),
                            ),
                    ),
            )
            // Animation clip picker
            .child(meta_text("Animation Clip"))
            .child(if anim.available_clips.is_empty() {
                div()
                    .p(px(8.0))
                    .rounded(px(theme::RADIUS_SM))
                    .bg(theme::bg_chrome())
                    .border_1()
                    .border_color(theme::border_subtle())
                    .text_size(px(theme::TEXT_XS))
                    .text_color(theme::text_muted())
                    .child("Assign a model in Controller Inspector (click empty canvas) to list clips.")
                    .into_any_element()
            } else {
                div()
                    .flex()
                    .flex_col()
                    .gap(px(2.0))
                    .child(
                        div()
                            .id("an-clip-none")
                            .h(px(24.0))
                            .px(px(8.0))
                            .rounded(px(theme::RADIUS_SM))
                            .flex()
                            .items_center()
                            .when(st.clip.is_empty(), |s| s.bg(theme::bg_selected()))
                            .hover(|s| s.bg(theme::bg_hover()))
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::text_muted())
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().anim_set_state_clip(si, "");
                                    s.refresh_animator(cx);
                                });
                            }))
                            .child("(none)"),
                    )
                    .children(anim.available_clips.iter().enumerate().map(|(ci, clip)| {
                        let is_cur = *clip == st.clip;
                        let c = clip.clone();
                        div()
                            .id(("an-clip", ci))
                            .h(px(24.0))
                            .px(px(8.0))
                            .rounded(px(theme::RADIUS_SM))
                            .flex()
                            .items_center()
                            .when(is_cur, |s| s.bg(theme::bg_selected()))
                            .hover(|s| s.bg(theme::bg_hover()))
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_SM))
                            .text_color(if is_cur {
                                theme::text_primary()
                            } else {
                                theme::text_secondary()
                            })
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().anim_set_state_clip(si, &c);
                                    s.refresh_animator(cx);
                                });
                            }))
                            .child(clip.clone())
                    }))
                    .into_any_element()
            })
            // Outgoing transitions
            .child(
                div()
                    .pt(px(4.0))
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .child(meta_text(format!("Outgoing Transitions ({})", outgoing.len())))
                    .children(outgoing.into_iter().map(|tr| {
                        let ti = tr.index as i32;
                        let to_name = state_display_name(anim, tr.to);
                        let c_cnt = tr.conditions.len();
                        div()
                            .id(("an-out-tr", tr.index))
                            .h(px(24.0))
                            .px(px(8.0))
                            .rounded(px(theme::RADIUS_SM))
                            .bg(theme::bg_chrome())
                            .hover(|s| s.bg(theme::bg_hover()))
                            .flex()
                            .items_center()
                            .justify_between()
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().anim_select(2, ti);
                                    s.refresh_animator(cx);
                                });
                            }))
                            .child(
                                div()
                                    .truncate()
                                    .text_size(px(theme::TEXT_SM))
                                    .text_color(theme::text_secondary())
                                    .child(format!("→ {to_name}")),
                            )
                            .child(accent_badge(format!("{c_cnt}c · {:.2}s", tr.duration)))
                    })),
            )
            .when(!incoming.is_empty(), |el| {
                el.child(
                    div()
                        .flex()
                        .flex_col()
                        .gap(px(4.0))
                        .child(meta_text(format!("Incoming Transitions ({})", incoming.len())))
                        .children(incoming.into_iter().map(|tr| {
                            let ti = tr.index as i32;
                            let from_name = state_display_name(anim, tr.from);
                            div()
                                .id(("an-in-tr", tr.index))
                                .h(px(24.0))
                                .px(px(8.0))
                                .rounded(px(theme::RADIUS_SM))
                                .bg(theme::bg_chrome())
                                .hover(|s| s.bg(theme::bg_hover()))
                                .flex()
                                .items_center()
                                .justify_between()
                                .cursor_pointer()
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().anim_select(2, ti);
                                        s.refresh_animator(cx);
                                    });
                                }))
                                .child(
                                    div()
                                        .truncate()
                                        .text_size(px(theme::TEXT_SM))
                                        .text_color(theme::text_secondary())
                                        .child(format!("{from_name} →")),
                                )
                                .child(badge(format!("{:.2}s", tr.duration)))
                        })),
                )
            })
            .into_any_element()
    }

    fn render_transition_inspector(
        &self,
        anim: &AnimatorState,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let ti = anim.selection.index;
        let Some(tr) = anim.transitions.get(ti.max(0) as usize).cloned() else {
            return div()
                .child(meta_text("No transition selected"))
                .into_any_element();
        };
        let from_name = state_display_name(anim, tr.from);
        let to_name = state_display_name(anim, tr.to);
        let tr_count = anim.transitions.len();
        let can_up = ti > 0;
        let can_down = (ti as usize) + 1 < tr_count;

        let editing_dur = self.editing == Some(TextEditTarget::TransitionDuration(ti));
        let editing_et = self.editing == Some(TextEditTarget::TransitionExitTime(ti));
        let editing_off = self.editing == Some(TextEditTarget::TransitionOffset(ti));
        let dur = tr.duration;
        let fixed_dur = tr.fixed_duration;
        let has_et = tr.has_exit_time;
        let et = tr.exit_time;
        let off = tr.offset;
        let params_snapshot = anim.parameters.clone();
        let has_params = !params_snapshot.is_empty();

        div()
            .flex()
            .flex_col()
            .gap(px(10.0))
            // Header + priority reorder + delete
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .gap(px(4.0))
                    .child(
                        div()
                            .min_w_0()
                            .truncate()
                            .text_size(px(13.0))
                            .font_weight(FontWeight::SEMIBOLD)
                            .child(format!("{from_name} → {to_name}")),
                    )
                    .child(
                        div()
                            .flex()
                            .flex_none()
                            .items_center()
                            .gap(px(2.0))
                            .child(
                                icon_btn("tr-up", icons::ARROW_UP, "Higher priority")
                                    .when(!can_up, |s| s.opacity(0.3))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        if can_up {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().anim_move_transition(ti, -1);
                                                s.refresh_animator(cx);
                                            });
                                        }
                                    })),
                            )
                            .child(
                                icon_btn("tr-dn", icons::ARROW_DOWN, "Lower priority")
                                    .when(!can_down, |s| s.opacity(0.3))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        if can_down {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().anim_move_transition(ti, 1);
                                                s.refresh_animator(cx);
                                            });
                                        }
                                    })),
                            )
                            .child(
                                icon_btn("tr-del", icons::TRASH, "Delete transition (Del)")
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_remove_transition(ti);
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            ),
                    ),
            )
            // Settings card
            .child(
                div()
                    .p(px(8.0))
                    .rounded(px(theme::RADIUS_SM))
                    .bg(theme::bg_chrome())
                    .border_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .flex_col()
                    .gap(px(8.0))
                    // Has Exit Time
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .text_color(theme::text_secondary())
                                    .child("Has Exit Time"),
                            )
                            .child(switch("tr-het", has_et).on_click(cx.listener(
                                move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut()
                                            .anim_set_transition_exit_time(ti, !has_et, et);
                                        s.refresh_animator(cx);
                                    });
                                },
                            ))),
                    )
                    // Exit Time
                    .when(has_et, |el| {
                        el.child(
                            div()
                                .flex()
                                .items_center()
                                .justify_between()
                                .child(meta_text("Exit Time (norm.)"))
                                .child(
                                    div()
                                        .flex()
                                        .items_center()
                                        .gap(px(2.0))
                                        .child(
                                            icon_btn("tr-et-d", icons::MINUS, "-0.1").on_click(
                                                cx.listener(move |this, _, _, cx| {
                                                    let next =
                                                        ((et - 0.1) * 100.0).round() / 100.0;
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut()
                                                            .anim_set_transition_exit_time(
                                                                ti,
                                                                true,
                                                                next.max(0.0),
                                                            );
                                                        s.refresh_animator(cx);
                                                    });
                                                }),
                                            ),
                                        )
                                        .child(if editing_et {
                                            div()
                                                .w(px(54.0))
                                                .child(
                                                    Input::new(&self.text_input)
                                                        .small()
                                                        .h(px(20.0)),
                                                )
                                                .into_any_element()
                                        } else {
                                            div()
                                                .id("tr-et-v")
                                                .min_w(px(44.0))
                                                .h(px(20.0))
                                                .px(px(5.0))
                                                .rounded(px(theme::RADIUS_SM))
                                                .bg(theme::bg_input())
                                                .flex()
                                                .items_center()
                                                .justify_center()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_XS))
                                                .cursor_text()
                                                .on_click(cx.listener(
                                                    move |this, _, window, cx| {
                                                        this.start_text_edit(
                                                            TextEditTarget::TransitionExitTime(ti),
                                                            &format!("{et:.2}"),
                                                            "0.90",
                                                            window,
                                                            cx,
                                                        );
                                                    },
                                                ))
                                                .child(format!("{et:.2}"))
                                                .into_any_element()
                                        })
                                        .child(
                                            icon_btn("tr-et-i", icons::PLUS, "+0.1").on_click(
                                                cx.listener(move |this, _, _, cx| {
                                                    let next =
                                                        ((et + 0.1) * 100.0).round() / 100.0;
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut()
                                                            .anim_set_transition_exit_time(
                                                                ti, true, next,
                                                            );
                                                        s.refresh_animator(cx);
                                                    });
                                                }),
                                            ),
                                        ),
                                ),
                        )
                    })
                    // Fixed Duration
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .text_color(theme::text_secondary())
                                    .child("Fixed Duration (s)"),
                            )
                            .child(switch("tr-fdur", fixed_dur).on_click(cx.listener(
                                move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut()
                                            .anim_set_transition_fixed_duration(ti, !fixed_dur);
                                        s.refresh_animator(cx);
                                    });
                                },
                            ))),
                    )
                    // Duration
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(meta_text(if fixed_dur {
                                "Duration (s)"
                            } else {
                                "Duration (norm.)"
                            }))
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(2.0))
                                    .child(
                                        icon_btn("tr-dur-d", icons::MINUS, "-0.05").on_click(
                                            cx.listener(move |this, _, _, cx| {
                                                let next = ((dur - 0.05) * 100.0).round() / 100.0;
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_set_transition_duration(
                                                        ti,
                                                        next.max(0.0),
                                                    );
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                        ),
                                    )
                                    .child(if editing_dur {
                                        div()
                                            .w(px(54.0))
                                            .child(Input::new(&self.text_input).small().h(px(20.0)))
                                            .into_any_element()
                                    } else {
                                        div()
                                            .id("tr-dur-v")
                                            .min_w(px(44.0))
                                            .h(px(20.0))
                                            .px(px(5.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .bg(theme::bg_input())
                                            .flex()
                                            .items_center()
                                            .justify_center()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS))
                                            .cursor_text()
                                            .on_click(cx.listener(move |this, _, window, cx| {
                                                this.start_text_edit(
                                                    TextEditTarget::TransitionDuration(ti),
                                                    &format!("{dur:.2}"),
                                                    "0.25",
                                                    window,
                                                    cx,
                                                );
                                            }))
                                            .child(format!("{dur:.2}"))
                                            .into_any_element()
                                    })
                                    .child(
                                        icon_btn("tr-dur-i", icons::PLUS, "+0.05").on_click(
                                            cx.listener(move |this, _, _, cx| {
                                                let next = ((dur + 0.05) * 100.0).round() / 100.0;
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut()
                                                        .anim_set_transition_duration(ti, next);
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                        ),
                                    ),
                            ),
                    )
                    // Offset
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(meta_text("Offset (norm.)"))
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(2.0))
                                    .child(
                                        icon_btn("tr-off-d", icons::MINUS, "-0.1").on_click(
                                            cx.listener(move |this, _, _, cx| {
                                                let next = ((off - 0.1) * 100.0).round() / 100.0;
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_set_transition_offset(
                                                        ti,
                                                        next.max(0.0),
                                                    );
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                        ),
                                    )
                                    .child(if editing_off {
                                        div()
                                            .w(px(54.0))
                                            .child(Input::new(&self.text_input).small().h(px(20.0)))
                                            .into_any_element()
                                    } else {
                                        div()
                                            .id("tr-off-v")
                                            .min_w(px(44.0))
                                            .h(px(20.0))
                                            .px(px(5.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .bg(theme::bg_input())
                                            .flex()
                                            .items_center()
                                            .justify_center()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_XS))
                                            .cursor_text()
                                            .on_click(cx.listener(move |this, _, window, cx| {
                                                this.start_text_edit(
                                                    TextEditTarget::TransitionOffset(ti),
                                                    &format!("{off:.2}"),
                                                    "0.00",
                                                    window,
                                                    cx,
                                                );
                                            }))
                                            .child(format!("{off:.2}"))
                                            .into_any_element()
                                    })
                                    .child(
                                        icon_btn("tr-off-i", icons::PLUS, "+0.1").on_click(
                                            cx.listener(move |this, _, _, cx| {
                                                let next = ((off + 0.1) * 100.0).round() / 100.0;
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_set_transition_offset(
                                                        ti,
                                                        next.min(1.0),
                                                    );
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                        ),
                                    ),
                            ),
                    ),
            )
            // Conditions header
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(meta_text(format!("Conditions ({})", tr.conditions.len())))
                    .child(
                        ghost_btn("tr-add-c", Some(icons::PLUS), "Add", false).on_click(
                            cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().anim_add_condition(ti);
                                    s.refresh_animator(cx);
                                });
                            }),
                        ),
                    ),
            )
            .when(!has_params, |el| {
                el.child(
                    div()
                        .p(px(8.0))
                        .rounded(px(theme::RADIUS_SM))
                        .bg(theme::bg_chrome())
                        .border_1()
                        .border_color(theme::border_subtle())
                        .text_size(px(theme::TEXT_XS))
                        .text_color(theme::text_muted())
                        .child("Add parameters in the left panel to bind transition conditions."),
                )
            })
            // Condition cards
            .children(tr.conditions.into_iter().map(|cd| {
                let ci = cd.index as i32;
                let cur_mode = ConditionMode::from_label(&cd.mode);
                let cur_mode_id = cur_mode.mode_id();
                let thresh = cd.threshold;
                let param_name = cd.parameter.clone();
                let matched_param = params_snapshot.iter().find(|p| p.name == cd.parameter);
                let ptype = matched_param
                    .map(|p| p.param_type.clone())
                    .unwrap_or_else(|| "Float".to_string());
                let is_int = ptype == "Int";
                let is_missing_param = matched_param.is_none();
                let valid_modes = ConditionMode::valid_for_param_type(&ptype);
                let show_threshold =
                    matched_param.is_none() || (ptype != "Bool" && ptype != "Trigger" && cur_mode.uses_threshold());

                let store_p = self.store.clone();
                let params_for_menu = params_snapshot.clone();
                let store_m = self.store.clone();
                let p_for_mode = param_name.clone();
                let p_for_dec = param_name.clone();
                let p_for_inc = param_name.clone();
                let p_for_edit = param_name.clone();
                let ptype_for_edit = ptype.clone();
                let editing_th = matches!(
                    &self.editing,
                    Some(TextEditTarget::ConditionThreshold(eti, eci, _, _, _))
                        if *eti == ti && *eci == ci
                );

                div()
                    .p(px(7.0))
                    .rounded(px(theme::RADIUS_SM))
                    .bg(theme::bg_elevated())
                    .border_1()
                    .border_color(if is_missing_param {
                        theme::warn_tint()
                    } else {
                        theme::border_subtle()
                    })
                    .flex()
                    .flex_col()
                    .gap(px(5.0))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .gap(px(4.0))
                            // Parameter Dropdown
                            .child(
                                div().flex_1().min_w_0().child(
                                    gpui_component::button::Button::new(("cd-p", ci as usize))
                                        .xsmall()
                                        .label(if param_name.is_empty() {
                                            "(parameter)".to_string()
                                        } else {
                                            param_name.clone()
                                        })
                                        .dropdown_caret(true)
                                        .dropdown_menu(move |mut menu, _, _| {
                                            menu = menu
                                                .min_w(px(150.0))
                                                .max_h(px(240.0))
                                                .scrollable(true);
                                            for p in &params_for_menu {
                                                let pn = p.name.clone();
                                                let is_cur = pn == param_name;
                                                let st = store_p.clone();
                                                let label = format!("{} ({})", p.name, p.param_type);
                                                menu = menu.item(
                                                    PopupMenuItem::new(label)
                                                        .checked(is_cur)
                                                        .on_click(move |_, _, cx| {
                                                            st.update(cx, |s, cx| {
                                                                s.engine_mut().anim_set_condition(
                                                                    ti,
                                                                    ci,
                                                                    &pn,
                                                                    cur_mode_id,
                                                                    thresh,
                                                                );
                                                                s.refresh_animator(cx);
                                                            });
                                                        }),
                                                );
                                            }
                                            menu
                                        }),
                                ),
                            )
                            // Operator Dropdown (filtered by parameter type)
                            .child(
                                gpui_component::button::Button::new(("cd-m", ci as usize))
                                    .xsmall()
                                    .label(cur_mode.label())
                                    .dropdown_caret(true)
                                    .dropdown_menu(move |mut menu, _, _| {
                                        for &m in valid_modes {
                                            let is_cur = m == cur_mode;
                                            let st = store_m.clone();
                                            let pm = p_for_mode.clone();
                                            menu = menu.item(
                                                PopupMenuItem::new(m.label())
                                                    .checked(is_cur)
                                                    .on_click(move |_, _, cx| {
                                                        st.update(cx, |s, cx| {
                                                            s.engine_mut().anim_set_condition(
                                                                ti,
                                                                ci,
                                                                &pm,
                                                                m.mode_id(),
                                                                thresh,
                                                            );
                                                            s.refresh_animator(cx);
                                                        });
                                                    }),
                                            );
                                        }
                                        menu
                                    }),
                            )
                            .child(
                                icon_btn(("cd-rm", ci as usize), icons::CLOSE, "Remove condition")
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().anim_remove_condition(ti, ci);
                                            s.refresh_animator(cx);
                                        });
                                    })),
                            ),
                    )
                    .when(is_missing_param, |el| {
                        el.child(
                            div()
                                .text_size(px(10.0))
                                .text_color(theme::warn_tint())
                                .child("Parameter not found in controller"),
                        )
                    })
                    .when(show_threshold, |el| {
                        let step = if is_int { 1.0 } else { 0.5 };
                        let disp = if is_int {
                            format!("{}", thresh.round() as i32)
                        } else {
                            format!("{thresh:.2}")
                        };
                        el.child(
                            div()
                                .flex()
                                .items_center()
                                .justify_between()
                                .child(meta_text("Threshold"))
                                .child(
                                    div()
                                        .flex()
                                        .items_center()
                                        .gap(px(2.0))
                                        .child(
                                            icon_btn(
                                                ("cd-td", ci as usize),
                                                icons::MINUS,
                                                "Decrease threshold",
                                            )
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                let next = if is_int {
                                                    (thresh - step).round()
                                                } else {
                                                    ((thresh - step) * 100.0).round() / 100.0
                                                };
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_set_condition(
                                                        ti,
                                                        ci,
                                                        &p_for_dec,
                                                        cur_mode_id,
                                                        next,
                                                    );
                                                    s.refresh_animator(cx);
                                                });
                                            })),
                                        )
                                        .child(if editing_th {
                                            div()
                                                .w(px(56.0))
                                                .child(
                                                    Input::new(&self.text_input)
                                                        .small()
                                                        .h(px(20.0)),
                                                )
                                                .into_any_element()
                                        } else {
                                            div()
                                                .id(("cd-tv", ci as usize))
                                                .min_w(px(44.0))
                                                .h(px(20.0))
                                                .px(px(5.0))
                                                .rounded(px(theme::RADIUS_SM))
                                                .bg(theme::bg_input())
                                                .flex()
                                                .items_center()
                                                .justify_center()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_XS))
                                                .cursor_text()
                                                .on_click(cx.listener(
                                                    move |this, _, window, cx| {
                                                        let init = if is_int {
                                                            format!("{}", thresh.round() as i32)
                                                        } else {
                                                            format!("{thresh:.2}")
                                                        };
                                                        this.start_text_edit(
                                                            TextEditTarget::ConditionThreshold(
                                                                ti,
                                                                ci,
                                                                p_for_edit.clone(),
                                                                cur_mode_id,
                                                                ptype_for_edit.clone(),
                                                            ),
                                                            &init,
                                                            "0",
                                                            window,
                                                            cx,
                                                        );
                                                    },
                                                ))
                                                .child(disp)
                                                .into_any_element()
                                        })
                                        .child(
                                            icon_btn(
                                                ("cd-ti", ci as usize),
                                                icons::PLUS,
                                                "Increase threshold",
                                            )
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                let next = if is_int {
                                                    (thresh + step).round()
                                                } else {
                                                    ((thresh + step) * 100.0).round() / 100.0
                                                };
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().anim_set_condition(
                                                        ti,
                                                        ci,
                                                        &p_for_inc,
                                                        cur_mode_id,
                                                        next,
                                                    );
                                                    s.refresh_animator(cx);
                                                });
                                            })),
                                        ),
                                ),
                        )
                    })
            }))
            .into_any_element()
    }

    fn render_entry_inspector(
        &self,
        anim: &AnimatorState,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let def_idx = anim.default_state;
        let def_name = anim
            .states
            .get(def_idx.max(0) as usize)
            .map(|s| s.name.clone());
        let def_pos = anim
            .states
            .get(def_idx.max(0) as usize)
            .map(|s| (s.x, s.y));
        div()
            .flex()
            .flex_col()
            .gap(px(10.0))
            .child(
                div()
                    .text_size(px(theme::TEXT_SM))
                    .text_color(theme::text_secondary())
                    .child("Entry points into the layer's Default State when the controller starts. It cannot be deleted."),
            )
            .when_some(def_name, |el, name| {
                el.child(meta_text(format!("Default State: {name}"))).child(
                    div()
                        .flex()
                        .gap(px(6.0))
                        .child(
                            ghost_btn("an-ent-sel", Some(icons::ARROW_UP), "Select Default", false)
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().anim_select(1, def_idx);
                                        s.refresh_animator(cx);
                                    });
                                })),
                        )
                        .when_some(def_pos, |el, p| {
                            el.child(
                                ghost_btn("an-ent-frm", Some(icons::FOCUS), "Frame", false)
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.frame_node(p, cx);
                                    })),
                            )
                        }),
                )
            })
    }

    fn render_any_state_inspector(
        &self,
        anim: &AnimatorState,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let any_transitions: Vec<_> = anim
            .transitions
            .iter()
            .filter(|t| t.from == -1)
            .cloned()
            .collect();
        div()
            .flex()
            .flex_col()
            .gap(px(10.0))
            .child(
                div()
                    .text_size(px(theme::TEXT_SM))
                    .text_color(theme::text_secondary())
                    .child("Any State transitions can fire regardless of which state is currently playing (e.g. Death, Hit, Jump). It cannot be deleted."),
            )
            .child(
                ghost_btn(
                    "an-any-mk-tr",
                    Some(icons::PLUS),
                    "Make Transition",
                    self.connecting_from == Some(-1),
                )
                .on_click(cx.listener(|this, _, _, cx| {
                    this.connecting_from = Some(-1);
                    cx.notify();
                })),
            )
            .child(meta_text(format!(
                "Any State Transitions ({})",
                any_transitions.len()
            )))
            .children(any_transitions.into_iter().map(|tr| {
                let ti = tr.index as i32;
                let to_name = state_display_name(anim, tr.to);
                div()
                    .id(("an-any-tr", tr.index))
                    .h(px(24.0))
                    .px(px(8.0))
                    .rounded(px(theme::RADIUS_SM))
                    .bg(theme::bg_chrome())
                    .hover(|s| s.bg(theme::bg_hover()))
                    .flex()
                    .items_center()
                    .justify_between()
                    .cursor_pointer()
                    .on_click(cx.listener(move |this, _, _, cx| {
                        this.store.update(cx, |s, cx| {
                            s.engine_mut().anim_select(2, ti);
                            s.refresh_animator(cx);
                        });
                    }))
                    .child(
                        div()
                            .truncate()
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::text_secondary())
                            .child(format!("Any State → {to_name}")),
                    )
                    .child(accent_badge(format!(
                        "{}c · {:.2}s",
                        tr.conditions.len(),
                        tr.duration
                    )))
            }))
    }

    fn render_controller_inspector(
        &self,
        anim: &AnimatorState,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let model_store = self.store.clone();
        let models = anim.models.clone();
        let cur_model = anim.model.clone();
        let node_store = self.store.clone();
        let nodes = anim.available_nodes.clone();
        let cur_node = anim.root_motion_node.clone();

        div()
            .flex()
            .flex_col()
            .gap(px(10.0))
            .child(meta_text("Controller Settings"))
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .gap(px(6.0))
                    .child(meta_text("Model"))
                    .child(
                        gpui_component::button::Button::new("an-model-dd")
                            .xsmall()
                            .label(if cur_model.is_empty() {
                                "(none)".to_string()
                            } else {
                                cur_model
                                    .rsplit('/')
                                    .next()
                                    .unwrap_or(&cur_model)
                                    .to_string()
                            })
                            .dropdown_caret(true)
                            .dropdown_menu(move |mut menu, _, _| {
                                menu = menu.min_w(px(180.0)).max_h(px(260.0)).scrollable(true);
                                let st0 = model_store.clone();
                                menu = menu.item(
                                    PopupMenuItem::new("(none)")
                                        .checked(cur_model.is_empty())
                                        .on_click(move |_, _, cx| {
                                            st0.update(cx, |s, cx| {
                                                s.engine_mut().anim_set_model("");
                                                s.refresh_animator(cx);
                                            });
                                        }),
                                );
                                for m in &models {
                                    let ms = m.clone();
                                    let is_cur = *m == cur_model;
                                    let short = m.rsplit('/').next().unwrap_or(m).to_string();
                                    let st = model_store.clone();
                                    menu = menu.item(
                                        PopupMenuItem::new(short)
                                            .checked(is_cur)
                                            .on_click(move |_, _, cx| {
                                                st.update(cx, |s, cx| {
                                                    s.engine_mut().anim_set_model(&ms);
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                    );
                                }
                                menu
                            }),
                    ),
            )
            .when(!nodes.is_empty(), |el| {
                el.child(
                    div()
                        .flex()
                        .items_center()
                        .justify_between()
                        .gap(px(6.0))
                        .child(meta_text("Root Motion"))
                        .child(
                            gpui_component::button::Button::new("an-rm-dd")
                                .xsmall()
                                .label(if cur_node.is_empty() {
                                    "(none)".to_string()
                                } else {
                                    cur_node.clone()
                                })
                                .dropdown_caret(true)
                                .dropdown_menu(move |mut menu, _, _| {
                                    menu = menu.min_w(px(180.0)).max_h(px(260.0)).scrollable(true);
                                    let st0 = node_store.clone();
                                    menu = menu.item(
                                        PopupMenuItem::new("(none)")
                                            .checked(cur_node.is_empty())
                                            .on_click(move |_, _, cx| {
                                                st0.update(cx, |s, cx| {
                                                    s.engine_mut().anim_set_root_motion_node("");
                                                    s.refresh_animator(cx);
                                                });
                                            }),
                                    );
                                    for n in &nodes {
                                        let ns = n.clone();
                                        let is_cur = *n == cur_node;
                                        let st = node_store.clone();
                                        menu = menu.item(
                                            PopupMenuItem::new(n.clone())
                                                .checked(is_cur)
                                                .on_click(move |_, _, cx| {
                                                    st.update(cx, |s, cx| {
                                                        s.engine_mut()
                                                            .anim_set_root_motion_node(&ns);
                                                        s.refresh_animator(cx);
                                                    });
                                                }),
                                        );
                                    }
                                    menu
                                }),
                        ),
                )
            })
            .child(
                div()
                    .flex()
                    .items_center()
                    .justify_between()
                    .child(
                        div()
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::text_secondary())
                            .child("Loop All Clips"),
                    )
                    .child(switch("an-loop-all", anim.loop_all).on_click(
                        cx.listener(move |this, _, _, cx| {
                            let next = !this.store.read(cx).animator.loop_all;
                            this.store.update(cx, |s, cx| {
                                s.engine_mut().anim_set_loop_all(next);
                                s.refresh_animator(cx);
                            });
                        }),
                    )),
            )
            .when(!anim.warnings.is_empty(), |el| {
                el.child(
                    div()
                        .p(px(8.0))
                        .rounded(px(theme::RADIUS_SM))
                        .bg(rgba(0xe2b05a1a))
                        .border_1()
                        .border_color(theme::warn_tint())
                        .flex()
                        .flex_col()
                        .gap(px(4.0))
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(5.0))
                                .child(icon(icons::TRIANGLE_ALERT, 12.0, theme::warn_tint()))
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_XS))
                                        .font_weight(FontWeight::SEMIBOLD)
                                        .text_color(theme::warn_tint())
                                        .child(format!("Warnings ({})", anim.warnings.len())),
                                ),
                        )
                        .children(anim.warnings.iter().map(|w| {
                            div()
                                .text_size(px(theme::TEXT_XS))
                                .text_color(theme::text_secondary())
                                .child(w.clone())
                        })),
                )
            })
            .child(
                div()
                    .pt(px(4.0))
                    .border_t_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .flex_col()
                    .gap(px(4.0))
                    .child(meta_text(format!("All Transitions ({})", anim.transitions.len())))
                    .when(anim.transitions.is_empty(), |el| {
                        el.child(meta_text(
                            "Right-click a state → Make Transition, or drag from its port dot.",
                        ))
                    })
                    .children(anim.transitions.iter().map(|tr| {
                        let ti = tr.index as i32;
                        let from_name = state_display_name(anim, tr.from);
                        let to_name = state_display_name(anim, tr.to);
                        let c_cnt = tr.conditions.len();
                        div()
                            .id(("an-tr-row", tr.index))
                            .h(px(24.0))
                            .px(px(8.0))
                            .rounded(px(theme::RADIUS_SM))
                            .bg(theme::bg_chrome())
                            .hover(|s| s.bg(theme::bg_hover()))
                            .flex()
                            .items_center()
                            .justify_between()
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| {
                                    s.engine_mut().anim_select(2, ti);
                                    s.refresh_animator(cx);
                                });
                            }))
                            .child(
                                div()
                                    .truncate()
                                    .text_size(px(theme::TEXT_SM))
                                    .text_color(theme::text_secondary())
                                    .child(format!("{from_name} → {to_name}")),
                            )
                            .child(accent_badge(format!("{c_cnt}c · {:.2}s", tr.duration)))
                    })),
            )
    }
}

// ------------------------------------------------------------ Window Helpers

pub fn open_or_focus_animator(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).animator_window {
        if existing
            .update(cx, |_, window, _| {
                window.activate_window();
            })
            .is_ok()
        {
            return;
        }
    }

    let bounds = Bounds::centered(None, size(px(1260.0), px(760.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Animator".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(900.0), px(540.0))),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| AnimatorView::new(store.clone(), window, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, cx| {
            s.animator_window = Some(handle);
            cx.notify();
        });
        crate::store::sync_window_menu_checkmarks(&store, cx);
    }
}

pub fn toggle_animator(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).animator_window {
        if crate::store::is_window_open(Some(existing), cx) {
            store.update(cx, |s, cx| {
                s.animator_window = None;
                cx.notify();
            });
            crate::store::close_window_deferred(existing, cx);
            crate::store::sync_window_menu_checkmarks(&store, cx);
            return;
        }
    }
    open_or_focus_animator(store, cx);
}

// ----------------------------------------------------------------- Unit Tests

#[cfg(test)]
mod tests {
    use super::*;

    fn mk_tr(index: usize, from: i32, to: i32) -> AnimTransition {
        AnimTransition {
            index,
            from,
            to,
            duration: 0.25,
            fixed_duration: true,
            offset: 0.0,
            has_exit_time: false,
            exit_time: 0.9,
            conditions: Vec::new(),
        }
    }

    #[test]
    fn screen_and_graph_coordinates_round_trip() {
        let origin = (252.0, 38.0);
        let pan = (-120.5, 84.25);
        for &zoom in &[0.25, 0.5, 1.0, 1.37, 2.5] {
            for &(gx, gy) in &[(0.0, 0.0), (310.0, 140.0), (-45.5, 620.25)] {
                let (sx, sy) = graph_to_screen(gx, gy, origin, pan, zoom);
                let (rx, ry) = screen_to_graph(sx, sy, origin, pan, zoom);
                assert!((rx - gx).abs() < 1e-3, "zoom={zoom} gx={gx} rx={rx}");
                assert!((ry - gy).abs() < 1e-3, "zoom={zoom} gy={gy} ry={ry}");
            }
        }
    }

    #[test]
    fn cursor_anchored_zoom_keeps_graph_point_stationary() {
        let pan = (40.0, -30.0);
        let zoom = 1.0;
        let cursor = (320.0, 240.0);
        let before = screen_to_graph(cursor.0, cursor.1, (0.0, 0.0), pan, zoom);
        let (new_pan, new_zoom) = zoom_at_point(pan, zoom, cursor, 1.75);
        let after = screen_to_graph(cursor.0, cursor.1, (0.0, 0.0), new_pan, new_zoom);
        assert!((before.0 - after.0).abs() < 1e-3);
        assert!((before.1 - after.1).abs() < 1e-3);

        // Clamp bounds respected.
        let (_, z_lo) = zoom_at_point(pan, zoom, cursor, 0.01);
        let (_, z_hi) = zoom_at_point(pan, zoom, cursor, 99.0);
        assert_eq!(z_lo, MIN_ZOOM);
        assert_eq!(z_hi, MAX_ZOOM);
    }

    #[test]
    fn frame_all_centers_nodes_inside_viewport() {
        let nodes = [(0.0, 0.0), (600.0, 400.0)];
        let (pan, zoom) = frame_all_view(&nodes, 800.0, 600.0);
        assert!(zoom >= MIN_ZOOM && zoom <= 1.15);
        let (s0x, s0y) = graph_to_screen(0.0, 0.0, (0.0, 0.0), pan, zoom);
        let (s1x, s1y) = graph_to_screen(600.0 + NODE_W, 400.0 + NODE_H, (0.0, 0.0), pan, zoom);
        assert!(s0x > 0.0 && s0y > 0.0);
        assert!(s1x < 800.0 && s1y < 600.0);
    }

    #[test]
    fn snap_pos_respects_flag() {
        assert_eq!(snap_pos(33.0, 49.0, false), (33.0, 49.0));
        assert_eq!(snap_pos(33.0, 49.0, true), (40.0, 40.0));
        assert_eq!(snap_pos(-12.0, 29.0, true), (-20.0, 20.0));
    }

    #[test]
    fn bidirectional_transitions_separate_on_opposite_sides() {
        let transitions = vec![mk_tr(0, 0, 1), mk_tr(1, 1, 0)];
        let slots = compute_edge_slots(&transitions);
        assert!(slots[0].offset > 0.0);
        assert!(slots[1].offset < 0.0);
        assert!((slots[0].offset + slots[1].offset).abs() < 1e-4);

        let g0 = compute_edge_geometry(0, 1, (100.0, 100.0), (400.0, 100.0), slots[0]);
        let g1 = compute_edge_geometry(1, 0, (400.0, 100.0), (100.0, 100.0), slots[1]);
        assert!(
            (g0.mid().1 - g1.mid().1).abs() > 16.0,
            "expected distinct vertical separation: {:?} vs {:?}",
            g0.mid(),
            g1.mid()
        );
    }

    #[test]
    fn parallel_same_direction_transitions_fan_out() {
        let transitions = vec![mk_tr(0, 0, 1), mk_tr(1, 0, 1), mk_tr(2, 0, 1)];
        let slots = compute_edge_slots(&transitions);
        assert!(slots[0].offset < slots[1].offset);
        assert!(slots[1].offset < slots[2].offset);
        assert!(slots[1].offset.abs() < 1e-4);
    }

    #[test]
    fn hit_testing_selects_correct_bidirectional_edge_and_self_loop() {
        let transitions = vec![mk_tr(0, 0, 1), mk_tr(1, 1, 0), mk_tr(2, 0, 0)];
        let center_of = |i: i32| match i {
            0 => Some((100.0, 200.0)),
            1 => Some((420.0, 200.0)),
            _ => None,
        };
        let slots = compute_edge_slots(&transitions);
        let g0 = compute_edge_geometry(0, 1, (100.0, 200.0), (420.0, 200.0), slots[0]);
        let g1 = compute_edge_geometry(1, 0, (420.0, 200.0), (100.0, 200.0), slots[1]);
        let g2 = compute_edge_geometry(0, 0, (100.0, 200.0), (100.0, 200.0), slots[2]);

        assert_eq!(hit_test_transitions(g0.mid(), &transitions, center_of, 1.0), Some(0));
        assert_eq!(hit_test_transitions(g1.mid(), &transitions, center_of, 1.0), Some(1));
        assert_eq!(hit_test_transitions(g2.mid(), &transitions, center_of, 1.0), Some(2));
        // Far away click hits nothing.
        assert_eq!(hit_test_transitions((900.0, 900.0), &transitions, center_of, 1.0), None);
    }

    #[test]
    fn condition_mode_parses_cpp_labels_and_filters_by_param_type() {
        // Exact C++ AnimatorWindow::ConditionModeLabel strings
        assert_eq!(ConditionMode::from_label("If (true)"), ConditionMode::If);
        assert_eq!(ConditionMode::from_label("If Not (false)"), ConditionMode::IfNot);
        assert_eq!(ConditionMode::from_label("Greater (>)"), ConditionMode::Greater);
        assert_eq!(ConditionMode::from_label("Less (<)"), ConditionMode::Less);
        assert_eq!(ConditionMode::from_label("Equals (==)"), ConditionMode::Equals);
        assert_eq!(ConditionMode::from_label("Not Equal (!=)"), ConditionMode::NotEqual);
        // Legacy short labels still work
        assert_eq!(ConditionMode::from_label("Greater"), ConditionMode::Greater);
        assert_eq!(ConditionMode::from_label("IfNot"), ConditionMode::IfNot);

        assert_eq!(
            ConditionMode::valid_for_param_type("Bool"),
            &[ConditionMode::If, ConditionMode::IfNot]
        );
        assert_eq!(
            ConditionMode::valid_for_param_type("Trigger"),
            &[ConditionMode::If, ConditionMode::IfNot]
        );
        assert_eq!(
            ConditionMode::valid_for_param_type("Float"),
            &[ConditionMode::Greater, ConditionMode::Less]
        );
        assert_eq!(
            ConditionMode::valid_for_param_type("Int"),
            &[
                ConditionMode::Greater,
                ConditionMode::Less,
                ConditionMode::Equals,
                ConditionMode::NotEqual
            ]
        );
    }
}
