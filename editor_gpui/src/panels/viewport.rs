// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Live Filament 3D Scene Viewport with GPU-painted SceneView overlays and
//! responsive camera/gizmo navigation.

use crate::ffi::{
    self, ME_OVERLAY_CIRCLE, ME_OVERLAY_CIRCLE_FILLED, ME_OVERLAY_LINE, ME_OVERLAY_QUAD,
    ME_OVERLAY_QUAD_FILLED, ME_OVERLAY_RECT, ME_OVERLAY_RECT_FILLED, ME_OVERLAY_TEXT,
    ME_OVERLAY_TRIANGLE_FILLED, OverlayBatch,
};
use crate::store::EditorStore;
use crate::theme::{self, ghost_btn, icon_btn, icons, panel_title, segment, segmented, vdivider};
use crate::windows::camera_preview_window::open_or_focus_camera_preview;
use gpui::{
    App, BorderStyle, Bounds, Context, Corners, Edges, Entity, EventEmitter, FocusHandle,
    Focusable, Font, FontFeatures, FontStyle, FontWeight, InteractiveElement, IntoElement,
    KeyDownEvent, KeyUpEvent, ModifiersChangedEvent, MouseButton, MouseDownEvent, MouseMoveEvent,
    MouseUpEvent, PaintQuad, ParentElement, PathBuilder, Pixels, Point, Render, RenderImage,
    ScrollDelta, ScrollWheelEvent, ShapedLine, SharedString, StatefulInteractiveElement, Styled,
    TextRun, Window, canvas, div, point, px, size,
};
use gpui::prelude::FluentBuilder;
use gpui_component::dock::{Panel, PanelEvent};
use image::{Frame, RgbaImage};
use smallvec::smallvec;
use std::cell::RefCell;
use std::collections::HashMap;
use std::f32::consts::TAU;
use std::rc::Rc;
use std::sync::Arc;
use std::time::Instant;

const FLY_W: i32 = 1 << 0;
const FLY_S: i32 = 1 << 1;
const FLY_D: i32 = 1 << 2;
const FLY_A: i32 = 1 << 3;
const FLY_E: i32 = 1 << 4;
const FLY_Q: i32 = 1 << 5;
const FLY_MASK: i32 = FLY_W | FLY_S | FLY_D | FLY_A | FLY_E | FLY_Q;
const NAV_UP: i32 = 1 << 6;
const NAV_DOWN: i32 = 1 << 7;
const NAV_LEFT: i32 = 1 << 8;
const NAV_RIGHT: i32 = 1 << 9;

fn debug_view_label(mode: i32) -> &'static str {
    match mode {
        1 => "Shadows Only",
        2 => "Cascades",
        3 => "Shadow Atlas",
        4 => "Direct Light",
        5 => "Indirect GI",
        6 => "Sky Vis",
        7 => "AO",
        8 => "Reflections",
        9 => "Normals",
        10 => "Albedo",
        11 => "ORM",
        12 => "TAA Disocc",
        13 => "Motion Vec",
        _ => "Lit",
    }
}

fn nav_bit_for_key(key: &str) -> i32 {
    match key {
        "w" | "W" => FLY_W,
        "s" | "S" => FLY_S,
        "d" | "D" => FLY_D,
        "a" | "A" => FLY_A,
        "e" | "E" => FLY_E,
        "q" | "Q" => FLY_Q,
        "up" => NAV_UP,
        "down" => NAV_DOWN,
        "left" => NAV_LEFT,
        "right" => NAV_RIGHT,
        _ => 0,
    }
}

pub struct SceneViewportPanel {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,
    #[cfg(target_os = "macos")]
    surface: Option<core_video::pixel_buffer::CVPixelBuffer>,
    image: Option<Arc<RenderImage>>,
    retired_images: Vec<Arc<RenderImage>>,
    last_frame_id: u64,
    last_size: (i32, i32),
    last_view_key: (u64, u64, u64, u64, u8),
    cached_overlays: Arc<OverlayBatch>,
    cached_overlay_key: (u64, u64, u64, bool, bool, bool),
    canvas_bounds: Rc<RefCell<Bounds<Pixels>>>,

