// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Unified Mercury Editor design system: monochromatic obsidian and graphite
//! tonal layering, razor-thin 1px outlines, pure alabaster active focus states,
//! three-role technical typography (Jost, Instrument Sans, Source Code Pro),
//! and reusable UI primitives shared across every panel and window.

use gpui::{
    AnyView, App, Div, FontWeight, Hsla, InteractiveElement, ParentElement, SharedString, Stateful,
    StatefulInteractiveElement, Styled, Svg, Window, div, prelude::FluentBuilder as _, px, rgb,
    rgba, svg,
};
use gpui_component::theme::{Theme, ThemeMode};
use gpui_component::tooltip::Tooltip;

// ------------------------------------------------------------------ Palette
// Strictly monochromatic obsidian-to-graphite tonal hierarchy with pure
// alabaster active focus states and restrained semantic tones for warnings
// and errors.

const SURFACE_LOWEST: u32 = 0x0e0e0e;
const SURFACE: u32 = 0x141313;
const SURFACE_LOW: u32 = 0x1c1b1c;
const SURFACE_CONTAINER: u32 = 0x201f20;
const SURFACE_HIGH: u32 = 0x2a2a2a;
const SURFACE_HIGHEST: u32 = 0x353435;
const SURFACE_BRIGHT: u32 = 0x3a3939;

const OUTLINE_VARIANT: u32 = 0x45474a;
const OUTLINE_SUBTLE: u32 = 0x333437;
const OUTLINE: u32 = 0x909095;

const ON_SURFACE: u32 = 0xe5e2e1;
const ON_SURFACE_VARIANT: u32 = 0xc6c6cb;
const TEXT_DISABLED_HEX: u32 = 0x64656a;

const ACCENT: u32 = 0xffffff;
const PRIMARY: u32 = 0xc6c6cb;
const ON_PRIMARY: u32 = 0x2e3034;

const TERTIARY: u32 = 0xd1c4be;
const TERTIARY_CONTAINER: u32 = 0x332b27;

const ERROR: u32 = 0xffb4ab;
const ERROR_CONTAINER: u32 = 0x93000a;
const ERROR_CONTAINER_HOVER: u32 = 0xba1a1a;
const ON_ERROR_CONTAINER: u32 = 0xffdad6;

/// Deepest recessed surface: 3D viewport backdrop, preview canvas, console log body.
pub fn bg_canvas() -> Hsla {
    rgb(SURFACE_LOWEST).into()
}
/// Root obsidian surface (`#141313`).
#[allow(dead_code)]
pub fn bg_surface() -> Hsla {
    rgb(SURFACE).into()
}
/// Recessed input fields, scrub controls, segmented wells, and code chips (`#0E0E0E`).
pub fn bg_input() -> Hsla {
    rgb(SURFACE_LOWEST).into()
}
/// Panel bodies: Hierarchy, Project, Inspector, Console dock, sidebars (`#1C1B1C`).
pub fn bg_panel() -> Hsla {
    rgb(SURFACE_LOW).into()
}
/// Structural chrome: top app bar, tab strips, panel headers, cards, status bar (`#201F20`).
pub fn bg_chrome() -> Hsla {
    rgb(SURFACE_CONTAINER).into()
}
/// Elevated interactive surfaces: secondary buttons, breadcrumb pills, badges (`#2A2A2A`).
pub fn bg_elevated() -> Hsla {
    rgb(SURFACE_HIGH).into()
}
/// Translucent hover step across obsidian and graphite surfaces.
pub fn bg_hover() -> Hsla {
    rgba(0xffffff12).into()
}
/// Translucent pressed overlay.
#[allow(dead_code)]
pub fn bg_active() -> Hsla {
    rgba(0xffffff1f).into()
}
/// Selected slot / active row surface (`#353435`).
pub fn bg_selected() -> Hsla {
    rgb(SURFACE_HIGHEST).into()
}
/// Brightest neutral highlight surface (`#3A3939`).
#[allow(dead_code)]
pub fn bg_bright() -> Hsla {
    rgb(SURFACE_BRIGHT).into()
}

