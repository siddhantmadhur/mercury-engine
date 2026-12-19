// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Separate native OS window for the UI Builder (.uxml / .uss visual editor).

use crate::ffi::{UiAttr, UiHierarchyNode, UiStyleProp};
use crate::panels::viewport::paint_overlays;
use crate::store::EditorStore;
use crate::theme::{
    self, accent_badge, badge, ghost_btn, icon, icon_btn, icons, meta_text, segment, segmented,
    vdivider,
};
use gpui::{
    AnyView, App, AppContext, Bounds, ClipboardItem, Context, Corners, DragMoveEvent, Entity,
    FocusHandle, Focusable, FontWeight, Hsla, InteractiveElement, IntoElement, KeyDownEvent,
    KeyUpEvent, ModifiersChangedEvent, MouseButton, MouseDownEvent, MouseMoveEvent, MouseUpEvent,
    ParentElement, Pixels, Point, Render, RenderImage, ScrollDelta, ScrollWheelEvent,
    SharedString, StatefulInteractiveElement, Styled, Window, WindowBounds, WindowOptions, canvas,
    div, point, prelude::FluentBuilder as _, px, rgba, size,
};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::menu::{ContextMenuExt as _, PopupMenuItem};
use gpui_component::tooltip::Tooltip;
use gpui_component::{Root, Sizable as _, TitleBar};
use image::{Frame, RgbaImage};
use smallvec::smallvec;
use std::cell::RefCell;
use std::collections::HashSet;
use std::rc::Rc;
use std::sync::Arc;

const CANVAS_PRESETS: &[(&str, i32, i32)] = &[
    ("1080p", 1920, 1080),
    ("720p", 1280, 720),
    ("4:3", 1024, 768),
    ("Portrait", 720, 1280),
];

const CANVAS_BG_PRESETS: &[(&str, [f32; 4], u32)] = &[
    ("Slate canvas", [0.32, 0.33, 0.36, 1.0], 0x52545cff),
    ("Dark canvas", [0.10, 0.11, 0.13, 1.0], 0x1a1c21ff),
    ("Light canvas", [0.85, 0.87, 0.90, 1.0], 0xd9dde6ff),
    ("Pure black", [0.02, 0.02, 0.03, 1.0], 0x050508ff),
];

const QUICK_ADD_TYPES: &[&str] = &[
    "VisualElement",
    "Label",
    "Button",
    "Image",
    "Toggle",
    "Slider",
    "TextField",
    "ProgressBar",
    "ScrollView",
];

#[derive(Clone, Copy, PartialEq, Eq)]
enum CenterMode {
    Canvas,
    Code,
}

#[derive(Clone, PartialEq, Eq)]
enum EditTarget {
    Attr(String),
    Classes,
    Style(String),
    RuleSelector { sheet: i32, rule: i32 },
}

#[derive(Clone, Debug)]
struct DraggedHierarchyNode {
    path: String,
    label: String,
}

struct DragGhost {
    label: SharedString,
}

impl Render for DragGhost {
    fn render(&mut self, _: &mut Window, _: &mut Context<Self>) -> impl IntoElement {
        div()
            .px(px(8.0))
            .py(px(4.0))
            .rounded(px(theme::RADIUS_SM))
            .bg(theme::bg_elevated())
            .border_1()
            .border_color(theme::accent())
            .shadow_md()
            .text_size(px(theme::TEXT_SM))
            .text_color(theme::text_primary())
            .child(self.label.clone())
    }
}

fn tooltip_builder(text: SharedString) -> impl Fn(&mut Window, &mut App) -> AnyView + 'static {
    move |window, cx| Tooltip::new(text.clone()).build(window, cx)
}

fn ui_node_icon(node_type: &str, is_container: bool) -> &'static str {
    if is_container {
        return match node_type {
            "ScrollView" => icons::LIST_TREE,
            "Foldout" | "GroupBox" => icons::FOLDER_OPEN,
            "ListView" => icons::LAYERS,
            _ => icons::LAYOUT_GRID,
        };
    }
    match node_type {
        "Label" | "TextElement" => icons::PENCIL,
        "Button" | "RepeatButton" => icons::SQUARE,
        "Image" => icons::IMAGE,
        "Toggle" | "RadioButton" => icons::CHECK,
        "Slider" | "SliderInt" | "ProgressBar" => icons::SLIDERS,
        "TextField" | "IntegerField" | "FloatField" => icons::CODE,
        "Instance" => icons::COMPONENT,
        _ => icons::LAYERS,
    }
}

fn format_zoom_pct(zoom: f32) -> String {
    format!("{}%", (zoom * 100.0).round() as i32)
}

fn split_parent_and_index(path: &str) -> Option<(String, i32)> {
    let trimmed = path.trim();
    if trimmed.is_empty() {
        return None;
    }
    if let Some((parent, last)) = trimmed.rsplit_once(',') {
        let idx = last.trim().parse::<i32>().ok()?;
        Some((parent.to_string(), idx))
    } else {
        let idx = trimmed.parse::<i32>().ok()?;
        Some((String::new(), idx))
    }
}

/// Computes `(parent_path, insert_index)` when dropping a hierarchy node onto a target row.
/// Dropping onto a container reparents as its last child; dropping onto a leaf inserts right after it.
fn classify_drop_target(
    target_path: &str,
    is_container: bool,
    target_child_count: usize,
) -> (String, i32) {
    if is_container {
        (target_path.to_string(), target_child_count as i32)
    } else if let Some((parent, idx)) = split_parent_and_index(target_path) {
        (parent, idx + 1)
    } else {
        (String::new(), 0)
    }
}

fn with_length_unit(raw: &str, unit: &str) -> String {
    if unit == "auto" {
        return "auto".to_string();
    }
    let t = raw.trim();
    if t.is_empty() || t.eq_ignore_ascii_case("auto") {
        return format!("0{unit}");
    }
    let num_end = t
        .find(|c: char| !(c.is_ascii_digit() || c == '.' || c == '-'))
        .unwrap_or(t.len());
    let num = &t[..num_end];
    if num.is_empty() || num == "-" || num == "." {
        format!("0{unit}")
    } else {
        format!("{num}{unit}")
    }
}

fn parse_css_color(input: &str) -> Option<Hsla> {
    let s = input.trim().to_ascii_lowercase();
    if s.is_empty() {
        return None;
    }
    if let Some(hex) = s.strip_prefix('#') {
        let parse_nib = |c: u8| -> Option<u8> {
            match c {
                b'0'..=b'9' => Some(c - b'0'),
                b'a'..=b'f' => Some(c - b'a' + 10),
                _ => None,
            }
        };
        let b = hex.as_bytes();
        let (r, g, bl, a) = match b.len() {
            3 => {
                let r = parse_nib(b[0])?;
                let g = parse_nib(b[1])?;
                let bl = parse_nib(b[2])?;
                (r * 17, g * 17, bl * 17, 255)
            }
            4 => {
                let r = parse_nib(b[0])?;
                let g = parse_nib(b[1])?;
                let bl = parse_nib(b[2])?;
                let a = parse_nib(b[3])?;
                (r * 17, g * 17, bl * 17, a * 17)
            }
            6 => {
                let r = u8::from_str_radix(&hex[0..2], 16).ok()?;
                let g = u8::from_str_radix(&hex[2..4], 16).ok()?;
                let bl = u8::from_str_radix(&hex[4..6], 16).ok()?;
                (r, g, bl, 255)
            }
            8 => {
                let r = u8::from_str_radix(&hex[0..2], 16).ok()?;
                let g = u8::from_str_radix(&hex[2..4], 16).ok()?;
                let bl = u8::from_str_radix(&hex[4..6], 16).ok()?;
                let a = u8::from_str_radix(&hex[6..8], 16).ok()?;
                (r, g, bl, a)
            }
            _ => return None,
        };
        let packed =
            ((r as u32) << 24) | ((g as u32) << 16) | ((bl as u32) << 8) | (a as u32);
        return Some(rgba(packed).into());
    }
    if let Some(inner) = s
        .strip_prefix("rgba(")
        .or_else(|| s.strip_prefix("rgb("))
        .and_then(|r| r.strip_suffix(')'))
    {
        let parts: Vec<&str> = inner.split(',').map(|p| p.trim()).collect();
        if parts.len() == 3 || parts.len() == 4 {
            let r = parts[0].parse::<f32>().ok()?.clamp(0.0, 255.0) as u32;
            let g = parts[1].parse::<f32>().ok()?.clamp(0.0, 255.0) as u32;
            let bl = parts[2].parse::<f32>().ok()?.clamp(0.0, 255.0) as u32;
            let a = if parts.len() == 4 {
                (parts[3].parse::<f32>().ok()?.clamp(0.0, 1.0) * 255.0).round() as u32
            } else {
                255
            };
            return Some(rgba((r << 24) | (g << 16) | (bl << 8) | a).into());
        }
    }
    let named = match s.as_str() {
        "white" => 0xffffffff,
        "black" => 0x000000ff,
        "transparent" => 0x00000000,
        "red" => 0xff0000ff,
        "green" => 0x008000ff,
        "lime" => 0x00ff00ff,
        "blue" => 0x0000ffff,
        "yellow" => 0xffff00ff,
        "cyan" | "aqua" => 0x00ffffff,
        "magenta" | "fuchsia" => 0xff00ffff,
        "orange" => 0xffa500ff,
        "gray" | "grey" => 0x808080ff,
        _ => return None,
    };
    Some(rgba(named).into())
}

fn should_handle_single_key(input_focused: bool, cmd_or_ctrl: bool) -> bool {
    !input_focused && !cmd_or_ctrl
}

fn format_numbered_lines(code: &str) -> Vec<(usize, String)> {
    if code.is_empty() {
        return vec![(1, String::new())];
    }
    code.lines()
        .enumerate()
        .map(|(i, line)| (i + 1, line.to_string()))
        .collect()
}

fn glfw_key_from_gpui(key: &str) -> i32 {
    match key {
        "space" => 32,
        "a" | "A" => 65,
        "c" | "C" => 67,
        "v" | "V" => 86,
        "x" | "X" => 88,
        "y" | "Y" => 89,
        "z" | "Z" => 90,
        "escape" => 256,
        "enter" => 257,
        "tab" => 258,
        "backspace" => 259,
        "delete" => 261,
        "right" => 262,
        "left" => 263,
        "down" => 264,
        "up" => 265,
        "home" => 268,
        "end" => 269,
        _ => -1,
    }
}

fn gpui_mods_to_glfw(m: &gpui::Modifiers) -> i32 {
    let mut out = 0;
    if m.shift {
        out |= 0x1;
    }
    if m.control {
        out |= 0x2;
    }
    if m.alt {
        out |= 0x4;
    }
    if m.platform {
        out |= 0x8;
    }
    out
}

pub struct UiBuilderView {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,
    #[cfg(target_os = "macos")]
    surface: Option<core_video::pixel_buffer::CVPixelBuffer>,
    image: Option<Arc<RenderImage>>,
    retired_images: Vec<Arc<RenderImage>>,
    last_frame_id: u64,
    canvas_bounds: Rc<RefCell<Bounds<Pixels>>>,
    dragging: bool,
    drag_button: i32,
    drag_is_pan: bool,
    space_down: bool,
    alt_down: bool,
    prev_mouse: (f32, f32),
    hovered_hier_path: Option<String>,
    drop_hover_path: Option<String>,

    center_mode: CenterMode,
    code_tab: usize, // 0 = UXML, 1+ = sheet index + 1
    collapsed_groups: HashSet<String>,
    collapsed_nodes: HashSet<String>,
    show_doc_picker: bool,

    selector_input: Entity<InputState>,
    selector_error: Option<String>,
    library_filter: Entity<InputState>,
    extract_input: Entity<InputState>,
    edit_target: Option<EditTarget>,
    edit_target_kind: String, // "length" / "color" / ""
    edit_input: Entity<InputState>,
    editing_committing: bool,
    last_ui_key: (u64, u64),
    copied_notice: bool,
}