    hovered: bool,
    local_mouse: (f32, f32),
    prev_mouse: (f32, f32),
    mouse_valid: bool,
    left_down: bool,
    right_down: bool,
    middle_down: bool,
    alt_down: bool,
    shift_down: bool,
    ctrl_down: bool,
    nav_mask: i32,
    last_nav_time: Instant,
}

impl EventEmitter<PanelEvent> for SceneViewportPanel {}

impl Focusable for SceneViewportPanel {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl Panel for SceneViewportPanel {
    fn panel_name(&self) -> &'static str {
        "SceneViewport"
    }

    fn closable(&self, _cx: &App) -> bool {
        false
    }

    fn title(&mut self, _window: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        panel_title(icons::BOX, "Scene")
    }

    fn inner_padding(&self, _cx: &App) -> bool {
        false
    }
}

impl SceneViewportPanel {
    pub fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        ffi::install_macos_gpui_drag_fix();
        cx.observe(&store, |this, _, cx| {
            if this.sync_frame(cx) {
                cx.notify();
            }
        })
        .detach();

        Self {
            store,
            focus_handle: cx.focus_handle(),
            #[cfg(target_os = "macos")]
            surface: None,
            image: None,
            retired_images: Vec::new(),
            last_frame_id: 0,
            last_size: (0, 0),
            last_view_key: (0, 0, 0, 0, 0),
            cached_overlays: Arc::new(OverlayBatch::default()),
            cached_overlay_key: (u64::MAX, u64::MAX, u64::MAX, false, false, false),
            canvas_bounds: Rc::new(RefCell::new(Bounds::default())),
            hovered: false,
            local_mouse: (0.0, 0.0),
            prev_mouse: (0.0, 0.0),
            mouse_valid: false,
            left_down: false,
            right_down: false,
            middle_down: false,
            alt_down: false,
            shift_down: false,
            ctrl_down: false,
            nav_mask: 0,
            last_nav_time: Instant::now(),
        }
    }

    fn sync_frame(&mut self, cx: &mut Context<Self>) -> bool {
        let bounds = *self.canvas_bounds.borrow();
        let w = (f32::from(bounds.size.width).round() as i32).max(0);
        let h = (f32::from(bounds.size.height).round() as i32).max(0);

        let now = Instant::now();
        let dt = now
            .duration_since(self.last_nav_time)
            .as_secs_f32()
            .min(0.1);
        self.last_nav_time = now;

        let left = self.left_down;
        let right = self.right_down;
        let middle = self.middle_down;
        let nav_mask = self.nav_mask;
        let shift = self.shift_down;
        let last_fid = self.last_frame_id;
        let size_changed = w > 0 && h > 0 && (w, h) != self.last_size;

        // Fast-path check before mutating store: only copy pixels when Filament
        // actually produced a newer frame_id, and only repaint when viewport
        // state changed.
        let (store_fid, view_key) = {
            let s = self.store.read(cx);
            let mode_bits = (if s.state.view_2d { 1u8 } else { 0 })
                | (if s.state.handle_space == "global" { 2u8 } else { 0 })
                | match s.state.tool.as_str() {
                    "rotate" => 4u8,
                    "scale" => 8u8,
                    _ => 0u8,
                };
            (
                s.scene_frame_id,
                (
                    s.scene_frame_id,
                    s.state.view_revision,
                    s.state.map_revision,
                    s.state.selection_revision,
                    mode_bits,
                ),
            )
        };

        let need_copy = store_fid != 0 && store_fid != last_fid;
        if !size_changed && nav_mask == 0 && !need_copy && view_key == self.last_view_key {
            return false;
        }
        self.last_view_key = view_key;

        #[cfg(target_os = "macos")]
        let (next_surface, next_frame) = if size_changed || nav_mask != 0 || need_copy {
            self.store.update(cx, |store, _| {
                if size_changed {
                    store.viewport_set_size(w, h);
                }
                // Apply continuous keyboard fly / arrow navigation on every frame tick.
                if nav_mask != 0 {
                    store.viewport_navigate(0.0, 0.0, left, right, middle, nav_mask, shift, dt);
                }
                if need_copy {
                    if let Some(surf) = store.viewport_acquire_macos_surface(last_fid) {
                        (Some(surf), None)
                    } else {
                        (None, store.viewport_copy_bgra(last_fid))
                    }
                } else {
                    (None, None)
                }
            })
        } else {
            (None, None)
        };
        #[cfg(not(target_os = "macos"))]
        let next_frame = if size_changed || nav_mask != 0 || need_copy {
            self.store.update(cx, |store, _| {
                if size_changed {
                    store.viewport_set_size(w, h);
                }
                // Apply continuous keyboard fly / arrow navigation on every frame tick.
                if nav_mask != 0 {
                    store.viewport_navigate(0.0, 0.0, left, right, middle, nav_mask, shift, dt);
                }
                if need_copy {
                    store.viewport_copy_bgra(last_fid)
                } else {
                    None
                }
            })
        } else {
            None
        };
        if size_changed {
            self.last_size = (w, h);
        }

        #[cfg(target_os = "macos")]
        if let Some(surf) = next_surface {
            self.surface = Some(surf.pixel_buffer);
            if let Some(old) = self.image.take() {
                self.retired_images.push(old);
            }
            self.last_frame_id = surf.frame_id;
        }
        if let Some(frame) = next_frame {
            if let Some(rgba) = RgbaImage::from_raw(frame.width, frame.height, frame.bgra) {
                let render_img = Arc::new(RenderImage::new(smallvec![Frame::new(rgba)]));
                if let Some(old) = self.image.replace(render_img) {
                    self.retired_images.push(old);
                }
                #[cfg(target_os = "macos")]
                {
                    self.surface = None;
                }
                self.last_frame_id = frame.frame_id;
            }
        }
        true
    }

    fn to_local(&self, pos: Point<Pixels>) -> (f32, f32) {
        let b = *self.canvas_bounds.borrow();
        (f32::from(pos.x - b.origin.x), f32::from(pos.y - b.origin.y))
    }

    fn on_mouse_down(&mut self, ev: &MouseDownEvent, window: &mut Window, cx: &mut Context<Self>) {
        ffi::install_macos_gpui_drag_fix();
        window.focus(&self.focus_handle);
        cx.stop_propagation();

        let (x, y) = self.to_local(ev.position);
        self.local_mouse = (x, y);
        self.prev_mouse = (x, y);
        self.mouse_valid = true;
        self.hovered = true;
        self.alt_down = ev.modifiers.alt;
        self.shift_down = ev.modifiers.shift;
        self.ctrl_down = ev.modifiers.control || ev.modifiers.platform;

        match ev.button {
            MouseButton::Left => {
                self.left_down = true;
                if !self.right_down && !self.middle_down {
                    let alt = self.alt_down;
                    self.store.update(cx, |s, cx| {
                        s.viewport_mouse_down(x, y, 0, alt);
                        s.sync_fast(cx);
                    });
                }
            }
            MouseButton::Right => {
                self.right_down = true;
            }
            MouseButton::Middle => {
                self.middle_down = true;
            }
            _ => {}
        }
        cx.notify();
    }

    fn on_mouse_up(&mut self, ev: &MouseUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        let (x, y) = self.to_local(ev.position);
        self.local_mouse = (x, y);
        self.prev_mouse = (x, y);
        self.alt_down = ev.modifiers.alt;
        self.shift_down = ev.modifiers.shift;
        self.ctrl_down = ev.modifiers.control || ev.modifiers.platform;

        match ev.button {
            MouseButton::Left => {
                self.left_down = false;
                self.store.update(cx, |s, cx| {
                    s.viewport_mouse_up();
                    s.sync_fast(cx);
                });
            }
            MouseButton::Right => {
                self.right_down = false;
                self.nav_mask &= !FLY_MASK;
            }
            MouseButton::Middle => self.middle_down = false,
            _ => {}
        }
        cx.notify();
    }

    fn on_mouse_up_out(&mut self, ev: &MouseUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        match ev.button {
            MouseButton::Left => {
                if self.left_down {
                    self.left_down = false;
                    self.store.update(cx, |s, cx| {
                        s.viewport_mouse_up();
                        s.sync_fast(cx);
                    });
                }
            }
            MouseButton::Right => {
                self.right_down = false;
                self.nav_mask &= !FLY_MASK;
            }
            MouseButton::Middle => self.middle_down = false,
            _ => {}
        }
        cx.notify();
    }

    fn on_mouse_move(&mut self, ev: &MouseMoveEvent, _window: &mut Window, cx: &mut Context<Self>) {
        let (x, y) = self.to_local(ev.position);
        if !self.mouse_valid {
            self.prev_mouse = (x, y);
            self.mouse_valid = true;
        }
        let dx = x - self.prev_mouse.0;
        let dy = y - self.prev_mouse.1;
        self.prev_mouse = (x, y);
        self.local_mouse = (x, y);
        self.hovered = true;
        self.alt_down = ev.modifiers.alt;
        self.shift_down = ev.modifiers.shift;
        self.ctrl_down = ev.modifiers.control || ev.modifiers.platform;

        // Keep button flags synchronized with native pressed_button so drags
        // never get stuck if a release occurred outside the viewport.
        match ev.pressed_button {
            Some(MouseButton::Right) => self.right_down = true,
            Some(MouseButton::Middle) => self.middle_down = true,
            Some(MouseButton::Left) => self.left_down = true,
            None => {
                if self.left_down {
                    self.left_down = false;
                    self.store.update(cx, |s, cx| {
                        s.viewport_mouse_up();
                        s.sync_fast(cx);
                    });
                }
                self.right_down = false;
                self.middle_down = false;
                self.nav_mask &= !FLY_MASK;
            }
            _ => {}
        }

        // Apply mouse camera navigation immediately in C++ so the next frame
        // renders the latest camera pose; let the frame tick's sync_frame drive
        // cx.notify() so GPUI overlays stay locked in phase with the 3D frame
        // instead of flooding 1000Hz redundant path tessellations.
        if (self.right_down || self.middle_down || (self.left_down && self.alt_down))
            && (dx.abs() > 0.0 || dy.abs() > 0.0)
        {
            let left = self.left_down;
            let right = self.right_down;
            let middle = self.middle_down;
            let shift = self.shift_down;
            self.store.update(cx, |s, _| {
                s.viewport_navigate(dx, dy, left, right, middle, 0, shift, 0.0);
            });
            self.cached_overlay_key.0 = u64::MAX;
        } else if self.left_down && !self.right_down && !self.middle_down {
            let ctrl = self.ctrl_down;
            self.store.update(cx, |s, cx| {
                s.viewport_mouse_drag(x, y, ctrl);
                s.sync_fast(cx);
            });
            self.cached_overlay_key.0 = u64::MAX;
            cx.notify();
        } else {
            let alt = self.alt_down;
            let right = self.right_down;
            let hover_changed = self
                .store
                .update(cx, |s, _| s.viewport_mouse_hover(x, y, true, alt, right));
            if hover_changed {
                self.cached_overlay_key.0 = u64::MAX;
                cx.notify();
            }
        }
    }

    fn on_scroll(&mut self, ev: &ScrollWheelEvent, _window: &mut Window, cx: &mut Context<Self>) {
        let (x, y) = self.to_local(ev.position);
        let steps = match ev.delta {
            ScrollDelta::Lines(delta) => delta.y,
            ScrollDelta::Pixels(delta) => f32::from(delta.y) / 36.0,
        };
        if steps.abs() > 1e-4 {
            self.store.update(cx, |s, _| {
                s.viewport_wheel(steps, x, y);
            });
            self.cached_overlay_key.0 = u64::MAX;
        }
    }

    fn on_key_down(&mut self, ev: &KeyDownEvent, window: &mut Window, cx: &mut Context<Self>) {
        self.shift_down = ev.keystroke.modifiers.shift;
        self.alt_down = ev.keystroke.modifiers.alt;
        self.ctrl_down = ev.keystroke.modifiers.control || ev.keystroke.modifiers.platform;

        let key = ev.keystroke.key.as_str();
        let bit = nav_bit_for_key(key);
        let is_arrow = matches!(key, "up" | "down" | "left" | "right");
        // Arrow keys always pan/fly; WASDQE only fly when RMB is held so W/E/R
        // remain free for Move/Rotate/Scale gizmos (matching the original editor).
        if bit != 0 && (is_arrow || self.right_down) {
            window.prevent_default();
            cx.stop_propagation();
            if (self.nav_mask & bit) == 0 {
                self.nav_mask |= bit;
                self.last_nav_time = Instant::now();
                cx.notify();
            }
            return;
        }
        if !self.right_down && !ev.keystroke.modifiers.platform && !ev.keystroke.modifiers.control {
            match key {
                "f" | "F" => self.store.update(cx, |s, cx| {
                    if s.state.selected_uid != 0 {
                        s.frame_selected(cx);
                    } else {
                        s.frame_map(cx);
                    }
                }),
                "w" | "W" | "1" => self.store.update(cx, |s, cx| s.set_tool(0, cx)),
                "e" | "E" | "2" => self.store.update(cx, |s, cx| s.set_tool(1, cx)),
                "r" | "R" | "3" => self.store.update(cx, |s, cx| s.set_tool(2, cx)),
                "g" | "G" | "x" | "X" => self.store.update(cx, |s, cx| s.toggle_handle_space(cx)),
                "f9" | "F9" => {
                    let shift = self.shift_down;
                    self.store.update(cx, |s, cx| {
                        if shift {
                            s.set_debug_view_mode(0, cx);
                        } else {
                            s.cycle_debug_view_mode(false, cx);
                        }
                    });
                }
                "delete" | "backspace" => self.store.update(cx, |s, cx| s.delete_selected(cx)),
                _ => {}
            }
        }
    }

    fn on_key_up(&mut self, ev: &KeyUpEvent, window: &mut Window, cx: &mut Context<Self>) {
        self.shift_down = ev.keystroke.modifiers.shift;
        self.alt_down = ev.keystroke.modifiers.alt;
        self.ctrl_down = ev.keystroke.modifiers.control || ev.keystroke.modifiers.platform;
        let bit = nav_bit_for_key(ev.keystroke.key.as_str());
        if bit != 0 {
            window.prevent_default();
            cx.stop_propagation();
            self.nav_mask &= !bit;
            cx.notify();
        }
    }

    fn on_modifiers_changed(
        &mut self,
        ev: &ModifiersChangedEvent,
        _window: &mut Window,
        _cx: &mut Context<Self>,
    ) {
        self.shift_down = ev.modifiers.shift;
        self.alt_down = ev.modifiers.alt;
        self.ctrl_down = ev.modifiers.control || ev.modifiers.platform;
    }
}