/// Subtle interior divider hairline (`#333437`).
pub fn border_subtle() -> Hsla {
    rgb(OUTLINE_SUBTLE).into()
}
/// Crisp 1px structural border (`#45474A`).
pub fn border() -> Hsla {
    rgb(OUTLINE_VARIANT).into()
}
/// Bright hover / focus outline (`#909095`).
pub fn border_strong() -> Hsla {
    rgb(OUTLINE).into()
}

/// High-contrast primary foreground (`#E5E2E1`).
pub fn text_primary() -> Hsla {
    rgb(ON_SURFACE).into()
}
/// Secondary labels and icons (`#C6C6CB`).
pub fn text_secondary() -> Hsla {
    rgb(ON_SURFACE_VARIANT).into()
}
/// Muted metadata, captions, and inactive icons (`#909095`).
pub fn text_muted() -> Hsla {
    rgb(OUTLINE).into()
}
/// Disabled / inactive text (`#64656A`).
pub fn text_disabled() -> Hsla {
    rgb(TEXT_DISABLED_HEX).into()
}

/// Pure alabaster active focus frame and primary highlight (`#FFFFFF`).
pub fn accent() -> Hsla {
    rgb(ACCENT).into()
}
/// High-contrast alabaster primary CTA fill (`#C6C6CB`).
pub fn primary() -> Hsla {
    rgb(PRIMARY).into()
}
/// Dark ink foreground on alabaster primary fills (`#2E3034`).
pub fn on_primary() -> Hsla {
    rgb(ON_PRIMARY).into()
}
/// Hover state on alabaster primary fills (`#FFFFFF`).
pub fn accent_hover() -> Hsla {
    rgb(ACCENT).into()
}
/// Selected / toggled container fill (`#353435`).
pub fn accent_bg() -> Hsla {
    rgb(SURFACE_HIGHEST).into()
}
/// Foreground on top of `accent_bg()` (`#E5E2E1`).
pub fn accent_text() -> Hsla {
    rgb(ON_SURFACE).into()
}
/// High-contrast dark ink on solid alabaster primary buttons (`#2E3034`).
#[allow(dead_code)]
pub fn accent_fg() -> Hsla {
    rgb(ON_PRIMARY).into()
}

/// Semantic Stop / danger hover fill (`#BA1A1A`).
pub fn stop_hover() -> Hsla {
    rgb(ERROR_CONTAINER_HOVER).into()
}
/// Clean monochromatic positive / active indicator (`#E5E2E1`).
pub fn success() -> Hsla {
    rgb(ON_SURFACE).into()
}
/// Warm muted tertiary warning foreground (`#D1C4BE`).
pub fn warn_tint() -> Hsla {
    rgb(TERTIARY).into()
}
/// Warm muted tertiary warning container (`#332B27`).
pub fn warn_bg() -> Hsla {
    rgb(TERTIARY_CONTAINER).into()
}
/// Semantic error foreground (`#FFB4AB`).
pub fn err_tint() -> Hsla {
    rgb(ERROR).into()
}
/// Semantic error container fill (`#93000A`).
pub fn err_bg() -> Hsla {
    rgb(ERROR_CONTAINER).into()
}
/// Foreground text on `err_bg()` (`#FFDAD6`).
pub fn err_fg() -> Hsla {
    rgb(ON_ERROR_CONTAINER).into()
}
/// Monochromatic info tint (`#C6C6CB`).
pub fn info_tint() -> Hsla {
    rgb(ON_SURFACE_VARIANT).into()
}
/// Modal backdrop scrim.
pub fn overlay() -> Hsla {
    rgba(0x00000080).into()
}

// Monochromatic technical luminance steps for X / Y / Z axis indicators.
pub fn axis_x() -> Hsla {
    rgb(OUTLINE).into()
}
pub fn axis_y() -> Hsla {
    rgb(ON_SURFACE_VARIANT).into()
}
pub fn axis_z() -> Hsla {
    rgb(ON_SURFACE).into()
}

// --------------------------------------------------------------- Typography

