// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Mercury GPUI design system: a calm, low-contrast dark palette in the spirit
//! of Zed, plus the small set of reusable primitives (icon buttons, segmented
//! controls, switches, badges, field rows) every panel is built from.
//!
//! Guidelines:
//! * Surfaces are layered by luminance, not by borders. Borders are hairlines
//!   used only where two surfaces of the same tone meet.
//! * Interactive states are translucent overlays (`bg_hover`, `bg_active`,
//!   `bg_selected`) so they read correctly on any surface.
//! * Toolbar actions are ghost icon buttons; colour is reserved for state
//!   (accent = selection/focus, green = play, red = stop/error).

use gpui::{
    AnyView, App, Div, FontWeight, Hsla, InteractiveElement, ParentElement, SharedString, Stateful,
    StatefulInteractiveElement, Styled, Svg, Window, div, prelude::FluentBuilder as _, px, rgb,
    rgba, svg,
};
use gpui_component::theme::{Theme, ThemeMode};
use gpui_component::tooltip::Tooltip;
use std::sync::atomic::{AtomicU8, Ordering};

// ------------------------------------------------------------------- Themes

#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum ThemePreset {
    #[default]
    MercuryDark = 0,
    MercuryLight = 1,
    Dracula = 2,
    CatppuccinMocha = 3,
    Nord = 4,
    TokyoNight = 5,
    GruvboxDark = 6,
    SolarizedLight = 7,
}

#[derive(Clone, Copy, Debug)]
pub struct ThemePalette {
    pub is_dark: bool,
    pub bg_canvas: u32,
    pub bg_input: u32,
    pub bg_chrome: u32,
    pub bg_panel: u32,
    pub bg_elevated: u32,
    pub bg_hover: u32,
    pub bg_active: u32,
    pub bg_selected: u32,
    pub border_subtle: u32,
    pub border: u32,
    pub border_strong: u32,
    pub switch_off_hover: u32,
    pub text_primary: u32,
    pub text_secondary: u32,
    pub text_muted: u32,
    pub text_disabled: u32,
    pub accent: u32,
    pub accent_hover: u32,
    pub accent_bg: u32,
    pub accent_text: u32,
    pub accent_fg: u32,
    pub play: u32,
    pub play_hover: u32,
    pub stop: u32,
    pub stop_hover: u32,
    pub success: u32,
    pub warn_tint: u32,
    pub err_tint: u32,
    pub info_tint: u32,
    pub scrollbar_thumb: u32,
    pub scrollbar_thumb_hover: u32,
    pub drop_target: u32,
    pub overlay: u32,
}

static ACTIVE_THEME: AtomicU8 = AtomicU8::new(ThemePreset::MercuryDark as u8);

impl ThemePreset {
    pub const ALL: &'static [ThemePreset] = &[
        ThemePreset::MercuryDark,
        ThemePreset::MercuryLight,
        ThemePreset::Dracula,
        ThemePreset::CatppuccinMocha,
        ThemePreset::Nord,
        ThemePreset::TokyoNight,
        ThemePreset::GruvboxDark,
        ThemePreset::SolarizedLight,
    ];

    pub const fn id(self) -> &'static str {
        match self {
            ThemePreset::MercuryDark => "dark",
            ThemePreset::MercuryLight => "light",
            ThemePreset::Dracula => "dracula",
            ThemePreset::CatppuccinMocha => "catppuccin_mocha",
            ThemePreset::Nord => "nord",
            ThemePreset::TokyoNight => "tokyo_night",
            ThemePreset::GruvboxDark => "gruvbox_dark",
            ThemePreset::SolarizedLight => "solarized_light",
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            ThemePreset::MercuryDark => "Mercury Dark",
            ThemePreset::MercuryLight => "Mercury Light",
            ThemePreset::Dracula => "Dracula",
            ThemePreset::CatppuccinMocha => "Catppuccin Mocha",
            ThemePreset::Nord => "Nord",
            ThemePreset::TokyoNight => "Tokyo Night",
            ThemePreset::GruvboxDark => "Gruvbox Dark",
            ThemePreset::SolarizedLight => "Solarized Light",
        }
    }

    pub const fn description(self) -> &'static str {
        match self {
            ThemePreset::MercuryDark => "Calm slate dark",
            ThemePreset::MercuryLight => "Clean daylight",
            ThemePreset::Dracula => "Purple & cyan dark",
            ThemePreset::CatppuccinMocha => "Warm pastel dark",
            ThemePreset::Nord => "Arctic frost blue",
            ThemePreset::TokyoNight => "Midnight indigo",
            ThemePreset::GruvboxDark => "Warm retro earth",
            ThemePreset::SolarizedLight => "Warm parchment light",
        }
    }

    pub fn from_id(id: &str) -> Self {
        match id.trim().to_ascii_lowercase().as_str() {
            "light" | "mercury_light" => ThemePreset::MercuryLight,
            "dracula" => ThemePreset::Dracula,
            "catppuccin" | "catppuccin_mocha" | "mocha" => ThemePreset::CatppuccinMocha,
            "nord" => ThemePreset::Nord,
            "tokyo_night" | "tokyonight" => ThemePreset::TokyoNight,
            "gruvbox" | "gruvbox_dark" => ThemePreset::GruvboxDark,
            "solarized_light" | "solarized" => ThemePreset::SolarizedLight,
            _ => ThemePreset::MercuryDark,
        }
    }

    const fn from_u8(v: u8) -> Self {
        match v {
            1 => ThemePreset::MercuryLight,
            2 => ThemePreset::Dracula,
            3 => ThemePreset::CatppuccinMocha,
            4 => ThemePreset::Nord,
            5 => ThemePreset::TokyoNight,
            6 => ThemePreset::GruvboxDark,
            7 => ThemePreset::SolarizedLight,
            _ => ThemePreset::MercuryDark,
        }
    }

    pub const fn palette(self) -> &'static ThemePalette {
        &PALETTES[self as usize]
    }
}