impl Focusable for UiBuilderView {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl UiBuilderView {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let key = {
                let s = store.read(cx);
                (s.state.ui_builder_rev, s.ui_frame_id)
            };
            let frame_updated = this.sync_frame(cx);
            if frame_updated || key != this.last_ui_key {
                this.last_ui_key = key;
                cx.notify();
            }
        })
        .detach();

        let selector_input =
            cx.new(|cx| InputState::new(window, cx).placeholder(".my-class or #id…"));
        let library_filter =
            cx.new(|cx| InputState::new(window, cx).placeholder("Filter controls…"));
        let extract_input =
            cx.new(|cx| InputState::new(window, cx).placeholder("new-class-name"));
        let edit_input = cx.new(|cx| InputState::new(window, cx).placeholder("Value…"));

        cx.subscribe_in(&selector_input, window, |this, _, ev: &InputEvent, window, cx| {
            match ev {
                InputEvent::PressEnter { .. } => this.submit_new_rule(window, cx),
                InputEvent::Change => {
                    if this.selector_error.is_some() {
                        this.selector_error = None;
                        cx.notify();
                    }
                }
                _ => {}
            }
        })
        .detach();

        cx.subscribe_in(&library_filter, window, |_, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::Change) {
                cx.notify();
            }
        })
        .detach();

        cx.subscribe_in(&extract_input, window, |this, _, ev: &InputEvent, window, cx| {
            if matches!(ev, InputEvent::PressEnter { .. }) {
                this.submit_extract_class(window, cx);
            }
        })
        .detach();

        cx.subscribe_in(&edit_input, window, |this, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::PressEnter { .. } | InputEvent::Blur) {
                this.commit_edit_input(cx);
            }
        })
        .detach();

        let mut view = Self {
            store,
            focus_handle: cx.focus_handle(),
            #[cfg(target_os = "macos")]
            surface: None,
            image: None,
            retired_images: Vec::new(),
            last_frame_id: 0,
            canvas_bounds: Rc::new(RefCell::new(Bounds::default())),
            dragging: false,
            drag_button: 0,
            drag_is_pan: false,
            space_down: false,
            alt_down: false,
            prev_mouse: (0.0, 0.0),
            hovered_hier_path: None,
            drop_hover_path: None,
            center_mode: CenterMode::Canvas,
            code_tab: 0,
            collapsed_groups: HashSet::new(),
            collapsed_nodes: HashSet::new(),
            show_doc_picker: false,
            selector_input,
            selector_error: None,
            library_filter,
            extract_input,
            edit_target: None,
            edit_target_kind: String::new(),
            edit_input,
            editing_committing: false,
            last_ui_key: (u64::MAX, u64::MAX),
            copied_notice: false,
        };
        view.sync_frame(cx);
        view
    }

    fn any_input_focused(&self, window: &Window, cx: &App) -> bool {
        self.selector_input.focus_handle(cx).is_focused(window)
            || self.library_filter.focus_handle(cx).is_focused(window)
            || self.extract_input.focus_handle(cx).is_focused(window)
            || self.edit_input.focus_handle(cx).is_focused(window)
    }

    fn sync_frame(&mut self, cx: &mut Context<Self>) -> bool {
        let store_fid = self.store.read(cx).ui_frame_id;
        if store_fid == 0 || store_fid == self.last_frame_id {
            return false;
        }
        let last_fid = self.last_frame_id;
        #[cfg(target_os = "macos")]
        {
            let (surf_opt, next_bgra) = self.store.update(cx, |s, _| {
                if let Some(surf) = s.ui_acquire_macos_surface(last_fid) {
                    (Some(surf), None)
                } else {
                    (None, s.engine_mut().ui_copy_bgra(last_fid))
                }
            });
            if let Some(surf) = surf_opt {
                self.surface = Some(surf.pixel_buffer);
                if let Some(old) = self.image.take() {
                    self.retired_images.push(old);
                }
                self.last_frame_id = surf.frame_id;
                return true;
            }
            if let Some(frame) = next_bgra {
                if let Some(rgba_img) = RgbaImage::from_raw(frame.width, frame.height, frame.bgra) {
                    let img = Arc::new(RenderImage::new(smallvec![Frame::new(rgba_img)]));
                    if let Some(old) = self.image.replace(img) {
                        self.retired_images.push(old);
                    }
                    self.surface = None;
                    self.last_frame_id = frame.frame_id;
                    return true;
                }
            }
            return false;
        }
        #[cfg(not(target_os = "macos"))]
        {
            let next = self
                .store
                .update(cx, |s, _| s.engine_mut().ui_copy_bgra(last_fid));
            if let Some(frame) = next {
                if let Some(rgba_img) = RgbaImage::from_raw(frame.width, frame.height, frame.bgra) {
                    let img = Arc::new(RenderImage::new(smallvec![Frame::new(rgba_img)]));
                    if let Some(old) = self.image.replace(img) {
                        self.retired_images.push(old);
                    }
                    self.last_frame_id = frame.frame_id;
                    return true;
                }
            }
            false
        }
    }

    fn submit_new_rule(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let sel = self.selector_input.read(cx).value().trim().to_string();
        if sel.is_empty() {
            return;
        }
        let res = self.store.update(cx, |s, cx| {
            let r = s.engine_mut().ui_add_rule_checked(&sel);
            s.refresh_ui_builder(cx);
            r
        });
        match res {
            Ok(()) => {
                self.selector_error = None;
                self.selector_input
                    .update(cx, |st, cx| st.set_value("", window, cx));
            }
            Err(err) => {
                self.selector_error = Some(err);
            }
        }
        cx.notify();
    }

    fn submit_extract_class(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let cls = self
            .extract_input
            .read(cx)
            .value()
            .trim()
            .trim_start_matches('.')
            .to_string();
        if cls.is_empty() {
            return;
        }
        self.store.update(cx, |s, cx| {
            s.engine_mut().ui_extract_to_class(&cls);
            s.refresh_ui_builder(cx);
        });
        self.extract_input
            .update(cx, |st, cx| st.set_value("", window, cx));
        cx.notify();
    }

    fn begin_edit(
        &mut self,
        target: EditTarget,
        kind: &str,
        current: &str,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        // Safely commit any previously open edit before switching targets so
        // values never get lost or written to the newly clicked field.
        if self.edit_target.is_some() && self.edit_target.as_ref() != Some(&target) {
            self.commit_edit_input(cx);
        }
        let initial = current.to_string();
        self.edit_target = Some(target);
        self.edit_target_kind = kind.to_string();
        self.edit_input.update(cx, |st, cx| {
            st.set_value(initial, window, cx);
            st.focus(window, cx);
        });
        cx.notify();
    }

    fn cancel_edit(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.edit_target = None;
        self.edit_target_kind.clear();
        window.focus(&self.focus_handle);
        cx.notify();
    }

    fn commit_edit_input(&mut self, cx: &mut Context<Self>) {
        if self.editing_committing {
            return;
        }
        let Some(target) = self.edit_target.take() else {
            return;
        };
        self.editing_committing = true;
        self.edit_target_kind.clear();
        let val = self.edit_input.read(cx).value().to_string();
        self.store.update(cx, |s, cx| {
            match target {
                EditTarget::Attr(name) => s.engine_mut().ui_set_attribute(&name, &val),
                EditTarget::Classes => s.engine_mut().ui_set_classes(&val),
                EditTarget::Style(prop) => {
                    if val.trim().is_empty() {
                        s.engine_mut().ui_unset_style(&prop);
                    } else {
                        s.engine_mut().ui_set_style(&prop, val.trim());
                    }
                }
                EditTarget::RuleSelector { sheet, rule } => {
                    if !val.trim().is_empty() {
                        s.engine_mut().ui_rename_rule(sheet, rule, val.trim());
                    }
                }
            }
            s.refresh_ui_builder(cx);
        });
        self.editing_committing = false;
        cx.notify();
    }

    fn to_local(&self, pos: Point<Pixels>) -> (f32, f32, f32, f32) {
        let b = *self.canvas_bounds.borrow();
        (
            f32::from(pos.x - b.origin.x),
            f32::from(pos.y - b.origin.y),
            f32::from(b.size.width).max(1.0),
            f32::from(b.size.height).max(1.0),
        )
    }

    fn zoom_center(&mut self, factor: f32, cx: &mut Context<Self>) {
        let b = *self.canvas_bounds.borrow();
        let vw = f32::from(b.size.width).max(100.0);
        let vh = f32::from(b.size.height).max(100.0);
        self.store.update(cx, |s, _| {
            s.engine_mut()
                .ui_canvas_zoom_by(factor, vw * 0.5, vh * 0.5, vw, vh);
        });
        cx.notify();
    }

    fn fit_canvas(&mut self, cx: &mut Context<Self>) {
        let b = *self.canvas_bounds.borrow();
        let vw = f32::from(b.size.width).max(100.0);
        let vh = f32::from(b.size.height).max(100.0);
        self.store.update(cx, |s, _| {
            s.engine_mut().ui_fit(vw, vh);
        });
        cx.notify();
    }

    fn on_canvas_down(&mut self, ev: &MouseDownEvent, window: &mut Window, cx: &mut Context<Self>) {
        if self.edit_target.is_some() {
            self.commit_edit_input(cx);
        }
        window.focus(&self.focus_handle);
        let (lx, ly, vw, vh) = self.to_local(ev.position);
        self.prev_mouse = (lx, ly);

        let preview = self.store.read(cx).ui_builder.preview_mode;
        let btn = match ev.button {
            MouseButton::Right => 1,
            MouseButton::Middle => 2,
            _ => 0,
        };
        let wants_pan = btn == 2 || ev.modifiers.alt || self.space_down;

        if preview && !wants_pan {
            self.dragging = true;
            self.drag_button = btn;
            self.drag_is_pan = false;
            self.store.update(cx, |s, _| {
                s.render_active = true;
                s.engine_mut()
                    .ui_preview_pointer(lx, ly, vw, vh, btn, 1, 0.0, 0.0);
            });
            return;
        }

        // Handle double-click to cycle through nested/overlapping elements.
        if !wants_pan && btn == 0 && ev.click_count >= 2 {
            self.dragging = false;
            self.drag_is_pan = false;
            self.store.update(cx, |s, cx| {
                s.engine_mut().ui_canvas_double_click(lx, ly, vw, vh);
                s.refresh_ui_builder(cx);
            });
            return;
        }

        self.dragging = true;
        self.drag_button = btn;
        self.drag_is_pan = wants_pan;
        // C++ OnCanvasMouseDown uses button == 1 for pan (middle-click) or alt_down.
        let cpp_btn = if btn == 2 { 1 } else { btn };
        let pan_mod = ev.modifiers.alt || self.space_down;
        if wants_pan {
            self.store.update(cx, |s, _| {
                s.engine_mut()
                    .ui_canvas_mouse_down(lx, ly, vw, vh, cpp_btn, pan_mod);
            });
            cx.notify();
        } else {
            self.store.update(cx, |s, cx| {
                s.engine_mut()
                    .ui_canvas_mouse_down(lx, ly, vw, vh, cpp_btn, pan_mod);
                s.refresh_ui_builder(cx);
            });
        }
    }

    fn on_canvas_move(&mut self, ev: &MouseMoveEvent, _window: &mut Window, cx: &mut Context<Self>) {
        let (lx, ly, vw, vh) = self.to_local(ev.position);
        let dx = lx - self.prev_mouse.0;
        let dy = ly - self.prev_mouse.1;
        self.prev_mouse = (lx, ly);
        let preview = self.store.read(cx).ui_builder.preview_mode;

        if self.dragging {
            if ev.pressed_button.is_none() {
                self.dragging = false;
                let was_pan = self.drag_is_pan;
                self.drag_is_pan = false;
                if preview && !self.space_down && !self.alt_down && self.drag_button != 2 {
                    self.store.update(cx, |s, _| {
                        s.render_active = true;
                        s.engine_mut()
                            .ui_preview_pointer(lx, ly, vw, vh, self.drag_button, 2, 0.0, 0.0);
                    });
                } else if was_pan {
                    self.store.update(cx, |s, _| {
                        s.engine_mut().ui_canvas_mouse_up();
                    });
                    cx.notify();
                } else {
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().ui_canvas_mouse_up();
                        s.refresh_ui_builder(cx);
                    });
                }
                return;
            }
            if preview && !self.space_down && !self.alt_down && self.drag_button != 2 {
                self.store.update(cx, |s, _| {
                    s.render_active = true;
                    s.engine_mut()
                        .ui_preview_pointer(lx, ly, vw, vh, self.drag_button, 0, 0.0, 0.0);
                });
                return;
            }
            let is_pan = self.drag_is_pan;
            self.store.update(cx, |s, _| {
                s.ui_canvas_mouse_drag_local(lx, ly, dx, dy, is_pan);
            });
            cx.notify();
        } else if preview {
            self.store.update(cx, |s, _| {
                s.render_active = true;
                s.engine_mut()
                    .ui_preview_pointer(lx, ly, vw, vh, 0, 0, 0.0, 0.0);
            });
        } else {
            let changed = self
                .store
                .update(cx, |s, _| s.engine_mut().ui_canvas_mouse_move(lx, ly, vw, vh));
            if changed {
                cx.notify();
            }
        }
    }

    fn on_canvas_up(&mut self, ev: &MouseUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        if !self.dragging {
            return;
        }
        let (lx, ly, vw, vh) = self.to_local(ev.position);
        let preview = self.store.read(cx).ui_builder.preview_mode;
        self.dragging = false;
        let was_pan = self.drag_is_pan;
        self.drag_is_pan = false;
        if preview && !self.space_down && !self.alt_down && self.drag_button != 2 {
            self.store.update(cx, |s, _| {
                s.render_active = true;
                s.engine_mut()
                    .ui_preview_pointer(lx, ly, vw, vh, self.drag_button, 2, 0.0, 0.0);
            });
        } else if was_pan {
            self.store.update(cx, |s, _| {
                s.engine_mut().ui_canvas_mouse_up();
            });
            cx.notify();
        } else {
            self.store.update(cx, |s, cx| {
                s.engine_mut().ui_canvas_mouse_up();
                s.refresh_ui_builder(cx);
            });
        }
    }

    fn on_canvas_wheel(
        &mut self,
        ev: &ScrollWheelEvent,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let (lx, ly, vw, vh) = self.to_local(ev.position);
        let (dy, dx) = match ev.delta {
            ScrollDelta::Lines(d) => (d.y, d.x),
            ScrollDelta::Pixels(d) => (f32::from(d.y) / 36.0, f32::from(d.x) / 36.0),
        };
        if dy.abs() <= 1e-4 && dx.abs() <= 1e-4 {
            return;
        }
        let ctrl = ev.modifiers.control || ev.modifiers.platform;
        let preview = self.store.read(cx).ui_builder.preview_mode;
        if preview && !ctrl {
            self.store.update(cx, |s, _| {
                s.render_active = true;
                s.engine_mut()
                    .ui_preview_pointer(lx, ly, vw, vh, 0, 3, -dy, -dx);
            });
            return;
        }
        self.store.update(cx, |s, _| {
            s.engine_mut()
                .ui_canvas_wheel_ex(dy, dx, lx, ly, vw, vh, ctrl);
        });
        cx.notify();
    }

    fn on_key_down(&mut self, ev: &KeyDownEvent, window: &mut Window, cx: &mut Context<Self>) {
        let key = ev.keystroke.key.as_str();
        let mods = &ev.keystroke.modifiers;
        let cmd_or_ctrl = mods.platform || mods.control;
        self.alt_down = mods.alt;

        let preview = self.store.read(cx).ui_builder.preview_mode;
        if preview && !cmd_or_ctrl {
            let kcode = glfw_key_from_gpui(key);
            let ch = ev
                .keystroke
                .key_char
                .as_deref()
                .and_then(|s| s.chars().next())
                .map(|c| c as u32)
                .unwrap_or(0);
            if kcode >= 0 || ch >= 32 {
                self.store.update(cx, |s, _| {
                    s.render_active = true;
                    s.engine_mut()
                        .ui_preview_key(kcode, true, gpui_mods_to_glfw(mods), ch);
                });
                return;
            }
        }

        // Escape cancels an active inline edit first.
        if key == "escape" && self.edit_target.is_some() {
            self.cancel_edit(window, cx);
            window.prevent_default();
            cx.stop_propagation();
            return;
        }

        let input_focused = self.any_input_focused(window, cx);
        if input_focused && !cmd_or_ctrl {
            return;
        }

        // Primary shortcuts with Cmd/Ctrl
        if cmd_or_ctrl {
            match key {
                "s" | "S" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.commit_edit_input(cx);
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().ui_save();
                        s.refresh_ui_builder(cx);
                    });
                }
                "z" | "Z" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.edit_target = None;
                    self.store.update(cx, |s, cx| {
                        if mods.shift {
                            s.engine_mut().ui_redo();
                        } else {
                            s.engine_mut().ui_undo();
                        }
                        s.refresh_ui_builder(cx);
                    });
                }
                "y" | "Y" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.edit_target = None;
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().ui_redo();
                        s.refresh_ui_builder(cx);
                    });
                }
                "d" | "D" if !input_focused => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().ui_duplicate();
                        s.refresh_ui_builder(cx);
                    });
                }
                "0" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.store.update(cx, |s, _| {
                        s.engine_mut().ui_reset_zoom();
                    });
                    cx.notify();
                }
                "=" | "+" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.zoom_center(1.2, cx);
                }
                "-" | "_" => {
                    window.prevent_default();
                    cx.stop_propagation();
                    self.zoom_center(1.0 / 1.2, cx);
                }
                _ => {}
            }
            return;
        }

        if !should_handle_single_key(input_focused, cmd_or_ctrl) {
            return;
        }

        match key {
            "space" => {
                self.space_down = true;
                window.prevent_default();
                cx.stop_propagation();
                cx.notify();
            }
            "delete" | "backspace" => {
                window.prevent_default();
                cx.stop_propagation();
                self.store.update(cx, |s, cx| {
                    s.engine_mut().ui_delete();
                    s.refresh_ui_builder(cx);
                });
            }
            "escape" => {
                window.prevent_default();
                cx.stop_propagation();
                self.store.update(cx, |s, cx| {
                    s.engine_mut().ui_select_parent();
                    s.refresh_ui_builder(cx);
                });
            }
            "f" | "F" => {
                window.prevent_default();
                cx.stop_propagation();
                self.fit_canvas(cx);
            }
            "0" => {
                window.prevent_default();
                cx.stop_propagation();
                self.store.update(cx, |s, _| {
                    s.engine_mut().ui_reset_zoom();
                });
                cx.notify();
            }
            "up" if mods.alt => {
                let p = self.store.read(cx).ui_builder.selection.element_path.clone();
                if !p.is_empty() {
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().ui_move_sibling(&p, -1);
                        s.refresh_ui_builder(cx);
                    });
                }
            }
            "down" if mods.alt => {
                let p = self.store.read(cx).ui_builder.selection.element_path.clone();
                if !p.is_empty() {
                    self.store.update(cx, |s, cx| {
                        s.engine_mut().ui_move_sibling(&p, 1);
                        s.refresh_ui_builder(cx);
                    });
                }
            }
            _ => {}
        }
    }

    fn on_key_up(&mut self, ev: &KeyUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        let key = ev.keystroke.key.as_str();
        self.alt_down = ev.keystroke.modifiers.alt;
        if key == "space" && self.space_down {
            self.space_down = false;
            cx.notify();
        }
        if self.store.read(cx).ui_builder.preview_mode {
            let kcode = glfw_key_from_gpui(key);
            if kcode >= 0 {
                let mods = gpui_mods_to_glfw(&ev.keystroke.modifiers);
                self.store.update(cx, |s, _| {
                    s.render_active = true;
                    s.engine_mut().ui_preview_key(kcode, false, mods, 0);
                });
            }
        }
    }

    fn on_modifiers_changed(
        &mut self,
        ev: &ModifiersChangedEvent,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if self.alt_down != ev.modifiers.alt {
            self.alt_down = ev.modifiers.alt;
            cx.notify();
        }
    }

    fn render_attr_row(
        &self,
        ai: usize,
        attr: &UiAttr,
        edit_target: &Option<EditTarget>,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let aname = attr.name.clone();
        let aval = attr.value.clone();
        let tip = attr.tooltip.clone();
        let is_editing = *edit_target == Some(EditTarget::Attr(aname.clone()));
        let is_bool = attr.r#type == "bool";
        let is_color = attr.r#type == "color";
        let has_enum = !attr.enum_values.is_empty();

        let value_el = if is_editing {
            div()
                .flex_1()
                .child(Input::new(&self.edit_input).small().h(px(26.0)))
                .into_any_element()
        } else if is_bool {
            let on = aval.eq_ignore_ascii_case("true");
            let tname = aname.clone();
            div()
                .flex_1()
                .flex()
                .items_center()
                .gap(px(8.0))
                .child(theme::switch(("ui-attr-sw", ai), on).on_click(cx.listener(
                    move |this, _, _, cx| {
                        let next = if on { "false" } else { "true" };
                        this.store.update(cx, |s, cx| {
                            s.engine_mut().ui_set_attribute(&tname, next);
                            s.refresh_ui_builder(cx);
                        });
                    },
                )))
                .child(meta_text(if on { "true" } else { "false" }))
                .into_any_element()
        } else if has_enum {
            let cur_val = aval.clone();
            let tname = aname.clone();
            div()
                .flex_1()
                .flex()
                .flex_wrap()
                .gap(px(3.0))
                .children(attr.enum_values.iter().enumerate().map(|(ei, opt)| {
                    let active = opt == &cur_val;
                    let opt_val = opt.clone();
                    let tname_opt = tname.clone();
                    div()
                        .id(("ui-attr-enum", ai * 100 + ei))
                        .px(px(6.0))
                        .h(px(20.0))
                        .rounded(px(theme::RADIUS_SM))
                        .border_1()
                        .border_color(if active {
                            theme::accent()
                        } else {
                            theme::border_subtle()
                        })
                        .bg(if active {
                            theme::accent_bg()
                        } else {
                            theme::bg_input()
                        })
                        .text_size(px(theme::TEXT_XS))
                        .text_color(if active {
                            theme::accent_text()
                        } else {
                            theme::text_secondary()
                        })
                        .flex()
                        .items_center()
                        .cursor_pointer()
                        .hover(|s| s.bg(theme::bg_hover()))
                        .on_click(cx.listener(move |this, _, _, cx| {
                            this.store.update(cx, |s, cx| {
                                s.engine_mut().ui_set_attribute(&tname_opt, &opt_val);
                                s.refresh_ui_builder(cx);
                            });
                        }))
                        .child(opt.clone())
                }))
                .into_any_element()
        } else {
            let cur = aval.clone();
            let target_name = aname.clone();
            let swatch = if is_color {
                parse_css_color(&aval)
            } else {
                None
            };
            div()
                .id(("ui-attr", ai))
                .flex_1()
                .h(px(24.0))
                .px(px(6.0))
                .gap(px(6.0))
                .rounded(px(theme::RADIUS_SM))
                .bg(theme::bg_input())
                .border_1()
                .border_color(if attr.is_set {
                    theme::border_strong()
                } else {
                    theme::border_subtle()
                })
                .flex()
                .items_center()
                .font_family(theme::font_mono())
                .text_size(px(theme::TEXT_SM))
                .text_color(if aval.is_empty() {
                    theme::text_disabled()
                } else {
                    theme::text_primary()
                })
                .cursor_text()
                .on_click(cx.listener(move |this, _, window, cx| {
                    this.begin_edit(
                        EditTarget::Attr(target_name.clone()),
                        if is_color { "color" } else { "" },
                        &cur,
                        window,
                        cx,
                    );
                }))
                .when_some(swatch, |d, col| {
                    d.child(
                        div()
                            .flex_none()
                            .size(px(12.0))
                            .rounded(px(3.0))
                            .border_1()
                            .border_color(theme::border_strong())
                            .bg(col),
                    )
                })
                .child(
                    div().flex_1().truncate().child(if aval.is_empty() {
                        "—".to_string()
                    } else {
                        aval
                    }),
                )
                .into_any_element()
        };

        div()
            .id(("ui-attr-row", ai))
            .flex()
            .items_start()
            .gap(px(8.0))
            .when(!tip.is_empty(), |d| d.tooltip(tooltip_builder(tip.into())))
            .child(
                div()
                    .w(px(90.0))
                    .pt(px(3.0))
                    .truncate()
                    .text_size(px(theme::TEXT_SM))
                    .text_color(if attr.is_set {
                        theme::text_primary()
                    } else {
                        theme::text_muted()
                    })
                    .child(aname),
            )
            .child(value_el)
    }

    fn render_style_row(
        &self,
        gi: usize,
        pi: usize,
        prop: &UiStyleProp,
        edit_target: &Option<EditTarget>,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let pname = prop.name.clone();
        let pval = prop.value.clone();
        let pkind = prop.kind.clone();
        let is_editing = *edit_target == Some(EditTarget::Style(pname.clone()));
        let pname_unset = pname.clone();
        let is_color = pkind == "color";
        let is_length = pkind == "length";
        let has_keywords = !prop.keywords.is_empty() && !is_length;
        let swatch = if is_color {
            parse_css_color(&pval)
        } else {
            None
        };

        div()
            .flex()
            .flex_col()
            .gap(px(3.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(6.0))
                    .child(
                        div()
                            .w(px(114.0))
                            .truncate()
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_XS + 0.5))
                            .text_color(if prop.is_set {
                                theme::accent_text()
                            } else {
                                theme::text_muted()
                            })
                            .child(pname.clone()),
                    )
                    .child(if is_editing {
                        div()
                            .flex_1()
                            .child(Input::new(&self.edit_input).small().h(px(26.0)))
                            .into_any_element()
                    } else if has_keywords && prop.keywords.len() <= 5 {
                        let cur_val = pval.clone();
                        let tprop = pname.clone();
                        div()
                            .flex_1()
                            .flex()
                            .flex_wrap()
                            .gap(px(2.0))
                            .children(prop.keywords.iter().enumerate().map(|(ki, kw)| {
                                let active = kw == &cur_val;
                                let kw_val = kw.clone();
                                let tprop_kw = tprop.clone();
                                div()
                                    .id(("ui-sp-kw", gi * 10000 + pi * 100 + ki))
                                    .px(px(5.0))
                                    .h(px(19.0))
                                    .rounded(px(3.0))
                                    .border_1()
                                    .border_color(if active {
                                        theme::accent()
                                    } else {
                                        theme::border_subtle()
                                    })
                                    .bg(if active {
                                        theme::accent_bg()
                                    } else {
                                        theme::bg_input()
                                    })
                                    .text_size(px(theme::TEXT_XS - 0.5))
                                    .text_color(if active {
                                        theme::accent_text()
                                    } else {
                                        theme::text_muted()
                                    })
                                    .flex()
                                    .items_center()
                                    .cursor_pointer()
                                    .hover(|s| {
                                        s.bg(theme::bg_hover()).text_color(theme::text_primary())
                                    })
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            if active {
                                                s.engine_mut().ui_unset_style(&tprop_kw);
                                            } else {
                                                s.engine_mut().ui_set_style(&tprop_kw, &kw_val);
                                            }
                                            s.refresh_ui_builder(cx);
                                        });
                                    }))
                                    .child(kw.clone())
                            }))
                            .into_any_element()
                    } else {
                        let cur = pval.clone();
                        let target_prop = pname.clone();
                        let kind_clone = pkind.clone();
                        div()
                            .id(("ui-sp", gi * 1000 + pi))
                            .flex_1()
                            .h(px(22.0))
                            .px(px(6.0))
                            .gap(px(6.0))
                            .rounded(px(theme::RADIUS_SM))
                            .bg(theme::bg_input())
                            .border_1()
                            .border_color(if prop.is_set {
                                theme::border_strong()
                            } else {
                                theme::border_subtle()
                            })
                            .flex()
                            .items_center()
                            .font_family(theme::font_mono())
                            .text_size(px(theme::TEXT_XS + 0.5))
                            .text_color(if prop.is_set {
                                theme::text_primary()
                            } else {
                                theme::text_disabled()
                            })
                            .cursor_text()
                            .on_click(cx.listener(move |this, _, window, cx| {
                                this.begin_edit(
                                    EditTarget::Style(target_prop.clone()),
                                    &kind_clone,
                                    &cur,
                                    window,
                                    cx,
                                );
                            }))
                            .when_some(swatch, |d, col| {
                                d.child(
                                    div()
                                        .flex_none()
                                        .size(px(12.0))
                                        .rounded(px(3.0))
                                        .border_1()
                                        .border_color(theme::border_strong())
                                        .bg(col),
                                )
                            })
                            .child(div().flex_1().truncate().child(if pval.is_empty() {
                                if is_length {
                                    "auto".to_string()
                                } else {
                                    "—".to_string()
                                }
                            } else {
                                pval
                            }))
                            .into_any_element()
                    })
                    .when(prop.is_set, |row| {
                        row.child(
                            icon_btn(("ui-sp-clr", gi * 1000 + pi), icons::CLOSE, "Unset style")
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().ui_unset_style(&pname_unset);
                                        s.refresh_ui_builder(cx);
                                    });
                                })),
                        )
                    }),
            )
            // Quick unit chips when editing a length property
            .when(is_editing && is_length, |col| {
                let pname_u = pname.clone();
                col.child(
                    div()
                        .pl(px(120.0))
                        .flex()
                        .items_center()
                        .gap(px(4.0))
                        .children(["px", "%", "auto"].into_iter().enumerate().map(|(ui, unit)| {
                            let pn = pname_u.clone();
                            div()
                                .id(("ui-unit", gi * 10000 + pi * 10 + ui))
                                .px(px(6.0))
                                .h(px(18.0))
                                .rounded(px(3.0))
                                .bg(theme::bg_elevated())
                                .border_1()
                                .border_color(theme::border())
                                .text_size(px(theme::TEXT_XS))
                                .font_family(theme::font_mono())
                                .text_color(theme::text_secondary())
                                .flex()
                                .items_center()
                                .cursor_pointer()
                                .hover(|s| s.bg(theme::bg_hover()).text_color(theme::text_primary()))
                                .on_mouse_down(MouseButton::Left, cx.listener(move |this, _, _, cx| {
                                    let raw = this.edit_input.read(cx).value().to_string();
                                    let next = with_length_unit(&raw, unit);
                                    this.edit_target = None;
                                    this.edit_target_kind.clear();
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().ui_set_style(&pn, &next);
                                        s.refresh_ui_builder(cx);
                                    });
                                    cx.stop_propagation();
                                    cx.notify();
                                }))
                                .child(unit)
                        })),
                )
            })
            // Quick keyword chips when editing a long-enum property
            .when(is_editing && has_keywords && prop.keywords.len() > 5, |col| {
                let pname_k = pname.clone();
                col.child(
                    div()
                        .pl(px(120.0))
                        .flex()
                        .flex_wrap()
                        .gap(px(3.0))
                        .children(prop.keywords.iter().enumerate().map(|(ki, kw)| {
                            let pn = pname_k.clone();
                            let kw_v = kw.clone();
                            div()
                                .id(("ui-kw-pop", gi * 10000 + pi * 100 + ki))
                                .px(px(5.0))
                                .h(px(18.0))
                                .rounded(px(3.0))
                                .bg(theme::bg_elevated())
                                .border_1()
                                .border_color(theme::border())
                                .text_size(px(theme::TEXT_XS - 0.5))
                                .font_family(theme::font_mono())
                                .text_color(theme::text_secondary())
                                .flex()
                                .items_center()
                                .cursor_pointer()
                                .hover(|s| s.bg(theme::bg_hover()).text_color(theme::text_primary()))
                                .on_mouse_down(MouseButton::Left, cx.listener(move |this, _, _, cx| {
                                    this.edit_target = None;
                                    this.edit_target_kind.clear();
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().ui_set_style(&pn, &kw_v);
                                        s.refresh_ui_builder(cx);
                                    });
                                    cx.stop_propagation();
                                    cx.notify();
                                }))
                                .child(kw.clone())
                        })),
                )
            })
    }

    fn visible_hierarchy<'a>(&self, nodes: &'a [UiHierarchyNode]) -> Vec<&'a UiHierarchyNode> {
        let mut out = Vec::with_capacity(nodes.len());
        let mut hidden_depth: Option<usize> = None;
        for n in nodes {
            if let Some(d) = hidden_depth {
                if n.depth > d {
                    continue;
                }
                hidden_depth = None;
            }
            out.push(n);
            if n.has_children && self.collapsed_nodes.contains(&n.path) {
                hidden_depth = Some(n.depth);
            }
        }
        out
    }
}