/// Geometric display / headline / panel title typeface (`Jost`).
pub fn font_title() -> SharedString {
    "Jost".into()
}

/// Readable UI body and label typeface (`Instrument Sans`).
pub fn font_sans() -> SharedString {
    "Instrument Sans".into()
}

/// Strictly tabular technical monospace typeface (`Source Code Pro`).
pub fn font_mono() -> SharedString {
    "Source Code Pro".into()
}

// Metrics (precision-machined corner radii & compact technical type scale)
pub const RADIUS_SM: f32 = 4.0;
pub const RADIUS: f32 = 6.0;
pub const RADIUS_MD: f32 = 8.0;
#[allow(dead_code)]
pub const RADIUS_LG: f32 = 12.0;
pub const CONTROL_H: f32 = 26.0;
pub const TEXT_XS: f32 = 11.0;
pub const TEXT_SM: f32 = 12.0;
pub const TEXT_MD: f32 = 13.0;

/// Returns a platform-native shortcut label (macOS glyphs vs Ctrl/Shift on Linux/Windows).
#[inline]
pub const fn shortcut_label(mac: &'static str, other: &'static str) -> &'static str {
    if cfg!(target_os = "macos") {
        mac
    } else {
        other
    }
}

// -------------------------------------------------------------------- Icons

/// Embedded icon paths (see `assets.rs`). Official Lucide SVGs + Mercury logo.
#[allow(dead_code)]
pub mod icons {
    pub const ACTIVITY: &str = "icons/activity.svg";
    pub const ARROW_DOWN: &str = "icons/arrow-down.svg";
    pub const ARROW_UP: &str = "icons/arrow-up.svg";
    pub const BOX: &str = "icons/box.svg";
    pub const CAMERA: &str = "icons/camera.svg";
    pub const CHECK: &str = "icons/check.svg";
    pub const CHEVRON_DOWN: &str = "icons/chevron-down.svg";
    pub const CHEVRON_RIGHT: &str = "icons/chevron-right.svg";
    pub const CIRCLE: &str = "icons/circle.svg";
    pub const CIRCLE_X: &str = "icons/circle-x.svg";
    pub const CLAPPERBOARD: &str = "icons/clapperboard.svg";
    pub const CLOSE: &str = "icons/close.svg";
    pub const CODE: &str = "icons/code.svg";
    pub const COMPONENT: &str = "icons/component.svg";
    pub const COPY: &str = "icons/copy.svg";
    pub const CORNER_LEFT_UP: &str = "icons/corner-left-up.svg";
    pub const CYLINDER: &str = "icons/cylinder.svg";
    pub const DOWNLOAD: &str = "icons/download.svg";
    pub const ELLIPSIS: &str = "icons/ellipsis.svg";
    pub const ELLIPSIS_VERTICAL: &str = "icons/ellipsis-vertical.svg";
    pub const EXTERNAL_LINK: &str = "icons/external-link.svg";
    pub const EYE: &str = "icons/eye.svg";
    pub const EYE_OFF: &str = "icons/eye-off.svg";
    pub const FILE: &str = "icons/file.svg";
    pub const FILE_CODE: &str = "icons/file-code.svg";
    pub const FILE_PLUS: &str = "icons/file-plus.svg";
    pub const FLAME: &str = "icons/flame.svg";
    pub const FOCUS: &str = "icons/focus.svg";
    pub const FOLDER: &str = "icons/folder.svg";
    pub const FOLDER_OPEN: &str = "icons/folder-open.svg";
    pub const FOLDER_PLUS: &str = "icons/folder-plus.svg";
    pub const GAMEPAD: &str = "icons/gamepad-2.svg";
    pub const GIT_BRANCH: &str = "icons/git-branch.svg";
    pub const GIT_COMMIT: &str = "icons/git-commit-horizontal.svg";
    pub const GLOBE: &str = "icons/globe.svg";
    pub const HAMMER: &str = "icons/hammer.svg";
    pub const IMAGE: &str = "icons/image.svg";
    pub const INFO: &str = "icons/info.svg";
    pub const LAYERS: &str = "icons/layers.svg";
    pub const LAYOUT_GRID: &str = "icons/layout-grid.svg";
    pub const LAYOUT_TEMPLATE: &str = "icons/layout-template.svg";
    pub const LIST_TREE: &str = "icons/list-tree.svg";
    pub const LOCK: &str = "icons/lock.svg";
    pub const MAP: &str = "icons/map.svg";
    pub const MAXIMIZE: &str = "icons/maximize.svg";
    pub const MERCURY_LOGO: &str = "icons/mercury-logo.svg";
    pub const MINUS: &str = "icons/minus.svg";
    pub const MOVE: &str = "icons/move.svg";
    pub const PACKAGE: &str = "icons/package.svg";
    pub const PAUSE: &str = "icons/pause.svg";
    pub const PENCIL: &str = "icons/pencil.svg";
    pub const PLAY: &str = "icons/play.svg";
    pub const PLUS: &str = "icons/plus.svg";
    pub const REDO: &str = "icons/redo.svg";
    pub const REFRESH: &str = "icons/refresh-cw.svg";
    pub const ROTATE: &str = "icons/rotate-cw.svg";
    pub const ROTATE_CCW: &str = "icons/rotate-ccw.svg";
    pub const SAVE: &str = "icons/save.svg";
    pub const SCALE: &str = "icons/scaling.svg";
    pub const SEARCH: &str = "icons/search.svg";
    pub const SLIDERS: &str = "icons/sliders-horizontal.svg";
    pub const SQUARE: &str = "icons/square.svg";
    pub const SPHERE: &str = "icons/circle.svg";
    pub const STOP: &str = "icons/square.svg";
    pub const SUN: &str = "icons/sun.svg";
    pub const TERMINAL: &str = "icons/terminal.svg";
    pub const TRASH: &str = "icons/trash.svg";
    pub const TRIANGLE_ALERT: &str = "icons/triangle-alert.svg";
    pub const UNDO: &str = "icons/undo.svg";
    pub const UPLOAD: &str = "icons/upload.svg";
    pub const VIDEO: &str = "icons/video.svg";
    pub const WORKFLOW: &str = "icons/workflow.svg";
}