const PALETTES: [ThemePalette; 8] = [
    // 0: Mercury Dark (default)
    ThemePalette {
        is_dark: true,
        bg_canvas: 0x131518,
        bg_input: 0x16181c,
        bg_chrome: 0x1a1c20,
        bg_panel: 0x1f2125,
        bg_elevated: 0x2a2d33,
        bg_hover: 0xffffff0d,
        bg_active: 0xffffff17,
        bg_selected: 0x4d8ff52e,
        border_subtle: 0x25282d,
        border: 0x2d3036,
        border_strong: 0x3d414a,
        switch_off_hover: 0x4a4f59,
        text_primary: 0xe4e6ea,
        text_secondary: 0xa5abb5,
        text_muted: 0x6e7581,
        text_disabled: 0x4b5059,
        accent: 0x4d8ff5,
        accent_hover: 0x67a1f7,
        accent_bg: 0x4d8ff526,
        accent_text: 0x9cc3fb,
        accent_fg: 0xffffff,
        play: 0x34a86a,
        play_hover: 0x3dbb78,
        stop: 0xd5534f,
        stop_hover: 0xe0625e,
        success: 0x4cc38a,
        warn_tint: 0xe2b05a,
        err_tint: 0xef6b67,
        info_tint: 0x6fa6f6,
        scrollbar_thumb: 0xffffff1f,
        scrollbar_thumb_hover: 0xffffff33,
        drop_target: 0x4d8ff51f,
        overlay: 0x00000066,
    },
    // 1: Mercury Light
    ThemePalette {
        is_dark: false,
        bg_canvas: 0xe2e5ec,
        bg_input: 0xffffff,
        bg_chrome: 0xebedf2,
        bg_panel: 0xf7f8fa,
        bg_elevated: 0xffffff,
        bg_hover: 0x0000000d,
        bg_active: 0x00000017,
        bg_selected: 0x2563eb22,
        border_subtle: 0xdce0e8,
        border: 0xcbd1dc,
        border_strong: 0xadb5c4,
        switch_off_hover: 0x97a1b3,
        text_primary: 0x181c24,
        text_secondary: 0x4b5565,
        text_muted: 0x6e7787,
        text_disabled: 0x9aa3b2,
        accent: 0x2563eb,
        accent_hover: 0x1d4ed8,
        accent_bg: 0x2563eb1c,
        accent_text: 0x1d4ed8,
        accent_fg: 0xffffff,
        play: 0x16a34a,
        play_hover: 0x15803d,
        stop: 0xdc2626,
        stop_hover: 0xb91c1c,
        success: 0x15803d,
        warn_tint: 0xb45309,
        err_tint: 0xdc2626,
        info_tint: 0x2563eb,
        scrollbar_thumb: 0x00000024,
        scrollbar_thumb_hover: 0x0000003d,
        drop_target: 0x2563eb22,
        overlay: 0x00000038,
    },
    // 2: Dracula
    ThemePalette {
        is_dark: true,
        bg_canvas: 0x191a21,
        bg_input: 0x1e2029,
        bg_chrome: 0x21222c,
        bg_panel: 0x282a36,
        bg_elevated: 0x343746,
        bg_hover: 0xffffff0f,
        bg_active: 0xffffff1a,
        bg_selected: 0xbd93f933,
        border_subtle: 0x313444,
        border: 0x44475a,
        border_strong: 0x565a72,
        switch_off_hover: 0x6272a4,
        text_primary: 0xf8f8f2,
        text_secondary: 0xc5c8d8,
        text_muted: 0x8390b8,
        text_disabled: 0x6272a4,
        accent: 0x9568e8,
        accent_hover: 0xa880f2,
        accent_bg: 0xbd93f92b,
        accent_text: 0xcba6fc,
        accent_fg: 0xffffff,
        play: 0x2fa85b,
        play_hover: 0x38be69,
        stop: 0xe04848,
        stop_hover: 0xf05656,
        success: 0x50fa7b,
        warn_tint: 0xffb86c,
        err_tint: 0xff5555,
        info_tint: 0x8be9fd,
        scrollbar_thumb: 0xf8f8f222,
        scrollbar_thumb_hover: 0xf8f8f238,
        drop_target: 0xbd93f924,
        overlay: 0x00000066,
    },
    // 3: Catppuccin Mocha
    ThemePalette {
        is_dark: true,
        bg_canvas: 0x11111b,
        bg_input: 0x141420,
        bg_chrome: 0x181825,
        bg_panel: 0x1e1e2e,
        bg_elevated: 0x313244,
        bg_hover: 0xcdd6f40f,
        bg_active: 0xcdd6f41a,
        bg_selected: 0x89b4fa30,
        border_subtle: 0x28293a,
        border: 0x313244,
        border_strong: 0x45475a,
        switch_off_hover: 0x585b70,
        text_primary: 0xcdd6f4,
        text_secondary: 0xa6adc8,
        text_muted: 0x7f849c,
        text_disabled: 0x585b70,
        accent: 0x89b4fa,
        accent_hover: 0xa1c4fc,
        accent_bg: 0x89b4fa26,
        accent_text: 0xb4befe,
        accent_fg: 0x11111b,
        play: 0x40a02b,
        play_hover: 0x4cb536,
        stop: 0xd24b69,
        stop_hover: 0xe35b79,
        success: 0xa6e3a1,
        warn_tint: 0xf9e2af,
        err_tint: 0xf38ba8,
        info_tint: 0x89dceb,
        scrollbar_thumb: 0xcdd6f420,
        scrollbar_thumb_hover: 0xcdd6f436,
        drop_target: 0x89b4fa24,
        overlay: 0x00000066,
    },
    // 4: Nord
    ThemePalette {
        is_dark: true,
        bg_canvas: 0x20252e,
        bg_input: 0x242933,
        bg_chrome: 0x292e39,
        bg_panel: 0x2e3440,
        bg_elevated: 0x3b4252,
        bg_hover: 0xeceff40d,
        bg_active: 0xeceff417,
        bg_selected: 0x88c0d02b,
        border_subtle: 0x363d4c,
        border: 0x434c5e,
        border_strong: 0x4c566a,
        switch_off_hover: 0x5c677d,
        text_primary: 0xeceff4,
        text_secondary: 0xd8dee9,
        text_muted: 0x8a96ad,
        text_disabled: 0x616e88,
        accent: 0x5e81ac,
        accent_hover: 0x6f93be,
        accent_bg: 0x88c0d024,
        accent_text: 0x88c0d0,
        accent_fg: 0xffffff,
        play: 0x6b9e6e,
        play_hover: 0x7bb07e,
        stop: 0xbf616a,
        stop_hover: 0xcf727b,
        success: 0xa3be8c,
        warn_tint: 0xebcb8b,
        err_tint: 0xbf616a,
        info_tint: 0x88c0d0,
        scrollbar_thumb: 0xeceff420,
        scrollbar_thumb_hover: 0xeceff436,
        drop_target: 0x88c0d022,
        overlay: 0x00000066,
    },
    // 5: Tokyo Night
    ThemePalette {
        is_dark: true,
        bg_canvas: 0x11121a,
        bg_input: 0x13141d,
        bg_chrome: 0x16161e,
        bg_panel: 0x1a1b26,
        bg_elevated: 0x24283b,
        bg_hover: 0xc0caf50d,
        bg_active: 0xc0caf517,
        bg_selected: 0x7aa2f72e,
        border_subtle: 0x222638,
        border: 0x292e42,
        border_strong: 0x3b4261,
        switch_off_hover: 0x4e567a,
        text_primary: 0xc0caf5,
        text_secondary: 0xa9b1d6,
        text_muted: 0x737aa2,
        text_disabled: 0x565f89,
        accent: 0x5a82e0,
        accent_hover: 0x7aa2f7,
        accent_bg: 0x7aa2f726,
        accent_text: 0x7aa2f7,
        accent_fg: 0xffffff,
        play: 0x41a66b,
        play_hover: 0x4eb87a,
        stop: 0xdb4b64,
        stop_hover: 0xeb5b74,
        success: 0x9ece6a,
        warn_tint: 0xe0af68,
        err_tint: 0xf7768e,
        info_tint: 0x7dcfff,
        scrollbar_thumb: 0xc0caf520,
        scrollbar_thumb_hover: 0xc0caf536,
        drop_target: 0x7aa2f722,
        overlay: 0x00000066,
    },
    // 6: Gruvbox Dark
    ThemePalette {
        is_dark: true,
        bg_canvas: 0x181a1b,
        bg_input: 0x1d2021,
        bg_chrome: 0x222222,
        bg_panel: 0x282828,
        bg_elevated: 0x3c3836,
        bg_hover: 0xebdbb20f,
        bg_active: 0xebdbb21a,
        bg_selected: 0xd7992130,
        border_subtle: 0x32302f,
        border: 0x3c3836,
        border_strong: 0x504945,
        switch_off_hover: 0x665c54,
        text_primary: 0xebdbb2,
        text_secondary: 0xd5c4a1,
        text_muted: 0xa89984,
        text_disabled: 0x665c54,
        accent: 0xd79921,
        accent_hover: 0xe5a82e,
        accent_bg: 0xd7992129,
        accent_text: 0xfabd2f,
        accent_fg: 0x1d2021,
        play: 0x798f1e,
        play_hover: 0x8ea625,
        stop: 0xcc241d,
        stop_hover: 0xde352e,
        success: 0xb8bb26,
        warn_tint: 0xfabd2f,
        err_tint: 0xfb4934,
        info_tint: 0x83a598,
        scrollbar_thumb: 0xebdbb222,
        scrollbar_thumb_hover: 0xebdbb238,
        drop_target: 0xd7992124,
        overlay: 0x00000066,
    },
    // 7: Solarized Light
    ThemePalette {
        is_dark: false,
        bg_canvas: 0xe4ddc8,
        bg_input: 0xfdf6e3,
        bg_chrome: 0xeee8d5,
        bg_panel: 0xfdf6e3,
        bg_elevated: 0xf5efdc,
        bg_hover: 0x0736420d,
        bg_active: 0x07364217,
        bg_selected: 0x268bd226,
        border_subtle: 0xe2dbc7,
        border: 0xd3cbb4,
        border_strong: 0x93a1a1,
        switch_off_hover: 0x839496,
        text_primary: 0x073642,
        text_secondary: 0x586e75,
        text_muted: 0x657b83,
        text_disabled: 0x93a1a1,
        accent: 0x268bd2,
        accent_hover: 0x1f76b4,
        accent_bg: 0x268bd21f,
        accent_text: 0x1b6ea8,
        accent_fg: 0xffffff,
        play: 0x6c8200,
        play_hover: 0x7d9600,
        stop: 0xdc322f,
        stop_hover: 0xc42825,
        success: 0x6c8200,
        warn_tint: 0xb58900,
        err_tint: 0xdc322f,
        info_tint: 0x268bd2,
        scrollbar_thumb: 0x07364224,
        scrollbar_thumb_hover: 0x0736423d,
        drop_target: 0x268bd222,
        overlay: 0x00000038,
    },
];