impl Render for UiBuilderView {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        for old in self.retired_images.drain(..) {
            let _ = window.drop_image(old);
        }

        let ui = self.store.read(cx).ui_builder.clone();
        let filename = if ui.path.is_empty() {
            "No document".to_string()
        } else {
            ui.path
                .rsplit('/')
                .next()
                .unwrap_or(&ui.path)
                .to_string()
        };
        let save_tip = theme::shortcut_label("Save document  ⌘S", "Save document  Ctrl+S");
        let undo_tip = theme::shortcut_label("Undo  ⌘Z", "Undo  Ctrl+Z");
        let redo_tip = theme::shortcut_label("Redo  ⇧⌘Z", "Redo  Ctrl+Shift+Z");
        let dup_tip = theme::shortcut_label("Duplicate selected  ⌘D", "Duplicate selected  Ctrl+D");
        let del_tip = theme::shortcut_label("Delete selected  ⌫", "Delete selected  Del");

        let title_bar = TitleBar::new().child(
            div()
                .size_full()
                .pr(px(10.0))
                .flex()
                .items_center()
                .justify_between()
                .gap(px(8.0))
                // Left: document title + dirty indicator + switch document
                .child(
                    div()
                        .flex()
                        .items_center()
                        .gap(px(6.0))
                        .min_w_0()
                        .child(icon(icons::LAYOUT_TEMPLATE, 13.0, theme::accent_text()))
                        .child(
                            div()
                                .text_size(px(theme::TEXT_MD))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text_primary())
                                .child("UI Builder"),
                        )
                        .child(icon(icons::CHEVRON_RIGHT, 11.0, theme::text_disabled()))
                        .child(
                            div()
                                .id("ui-doc-switch")
                                .px(px(5.0))
                                .h(px(22.0))
                                .rounded(px(theme::RADIUS_SM))
                                .flex()
                                .items_center()
                                .gap(px(5.0))
                                .cursor_pointer()
                                .hover(|s| s.bg(theme::bg_hover()))
                                .tooltip(tooltip_builder("Switch or close .uxml document".into()))
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.show_doc_picker = !this.show_doc_picker;
                                    cx.notify();
                                }))
                                .child(
                                    div()
                                        .max_w(px(180.0))
                                        .truncate()
                                        .font_family(theme::font_mono())
                                        .text_size(px(theme::TEXT_SM))
                                        .text_color(theme::text_secondary())
                                        .child(filename),
                                )
                                .when(ui.dirty, |s| {
                                    s.child(
                                        div()
                                            .size(px(6.0))
                                            .rounded_full()
                                            .bg(theme::warn_tint())
                                            .flex_none(),
                                    )
                                }),
                        ),
                )
                // Center: edit & canvas controls
                .when(ui.open && !self.show_doc_picker, |el| {
                    el.child(
                        div()
                            .flex()
                            .items_center()
                            .gap(px(3.0))
                            .child(
                                icon_btn("ui-save", icons::SAVE, save_tip)
                                    .when(!ui.dirty, |s| s.opacity(0.45))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.commit_edit_input(cx);
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_save();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("ui-revert", icons::ROTATE_CCW, "Revert to saved file")
                                    .when(!ui.dirty, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.edit_target = None;
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_revert();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("ui-undo", icons::UNDO, undo_tip)
                                    .when(!ui.can_undo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.edit_target = None;
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_undo();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("ui-redo", icons::REDO, redo_tip)
                                    .when(!ui.can_redo, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.edit_target = None;
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_redo();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(vdivider())
                            .child(
                                icon_btn("ui-dup", icons::COPY, dup_tip)
                                    .when(!ui.can_duplicate, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_duplicate();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(
                                icon_btn("ui-del", icons::TRASH, del_tip)
                                    .when(!ui.can_delete, |s| s.opacity(0.4))
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_delete();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            )
                            .child(vdivider())
                            .child(
                                ghost_btn(
                                    "ui-preview",
                                    Some(icons::PLAY),
                                    "Preview",
                                    ui.preview_mode,
                                )
                                .tooltip(tooltip_builder(
                                    "Interactive preview: hides outlines and forwards clicks/scroll/keys to UI".into(),
                                ))
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| {
                                        s.engine_mut().ui_set_preview_mode(!ui.preview_mode);
                                        s.refresh_ui_builder(cx);
                                    });
                                })),
                            )
                            .child(
                                segmented().children(CANVAS_PRESETS.iter().enumerate().map(
                                    |(i, (lbl, w, h))| {
                                        let active = ui.canvas_w == *w && ui.canvas_h == *h;
                                        let (pw, ph) = (*w, *h);
                                        segment(
                                            ("ui-pre", i),
                                            None,
                                            *lbl,
                                            format!("Canvas {pw}×{ph}"),
                                            active,
                                        )
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_set_canvas_size(pw, ph, true);
                                                s.refresh_ui_builder(cx);
                                            });
                                        }))
                                    },
                                )),
                            ),
                    )
                })
                // Right: Canvas | Code switch
                .child(
                    segmented()
                        .child(
                            segment(
                                "ui-mode-canvas",
                                Some(icons::LAYOUT_TEMPLATE),
                                "Canvas",
                                "Visual layout editor",
                                self.center_mode == CenterMode::Canvas,
                            )
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.center_mode = CenterMode::Canvas;
                                cx.notify();
                            })),
                        )
                        .child(
                            segment(
                                "ui-mode-code",
                                Some(icons::CODE),
                                "Code",
                                "Generated UXML and USS source",
                                self.center_mode == CenterMode::Code,
                            )
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.center_mode = CenterMode::Code;
                                cx.notify();
                            })),
                        ),
                ),
        );

        // Empty / document picker view
        if !ui.open || self.show_doc_picker {
            let has_open = ui.open;
            let current_path = ui.path.clone();
            return div()
                .size_full()
                .flex()
                .flex_col()
                .bg(theme::bg_panel())
                .text_color(theme::text_primary())
                .font_family(theme::font_sans())
                .child(title_bar)
                .child(if ui.uxml_files.is_empty() {
                    theme::empty_state(
                        icons::LAYOUT_TEMPLATE,
                        "No UI documents in project",
                        "Create a .uxml file in the Project Browser (+ New -> UI Document) and click it to edit here.",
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
                        .p(px(24.0))
                        .child(
                            div()
                                .text_size(px(14.0))
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(theme::text_primary())
                                .child("Open a UI Document (.uxml)"),
                        )
                        .child(
                            div()
                                .w(px(460.0))
                                .max_h(px(420.0))
                                .id("ui-doc-picker-list")
                                .overflow_y_scroll()
                                .rounded(px(theme::RADIUS + 2.0))
                                .border_1()
                                .border_color(theme::border())
                                .bg(theme::bg_chrome())
                                .p(px(6.0))
                                .flex()
                                .flex_col()
                                .gap(px(2.0))
                                .children(ui.uxml_files.into_iter().enumerate().map(|(i, f)| {
                                    let is_cur = has_open && f == current_path;
                                    let path = f.clone();
                                    div()
                                        .id(("ui-pick-doc", i))
                                        .h(px(30.0))
                                        .px(px(10.0))
                                        .rounded(px(theme::RADIUS_SM))
                                        .flex()
                                        .items_center()
                                        .gap(px(8.0))
                                        .when(is_cur, |s| s.bg(theme::bg_selected()))
                                        .hover(|s| s.bg(theme::bg_hover()))
                                        .cursor_pointer()
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.show_doc_picker = false;
                                            this.collapsed_nodes.clear();
                                            this.edit_target = None;
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_open(&path);
                                                s.refresh_ui_builder(cx);
                                            });
                                        }))
                                        .child(icon(icons::LAYOUT_TEMPLATE, 14.0, theme::accent_text()))
                                        .child(
                                            div()
                                                .flex_1()
                                                .truncate()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_SM + 0.5))
                                                .text_color(theme::text_primary())
                                                .child(f),
                                        )
                                        .when(is_cur, |s| s.child(accent_badge("open")))
                                })),
                        )
                        .when(has_open, |d| {
                            d.child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(8.0))
                                    .child(ghost_btn("ui-cancel-pick", None, "Back", false).on_click(
                                        cx.listener(|this, _, _, cx| {
                                            this.show_doc_picker = false;
                                            cx.notify();
                                        }),
                                    ))
                                    .child(ghost_btn("ui-close-doc", None, "Close Document", false).on_click(
                                        cx.listener(|this, _, _, cx| {
                                            this.show_doc_picker = false;
                                            this.edit_target = None;
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_close();
                                                s.refresh_ui_builder(cx);
                                            });
                                        }),
                                    )),
                            )
                        })
                        .into_any_element()
                })
                .into_any_element();
        }

        // Single source of truth for canvas layout + overlays (runs FitIfRequested first!).
        let b = *self.canvas_bounds.borrow();
        let vw = f32::from(b.size.width).max(1.0);
        let vh = f32::from(b.size.height).max(1.0);
        let (cam_ox, cam_oy, draw_w, draw_h, live_zoom, live_pan_x, live_pan_y, overlays) =
            self.store.update(cx, |s, _| {
                let (ox, oy, dw, dh, z, px_val, py_val) = s.engine_mut().ui_canvas_layout(vw, vh);
                let ov = s.engine_mut().ui_overlays(vw, vh);
                (ox, oy, dw, dh, z, px_val, py_val, ov)
            });
        #[cfg(target_os = "macos")]
        let surface_opt = self.surface.clone();
        let image_arc = self.image.clone();
        let bounds_cell = self.canvas_bounds.clone();
        let zoom_pct = format_zoom_pct(live_zoom);
        let _pan_nonzero = live_pan_x.abs() > 0.5 || live_pan_y.abs() > 0.5;

        // Library filter
        let filter_q = self.library_filter.read(cx).value().trim().to_ascii_lowercase();
        let containers: Vec<_> = ui
            .library
            .iter()
            .filter(|it| {
                it.category == "Containers"
                    && (filter_q.is_empty() || it.name.to_ascii_lowercase().contains(&filter_q))
            })
            .cloned()
            .collect();
        let controls: Vec<_> = ui
            .library
            .iter()
            .filter(|it| {
                it.category != "Containers"
                    && (filter_q.is_empty() || it.name.to_ascii_lowercase().contains(&filter_q))
            })
            .cloned()
            .collect();

        // Visible hierarchy rows (respecting expand/collapse)
        let visible_rows: Vec<UiHierarchyNode> = self
            .visible_hierarchy(&ui.hierarchy)
            .into_iter()
            .cloned()
            .collect();

        // Left pane: StyleSheets + Hierarchy + Library
        let left_pane = div()
            .flex_none()
            .w(px(272.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_r_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            .overflow_hidden()
            // StyleSheets
            .child(
                div()
                    .flex_none()
                    .max_h(px(195.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .flex_col()
                    .child(
                        div()
                            .h(px(28.0))
                            .px(px(10.0))
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_SM))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text_secondary())
                                            .child("StyleSheets"),
                                    )
                                    .child(meta_text(format!("{}", ui.sheets.len()))),
                            )
                            .child(
                                icon_btn("ui-new-sheet", icons::PLUS, "Create & attach new .uss")
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_create_sheet();
                                            s.refresh_ui_builder(cx);
                                        });
                                    })),
                            ),
                    )
                    .child(
                        div()
                            .px(px(8.0))
                            .pb(px(4.0))
                            .flex()
                            .items_center()
                            .gap(px(4.0))
                            .child(
                                div()
                                    .flex_1()
                                    .child(Input::new(&self.selector_input).small().h(px(26.0))),
                            )
                            .child(icon_btn("ui-add-rule", icons::PLUS, "Add selector rule").on_click(
                                cx.listener(|this, _, window, cx| {
                                    this.submit_new_rule(window, cx);
                                }),
                            )),
                    )
                    .when_some(self.selector_error.clone(), |d, err| {
                        d.child(
                            div()
                                .px(px(10.0))
                                .pb(px(4.0))
                                .text_size(px(theme::TEXT_XS))
                                .text_color(theme::err_tint())
                                .truncate()
                                .child(err),
                        )
                    })
                    .child(
                        div()
                            .id("ui-sheets-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .px(px(4.0))
                            .pb(px(4.0))
                            .flex()
                            .flex_col()
                            .when(ui.sheets.is_empty(), |d| {
                                d.child(
                                    div()
                                        .px(px(8.0))
                                        .py(px(6.0))
                                        .text_size(px(theme::TEXT_XS))
                                        .text_color(theme::text_muted())
                                        .child("No stylesheets attached. Type a selector or click +."),
                                )
                            })
                            .children(ui.sheets.iter().map(|sh| {
                                let si = sh.index as i32;
                                let is_active_sheet = ui.active_sheet == si;
                                div()
                                    .flex()
                                    .flex_col()
                                    .child(
                                        div()
                                            .h(px(22.0))
                                            .px(px(6.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .flex()
                                            .items_center()
                                            .justify_between()
                                            .gap(px(4.0))
                                            .when(is_active_sheet, |s| s.bg(theme::bg_hover()))
                                            .child(
                                                div()
                                                    .flex()
                                                    .items_center()
                                                    .gap(px(5.0))
                                                    .min_w_0()
                                                    .flex_1()
                                                    .child(
                                                        div()
                                                            .truncate()
                                                            .font_family(theme::font_mono())
                                                            .text_size(px(theme::TEXT_XS + 0.5))
                                                            .text_color(if is_active_sheet {
                                                                theme::text_primary()
                                                            } else {
                                                                theme::text_muted()
                                                            })
                                                            .child(sh.src.clone()),
                                                    )
                                                    .when(sh.dirty, |s| {
                                                        s.child(
                                                            div()
                                                                .flex_none()
                                                                .size(px(5.0))
                                                                .rounded_full()
                                                                .bg(theme::warn_tint()),
                                                        )
                                                    }),
                                            )
                                            .child(
                                                icon_btn(
                                                    ("ui-rm-sh", sh.index),
                                                    icons::CLOSE,
                                                    "Detach stylesheet",
                                                )
                                                .on_click(cx.listener(move |this, _, _, cx| {
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().ui_remove_sheet(si);
                                                        s.refresh_ui_builder(cx);
                                                    });
                                                })),
                                            ),
                                    )
                                    .children(sh.rules.iter().map(|r| {
                                        let ri = r.index as i32;
                                        let is_sel = ui.selection.kind == "selector"
                                            && ui.selection.sheet == si
                                            && ui.selection.rule == ri;
                                        let store_ctx = self.store.clone();
                                        div()
                                            .id(("ui-rule-wrap", sh.index * 1000 + r.index))
                                            .child(
                                                div()
                                                    .id(("ui-rule", sh.index * 1000 + r.index))
                                                    .h(px(22.0))
                                                    .pl(px(14.0))
                                                    .pr(px(4.0))
                                                    .rounded(px(theme::RADIUS_SM))
                                                    .flex()
                                                    .items_center()
                                                    .justify_between()
                                                    .gap(px(4.0))
                                                    .when(is_sel, |s| s.bg(theme::bg_selected()))
                                                    .when(!is_sel, |s| {
                                                        s.hover(|s| s.bg(theme::bg_hover()))
                                                    })
                                                    .cursor_pointer()
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.engine_mut()
                                                                .ui_select_selector(si, ri);
                                                            s.refresh_ui_builder(cx);
                                                        });
                                                    }))
                                                    .context_menu(move |menu, _, _| {
                                                        let st_d = store_ctx.clone();
                                                        let st_rm = store_ctx.clone();
                                                        menu.min_w(px(150.0))
                                                            .item(
                                                                PopupMenuItem::new("Duplicate Rule")
                                                                    .on_click(move |_, _, cx| {
                                                                        st_d.update(cx, |s, cx| {
                                                                            s.engine_mut()
                                                                                .ui_duplicate_rule(
                                                                                    si, ri,
                                                                                );
                                                                            s.refresh_ui_builder(
                                                                                cx,
                                                                            );
                                                                        });
                                                                    }),
                                                            )
                                                            .item(
                                                                PopupMenuItem::new("Delete Rule")
                                                                    .on_click(move |_, _, cx| {
                                                                        st_rm.update(cx, |s, cx| {
                                                                            s.engine_mut()
                                                                                .ui_delete_rule(
                                                                                    si, ri,
                                                                                );
                                                                            s.refresh_ui_builder(
                                                                                cx,
                                                                            );
                                                                        });
                                                                    }),
                                                            )
                                                    })
                                                    .child(
                                                        div()
                                                            .flex_1()
                                                            .truncate()
                                                            .font_family(theme::font_mono())
                                                            .text_size(px(theme::TEXT_SM))
                                                            .text_color(if is_sel {
                                                                theme::text_primary()
                                                            } else {
                                                                theme::accent_text()
                                                            })
                                                            .child(r.selector.clone()),
                                                    )
                                                    .when(r.decl_count > 0, |d| {
                                                        d.child(meta_text(format!(
                                                            "{}",
                                                            r.decl_count
                                                        )))
                                                    })
                                                    .child(
                                                        icon_btn(
                                                            (
                                                                "ui-del-rule",
                                                                sh.index * 1000 + r.index,
                                                            ),
                                                            icons::TRASH,
                                                            "Delete rule",
                                                        )
                                                        .on_click(cx.listener(
                                                            move |this, _, _, cx| {
                                                                this.store.update(cx, |s, cx| {
                                                                    s.engine_mut()
                                                                        .ui_delete_rule(si, ri);
                                                                    s.refresh_ui_builder(cx);
                                                                });
                                                            },
                                                        )),
                                                    ),
                                            )
                                    }))
                            })),
                    ),
            )
            // Hierarchy (with drag-to-reorder/reparent, foldouts, hover highlight & context menu)
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .flex_col()
                    .child(
                        div()
                            .h(px(28.0))
                            .px(px(10.0))
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_SM))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text_secondary())
                                            .child("Hierarchy"),
                                    )
                                    .child(meta_text(format!("{}", ui.hierarchy.len()))),
                            )
                            .child(meta_text("Drag to reorder")),
                    )
                    .child(
                        div()
                            .id("ui-hier-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .px(px(4.0))
                            .pb(px(4.0))
                            .flex()
                            .flex_col()
                            .on_mouse_up(MouseButton::Left, cx.listener(|this, _, _, cx| {
                                if this.drop_hover_path.take().is_some() {
                                    cx.notify();
                                }
                            }))
                            .on_mouse_up_out(MouseButton::Left, cx.listener(|this, _, _, cx| {
                                if this.drop_hover_path.take().is_some() {
                                    cx.notify();
                                }
                            }))
                            // Root Document row (also serves as root drop target)
                            .child({
                                let is_doc_sel = ui.selection.kind == "document";
                                let drop_on_root =
                                    self.drop_hover_path.as_deref() == Some("__root__");
                                let root_count = ui.hierarchy.iter().filter(|n| n.depth == 0).count() as i32;
                                div()
                                    .id("ui-hier-root")
                                    .h(px(24.0))
                                    .px(px(6.0))
                                    .rounded(px(theme::RADIUS_SM))
                                    .flex()
                                    .items_center()
                                    .gap(px(5.0))
                                    .when(is_doc_sel, |s| s.bg(theme::bg_selected()))
                                    .when(drop_on_root, |s| {
                                        s.border_1().border_color(theme::accent())
                                    })
                                    .when(!is_doc_sel, |s| s.hover(|s| s.bg(theme::bg_hover())))
                                    .cursor_pointer()
                                    .on_click(cx.listener(|this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_select_document();
                                            s.refresh_ui_builder(cx);
                                        });
                                    }))
                                    .on_drag_move(cx.listener(
                                        |this, _ev: &DragMoveEvent<DraggedHierarchyNode>, _, cx| {
                                            if this.drop_hover_path.as_deref() != Some("__root__") {
                                                this.drop_hover_path = Some("__root__".into());
                                                cx.notify();
                                            }
                                        },
                                    ))
                                    .on_drop(cx.listener(
                                        move |this, dragged: &DraggedHierarchyNode, _, cx| {
                                            this.drop_hover_path = None;
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_move_element(
                                                    &dragged.path,
                                                    "",
                                                    root_count,
                                                );
                                                s.refresh_ui_builder(cx);
                                            });
                                        },
                                    ))
                                    .child(icon(
                                        icons::LAYOUT_TEMPLATE,
                                        12.0,
                                        if is_doc_sel {
                                            theme::accent_text()
                                        } else {
                                            theme::text_muted()
                                        },
                                    ))
                                    .child(
                                        div()
                                            .flex_1()
                                            .truncate()
                                            .text_size(px(theme::TEXT_SM))
                                            .font_weight(FontWeight::MEDIUM)
                                            .text_color(if is_doc_sel {
                                                theme::text_primary()
                                            } else {
                                                theme::text_secondary()
                                            })
                                            .child("Document (root)"),
                                    )
                            })
                            .when(ui.hierarchy.is_empty(), |d| {
                                d.child(
                                    div()
                                        .px(px(10.0))
                                        .py(px(12.0))
                                        .text_size(px(theme::TEXT_XS))
                                        .text_color(theme::text_muted())
                                        .child("Empty document. Click a control in Library below to add it."),
                                )
                            })
                            .children(visible_rows.into_iter().enumerate().map(|(ix, n)| {
                                let is_sel = ui.selection.kind == "element"
                                    && ui.selection.element_path == n.path;
                                let is_collapsed = self.collapsed_nodes.contains(&n.path);
                                let is_drop_target =
                                    self.drop_hover_path.as_deref() == Some(n.path.as_str());
                                let p = n.path.clone();
                                let p_hover = n.path.clone();
                                let p_fold = n.path.clone();
                                let p_drop = n.path.clone();
                                let p_drag = n.path.clone();
                                let label_drag = n.label.clone();
                                let target_is_container = n.is_container;
                                let target_children = n.child_count;
                                let indent = (n.depth as f32) * 12.0 + 10.0;
                                let node_glyph = ui_node_icon(&n.node_type, n.is_container);
                                let store_ctx = self.store.clone();
                                let p_ctx = n.path.clone();
                                let has_children = n.has_children;

                                div()
                                    .id(("ui-node-wrap", ix))
                                    .child(
                                        div()
                                            .id(("ui-node", ix))
                                            .h(px(24.0))
                                            .pl(px(indent))
                                            .pr(px(6.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .flex()
                                            .items_center()
                                            .gap(px(4.0))
                                            .when(is_sel, |s| s.bg(theme::bg_selected()))
                                            .when(!is_sel, |s| {
                                                s.hover(|s| s.bg(theme::bg_hover()))
                                            })
                                            .when(is_drop_target, |s| {
                                                if target_is_container {
                                                    s.border_1().border_color(theme::accent())
                                                } else {
                                                    s.border_b_2().border_color(theme::accent())
                                                }
                                            })
                                            .cursor_pointer()
                                            .on_click(cx.listener(move |this, _, window, cx| {
                                                window.focus(&this.focus_handle);
                                                this.store.update(cx, |s, cx| {
                                                    s.engine_mut().ui_select_element(&p);
                                                    s.refresh_ui_builder(cx);
                                                });
                                            }))
                                            .on_hover(cx.listener(move |this, hovered: &bool, _, cx| {
                                                if *hovered {
                                                    this.hovered_hier_path = Some(p_hover.clone());
                                                    this.store.update(cx, |s, _| {
                                                        s.engine_mut()
                                                            .ui_set_hovered_element(&p_hover);
                                                    });
                                                } else if this.hovered_hier_path.as_deref()
                                                    == Some(p_hover.as_str())
                                                {
                                                    this.hovered_hier_path = None;
                                                    this.store.update(cx, |s, _| {
                                                        s.engine_mut().ui_set_hovered_element("");
                                                    });
                                                }
                                                cx.notify();
                                            }))
                                            .on_drag(
                                                DraggedHierarchyNode {
                                                    path: p_drag,
                                                    label: label_drag.clone(),
                                                },
                                                |dragged, _, _, cx| {
                                                    cx.new(|_| DragGhost {
                                                        label: dragged.label.clone().into(),
                                                    })
                                                },
                                            )
                                            .on_drag_move(cx.listener(
                                                move |this,
                                                      ev: &DragMoveEvent<DraggedHierarchyNode>,
                                                      _,
                                                      cx| {
                                                    if ev.drag(cx).path != p_drop
                                                        && this.drop_hover_path.as_deref()
                                                            != Some(p_drop.as_str())
                                                    {
                                                        this.drop_hover_path =
                                                            Some(p_drop.clone());
                                                        cx.notify();
                                                    }
                                                },
                                            ))
                                            .on_drop(cx.listener(
                                                move |this,
                                                      dragged: &DraggedHierarchyNode,
                                                      _,
                                                      cx| {
                                                    this.drop_hover_path = None;
                                                    if dragged.path == n.path {
                                                        return;
                                                    }
                                                    let (parent, index) = classify_drop_target(
                                                        &n.path,
                                                        target_is_container,
                                                        target_children,
                                                    );
                                                    this.store.update(cx, |s, cx| {
                                                        s.engine_mut().ui_move_element(
                                                            &dragged.path,
                                                            &parent,
                                                            index,
                                                        );
                                                        s.refresh_ui_builder(cx);
                                                    });
                                                },
                                            ))
                                            .context_menu(move |menu, window, cx| {
                                                let st_add = store_ctx.clone();
                                                let st_up = store_ctx.clone();
                                                let st_dn = store_ctx.clone();
                                                let st_dup = store_ctx.clone();
                                                let st_wrap = store_ctx.clone();
                                                let st_unwrap = store_ctx.clone();
                                                let st_del = store_ctx.clone();
                                                let p_add = p_ctx.clone();
                                                let p_up = p_ctx.clone();
                                                let p_dn = p_ctx.clone();
                                                let p_dup = p_ctx.clone();
                                                let p_wrap = p_ctx.clone();
                                                let p_unwrap = p_ctx.clone();
                                                let p_del = p_ctx.clone();
                                                let mut m = menu
                                                    .min_w(px(180.0))
                                                    .submenu_with_icon(
                                                        Some(theme::menu_icon(icons::PLUS)),
                                                        "Add Child",
                                                        window,
                                                        cx,
                                                        move |mut sub, _, _| {
                                                            for &t in QUICK_ADD_TYPES {
                                                                let st_t = st_add.clone();
                                                                let p_t = p_add.clone();
                                                                sub = sub.item(
                                                                    PopupMenuItem::new(t).on_click(
                                                                        move |_, _, cx| {
                                                                            st_t.update(
                                                                                cx,
                                                                                |s, cx| {
                                                                                    s.engine_mut()
                                                                                        .ui_add_element(
                                                                                            t, &p_t,
                                                                                        );
                                                                                    s.refresh_ui_builder(cx);
                                                                                },
                                                                            );
                                                                        },
                                                                    ),
                                                                );
                                                            }
                                                            sub
                                                        },
                                                    )
                                                    .separator()
                                                    .item(
                                                        PopupMenuItem::new("Move Up").on_click(
                                                            move |_, _, cx| {
                                                                st_up.update(cx, |s, cx| {
                                                                    s.engine_mut()
                                                                        .ui_move_sibling(&p_up, -1);
                                                                    s.refresh_ui_builder(cx);
                                                                });
                                                            },
                                                        ),
                                                    )
                                                    .item(
                                                        PopupMenuItem::new("Move Down").on_click(
                                                            move |_, _, cx| {
                                                                st_dn.update(cx, |s, cx| {
                                                                    s.engine_mut()
                                                                        .ui_move_sibling(&p_dn, 1);
                                                                    s.refresh_ui_builder(cx);
                                                                });
                                                            },
                                                        ),
                                                    )
                                                    .separator()
                                                    .item(
                                                        PopupMenuItem::new("Duplicate")
                                                            .icon(theme::menu_icon(icons::COPY))
                                                            .on_click(move |_, _, cx| {
                                                                st_dup.update(cx, |s, cx| {
                                                                    s.engine_mut()
                                                                        .ui_select_element(&p_dup);
                                                                    s.engine_mut().ui_duplicate();
                                                                    s.refresh_ui_builder(cx);
                                                                });
                                                            }),
                                                    )
                                                    .item(
                                                        PopupMenuItem::new("Wrap in VisualElement")
                                                            .icon(theme::menu_icon(icons::BOX))
                                                            .on_click(move |_, _, cx| {
                                                                st_wrap.update(cx, |s, cx| {
                                                                    s.engine_mut()
                                                                        .ui_wrap_element(&p_wrap);
                                                                    s.refresh_ui_builder(cx);
                                                                });
                                                            }),
                                                    );
                                                if has_children {
                                                    m = m.item(
                                                        PopupMenuItem::new("Unwrap")
                                                            .icon(theme::menu_icon(icons::MINUS))
                                                            .on_click(move |_, _, cx| {
                                                                st_unwrap.update(cx, |s, cx| {
                                                                    s.engine_mut()
                                                                        .ui_unwrap_element(
                                                                            &p_unwrap,
                                                                        );
                                                                    s.refresh_ui_builder(cx);
                                                                });
                                                            }),
                                                    );
                                                }
                                                m.separator().item(
                                                    PopupMenuItem::new("Delete")
                                                        .icon(theme::menu_icon(icons::TRASH))
                                                        .on_click(move |_, _, cx| {
                                                            st_del.update(cx, |s, cx| {
                                                                s.engine_mut()
                                                                    .ui_select_element(&p_del);
                                                                s.engine_mut().ui_delete();
                                                                s.refresh_ui_builder(cx);
                                                            });
                                                        }),
                                                )
                                            })
                                            .child(
                                                div()
                                                    .id(("ui-fold", ix))
                                                    .flex_none()
                                                    .w(px(14.0))
                                                    .h(px(18.0))
                                                    .flex()
                                                    .items_center()
                                                    .justify_center()
                                                    .when(has_children, |s| {
                                                        s.on_click(cx.listener(
                                                            move |this, _, _, cx| {
                                                                if !this
                                                                    .collapsed_nodes
                                                                    .remove(&p_fold)
                                                                {
                                                                    this.collapsed_nodes
                                                                        .insert(p_fold.clone());
                                                                }
                                                                cx.stop_propagation();
                                                                cx.notify();
                                                            },
                                                        ))
                                                        .child(icon(
                                                            if is_collapsed {
                                                                icons::CHEVRON_RIGHT
                                                            } else {
                                                                icons::CHEVRON_DOWN
                                                            },
                                                            10.0,
                                                            theme::text_muted(),
                                                        ))
                                                    }),
                                            )
                                            .child(icon(
                                                node_glyph,
                                                12.0,
                                                if is_sel {
                                                    theme::accent_text()
                                                } else {
                                                    theme::text_muted()
                                                },
                                            ))
                                            .child(
                                                div()
                                                    .flex_1()
                                                    .truncate()
                                                    .text_size(px(theme::TEXT_SM + 0.5))
                                                    .text_color(if is_sel {
                                                        theme::text_primary()
                                                    } else {
                                                        theme::text_secondary()
                                                    })
                                                    .child(n.label.clone()),
                                            )
                                            .when(n.is_absolute, |s| s.child(meta_text("abs"))),
                                    )
                            })),
                    ),
            )
            // Library (search + categorized Containers / Controls)
            .child(
                div()
                    .flex_none()
                    .h(px(230.0))
                    .flex()
                    .flex_col()
                    .child(
                        div()
                            .h(px(28.0))
                            .px(px(10.0))
                            .flex()
                            .items_center()
                            .justify_between()
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_SM))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(theme::text_secondary())
                                    .child("Library"),
                            )
                            .child(meta_text("Click to add")),
                    )
                    .child(
                        div()
                            .px(px(8.0))
                            .pb(px(6.0))
                            .child(Input::new(&self.library_filter).small().h(px(24.0))),
                    )
                    .child(
                        div()
                            .id("ui-lib-scroll")
                            .flex_1()
                            .overflow_y_scroll()
                            .px(px(6.0))
                            .pb(px(6.0))
                            .flex()
                            .flex_col()
                            .gap(px(6.0))
                            .when(!containers.is_empty(), |col| {
                                col.child(
                                    div()
                                        .flex()
                                        .flex_col()
                                        .gap(px(3.0))
                                        .child(
                                            div()
                                                .px(px(2.0))
                                                .text_size(px(theme::TEXT_XS - 0.5))
                                                .font_weight(FontWeight::SEMIBOLD)
                                                .text_color(theme::text_muted())
                                                .child("CONTAINERS"),
                                        )
                                        .child(
                                            div().flex().flex_wrap().gap(px(3.0)).children(
                                                containers.into_iter().enumerate().map(
                                                    |(ix, item)| {
                                                        let tname = item.name.clone();
                                                        div()
                                                            .id(("ui-lib-c", ix))
                                                            .h(px(22.0))
                                                            .px(px(7.0))
                                                            .rounded(px(theme::RADIUS_SM))
                                                            .bg(theme::bg_input())
                                                            .border_1()
                                                            .border_color(theme::border_subtle())
                                                            .flex()
                                                            .items_center()
                                                            .gap(px(4.0))
                                                            .text_size(px(theme::TEXT_XS + 0.5))
                                                            .text_color(theme::text_secondary())
                                                            .cursor_pointer()
                                                            .tooltip(tooltip_builder(
                                                                format!(
                                                                    "Add {} (inside selected container or after leaf)",
                                                                    item.name
                                                                )
                                                                .into(),
                                                            ))
                                                            .hover(|s| {
                                                                s.bg(theme::bg_hover())
                                                                    .border_color(
                                                                        theme::border_strong(),
                                                                    )
                                                                    .text_color(
                                                                        theme::text_primary(),
                                                                    )
                                                            })
                                                            .on_click(cx.listener(
                                                                move |this, _, _, cx| {
                                                                    this.store.update(
                                                                        cx,
                                                                        |s, cx| {
                                                                            s.engine_mut()
                                                                                .ui_add_element(
                                                                                    &tname, "",
                                                                                );
                                                                            s.refresh_ui_builder(
                                                                                cx,
                                                                            );
                                                                        },
                                                                    );
                                                                },
                                                            ))
                                                            .child(icon(
                                                                ui_node_icon(&item.name, true),
                                                                10.0,
                                                                theme::accent_text(),
                                                            ))
                                                            .child(item.name)
                                                    },
                                                ),
                                            ),
                                        ),
                                )
                            })
                            .when(!controls.is_empty(), |col| {
                                col.child(
                                    div()
                                        .flex()
                                        .flex_col()
                                        .gap(px(3.0))
                                        .child(
                                            div()
                                                .px(px(2.0))
                                                .text_size(px(theme::TEXT_XS - 0.5))
                                                .font_weight(FontWeight::SEMIBOLD)
                                                .text_color(theme::text_muted())
                                                .child("CONTROLS"),
                                        )
                                        .child(
                                            div().flex().flex_wrap().gap(px(3.0)).children(
                                                controls.into_iter().enumerate().map(
                                                    |(ix, item)| {
                                                        let tname = item.name.clone();
                                                        div()
                                                            .id(("ui-lib-ctrl", ix))
                                                            .h(px(22.0))
                                                            .px(px(7.0))
                                                            .rounded(px(theme::RADIUS_SM))
                                                            .bg(theme::bg_input())
                                                            .border_1()
                                                            .border_color(theme::border_subtle())
                                                            .flex()
                                                            .items_center()
                                                            .gap(px(4.0))
                                                            .text_size(px(theme::TEXT_XS + 0.5))
                                                            .text_color(theme::text_secondary())
                                                            .cursor_pointer()
                                                            .tooltip(tooltip_builder(
                                                                format!(
                                                                    "Add {} (inside selected container or after leaf)",
                                                                    item.name
                                                                )
                                                                .into(),
                                                            ))
                                                            .hover(|s| {
                                                                s.bg(theme::bg_hover())
                                                                    .border_color(
                                                                        theme::border_strong(),
                                                                    )
                                                                    .text_color(
                                                                        theme::text_primary(),
                                                                    )
                                                            })
                                                            .on_click(cx.listener(
                                                                move |this, _, _, cx| {
                                                                    this.store.update(
                                                                        cx,
                                                                        |s, cx| {
                                                                            s.engine_mut()
                                                                                .ui_add_element(
                                                                                    &tname, "",
                                                                                );
                                                                            s.refresh_ui_builder(
                                                                                cx,
                                                                            );
                                                                        },
                                                                    );
                                                                },
                                                            ))
                                                            .child(icon(
                                                                ui_node_icon(&item.name, false),
                                                                10.0,
                                                                theme::text_muted(),
                                                            ))
                                                            .child(item.name)
                                                    },
                                                ),
                                            ),
                                        ),
                                )
                            }),
                    ),
            );

        // Center pane: Live Canvas (exact synced origin/pan/zoom + floating controls) or Code
        let center_pane = if self.center_mode == CenterMode::Canvas {
            let zoom_lbl = zoom_pct.clone();
            let canvas_dim_lbl = format!("{}×{}", ui.canvas_w, ui.canvas_h);
            let is_pan_cursor = self.space_down || self.alt_down;
            div()
                .flex_1()
                .h_full()
                .relative()
                .bg(theme::bg_canvas())
                .overflow_hidden()
                .when(is_pan_cursor, |d| d.cursor_grab())
                .on_mouse_down(MouseButton::Left, cx.listener(Self::on_canvas_down))
                .on_mouse_down(MouseButton::Middle, cx.listener(Self::on_canvas_down))
                .on_mouse_move(cx.listener(Self::on_canvas_move))
                .on_mouse_up(MouseButton::Left, cx.listener(Self::on_canvas_up))
                .on_mouse_up(MouseButton::Middle, cx.listener(Self::on_canvas_up))
                .on_mouse_up_out(MouseButton::Left, cx.listener(Self::on_canvas_up))
                .on_mouse_up_out(MouseButton::Middle, cx.listener(Self::on_canvas_up))
                .on_scroll_wheel(cx.listener(Self::on_canvas_wheel))
                .child(
                    canvas(
                        move |bounds, _, _| {
                            *bounds_cell.borrow_mut() = bounds;
                            bounds
                        },
                        move |bounds, _, window, cx| {
                            let img_bounds = Bounds::new(
                                point(
                                    bounds.origin.x + px(cam_ox),
                                    bounds.origin.y + px(cam_oy),
                                ),
                                size(px(draw_w), px(draw_h)),
                            );
                            #[cfg(target_os = "macos")]
                            let painted_surface = if let Some(buf) = surface_opt {
                                window.paint_surface(img_bounds, buf);
                                true
                            } else {
                                false
                            };
                            #[cfg(not(target_os = "macos"))]
                            let painted_surface = false;
                            if !painted_surface {
                                if let Some(img) = image_arc.as_ref() {
                                    let _ = window.paint_image(
                                        img_bounds,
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
                )
                // Top-left Preview mode pill
                .when(ui.preview_mode, |d| {
                    d.child(
                        div()
                            .absolute()
                            .top(px(10.0))
                            .left(px(10.0))
                            .px(px(10.0))
                            .h(px(24.0))
                            .rounded_full()
                            .bg(theme::primary())
                            .border_1()
                            .border_color(theme::accent())
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .text_size(px(theme::TEXT_XS))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::on_primary())
                            .child(icon(icons::PLAY, 10.0, theme::on_primary()))
                            .child("PREVIEW MODE — interacting with live UI"),
                    )
                })
                // Bottom floating canvas navigation bar (zoom -, %, +, Fit, 1:1, bg swatches)
                .child(
                    div()
                        .absolute()
                        .bottom(px(12.0))
                        .right(px(12.0))
                        .px(px(6.0))
                        .h(px(28.0))
                        .rounded(px(theme::RADIUS_SM))
                        .bg(theme::bg_chrome())
                        .border_1()
                        .border_color(theme::border())
                        .flex()
                        .items_center()
                        .gap(px(3.0))
                        .child(meta_text(canvas_dim_lbl))
                        .child(vdivider())
                        .child(
                            icon_btn("ui-z-out", icons::MINUS, "Zoom out  ⌘-").on_click(
                                cx.listener(|this, _, _, cx| {
                                    this.zoom_center(1.0 / 1.2, cx);
                                }),
                            ),
                        )
                        .child(
                            div()
                                .id("ui-z-pct")
                                .min_w(px(42.0))
                                .h(px(20.0))
                                .px(px(4.0))
                                .rounded(px(theme::RADIUS_SM))
                                .flex()
                                .items_center()
                                .justify_center()
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_XS))
                                .text_color(theme::text_primary())
                                .cursor_pointer()
                                .hover(|s| s.bg(theme::bg_hover()))
                                .tooltip(tooltip_builder("Reset zoom to 100%  ⌘0".into()))
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.store.update(cx, |s, _| {
                                        s.engine_mut().ui_reset_zoom();
                                    });
                                    cx.notify();
                                }))
                                .child(zoom_lbl),
                        )
                        .child(
                            icon_btn("ui-z-in", icons::PLUS, "Zoom in  ⌘+").on_click(cx.listener(
                                |this, _, _, cx| {
                                    this.zoom_center(1.2, cx);
                                },
                            )),
                        )
                        .child(
                            icon_btn("ui-z-fit", icons::FOCUS, "Fit canvas to viewport  F")
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.fit_canvas(cx);
                                })),
                        )
                        .child(vdivider())
                        .children(CANVAS_BG_PRESETS.iter().enumerate().map(
                            |(bi, (tip, c, packed))| {
                                let [r, g, b, a] = *c;
                                let active = (ui.bg_r - r).abs() < 0.03
                                    && (ui.bg_g - g).abs() < 0.03
                                    && (ui.bg_b - b).abs() < 0.03;
                                div()
                                    .id(("ui-bg-sw", bi))
                                    .size(px(14.0))
                                    .rounded(px(3.0))
                                    .bg(rgba(*packed))
                                    .border_1()
                                    .border_color(if active {
                                        theme::accent()
                                    } else {
                                        theme::border_strong()
                                    })
                                    .cursor_pointer()
                                    .tooltip(tooltip_builder((*tip).into()))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_set_background(r, g, b, a);
                                            s.refresh_ui_builder(cx);
                                        });
                                    }))
                            },
                        )),
                )
                .into_any_element()
        } else {
            let active_tab = self.code_tab.min(ui.sheets.len());
            let code_text = if active_tab == 0 {
                ui.uxml_code.clone()
            } else {
                ui.sheets
                    .get(active_tab - 1)
                    .map(|s| s.code.clone())
                    .unwrap_or_default()
            };
            let code_copy = code_text.clone();
            let numbered = format_numbered_lines(&code_text);
            div()
                .flex_1()
                .h_full()
                .bg(theme::bg_input())
                .flex()
                .flex_col()
                .child(
                    div()
                        .h(px(32.0))
                        .px(px(8.0))
                        .bg(theme::bg_chrome())
                        .border_b_1()
                        .border_color(theme::border_subtle())
                        .flex()
                        .items_center()
                        .justify_between()
                        .gap(px(4.0))
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(4.0))
                                .child(
                                    ghost_btn("code-uxml", None, "UXML", active_tab == 0).on_click(
                                        cx.listener(|this, _, _, cx| {
                                            this.code_tab = 0;
                                            this.copied_notice = false;
                                            cx.notify();
                                        }),
                                    ),
                                )
                                .children(ui.sheets.iter().enumerate().map(|(i, sh)| {
                                    let idx = i + 1;
                                    let lbl = if sh.dirty {
                                        format!("{} •", sh.src)
                                    } else {
                                        sh.src.clone()
                                    };
                                    ghost_btn(("code-sh", i), None, lbl, active_tab == idx)
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.code_tab = idx;
                                            this.copied_notice = false;
                                            cx.notify();
                                        }))
                                })),
                        )
                        .child(
                            ghost_btn(
                                "code-copy",
                                Some(if self.copied_notice {
                                    icons::CHECK
                                } else {
                                    icons::COPY
                                }),
                                if self.copied_notice { "Copied" } else { "Copy" },
                                self.copied_notice,
                            )
                            .on_click(cx.listener(move |this, _, _, cx| {
                                cx.write_to_clipboard(ClipboardItem::new_string(code_copy.clone()));
                                this.copied_notice = true;
                                cx.notify();
                            })),
                        ),
                )
                .child(
                    div()
                        .id("ui-code-scroll")
                        .flex_1()
                        .overflow_scroll()
                        .p(px(10.0))
                        .font_family(theme::font_mono())
                        .text_size(px(11.5))
                        .flex()
                        .flex_col()
                        .children(numbered.into_iter().map(|(ln, line)| {
                            div()
                                .flex()
                                .items_start()
                                .gap(px(12.0))
                                .child(
                                    div()
                                        .flex_none()
                                        .w(px(30.0))
                                        .text_right()
                                        .text_color(theme::text_disabled())
                                        .child(format!("{ln}")),
                                )
                                .child(
                                    div()
                                        .whitespace_nowrap()
                                        .text_color(theme::text_secondary())
                                        .child(if line.is_empty() {
                                            " ".to_string()
                                        } else {
                                            line
                                        }),
                                )
                        })),
                )
                .into_any_element()
        };

        // Right pane: Inspector (Attributes, Matching Selectors, Extract Class, Style Groups)
        let edit_target = self.edit_target.clone();
        let mut attr_rows = Vec::new();
        if ui.selection.kind == "element" {
            for (ai, attr) in ui.attributes.iter().enumerate() {
                attr_rows.push(
                    self.render_attr_row(ai, attr, &edit_target, cx)
                        .into_any_element(),
                );
            }
        }
        let mut style_group_els = Vec::new();
        for (gi, grp) in ui.style_groups.iter().enumerate() {
            let gname = grp.name.clone();
            let gname_toggle = gname.clone();
            let collapsed = self.collapsed_groups.contains(&gname);
            let set_count = grp.properties.iter().filter(|p| p.is_set).count();
            let mut prop_rows = Vec::new();
            if !collapsed {
                for (pi, prop) in grp.properties.iter().enumerate() {
                    prop_rows.push(
                        self.render_style_row(gi, pi, prop, &edit_target, cx)
                            .into_any_element(),
                    );
                }
            }
            style_group_els.push(
                div()
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .flex_col()
                    .child(
                        div()
                            .id(("ui-sgrp", gi))
                            .h(px(30.0))
                            .px(px(10.0))
                            .flex()
                            .items_center()
                            .justify_between()
                            .hover(|s| s.bg(theme::bg_hover()))
                            .cursor_pointer()
                            .on_click(cx.listener(move |this, _, _, cx| {
                                if !this.collapsed_groups.remove(&gname_toggle) {
                                    this.collapsed_groups.insert(gname_toggle.clone());
                                }
                                cx.notify();
                            }))
                            .child(
                                div()
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .child(icon(
                                        if collapsed {
                                            icons::CHEVRON_RIGHT
                                        } else {
                                            icons::CHEVRON_DOWN
                                        },
                                        11.0,
                                        theme::text_muted(),
                                    ))
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_SM + 0.5))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text_primary())
                                            .child(gname),
                                    ),
                            )
                            .when(set_count > 0, |s| s.child(accent_badge(format!("{set_count}")))),
                    )
                    .when(!collapsed, |s| {
                        s.child(
                            div()
                                .px(px(10.0))
                                .pb(px(8.0))
                                .flex()
                                .flex_col()
                                .gap(px(4.0))
                                .children(prop_rows),
                        )
                    }),
            );
        }
        let right_pane = div()
            .flex_none()
            .w(px(340.0))
            .h_full()
            .bg(theme::bg_panel())
            .border_l_1()
            .border_color(theme::border_subtle())
            .flex()
            .flex_col()
            .child(
                div()
                    .h(px(36.0))
                    .px(px(12.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .justify_between()
                    .gap(px(6.0))
                    .child(
                        div()
                            .flex_1()
                            .truncate()
                            .text_size(px(theme::TEXT_MD))
                            .font_weight(FontWeight::SEMIBOLD)
                            .text_color(theme::text_primary())
                            .child(match ui.selection.kind.as_str() {
                                "element" => {
                                    if ui.selected_name.is_empty() {
                                        ui.selected_type.clone()
                                    } else {
                                        format!("{}  #{}", ui.selected_type, ui.selected_name)
                                    }
                                }
                                "selector" => ui.selected_selector.clone(),
                                _ => "Document".to_string(),
                            }),
                    )
                    .when(ui.selection.kind == "element", |s| {
                        let p = ui.selection.element_path.clone();
                        let p_up = p.clone();
                        let p_dn = p.clone();
                        let p_wrap = p.clone();
                        let p_unwrap = p.clone();
                        s.child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(2.0))
                                .child(icon_btn("ui-mv-up", icons::ARROW_UP, "Move up  ⌥↑").on_click(
                                    cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| {
                                            s.engine_mut().ui_move_sibling(&p_up, -1);
                                            s.refresh_ui_builder(cx);
                                        });
                                    }),
                                ))
                                .child(
                                    icon_btn("ui-mv-dn", icons::ARROW_DOWN, "Move down  ⌥↓")
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_move_sibling(&p_dn, 1);
                                                s.refresh_ui_builder(cx);
                                            });
                                        })),
                                )
                                .child(
                                    icon_btn("ui-wrap", icons::BOX, "Wrap in VisualElement")
                                        .when(!ui.can_wrap, |b| b.opacity(0.4))
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_wrap_element(&p_wrap);
                                                s.refresh_ui_builder(cx);
                                            });
                                        })),
                                )
                                .child(
                                    icon_btn("ui-unwrap", icons::MINUS, "Unwrap element")
                                        .when(!ui.can_unwrap, |b| b.opacity(0.4))
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_unwrap_element(&p_unwrap);
                                                s.refresh_ui_builder(cx);
                                            });
                                        })),
                                ),
                        )
                    })
                    .when(ui.selection.kind == "selector", |s| {
                        let sh = ui.selection.sheet;
                        let rl = ui.selection.rule;
                        s.child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(2.0))
                                .child(
                                    icon_btn("ui-rl-dup", icons::COPY, "Duplicate rule").on_click(
                                        cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_duplicate_rule(sh, rl);
                                                s.refresh_ui_builder(cx);
                                            });
                                        }),
                                    ),
                                )
                                .child(
                                    icon_btn("ui-rl-del", icons::TRASH, "Delete rule").on_click(
                                        cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.engine_mut().ui_delete_rule(sh, rl);
                                                s.refresh_ui_builder(cx);
                                            });
                                        }),
                                    ),
                                ),
                        )
                    }),
            )
            .child(
                div()
                    .id("ui-insp-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .flex()
                    .flex_col()
                    // Document summary card when root is selected
                    .when(ui.selection.kind == "document", |el| {
                        el.child(
                            div()
                                .p(px(12.0))
                                .flex()
                                .flex_col()
                                .gap(px(8.0))
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_SM))
                                        .font_weight(FontWeight::SEMIBOLD)
                                        .text_color(theme::text_secondary())
                                        .child("Document Overview"),
                                )
                                .child(
                                    div()
                                        .p(px(8.0))
                                        .rounded(px(theme::RADIUS_SM))
                                        .bg(theme::bg_input())
                                        .border_1()
                                        .border_color(theme::border_subtle())
                                        .flex()
                                        .flex_col()
                                        .gap(px(4.0))
                                        .font_family(theme::font_mono())
                                        .text_size(px(theme::TEXT_XS))
                                        .text_color(theme::text_secondary())
                                        .child(format!("Path: {}", ui.path))
                                        .child(format!("Canvas: {} × {} px", ui.canvas_w, ui.canvas_h))
                                        .child(format!("Elements: {}", ui.hierarchy.len()))
                                        .child(format!("StyleSheets: {}", ui.sheets.len())),
                                )
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_XS))
                                        .text_color(theme::text_muted())
                                        .child("Select an element in Hierarchy or on the Canvas, or select a USS selector rule to edit its styles."),
                                ),
                        )
                    })
                    // Selector rename field
                    .when(ui.selection.kind == "selector", |el| {
                        let sh = ui.selection.sheet;
                        let rl = ui.selection.rule;
                        let cur_sel = ui.selected_selector.clone();
                        let editing_sel =
                            edit_target == Some(EditTarget::RuleSelector { sheet: sh, rule: rl });
                        el.child(
                            div()
                                .p(px(10.0))
                                .border_b_1()
                                .border_color(theme::border_subtle())
                                .flex()
                                .flex_col()
                                .gap(px(4.0))
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_XS))
                                        .font_weight(FontWeight::SEMIBOLD)
                                        .text_color(theme::text_muted())
                                        .child("Selector (click to rename)"),
                                )
                                .child(if editing_sel {
                                    div()
                                        .child(Input::new(&self.edit_input).small().h(px(26.0)))
                                        .into_any_element()
                                } else {
                                    let cur = cur_sel.clone();
                                    div()
                                        .id("ui-rename-sel")
                                        .h(px(24.0))
                                        .px(px(6.0))
                                        .rounded(px(theme::RADIUS_SM))
                                        .bg(theme::bg_input())
                                        .border_1()
                                        .border_color(theme::border_strong())
                                        .flex()
                                        .items_center()
                                        .font_family(theme::font_mono())
                                        .text_size(px(theme::TEXT_SM))
                                        .text_color(theme::accent_text())
                                        .cursor_text()
                                        .on_click(cx.listener(move |this, _, window, cx| {
                                            this.begin_edit(
                                                EditTarget::RuleSelector { sheet: sh, rule: rl },
                                                "",
                                                &cur,
                                                window,
                                                cx,
                                            );
                                        }))
                                        .child(cur_sel)
                                        .into_any_element()
                                }),
                        )
                    })
                    // Element Attributes & Classes
                    .when(ui.selection.kind == "element", |el| {
                        let classes_val = ui.selected_classes.clone();
                        let editing_classes = edit_target == Some(EditTarget::Classes);
                        el.child(
                            div()
                                .p(px(10.0))
                                .gap(px(6.0))
                                .border_b_1()
                                .border_color(theme::border_subtle())
                                .flex()
                                .flex_col()
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_SM))
                                        .font_weight(FontWeight::SEMIBOLD)
                                        .text_color(theme::text_secondary())
                                        .child("Attributes"),
                                )
                                // Classes row
                                .child(
                                    div()
                                        .flex()
                                        .items_center()
                                        .gap(px(8.0))
                                        .child(
                                            div()
                                                .w(px(90.0))
                                                .text_size(px(theme::TEXT_SM))
                                                .text_color(theme::text_muted())
                                                .child("class"),
                                        )
                                        .child(if editing_classes {
                                            div()
                                                .flex_1()
                                                .child(
                                                    Input::new(&self.edit_input).small().h(px(26.0)),
                                                )
                                                .into_any_element()
                                        } else {
                                            let cur = classes_val.clone();
                                            div()
                                                .id("ui-edit-classes")
                                                .flex_1()
                                                .h(px(24.0))
                                                .px(px(6.0))
                                                .rounded(px(theme::RADIUS_SM))
                                                .bg(theme::bg_input())
                                                .border_1()
                                                .border_color(if cur.is_empty() {
                                                    theme::border_subtle()
                                                } else {
                                                    theme::border_strong()
                                                })
                                                .flex()
                                                .items_center()
                                                .font_family(theme::font_mono())
                                                .text_size(px(theme::TEXT_SM))
                                                .text_color(if cur.is_empty() {
                                                    theme::text_disabled()
                                                } else {
                                                    theme::text_primary()
                                                })
                                                .cursor_text()
                                                .on_click(cx.listener(move |this, _, window, cx| {
                                                    this.begin_edit(
                                                        EditTarget::Classes,
                                                        "",
                                                        &cur,
                                                        window,
                                                        cx,
                                                    );
                                                }))
                                                .child(if classes_val.is_empty() {
                                                    "none (space-separated)".to_string()
                                                } else {
                                                    classes_val
                                                })
                                                .into_any_element()
                                        }),
                                )
                                // Attributes
                                .children(attr_rows),
                        )
                        // Matching USS Selectors (click to jump to rule)
                        .when(!ui.matching_rules.is_empty(), |el2| {
                            el2.child(
                                div()
                                    .p(px(10.0))
                                    .gap(px(5.0))
                                    .border_b_1()
                                    .border_color(theme::border_subtle())
                                    .flex()
                                    .flex_col()
                                    .child(
                                        div()
                                            .text_size(px(theme::TEXT_XS))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text_muted())
                                            .child("Matching Selectors"),
                                    )
                                    .child(
                                        div().flex().flex_wrap().gap(px(4.0)).children(
                                            ui.matching_rules.iter().enumerate().map(|(mi, mr)| {
                                                let si = mr.sheet_index;
                                                let ri = mr.rule_order;
                                                let clickable = si >= 0 && ri >= 0;
                                                let tip = if mr.tooltip.is_empty() {
                                                    format!("From {}", mr.sheet_file)
                                                } else {
                                                    format!("{}\n{}", mr.sheet_file, mr.tooltip.trim())
                                                };
                                                div()
                                                    .id(("ui-mr", mi))
                                                    .px(px(6.0))
                                                    .h(px(20.0))
                                                    .rounded(px(theme::RADIUS_SM))
                                                    .bg(theme::accent_bg())
                                                    .text_size(px(theme::TEXT_XS))
                                                    .font_family(theme::font_mono())
                                                    .text_color(theme::accent_text())
                                                    .flex()
                                                    .items_center()
                                                    .tooltip(tooltip_builder(tip.into()))
                                                    .when(clickable, |d| {
                                                        d.cursor_pointer().on_click(cx.listener(
                                                            move |this, _, _, cx| {
                                                                this.store.update(cx, |s, cx| {
                                                                    s.engine_mut()
                                                                        .ui_select_selector(si, ri);
                                                                    s.refresh_ui_builder(cx);
                                                                });
                                                            },
                                                        ))
                                                    })
                                                    .child(mr.selector.clone())
                                            }),
                                        ),
                                    ),
                            )
                        })
                        // Extract inline styles to a reusable USS class
                        .when(ui.selected_inline_count > 0, |el2| {
                            el2.child(
                                div()
                                    .px(px(10.0))
                                    .py(px(8.0))
                                    .border_b_1()
                                    .border_color(theme::border_subtle())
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
                                                    .text_size(px(theme::TEXT_XS))
                                                    .font_weight(FontWeight::SEMIBOLD)
                                                    .text_color(theme::text_secondary())
                                                    .child("Extract inline styles to class"),
                                            )
                                            .child(badge(format!(
                                                "{} inline",
                                                ui.selected_inline_count
                                            ))),
                                    )
                                    .child(
                                        div()
                                            .flex()
                                            .items_center()
                                            .gap(px(4.0))
                                            .child(
                                                div().flex_1().child(
                                                    Input::new(&self.extract_input)
                                                        .small()
                                                        .h(px(24.0)),
                                                ),
                                            )
                                            .child(
                                                ghost_btn("ui-extract-btn", None, "Extract", false)
                                                    .on_click(cx.listener(|this, _, window, cx| {
                                                        this.submit_extract_class(window, cx);
                                                    })),
                                            ),
                                    ),
                            )
                        })
                    })
                    // Style Groups
                    .children(style_group_els),
            );

        // Bottom status & shortcut hint bar
        let status_bar = div()
            .flex_none()
            .h(px(22.0))
            .px(px(10.0))
            .bg(theme::bg_chrome())
            .border_t_1()
            .border_color(theme::border_subtle())
            .flex()
            .items_center()
            .justify_between()
            .gap(px(10.0))
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(px(8.0))
                    .child(meta_text(if ui.dirty { "Unsaved" } else { "Saved" }))
                    .child(meta_text(format!("{}×{}", ui.canvas_w, ui.canvas_h)))
                    .child(meta_text(zoom_pct))
                    .when(live_pan_x.abs() > 0.5 || live_pan_y.abs() > 0.5, |d| {
                        d.child(meta_text(format!(
                            "pan {:.0}, {:.0}",
                            live_pan_x, live_pan_y
                        )))
                    }),
            )
            .child(
                div()
                    .truncate()
                    .font_family(theme::font_mono())
                    .text_size(px(theme::TEXT_XS - 0.5))
                    .text_color(theme::text_muted())
                    .child(theme::shortcut_label(
                        "Mid/Alt/Space+drag: Pan · Scroll: Pan · ⌘/Ctrl+Scroll: Zoom · Dbl-click: Drill · F: Fit · ⌘S Save · ⌘D Dup · ⌫ Del",
                        "Mid/Alt/Space+drag: Pan · Scroll: Pan · Ctrl+Scroll: Zoom · Dbl-click: Drill · F: Fit · Ctrl+S Save · Ctrl+D Dup · Del",
                    )),
            );

        div()
            .id("ui-builder-root")
            .track_focus(&self.focus_handle)
            .on_key_down(cx.listener(Self::on_key_down))
            .on_key_up(cx.listener(Self::on_key_up))
            .on_modifiers_changed(cx.listener(Self::on_modifiers_changed))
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
                    .child(center_pane)
                    .child(right_pane),
            )
            .child(status_bar)
            .into_any_element()
    }
}