/// A monochrome SVG icon tinted with `color`.
pub fn icon(path: &'static str, size: f32, color: Hsla) -> Svg {
    svg()
        .path(path)
        .flex_none()
        .size(px(size))
        .text_color(color)
}

/// High-contrast alabaster Mercury brand mark (`Hg`) with crisp 4px corners.
pub fn mercury_logo_badge(size: f32) -> Div {
    let radius = if size <= 24.0 { RADIUS_SM } else { RADIUS };
    let glyph_size = (size * 0.76).max(12.0);
    div()
        .flex_none()
        .size(px(size))
        .rounded(px(radius))
        .bg(primary())
        .border_1()
        .border_color(primary())
        .flex()
        .items_center()
        .justify_center()
        .child(icon(icons::MERCURY_LOGO, glyph_size, on_primary()))
}

/// `gpui-component` `Icon` backed by one of our embedded Lucide SVGs.
pub fn menu_icon(path: &'static str) -> gpui_component::Icon {
    gpui_component::Icon::empty().path(path)
}

fn tooltip_builder(text: SharedString) -> impl Fn(&mut Window, &mut App) -> AnyView + 'static {
    move |window, cx| Tooltip::new(text.clone()).build(window, cx)
}

// ------------------------------------------------------------ Theme install

/// Installs the unified Mercury design language globally into `gpui-component`
/// and refreshes every open GPUI window.
pub fn apply_editor_theme(cx: &mut App) {
    Theme::change(ThemeMode::Dark, None, cx);
    let theme = Theme::global_mut(cx);
    theme.mode = ThemeMode::Dark;
    theme.radius = px(RADIUS_SM);
    theme.radius_lg = px(RADIUS_MD);
    theme.shadow = false;
    theme.font_family = font_sans();
    theme.mono_font_family = font_mono();
    theme.font_size = px(13.0);
    theme.mono_font_size = px(12.0);

    let c = &mut theme.colors;
    c.background = bg_panel();
    c.foreground = text_primary();
    c.border = border();
    c.input = border();
    c.ring = accent();
    c.accent = bg_elevated();
    c.accent_foreground = text_primary();
    c.muted = bg_input();
    c.muted_foreground = text_muted();
    c.secondary = bg_elevated();
    c.secondary_foreground = text_primary();
    c.secondary_hover = bg_selected();
    c.secondary_active = bg_selected();
    c.primary = primary();
    c.primary_foreground = on_primary();
    c.primary_hover = accent();
    c.primary_active = primary();
    c.danger = err_bg();
    c.danger_hover = stop_hover();
    c.danger_active = err_bg();
    c.danger_foreground = err_fg();
    c.success = primary();
    c.success_foreground = on_primary();
    c.warning = warn_tint();
    c.warning_foreground = rgb(0x372f2b).into();
    c.info = text_secondary();
    c.info_foreground = on_primary();
    c.link = text_primary();
    c.link_hover = accent();
    c.link_active = primary();
    c.popover = bg_chrome();
    c.popover_foreground = text_primary();
    c.group_box = bg_chrome();
    c.group_box_foreground = text_primary();
    c.sidebar = bg_panel();
    c.sidebar_foreground = text_secondary();
    c.sidebar_border = border();
    c.sidebar_accent = bg_selected();
    c.sidebar_accent_foreground = text_primary();
    c.sidebar_primary = primary();
    c.sidebar_primary_foreground = on_primary();
    c.title_bar = bg_chrome();
    c.title_bar_border = border();
    c.window_border = border();
    c.tab_bar = bg_chrome();
    c.tab_bar_segmented = bg_input();
    c.tab = bg_chrome();
    c.tab_foreground = text_muted();
    c.tab_active = bg_panel();
    c.tab_active_foreground = text_primary();
    c.tiles = bg_surface();
    c.list = bg_panel();
    c.list_even = bg_panel();
    c.list_head = bg_chrome();
    c.list_hover = bg_elevated();
    c.list_active = bg_selected();
    c.list_active_border = accent();
    c.table = bg_panel();
    c.table_even = bg_chrome();
    c.table_head = bg_chrome();
    c.table_head_foreground = text_secondary();
    c.table_hover = bg_elevated();
    c.table_active = bg_selected();
    c.table_active_border = accent();
    c.table_row_border = border_subtle();
    c.progress_bar = primary();
    c.slider_bar = primary();
    c.slider_thumb = accent();
    c.switch = border();
    c.switch_thumb = text_primary();
    c.scrollbar = gpui::transparent_black();
    c.scrollbar_thumb = rgba(0xc6c6cb33).into();
    c.scrollbar_thumb_hover = rgba(0xffffff55).into();
    c.selection = rgba(0xffffff29).into();
    c.caret = accent();
    c.drag_border = accent();
    c.drop_target = rgba(0xffffff1a).into();
    c.overlay = overlay();

    cx.refresh_windows();
}