pub fn current_theme() -> ThemePreset {
    ThemePreset::from_u8(ACTIVE_THEME.load(Ordering::Relaxed))
}

#[inline]
fn pal() -> &'static ThemePalette {
    current_theme().palette()
}

// ------------------------------------------------------------------ Palette

/// Viewport / camera preview backdrop.
pub fn bg_canvas() -> Hsla {
    rgb(pal().bg_canvas).into()
}
/// Recessed fields: inputs, scrub fields, console body.
pub fn bg_input() -> Hsla {
    rgb(pal().bg_input).into()
}
/// Window chrome: title bar, dock tab strip, status bar.
pub fn bg_chrome() -> Hsla {
    rgb(pal().bg_chrome).into()
}
/// Panel bodies (Hierarchy, Inspector, Project, Console).
pub fn bg_panel() -> Hsla {
    rgb(pal().bg_panel).into()
}
/// Raised surfaces: popovers, segmented thumbs, launcher tiles.
pub fn bg_elevated() -> Hsla {
    rgb(pal().bg_elevated).into()
}
/// Translucent hover overlay.
pub fn bg_hover() -> Hsla {
    rgba(pal().bg_hover).into()
}
/// Translucent pressed / toggled overlay.
pub fn bg_active() -> Hsla {
    rgba(pal().bg_active).into()
}
/// Selected row (accent tint).
pub fn bg_selected() -> Hsla {
    rgba(pal().bg_selected).into()
}