pub fn paint_overlays(bounds: Bounds<Pixels>, batch: &OverlayBatch, window: &mut Window, cx: &mut App) {
    let ox = f32::from(bounds.origin.x);
    let oy = f32::from(bounds.origin.y);
    let font = Font {
        family: theme::font_sans(),
        features: FontFeatures::default(),
        fallbacks: None,
        weight: FontWeight::MEDIUM,
        style: FontStyle::Normal,
    };

    let mut idx = 0usize;
    while idx < batch.cmds.len() {
        let cmd = &batch.cmds[idx];
        // Batch consecutive line segments sharing color + thickness into a single
        // stroked PathBuilder (cuts grid/wireframe tessellation & draw calls 10-50x).
        if cmd.kind == ME_OVERLAY_LINE {
            let rgba = cmd.rgba;
            let thickness = cmd.thickness.max(1.0);
            let color = theme::unpack_rgba(rgba);
            let mut pb = PathBuilder::stroke(px(thickness));
            while idx < batch.cmds.len() {
                let c = &batch.cmds[idx];
                if c.kind != ME_OVERLAY_LINE
                    || c.rgba != rgba
                    || (c.thickness.max(1.0) - thickness).abs() > 0.01
                {
                    break;
                }
                pb.move_to(point(px(ox + c.p[0]), px(oy + c.p[1])));
                pb.line_to(point(px(ox + c.p[2]), px(oy + c.p[3])));
                idx += 1;
            }
            if let Ok(path) = pb.build() {
                window.paint_path(path, color);
            }
            continue;
        }
        let color = theme::unpack_rgba(cmd.rgba);
        match cmd.kind {
            ME_OVERLAY_CIRCLE | ME_OVERLAY_CIRCLE_FILLED => {
                let cx_pt = ox + cmd.p[0];
                let cy_pt = oy + cmd.p[1];
                let r = cmd.p[2].max(0.5);
                let segments = if r > 18.0 { 24usize } else { 16usize };
                let mut pb = if cmd.kind == ME_OVERLAY_CIRCLE_FILLED {
                    PathBuilder::fill()
                } else {
                    PathBuilder::stroke(px(cmd.thickness.max(1.0)))
                };
                for i in 0..segments {
                    let a = (i as f32 / segments as f32) * TAU;
                    let pt = point(px(cx_pt + r * a.cos()), px(cy_pt + r * a.sin()));
                    if i == 0 {
                        pb.move_to(pt);
                    } else {
                        pb.line_to(pt);
                    }
                }
                pb.close();
                if let Ok(path) = pb.build() {
                    window.paint_path(path, color);
                }
            }
            ME_OVERLAY_RECT => {
                let x0 = ox + cmd.p[0];
                let y0 = oy + cmd.p[1];
                let w = (cmd.p[2] - cmd.p[0]).max(0.0);
                let h = (cmd.p[3] - cmd.p[1]).max(0.0);
                window.paint_quad(PaintQuad {
                    bounds: Bounds::new(point(px(x0), px(y0)), size(px(w), px(h))),
                    corner_radii: Corners::all(px(cmd.rounding.max(0.0))),
                    background: gpui::transparent_black().into(),
                    border_widths: Edges::all(px(cmd.thickness.max(1.0))),
                    border_color: color,
                    border_style: BorderStyle::Solid,
                });
            }
            ME_OVERLAY_RECT_FILLED => {
                let x0 = ox + cmd.p[0];
                let y0 = oy + cmd.p[1];
                let w = (cmd.p[2] - cmd.p[0]).max(0.0);
                let h = (cmd.p[3] - cmd.p[1]).max(0.0);
                window.paint_quad(PaintQuad {
                    bounds: Bounds::new(point(px(x0), px(y0)), size(px(w), px(h))),
                    corner_radii: Corners::all(px(cmd.rounding.max(0.0))),
                    background: color.into(),
                    border_widths: Edges::default(),
                    border_color: gpui::transparent_black(),
                    border_style: BorderStyle::Solid,
                });
            }
            ME_OVERLAY_QUAD | ME_OVERLAY_QUAD_FILLED => {
                let mut pb = if cmd.kind == ME_OVERLAY_QUAD_FILLED {
                    PathBuilder::fill()
                } else {
                    PathBuilder::stroke(px(cmd.thickness.max(1.0)))
                };
                pb.move_to(point(px(ox + cmd.p[0]), px(oy + cmd.p[1])));
                pb.line_to(point(px(ox + cmd.p[2]), px(oy + cmd.p[3])));
                pb.line_to(point(px(ox + cmd.p[4]), px(oy + cmd.p[5])));
                pb.line_to(point(px(ox + cmd.p[6]), px(oy + cmd.p[7])));
                pb.close();
                if let Ok(path) = pb.build() {
                    window.paint_path(path, color);
                }
            }
            ME_OVERLAY_TRIANGLE_FILLED => {
                let mut pb = PathBuilder::fill();
                pb.move_to(point(px(ox + cmd.p[0]), px(oy + cmd.p[1])));
                pb.line_to(point(px(ox + cmd.p[2]), px(oy + cmd.p[3])));
                pb.line_to(point(px(ox + cmd.p[4]), px(oy + cmd.p[5])));
                pb.close();
                if let Ok(path) = pb.build() {
                    window.paint_path(path, color);
                }
            }
            ME_OVERLAY_TEXT => {
                let txt = batch.text_for(cmd);
                if !txt.is_empty() {
                    thread_local! {
                        static SHAPED_CACHE: RefCell<HashMap<(String, u32), ShapedLine>> =
                            RefCell::new(HashMap::new());
                    }
                    SHAPED_CACHE.with(|cache| {
                        let mut map = cache.borrow_mut();
                        if map.len() > 128 {
                            map.clear();
                        }
                        let key = (txt.to_string(), cmd.rgba);
                        let shaped = map.entry(key).or_insert_with(|| {
                            let text_shared: SharedString = txt.to_string().into();
                            let run = TextRun {
                                len: text_shared.len(),
                                font: font.clone(),
                                color,
                                background_color: None,
                                underline: None,
                                strikethrough: None,
                            };
                            window
                                .text_system()
                                .shape_line(text_shared, px(11.0), &[run], None)
                        });
                        let _ = shaped.paint(
                            point(px(ox + cmd.p[0]), px(oy + cmd.p[1])),
                            px(14.0),
                            window,
                            cx,
                        );
                    });
                }
            }
            _ => {}
        }
        idx += 1;
    }
}