// --------------------------------------------------------------- Primitives

/// Crisp 1px-bordered square icon button (toolbar / panel header actions).
pub fn icon_btn(
    id: impl Into<gpui::ElementId>,
    icon_path: &'static str,
    tooltip: impl Into<SharedString>,
) -> Stateful<Div> {
    div()
        .id(id)
        .flex_none()
        .size(px(CONTROL_H))
        .rounded(px(RADIUS_SM))
        .bg(bg_panel())
        .border_1()
        .border_color(border())
        .flex()
        .items_center()
        .justify_center()
        .group("icon-btn")
        .cursor_pointer()
        .hover(|s| s.bg(bg_elevated()).border_color(border_strong()))
        .active(|s| s.bg(bg_selected()))
        .tooltip(tooltip_builder(tooltip.into()))
        .child(
            svg()
                .path(icon_path)
                .size(px(14.0))
                .text_color(text_secondary())
                .group_hover("icon-btn", |s| s.text_color(text_primary())),
        )
}

/// Square icon toggle button: steps up to elevated graphite with bright border when active.
pub fn icon_toggle(
    id: impl Into<gpui::ElementId>,
    icon_path: &'static str,
    tooltip: impl Into<SharedString>,
    active: bool,
) -> Stateful<Div> {
    let fg = if active {
        text_primary()
    } else {
        text_muted()
    };
    div()
        .id(id)
        .flex_none()
        .size(px(CONTROL_H))
        .rounded(px(RADIUS_SM))
        .bg(if active { bg_elevated() } else { bg_panel() })
        .border_1()
        .border_color(if active { border_strong() } else { border() })
        .flex()
        .items_center()
        .justify_center()
        .cursor_pointer()
        .hover(move |s| {
            if active {
                s.bg(bg_selected()).border_color(accent())
            } else {
                s.bg(bg_elevated()).border_color(border_strong())
            }
        })
        .active(|s| s.bg(bg_selected()))
        .tooltip(tooltip_builder(tooltip.into()))
        .child(svg().path(icon_path).size(px(14.0)).text_color(fg))
}