pub fn border_subtle() -> Hsla {
    rgb(pal().border_subtle).into()
}
pub fn border() -> Hsla {
    rgb(pal().border).into()
}
pub fn border_strong() -> Hsla {
    rgb(pal().border_strong).into()
}

pub fn text_primary() -> Hsla {
    rgb(pal().text_primary).into()
}
pub fn text_secondary() -> Hsla {
    rgb(pal().text_secondary).into()
}
pub fn text_muted() -> Hsla {
    rgb(pal().text_muted).into()
}
pub fn text_disabled() -> Hsla {
    rgb(pal().text_disabled).into()
}

pub fn accent() -> Hsla {
    rgb(pal().accent).into()
}
pub fn accent_hover() -> Hsla {
    rgb(pal().accent_hover).into()
}
/// Soft accent fill for toggled controls.
pub fn accent_bg() -> Hsla {
    rgba(pal().accent_bg).into()
}
/// Foreground used on top of `accent_bg`.
pub fn accent_text() -> Hsla {
    rgb(pal().accent_text).into()
}
/// High-contrast foreground used on solid `accent()` buttons.
pub fn accent_fg() -> Hsla {
    rgb(pal().accent_fg).into()
}

pub fn play() -> Hsla {
    rgb(pal().play).into()
}
pub fn play_hover() -> Hsla {
    rgb(pal().play_hover).into()
}
pub fn stop() -> Hsla {
    rgb(pal().stop).into()
}
pub fn stop_hover() -> Hsla {
    rgb(pal().stop_hover).into()
}
pub fn success() -> Hsla {
    rgb(pal().success).into()
}
pub fn warn_tint() -> Hsla {
    rgb(pal().warn_tint).into()
}
pub fn err_tint() -> Hsla {
    rgb(pal().err_tint).into()
}
pub fn info_tint() -> Hsla {
    rgb(pal().info_tint).into()
}
pub fn overlay() -> Hsla {
    rgba(pal().overlay).into()
}

