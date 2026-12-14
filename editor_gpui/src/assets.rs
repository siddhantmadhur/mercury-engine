// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Embedded editor assets: official Lucide SVG icons and the Mercury logo
//! (`docs/favicon.svg`), compiled into the binary under `icons/<name>.svg`.

use gpui::{AssetSource, Result, SharedString};
use std::borrow::Cow;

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
}