impl Render for SceneViewportPanel {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        for old in self.retired_images.drain(..) {
            let _ = window.drop_image(old);
        }

        let (tool_str, is_global, is_2d, overlay_key) = {
            let s = &self.store.read(cx).state;
            (
                s.tool.clone(),
                s.handle_space == "global",
                s.view_2d,
                (
                    s.view_revision,
                    s.map_revision,
                    s.selection_revision,
                    self.hovered,
                    self.alt_down,
                    self.right_down,
                ),
            )
        };
        let tool = tool_str.as_str();

        if overlay_key != self.cached_overlay_key {
            let mx = self.local_mouse.0;
            let my = self.local_mouse.1;
            let hovered = self.hovered;
            let alt = self.alt_down;
            let right = self.right_down;
            let batch = self
                .store
                .update(cx, |s, _| s.viewport_overlays(mx, my, hovered, alt, right));
            self.cached_overlays = Arc::new(batch);
            self.cached_overlay_key = overlay_key;
        }
        let overlays = self.cached_overlays.clone();

        #[cfg(target_os = "macos")]
        let surface_opt = self.surface.clone();
        let image_arc = self.image.clone();
        let bounds_cell = self.canvas_bounds.clone();
        let store_for_popout = self.store.clone();
        let debug_mode = self.store.read(cx).debug_view_mode();
        let debug_layer = self.store.read(cx).debug_shadow_layer();