// Gizmo axis colours (shared with the wx editor / SceneView overlays).
pub fn axis_x() -> Hsla {
    rgb(0xe8604f).into()
}
pub fn axis_y() -> Hsla {
    rgb(0x74c157).into()
}
pub fn axis_z() -> Hsla {
    rgb(0x5596ec).into()
}

pub fn font_sans() -> SharedString {
    if cfg!(target_os = "macos") {
        ".SystemUIFont".into()
    } else {
        "Inter".into()
    }
}

pub fn font_mono() -> SharedString {
    if cfg!(target_os = "macos") {
        "Menlo".into()
    } else {
        "JetBrains Mono".into()
    }
}

// Metrics
pub const RADIUS_SM: f32 = 4.0;
pub const RADIUS: f32 = 6.0;
pub const RADIUS_LG: f32 = 10.0;
pub const CONTROL_H: f32 = 24.0;
pub const TEXT_XS: f32 = 10.5;
pub const TEXT_SM: f32 = 11.5;
pub const TEXT_MD: f32 = 12.5;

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

/// Square dark brand mark featuring Mercury's serif chemical symbol ("Hg").
pub fn mercury_logo_badge(size: f32) -> Div {
    let radius = (size * 0.22).clamp(4.0, 9.0);
    let glyph_size = (size * 0.78).max(13.0);
    div()
        .flex_none()
        .size(px(size))
        .rounded(px(radius))
        .bg(rgb(0x101113))
        .border_1()
        .border_color(border_strong())
        .flex()
        .items_center()
        .justify_center()
        .child(icon(icons::MERCURY_LOGO, glyph_size, rgb(0xffffff).into()))
}

/// `gpui-component` `Icon` backed by one of our embedded Lucide SVGs.
pub fn menu_icon(path: &'static str) -> gpui_component::Icon {
    gpui_component::Icon::empty().path(path)
}

fn tooltip_builder(text: SharedString) -> impl Fn(&mut Window, &mut App) -> AnyView + 'static {
    move |window, cx| Tooltip::new(text.clone()).build(window, cx)
}

