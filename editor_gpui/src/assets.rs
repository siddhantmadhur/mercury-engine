// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Embedded editor assets: official Lucide SVG icons, the Mercury logo
//! (`docs/favicon.svg`), and bundled typography (Jost, Instrument Sans,
//! Source Code Pro), compiled directly into the binary.

use gpui::{AssetSource, Result, SharedString};
use std::borrow::Cow;

static FONTS: &[&[u8]] = &[
    include_bytes!("../assets/fonts/Jost-Regular.ttf"),
    include_bytes!("../assets/fonts/Jost-Medium.ttf"),
    include_bytes!("../assets/fonts/Jost-SemiBold.ttf"),
    include_bytes!("../assets/fonts/InstrumentSans-Regular.ttf"),
    include_bytes!("../assets/fonts/InstrumentSans-Medium.ttf"),
    include_bytes!("../assets/fonts/InstrumentSans-SemiBold.ttf"),
    include_bytes!("../assets/fonts/SourceCodePro-Regular.ttf"),
    include_bytes!("../assets/fonts/SourceCodePro-Medium.ttf"),
    include_bytes!("../assets/fonts/SourceCodePro-SemiBold.ttf"),
];

/// Returns all bundled TrueType font faces for registration with GPUI.
pub fn bundled_fonts() -> Vec<Cow<'static, [u8]>> {
    FONTS.iter().map(|bytes| Cow::Borrowed(*bytes)).collect()
}

macro_rules! embed_icons {
    ($($name:literal),* $(,)?) => {
        &[$(
            (
                concat!("icons/", $name, ".svg"),
                include_bytes!(concat!("../assets/icons/", $name, ".svg")) as &[u8],
            ),
        )*]
    };
}

static ICONS: &[(&str, &[u8])] = embed_icons![
    "activity",
    "arrow-down",
    "arrow-left",
    "arrow-right",
    "arrow-up",
    "box",
    "camera",
    "check",
    "chevron-down",
    "chevron-left",
    "chevron-right",
    "chevron-up",
    "circle",
    "circle-check",
    "circle-dot",
    "circle-x",
    "clapperboard",
    "close",
    "code",
    "component",
    "copy",
    "corner-left-up",
    "cpu",
    "cylinder",
    "download",
    "ellipsis",
    "ellipsis-vertical",
    "external-link",
    "eye",
    "eye-off",
    "file",
    "file-code",
    "file-plus",
    "flame",
    "focus",
    "folder",
    "folder-open",
    "folder-plus",
    "gamepad-2",
    "git-branch",
    "git-commit-horizontal",
    "git-pull-request",
    "globe",
    "hammer",
    "image",
    "info",
    "layers",
    "layout-grid",
    "layout-panel-left",
    "layout-template",
    "list-tree",
    "lock",
    "lock-open",
    "map",
    "maximize",
    "mercury-logo",
    "minimize",
    "minus",
    "move",
    "move-3d",
    "package",
    "panel-bottom",
    "panel-bottom-open",
    "panel-left",
    "panel-left-open",
    "panel-right",
    "panel-right-open",
    "pause",
    "pencil",
    "play",
    "plus",
    "redo",
    "refresh-cw",
    "resize-corner",
    "rotate-3d",
    "rotate-ccw",
    "rotate-cw",
    "save",
    "scale",
    "scale-3d",
    "scaling",
    "search",
    "sliders-horizontal",
    "square",
    "sun",
    "terminal",
    "trash",
    "triangle-alert",
    "undo",
    "upload",
    "video",
    "window-close",
    "window-maximize",
    "window-minimize",
    "window-restore",
    "workflow",
    "x",
];

/// Static asset source backed by [`ICONS`].
pub struct Assets;

impl AssetSource for Assets {
    fn load(&self, path: &str) -> Result<Option<Cow<'static, [u8]>>> {
        Ok(ICONS
            .iter()
            .find(|(p, _)| *p == path)
            .map(|(_, bytes)| Cow::Borrowed(*bytes)))
    }

    fn list(&self, path: &str) -> Result<Vec<SharedString>> {
        Ok(ICONS
            .iter()
            .filter(|(p, _)| p.starts_with(path))
            .map(|(p, _)| SharedString::from(*p))
            .collect())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn serves_gpui_component_and_mercury_icons() {
        for path in [
            "icons/mercury-logo.svg",
            "icons/ellipsis.svg",
            "icons/close.svg",
            "icons/window-close.svg",
            "icons/window-maximize.svg",
            "icons/window-minimize.svg",
            "icons/window-restore.svg",
            "icons/panel-left.svg",
        ] {
            assert!(Assets.load(path).unwrap().is_some(), "missing {path}");
        }
        assert!(Assets.load("icons/sparkles.svg").unwrap().is_none());
    }

    #[test]
    fn embeds_all_bundled_truetype_fonts() {
        let fonts = bundled_fonts();
        assert_eq!(fonts.len(), 9);
        for bytes in fonts {
            assert!(bytes.len() > 10_000, "unexpectedly small font payload");
            assert_eq!(&bytes[0..4], &[0x00, 0x01, 0x00, 0x00], "expected TrueType sfnt header");
        }
    }
}