        // Clear stuck navigation keys if the viewport lost keyboard focus.
        if self.nav_mask != 0 && !self.focus_handle.is_focused(window) {
            self.nav_mask = 0;
        }

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_canvas())
            .track_focus(&self.focus_handle)
            .on_key_down(cx.listener(Self::on_key_down))
            .on_key_up(cx.listener(Self::on_key_up))
            .on_modifiers_changed(cx.listener(Self::on_modifiers_changed))
            // Viewport toolbar: transform tools, handle space, view mode, framing.
            .child(
                div()
                    .w_full()
                    .flex_none()
                    .h(px(36.0))
                    .px(px(8.0))
                    .flex()
                    .items_center()
                    .justify_between()
                    .bg(theme::bg_panel())
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .child(
                                segmented()
                                    .child(
                                        segment(
                                            "tool-move",
                                            Some(icons::MOVE),
                                            "",
                                            "Move  1",
                                            tool == "move",
                                        )
                                        .on_click(
                                            cx.listener(|this, _, _, cx| {
                                                this.store.update(cx, |s, cx| s.set_tool(0, cx));
                                            }),
                                        ),
                                    )
                                    .child(
                                        segment(
                                            "tool-rotate",
                                            Some(icons::ROTATE),
                                            "",
                                            "Rotate  2",
                                            tool == "rotate",
                                        )
                                        .on_click(
                                            cx.listener(|this, _, _, cx| {
                                                this.store.update(cx, |s, cx| s.set_tool(1, cx));
                                            }),
                                        ),
                                    )
                                    .child(
                                        segment(
                                            "tool-scale",
                                            Some(icons::SCALE),
                                            "",
                                            "Scale  3",
                                            tool == "scale",
                                        )
                                        .on_click(
                                            cx.listener(|this, _, _, cx| {
                                                this.store.update(cx, |s, cx| s.set_tool(2, cx));
                                            }),
                                        ),
                                    ),
                            )
                            .child(vdivider())
                            .child(
                                ghost_btn(
                                    "tool-space",
                                    Some(if is_global { icons::GLOBE } else { icons::BOX }),
                                    if is_global { "Global" } else { "Local" },
                                    false,
                                )
                                .on_click(cx.listener(
                                    |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| s.toggle_handle_space(cx));
                                    },
                                )),
                            )
                            .child(
                                segmented()
                                    .child(
                                        segment("view-3d", None, "3D", "Perspective view", !is_2d)
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                if is_2d {
                                                    this.store
                                                        .update(cx, |s, cx| s.toggle_view_2d(cx));
                                                }
                                            })),
                                    )
                                    .child(
                                        segment(
                                            "view-2d",
                                            None,
                                            "2D",
                                            "Orthographic 2D view",
                                            is_2d,
                                        )
                                        .on_click(
                                            cx.listener(move |this, _, _, cx| {
                                                if !is_2d {
                                                    this.store
                                                        .update(cx, |s, cx| s.toggle_view_2d(cx));
                                                }
                                            }),
                                        ),
                                    ),
                            )
                            .child(vdivider())
                            .child(
                                ghost_btn(
                                    "view-debug-mode",
                                    None,
                                    debug_view_label(debug_mode),
                                    debug_mode != 0,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    let shift = this.shift_down;
                                    this.store.update(cx, |s, cx| {
                                        if shift {
                                            s.set_debug_view_mode(0, cx);
                                        } else {
                                            s.cycle_debug_view_mode(false, cx);
                                        }
                                    });
                                })),
                            )
                            .when(debug_mode == 3, |el| {
                                el.child(
                                    ghost_btn(
                                        "view-debug-shadow-layer",
                                        None,
                                        format!("L{}", debug_layer),
                                        true,
                                    )
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store
                                            .update(cx, |s, cx| s.cycle_debug_shadow_layer(cx));
                                    })),
                                )
                            }),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(2.0))
                            .child(
                                icon_btn("tool-frame", icons::FOCUS, "Frame selection  F")
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| s.frame_selected(cx));
                                    })),
                            )
                            .child(
                                icon_btn("btn-popout-cam", icons::VIDEO, "Camera preview")
                                    .on_click(move |_, _, cx| {
                                        open_or_focus_camera_preview(store_for_popout.clone(), cx);
                                    }),
                            ),
                    ),
            )
            // Live Filament 3D framebuffer + GPU OverlayCanvas
            .child(
                div()
                    .flex_1()
                    .w_full()
                    .relative()
                    .bg(theme::bg_canvas())
                    .overflow_hidden()
                    .on_mouse_down(MouseButton::Left, cx.listener(Self::on_mouse_down))
                    .on_mouse_down(MouseButton::Right, cx.listener(Self::on_mouse_down))
                    .on_mouse_down(MouseButton::Middle, cx.listener(Self::on_mouse_down))
                    .on_mouse_up(MouseButton::Left, cx.listener(Self::on_mouse_up))
                    .on_mouse_up(MouseButton::Right, cx.listener(Self::on_mouse_up))
                    .on_mouse_up(MouseButton::Middle, cx.listener(Self::on_mouse_up))
                    .on_mouse_up_out(MouseButton::Left, cx.listener(Self::on_mouse_up_out))
                    .on_mouse_up_out(MouseButton::Right, cx.listener(Self::on_mouse_up_out))
                    .on_mouse_up_out(MouseButton::Middle, cx.listener(Self::on_mouse_up_out))
                    .on_mouse_move(cx.listener(Self::on_mouse_move))
                    .on_scroll_wheel(cx.listener(Self::on_scroll))
                    .child(
                        canvas(
                            move |bounds, _, _| {
                                *bounds_cell.borrow_mut() = bounds;
                                bounds
                            },
                            move |bounds, _, window, cx| {
                                #[cfg(target_os = "macos")]
                                let painted_surface = if let Some(buf) = surface_opt {
                                    window.paint_surface(bounds, buf);
                                    true
                                } else {
                                    false
                                };
                                #[cfg(not(target_os = "macos"))]
                                let painted_surface = false;
                                if !painted_surface {
                                    if let Some(img) = image_arc.as_ref() {
                                        let _ = window.paint_image(
                                            bounds,
                                            Corners::all(px(0.0)),
                                            img.clone(),
                                            0,
                                            false,
                                        );
                                    }
                                }
                                paint_overlays(bounds, &overlays, window, cx);
                            },
                        )
                        .size_full(),
                    ),
            )
    }
}