// ------------------------------------------------------------ Theme install

/// Applies the currently selected Mercury palette globally to `gpui-component`
/// and refreshes every open GPUI window.
pub fn apply_editor_theme(cx: &mut App) {
    apply_theme(current_theme(), cx);
}

/// Switches the active editor theme preset, updates `gpui-component`'s global
/// theme colors, and immediately repaints all open windows.
pub fn apply_theme(preset: ThemePreset, cx: &mut App) {
    ACTIVE_THEME.store(preset as u8, Ordering::Relaxed);
    let p = preset.palette();
    let mode = if p.is_dark {
        ThemeMode::Dark
    } else {
        ThemeMode::Light
    };

    Theme::change(mode, None, cx);
    let theme = Theme::global_mut(cx);
    theme.mode = mode;
    theme.radius = px(RADIUS);
    theme.radius_lg = px(RADIUS_LG);
    theme.shadow = true;
    theme.font_family = font_sans();
    theme.mono_font_family = font_mono();
    theme.font_size = px(13.0);
    theme.mono_font_size = px(12.0);

    let c = &mut theme.colors;
    c.background = bg_panel();
    c.foreground = text_primary();
    c.border = border_subtle();
    c.input = border();
    c.ring = accent();
    c.accent = bg_hover();
    c.accent_foreground = text_primary();
    c.muted = bg_input();
    c.muted_foreground = text_muted();
    c.secondary = bg_elevated();
    c.secondary_foreground = text_secondary();
    c.secondary_hover = bg_hover();
    c.secondary_active = bg_active();
    c.primary = accent();
    c.primary_foreground = accent_fg();
    c.primary_hover = accent_hover();
    c.primary_active = accent();
    c.danger = stop();
    c.danger_hover = stop_hover();
    c.danger_active = stop();
    c.danger_foreground = rgb(0xffffff).into();
    c.success = success();
    c.warning = warn_tint();
    c.info = info_tint();
    c.link = accent_text();
    c.link_hover = accent_hover();
    c.link_active = accent();
    c.popover = bg_elevated();
    c.popover_foreground = text_primary();
    c.group_box = bg_chrome();
    c.group_box_foreground = text_primary();
    c.sidebar = bg_chrome();
    c.sidebar_foreground = text_secondary();
    c.sidebar_border = border_subtle();
    c.sidebar_accent = bg_selected();
    c.sidebar_accent_foreground = text_primary();
    c.sidebar_primary = accent();
    c.sidebar_primary_foreground = accent_fg();
    c.title_bar = bg_chrome();
    c.title_bar_border = border_subtle();
    c.window_border = border();
    c.tab_bar = bg_chrome();
    c.tab_bar_segmented = bg_input();
    c.tab = bg_chrome();
    c.tab_foreground = text_muted();
    c.tab_active = bg_panel();
    c.tab_active_foreground = text_primary();
    c.tiles = bg_canvas();
    c.list = bg_panel();
    c.list_even = bg_panel();
    c.list_head = bg_chrome();
    c.list_hover = bg_hover();
    c.list_active = bg_selected();
    c.list_active_border = accent();
    c.table = bg_panel();
    c.table_even = bg_chrome();
    c.table_head = bg_chrome();
    c.table_head_foreground = text_secondary();
    c.table_hover = bg_hover();
    c.table_active = bg_selected();
    c.table_active_border = accent();
    c.table_row_border = border_subtle();
    c.progress_bar = accent();
    c.slider_bar = accent();
    c.slider_thumb = text_primary();
    c.switch = border_strong();
    c.switch_thumb = rgb(0xffffff).into();
    c.scrollbar = gpui::transparent_black();
    c.scrollbar_thumb = rgba(p.scrollbar_thumb).into();
    c.scrollbar_thumb_hover = rgba(p.scrollbar_thumb_hover).into();
    c.selection = bg_selected();
    c.caret = accent();
    c.drag_border = accent();
    c.drop_target = rgba(p.drop_target).into();
    c.window_border = border();
    c.overlay = rgba(p.overlay).into();

    cx.refresh_windows();
}

// --------------------------------------------------------------- Primitives

/// Square ghost icon button (toolbar / panel header actions).
pub fn icon_btn(
    id: impl Into<gpui::ElementId>,
    icon_path: &'static str,
    tooltip: impl Into<SharedString>,
) -> Stateful<Div> {
    div()
        .id(id)
        .flex_none()
        .size(px(CONTROL_H))
        .rounded(px(RADIUS_SM + 1.0))
        .flex()
        .items_center()
        .justify_center()
        .group("icon-btn")
        .cursor_pointer()
        .hover(|s| s.bg(bg_hover()))
        .active(|s| s.bg(bg_active()))
        .tooltip(tooltip_builder(tooltip.into()))
        .child(
            svg()
                .path(icon_path)
                .size(px(14.0))
                .text_color(text_secondary())
                .group_hover("icon-btn", |s| s.text_color(text_primary())),
        )
}