/// Bordered button with optional leading icon and label.
/// Active state uses the high-contrast alabaster primary fill (`#C6C6CB` / `#2E3034`).
pub fn ghost_btn(
    id: impl Into<gpui::ElementId>,
    icon_path: Option<&'static str>,
    label: impl Into<SharedString>,
    active: bool,
) -> Stateful<Div> {
    let fg = if active {
        on_primary()
    } else {
        text_secondary()
    };
    div()
        .id(id)
        .flex_none()
        .h(px(CONTROL_H))
        .px(px(9.0))
        .gap(px(6.0))
        .rounded(px(RADIUS_SM))
        .border_1()
        .border_color(if active { primary() } else { border() })
        .bg(if active { primary() } else { bg_elevated() })
        .flex()
        .items_center()
        .text_size(px(TEXT_SM))
        .font_weight(FontWeight::MEDIUM)
        .text_color(fg)
        .group("ghost-btn")
        .cursor_pointer()
        .hover(move |s| {
            if active {
                s.bg(accent()).border_color(accent())
            } else {
                s.bg(bg_selected())
                    .border_color(border_strong())
                    .text_color(text_primary())
            }
        })
        .active(move |s| {
            if active {
                s.bg(primary())
            } else {
                s.bg(bg_selected())
            }
        })
        .when_some(icon_path, move |s, p| {
            s.child(
                svg()
                    .path(p)
                    .size(px(13.0))
                    .text_color(fg)
                    .group_hover("ghost-btn", move |s| {
                        s.text_color(if active { on_primary() } else { text_primary() })
                    }),
            )
        })
        .child(label.into())
}

/// High-contrast alabaster primary button (`#C6C6CB` fill, `#2E3034` ink, `#FFFFFF` hover).
pub fn primary_btn(
    id: impl Into<gpui::ElementId>,
    icon_path: Option<&'static str>,
    label: impl Into<SharedString>,
) -> Stateful<Div> {
    div()
        .id(id)
        .flex_none()
        .h(px(28.0))
        .px(px(12.0))
        .gap(px(6.0))
        .rounded(px(RADIUS_SM))
        .flex()
        .items_center()
        .justify_center()
        .bg(primary())
        .border_1()
        .border_color(primary())
        .text_size(px(TEXT_SM + 0.5))
        .font_weight(FontWeight::MEDIUM)
        .text_color(on_primary())
        .cursor_pointer()
        .hover(|s| s.bg(accent()).border_color(accent()))
        .when_some(icon_path, |s, p| {
            s.child(svg().path(p).size(px(13.0)).text_color(on_primary()))
        })
        .child(label.into())
}