pub fn open_or_focus_ui_builder(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).ui_builder_window {
        if existing
            .update(cx, |_, window, _| {
                window.activate_window();
            })
            .is_ok()
        {
            return;
        }
    }

    let bounds = Bounds::centered(None, size(px(1360.0), px(840.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("UI Builder".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        window_min_size: Some(size(px(960.0), px(580.0))),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| UiBuilderView::new(store.clone(), window, cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, cx| {
            s.ui_builder_window = Some(handle);
            cx.notify();
        });
        crate::store::sync_window_menu_checkmarks(&store, cx);
    }
}

pub fn toggle_ui_builder(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).ui_builder_window {
        if crate::store::is_window_open(Some(existing), cx) {
            store.update(cx, |s, cx| {
                s.ui_builder_window = None;
                cx.notify();
            });
            crate::store::close_window_deferred(existing, cx);
            crate::store::sync_window_menu_checkmarks(&store, cx);
            return;
        }
    }
    open_or_focus_ui_builder(store, cx);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_css_colors() {
        let white = parse_css_color("#fff").unwrap();
        assert!(white.l > 0.99 && white.a > 0.99);

        let hex6 = parse_css_color("#4d8ff5").unwrap();
        assert!(hex6.a > 0.99 && hex6.s > 0.5);

        let hex8 = parse_css_color("#ff000080").unwrap();
        assert!(hex8.a > 0.48 && hex8.a < 0.52);

        let rgba_str = parse_css_color("rgba(0, 0, 0, 0.45)").unwrap();
        assert!(rgba_str.a > 0.43 && rgba_str.a < 0.47);
        assert!(rgba_str.l < 0.01);

        let rgb_str = parse_css_color("rgb(255, 255, 255)").unwrap();
        assert!(rgb_str.l > 0.99);

        assert!(parse_css_color("transparent").unwrap().a < 0.01);
        assert!(parse_css_color("white").unwrap().l > 0.99);
        assert!(parse_css_color("not-a-color").is_none());
    }

    #[test]
    fn drop_target_classification_handles_containers_and_leaves() {
        assert_eq!(classify_drop_target("0,1", true, 3), ("0,1".into(), 3));
        assert_eq!(classify_drop_target("0,1", false, 0), ("0".into(), 2));
        assert_eq!(classify_drop_target("2", false, 0), ("".into(), 3));
        assert_eq!(split_parent_and_index(""), None);
        assert_eq!(split_parent_and_index("4"), Some(("".into(), 4)));
        assert_eq!(split_parent_and_index("0,2,5"), Some(("0,2".into(), 5)));
    }

    #[test]
    fn length_unit_conversion_preserves_numbers() {
        assert_eq!(with_length_unit("120", "px"), "120px");
        assert_eq!(with_length_unit("120px", "%"), "120%");
        assert_eq!(with_length_unit("-12.5%", "px"), "-12.5px");
        assert_eq!(with_length_unit("auto", "px"), "0px");
        assert_eq!(with_length_unit("120px", "auto"), "auto");
        assert_eq!(with_length_unit("", "%"), "0%");
    }

    #[test]
    fn zoom_percentage_and_shortcut_guards() {
        assert_eq!(format_zoom_pct(0.5), "50%");
        assert_eq!(format_zoom_pct(1.0), "100%");
        assert_eq!(format_zoom_pct(1.333), "133%");

        assert!(should_handle_single_key(false, false));
        assert!(!should_handle_single_key(true, false));
        assert!(!should_handle_single_key(false, true));
        assert!(!should_handle_single_key(true, true));
    }

    #[test]
    fn key_mapping_matches_glfw_constants() {
        assert_eq!(glfw_key_from_gpui("space"), 32);
        assert_eq!(glfw_key_from_gpui("enter"), 257);
        assert_eq!(glfw_key_from_gpui("escape"), 256);
        assert_eq!(glfw_key_from_gpui("backspace"), 259);
        assert_eq!(glfw_key_from_gpui("delete"), 261);
        assert_eq!(glfw_key_from_gpui("unknown-key"), -1);
    }

    #[test]
    fn numbered_lines_handles_empty_and_multiline() {
        assert_eq!(format_numbered_lines(""), vec![(1, String::new())]);
        assert_eq!(
            format_numbered_lines("a\nb\nc"),
            vec![(1, "a".into()), (2, "b".into()), (3, "c".into())]
        );
    }
}