/// Icon button that tints when `active`.
pub fn icon_toggle(
    id: impl Into<gpui::ElementId>,
    icon_path: &'static str,
    tooltip: impl Into<SharedString>,
    active: bool,
) -> Stateful<Div> {
    let fg = if active {
        accent_text()
    } else {
        text_secondary()
    };
    div()
        .id(id)
        .flex_none()
        .size(px(CONTROL_H))
        .rounded(px(RADIUS_SM + 1.0))
        .flex()
        .items_center()
        .justify_center()
        .when(active, |s| s.bg(accent_bg()))
        .cursor_pointer()
        .hover(move |s| if active { s } else { s.bg(bg_hover()) })
        .active(|s| s.bg(bg_active()))
        .tooltip(tooltip_builder(tooltip.into()))
        .child(svg().path(icon_path).size(px(14.0)).text_color(fg))
}

/// Ghost button with optional leading icon and a label.
pub fn ghost_btn(
    id: impl Into<gpui::ElementId>,
    icon_path: Option<&'static str>,
    label: impl Into<SharedString>,
    active: bool,
) -> Stateful<Div> {
    let fg = if active {
        accent_text()
    } else {
        text_secondary()
    };
    div()
        .id(id)
        .flex_none()
        .h(px(CONTROL_H))
        .px(px(8.0))
        .gap(px(6.0))
        .rounded(px(RADIUS_SM + 1.0))
        .flex()
        .items_center()
        .when(active, |s| s.bg(accent_bg()))
        .text_size(px(TEXT_SM))
        .font_weight(FontWeight::MEDIUM)
        .text_color(fg)
        .group("ghost-btn")
        .cursor_pointer()
        .hover(move |s| {
            if active {
                s
            } else {
                s.bg(bg_hover()).text_color(text_primary())
            }
        })
        .active(|s| s.bg(bg_active()))
        .when_some(icon_path, move |s, p| {
            s.child(
                svg()
                    .path(p)
                    .size(px(13.0))
                    .text_color(fg)
                    .group_hover("ghost-btn", move |s| {
                        s.text_color(if active { fg } else { text_primary() })
                    }),
            )
        })
        .child(label.into())
}

/// Filled accent button (Open / Launch).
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
        .rounded(px(RADIUS))
        .flex()
        .items_center()
        .justify_center()
        .bg(accent())
        .text_size(px(TEXT_SM + 0.5))
        .font_weight(FontWeight::MEDIUM)
        .text_color(accent_fg())
        .cursor_pointer()
        .hover(|s| s.bg(accent_hover()))
        .when_some(icon_path, |s, p| {
            s.child(svg().path(p).size(px(13.0)).text_color(accent_fg()))
        })
        .child(label.into())
}

/// Main toolbar Play / Stop pill. `busy` dims it while building.
pub fn play_btn(
    id: impl Into<gpui::ElementId>,
    label: impl Into<SharedString>,
    is_playing: bool,
    busy: bool,
) -> Stateful<Div> {
    let (bg, hover) = if is_playing {
        (stop(), stop_hover())
    } else {
        (play(), play_hover())
    };
    div()
        .id(id)
        .flex_none()
        .h(px(CONTROL_H))
        .pl(px(9.0))
        .pr(px(11.0))
        .gap(px(6.0))
        .rounded(px(RADIUS))
        .flex()
        .items_center()
        .bg(bg)
        .when(busy, |s| s.opacity(0.7))
        .text_size(px(TEXT_SM))
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(rgb(0xffffff))
        .cursor_pointer()
        .hover(move |s| s.bg(hover))
        .child(
            svg()
                .path(if is_playing { icons::STOP } else { icons::PLAY })
                .size(px(11.0))
                .text_color(rgb(0xffffff)),
        )
        .child(label.into())
}

/// Container for a group of [`segment`]s.
pub fn segmented() -> Div {
    div()
        .flex_none()
        .h(px(CONTROL_H + 2.0))
        .p(px(2.0))
        .gap(px(2.0))
        .rounded(px(RADIUS + 1.0))
        .bg(bg_input())
        .border_1()
        .border_color(border_subtle())
        .flex()
        .items_center()
}