/// Main toolbar Play / Stop CTA. Play uses the alabaster primary fill;
/// Stop uses the semantic error container. `busy` dims while building.
pub fn play_btn(
    id: impl Into<gpui::ElementId>,
    label: impl Into<SharedString>,
    is_playing: bool,
    busy: bool,
) -> Stateful<Div> {
    let (bg, border_col, hover_bg, fg) = if is_playing {
        (err_bg(), err_tint(), stop_hover(), err_fg())
    } else {
        (primary(), primary(), accent(), on_primary())
    };
    div()
        .id(id)
        .flex_none()
        .h(px(CONTROL_H))
        .pl(px(10.0))
        .pr(px(12.0))
        .gap(px(6.0))
        .rounded(px(RADIUS_SM))
        .border_1()
        .border_color(border_col)
        .flex()
        .items_center()
        .bg(bg)
        .when(busy, |s| s.opacity(0.65))
        .text_size(px(TEXT_SM + 0.5))
        .font_weight(FontWeight::MEDIUM)
        .text_color(fg)
        .cursor_pointer()
        .hover(move |s| s.bg(hover_bg).border_color(hover_bg))
        .child(
            svg()
                .path(if is_playing { icons::STOP } else { icons::PLAY })
                .size(px(11.5))
                .text_color(fg),
        )
        .child(label.into())
}

/// Recessed container for a group of [`segment`] controls.
pub fn segmented() -> Div {
    div()
        .flex_none()
        .h(px(CONTROL_H + 2.0))
        .p(px(2.0))
        .gap(px(2.0))
        .rounded(px(RADIUS_SM))
        .bg(bg_input())
        .border_1()
        .border_color(border())
        .flex()
        .items_center()
}

/// One option inside a [`segmented`] control. Active segment receives the
/// crisp alabaster focus frame (`#353435` fill + `1px` `#FFFFFF` outline).
pub fn segment(
    id: impl Into<gpui::ElementId>,
    icon_path: Option<&'static str>,
    label: impl Into<SharedString>,
    tooltip: impl Into<SharedString>,
    selected: bool,
) -> Stateful<Div> {
    let label: SharedString = label.into();
    let tooltip: SharedString = tooltip.into();
    let fg = if selected {
        text_primary()
    } else {
        text_muted()
    };
    div()
        .id(id)
        .h_full()
        .min_w(px(CONTROL_H - 2.0))
        .px(px(if label.is_empty() { 0.0 } else { 8.0 }))
        .gap(px(5.0))
        .rounded(px(RADIUS_SM - 1.0))
        .border_1()
        .border_color(if selected {
            accent()
        } else {
            gpui::transparent_black()
        })
        .flex()
        .items_center()
        .justify_center()
        .when(selected, |s| s.bg(bg_selected()))
        .text_size(px(TEXT_SM))
        .font_weight(FontWeight::MEDIUM)
        .text_color(fg)
        .cursor_pointer()
        .hover(move |s| {
            if selected {
                s
            } else {
                s.bg(bg_elevated()).text_color(text_primary())
            }
        })
        .when(!tooltip.is_empty(), |s| s.tooltip(tooltip_builder(tooltip)))
        .when_some(icon_path, move |s, p| {
            s.child(svg().path(p).size(px(13.0)).text_color(fg))
        })
        .when(!label.is_empty(), |s| s.child(label))
}

/// Compact monochromatic pill switch.
pub fn switch(id: impl Into<gpui::ElementId>, on: bool) -> Stateful<Div> {
    div()
        .id(id)
        .flex_none()
        .w(px(30.0))
        .h(px(16.0))
        .p(px(2.0))
        .rounded_full()
        .border_1()
        .border_color(if on { primary() } else { border() })
        .flex()
        .items_center()
        .when(on, |s| s.justify_end())
        .bg(if on { primary() } else { bg_input() })
        .cursor_pointer()
        .hover(move |s| {
            if on {
                s.bg(accent()).border_color(accent())
            } else {
                s.border_color(border_strong())
            }
        })
        .child(
            div()
                .size(px(10.0))
                .rounded_full()
                .bg(if on { on_primary() } else { text_muted() }),
        )
}

/// Small technical mono pill (counts, file types, versions, material slots).
pub fn badge(label: impl Into<SharedString>) -> Div {
    div()
        .flex_none()
        .h(px(20.0))
        .px(px(6.0))
        .rounded(px(RADIUS_SM))
        .flex()
        .items_center()
        .bg(bg_elevated())
        .border_1()
        .border_color(border())
        .font_family(font_mono())
        .text_size(px(TEXT_XS))
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(text_secondary())
        .child(label.into())
}