/// One option inside a [`segmented`] control. Pass `label = ""` for icon-only.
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
        .rounded(px(RADIUS_SM + 1.0))
        .flex()
        .items_center()
        .justify_center()
        .when(selected, |s| s.bg(bg_elevated()).shadow_sm())
        .text_size(px(TEXT_SM))
        .font_weight(FontWeight::MEDIUM)
        .text_color(fg)
        .cursor_pointer()
        .hover(move |s| {
            if selected {
                s
            } else {
                s.text_color(text_secondary())
            }
        })
        .when(!tooltip.is_empty(), |s| s.tooltip(tooltip_builder(tooltip)))
        .when_some(icon_path, move |s, p| {
            s.child(svg().path(p).size(px(13.0)).text_color(fg))
        })
        .when(!label.is_empty(), |s| s.child(label))
}

/// Compact iOS-style switch.
pub fn switch(id: impl Into<gpui::ElementId>, on: bool) -> Stateful<Div> {
    div()
        .id(id)
        .flex_none()
        .w(px(28.0))
        .h(px(16.0))
        .p(px(2.0))
        .rounded_full()
        .flex()
        .items_center()
        .when(on, |s| s.justify_end())
        .bg(if on { accent() } else { border_strong() })
        .cursor_pointer()
        .hover(move |s| {
            s.bg(if on {
                accent_hover()
            } else {
                rgb(pal().switch_off_hover).into()
            })
        })
        .child(
            div()
                .size(px(12.0))
                .rounded_full()
                .bg(rgb(0xffffff))
                .shadow_sm(),
        )
}

/// Small pill label (counts, file types, versions).
pub fn badge(label: impl Into<SharedString>) -> Div {
    div()
        .flex_none()
        .h(px(18.0))
        .px(px(6.0))
        .rounded(px(RADIUS_SM))
        .flex()
        .items_center()
        .bg(bg_hover())
        .font_family(font_mono())
        .text_size(px(TEXT_XS))
        .text_color(text_muted())
        .child(label.into())
}

/// Accent-tinted pill.
pub fn accent_badge(label: impl Into<SharedString>) -> Div {
    badge(label).bg(accent_bg()).text_color(accent_text())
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

/// Dock tab / panel header title: icon + label.
pub fn panel_title(icon_path: &'static str, label: &'static str) -> Div {
    div()
        .flex()
        .items_center()
        .gap(px(6.0))
        .font_family(font_sans())
        .text_size(px(TEXT_SM + 0.5))
        .font_weight(FontWeight::MEDIUM)
        .child(icon(icon_path, 13.0, text_muted()))
        .child(label)
}

/// Muted mono meta text for dock header suffixes.
pub fn meta_text(text: impl Into<SharedString>) -> Div {
    div()
        .flex_none()
        .font_family(font_mono())
        .text_size(px(TEXT_XS))
        .text_color(text_muted())
        .child(text.into())
}

/// Slim in-panel toolbar row (no fill, hairline bottom border).
pub fn panel_toolbar() -> Div {
    div()
        .w_full()
        .flex_none()
        .h(px(34.0))
        .px(px(8.0))
        .gap(px(4.0))
        .flex()
        .items_center()
        .border_b_1()
        .border_color(border_subtle())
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
                .size(px(36.0))
                .rounded(px(RADIUS_LG))
                .bg(bg_hover())
                .flex()
                .items_center()
                .justify_center()
                .child(icon(icon_path, 18.0, text_muted())),
        )
        .child(
            div()
                .text_size(px(TEXT_MD))
                .font_weight(FontWeight::MEDIUM)
                .text_color(text_secondary())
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
    fn palette_layers_get_lighter() {
        let l = |c: Hsla| c.l;
        for preset in ThemePreset::ALL {
            let p = preset.palette();
            if p.is_dark {
                let c_canvas: Hsla = rgb(p.bg_canvas).into();
                let c_chrome: Hsla = rgb(p.bg_chrome).into();
                let c_panel: Hsla = rgb(p.bg_panel).into();
                let c_elev: Hsla = rgb(p.bg_elevated).into();
                assert!(l(c_canvas) < l(c_chrome), "{preset:?} canvas < chrome");
                assert!(l(c_chrome) < l(c_panel), "{preset:?} chrome < panel");
                assert!(l(c_panel) < l(c_elev), "{preset:?} panel < elevated");
            }
            assert_eq!(ThemePreset::from_id(preset.id()), *preset);
        }
        assert_eq!(ThemePreset::from_id("unknown"), ThemePreset::MercuryDark);
    }
}