/// Highlighted monochromatic pill badge.
pub fn accent_badge(label: impl Into<SharedString>) -> Div {
    badge(label)
        .bg(bg_selected())
        .border_color(border_strong())
        .text_color(text_primary())
}

/// Elevated tonal card (`#201F20` fill, `1px` `#45474A` hairline, `8px` corners).
#[allow(dead_code)]
pub fn card() -> Div {
    div()
        .w_full()
        .rounded(px(RADIUS_MD))
        .bg(bg_chrome())
        .border_1()
        .border_color(border())
        .flex()
        .flex_col()
}

/// 1px vertical separator for toolbars.
pub fn vdivider() -> Div {
    div()
        .flex_none()
        .w(px(1.0))
        .h(px(16.0))
        .mx(px(4.0))
        .bg(border())
}

/// Dock tab / panel header title: icon + geometric Jost label.
pub fn panel_title(icon_path: &'static str, label: &'static str) -> Div {
    div()
        .flex()
        .items_center()
        .gap(px(6.0))
        .font_family(font_title())
        .text_size(px(13.0))
        .font_weight(FontWeight::SEMIBOLD)
        .child(icon(icon_path, 13.5, text_muted()))
        .child(label)
}

/// Muted mono meta text for dock header suffixes and file extensions.
pub fn meta_text(text: impl Into<SharedString>) -> Div {
    div()
        .flex_none()
        .font_family(font_mono())
        .text_size(px(TEXT_XS))
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(text_muted())
        .child(text.into())
}

/// Slim in-panel toolbar row with crisp hairline bottom border.
pub fn panel_toolbar() -> Div {
    div()
        .w_full()
        .flex_none()
        .h(px(36.0))
        .px(px(8.0))
        .gap(px(6.0))
        .flex()
        .items_center()
        .bg(bg_panel())
        .border_b_1()
        .border_color(border())
}

/// Centered empty-state message with an icon.
pub fn empty_state(icon_path: &'static str, title: &'static str, hint: &'static str) -> Div {
    div()
        .size_full()
        .flex()
        .flex_col()
        .items_center()
        .justify_center()
        .gap(px(8.0))
        .p(px(24.0))
        .child(
            div()
                .size(px(38.0))
                .rounded(px(RADIUS_MD))
                .bg(bg_chrome())
                .border_1()
                .border_color(border())
                .flex()
                .items_center()
                .justify_center()
                .child(icon(icon_path, 18.0, text_muted())),
        )
        .child(
            div()
                .font_family(font_title())
                .text_size(px(14.0))
                .font_weight(FontWeight::SEMIBOLD)
                .text_color(text_primary())
                .child(title),
        )
        .child(
            div()
                .text_size(px(TEXT_SM))
                .text_color(text_muted())
                .text_center()
                .child(hint),
        )
}

pub fn unpack_rgba(packed: u32) -> Hsla {
    let r = packed & 0xff;
    let g = (packed >> 8) & 0xff;
    let b = (packed >> 16) & 0xff;
    let a = (packed >> 24) & 0xff;
    rgba((r << 24) | (g << 16) | (b << 8) | a).into()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn unpack_rgba_preserves_channels() {
        let packed = 0xFF_00_80_FFu32; // R=255, G=128, B=0, A=255
        let hsla = unpack_rgba(packed);
        assert!(hsla.a > 0.99);
        assert!(hsla.l > 0.45 && hsla.l < 0.55);
    }

    #[test]
    fn tonal_layers_step_monotonically() {
        let l = |c: Hsla| c.l;
        assert!(l(bg_canvas()) < l(bg_surface()));
        assert!(l(bg_surface()) < l(bg_panel()));
        assert!(l(bg_panel()) < l(bg_chrome()));
        assert!(l(bg_chrome()) < l(bg_elevated()));
        assert!(l(bg_elevated()) < l(bg_selected()));
        assert!(l(bg_selected()) < l(text_primary()));
    }
}
