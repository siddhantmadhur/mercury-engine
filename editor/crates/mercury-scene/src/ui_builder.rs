// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust UI Builder (`.uxml` / `.uss`) authoring engine, AST, undo/redo,
//! layout-rect hit-testing & interactive canvas overlays, in-memory FlatBuffers
//! cooking (`CookedVisualTree` `"MUIX"` and `CookedStyleSheet` `"MUSS"`), and
//! editor state JSON snapshot.
//!
//! Mirrors C++:
//! - `editor/ui_builder.{h,cc}`
//! - `mercury/ui/uxml.{h,cc}`
//! - `mercury/ui/style.{h,cc}`, `mercury/ui/style_sheet.h`,
//!   `mercury/ui/uss_parser.cc`, `mercury/ui/style_resolver.cc`
//! - `mercury/uss/uss.{h,cc}`
//! - `mercury/ui/controls.cc` (`RegisterBuiltinControls`)
//! - `editor/ffi/mercury_editor_ffi.cc` (`me_ui_*` / `me_ui_get_state_json`)

use std::collections::{HashMap, HashSet};
use std::fmt::Write as _;
use std::fs;
use std::path::{Component, Path, PathBuf};
use std::sync::OnceLock;

use flatbuffers::FlatBufferBuilder;
use mercury_fbs as fbs;
use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};
use thiserror::Error;

use crate::input_actions::{resolve_res_path, write_file_atomic};

/// File extension for UXML visual tree documents.
pub const UXML_EXTENSION: &str = ".uxml";
/// File extension for USS stylesheets.
pub const USS_EXTENSION: &str = ".uss";

const MAX_UNDO_STEPS: usize = 200;
const MAX_CSS_NESTING: u32 = 32;
const MAX_SELECTOR_PARTS: usize = 32;
const MAX_VAR_DEPTH: usize = 32;

/// Pseudo-state bitmask constants matching `Mercury::UI::PseudoState` and `schemas/ui.fbs`.
pub const PSEUDO_NONE: u32 = 0;
pub const PSEUDO_HOVER: u32 = 1 << 0;
pub const PSEUDO_ACTIVE: u32 = 1 << 1;
pub const PSEUDO_FOCUS: u32 = 1 << 2;
pub const PSEUDO_CHECKED: u32 = 1 << 3;
pub const PSEUDO_DISABLED: u32 = 1 << 4;
pub const PSEUDO_ROOT: u32 = 1 << 5;

/// Overlay colors matching `editor/ui_builder.cc`.
pub const SELECTION_COLOR: [u8; 4] = [60, 150, 255, 255];
pub const HOVER_COLOR: [u8; 4] = [120, 190, 255, 140];
pub const MARGIN_COLOR: [u8; 4] = [255, 160, 60, 60];
pub const PADDING_COLOR: [u8; 4] = [110, 200, 110, 60];
pub const ARTBOARD_BORDER_COLOR: [u8; 4] = [255, 255, 255, 55];
pub const WHITE_COLOR: [u8; 4] = [255, 255, 255, 255];
pub const SIZE_PILL_BG_COLOR: [u8; 4] = [22, 26, 36, 225];

/// Errors produced by UI Builder parsing or file operations.
#[derive(Debug, Error)]
pub enum UiBuilderError {
    #[error("no project root configured")]
    NoProject,
    #[error("invalid resource path: {0}")]
    InvalidPath(String),
    #[error("I/O error for {path}: {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },
    #[error("XML parse error: {0}")]
    XmlParse(String),
    #[error("invalid selector: {0}")]
    InvalidSelector(String),
}

// ============================================================================
// Style Property Registry (1:1 with MERCURY_UI_STYLE_PROPERTIES & ui.fbs)
// ============================================================================

/// Total number of USS style properties.
pub const STYLE_PROPERTY_COUNT: usize = 74;

/// Style property identifier in exact `MERCURY_UI_STYLE_PROPERTIES` / `schemas/ui.fbs` order.
#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum StylePropertyId {
    Width = 0,
    Height = 1,
    MinWidth = 2,
    MinHeight = 3,
    MaxWidth = 4,
    MaxHeight = 5,
    FlexDirection = 6,
    FlexWrap = 7,
    FlexGrow = 8,
    FlexShrink = 9,
    FlexBasis = 10,
    AlignItems = 11,
    AlignContent = 12,
    AlignSelf = 13,
    JustifyContent = 14,
    Position = 15,
    Left = 16,
    Top = 17,
    Right = 18,
    Bottom = 19,
    MarginLeft = 20,
    MarginTop = 21,
    MarginRight = 22,
    MarginBottom = 23,
    PaddingLeft = 24,
    PaddingTop = 25,
    PaddingRight = 26,
    PaddingBottom = 27,
    BorderLeftWidth = 28,
    BorderTopWidth = 29,
    BorderRightWidth = 30,
    BorderBottomWidth = 31,
    BorderLeftColor = 32,
    BorderTopColor = 33,
    BorderRightColor = 34,
    BorderBottomColor = 35,
    BorderTopLeftRadius = 36,
    BorderTopRightRadius = 37,
    BorderBottomRightRadius = 38,
    BorderBottomLeftRadius = 39,
    BackgroundColor = 40,
    BackgroundImage = 41,
    BackgroundImageTintColor = 42,
    BackgroundScaleMode = 43,
    SliceLeft = 44,
    SliceTop = 45,
    SliceRight = 46,
    SliceBottom = 47,
    SliceScale = 48,
    Color = 49,
    FontSize = 50,
    Font = 51,
    FontStyle = 52,
    TextAlign = 53,
    WhiteSpace = 54,
    TextOverflow = 55,
    LetterSpacing = 56,
    WordSpacing = 57,
    ParagraphSpacing = 58,
    TextOutlineWidth = 59,
    TextOutlineColor = 60,
    TextShadow = 61,
    Opacity = 62,
    Display = 63,
    Visibility = 64,
    Overflow = 65,
    Translate = 66,
    Scale = 67,
    Rotate = 68,
    TransformOrigin = 69,
    TransitionProperty = 70,
    TransitionDuration = 71,
    TransitionTimingFunction = 72,
    TransitionDelay = 73,
}

impl StylePropertyId {
    /// All 74 style properties in canonical order.
    pub const ALL: [Self; STYLE_PROPERTY_COUNT] = [
        Self::Width,
        Self::Height,
        Self::MinWidth,
        Self::MinHeight,
        Self::MaxWidth,
        Self::MaxHeight,
        Self::FlexDirection,
        Self::FlexWrap,
        Self::FlexGrow,
        Self::FlexShrink,
        Self::FlexBasis,
        Self::AlignItems,
        Self::AlignContent,
        Self::AlignSelf,
        Self::JustifyContent,
        Self::Position,
        Self::Left,
        Self::Top,
        Self::Right,
        Self::Bottom,
        Self::MarginLeft,
        Self::MarginTop,
        Self::MarginRight,
        Self::MarginBottom,
        Self::PaddingLeft,
        Self::PaddingTop,
        Self::PaddingRight,
        Self::PaddingBottom,
        Self::BorderLeftWidth,
        Self::BorderTopWidth,
        Self::BorderRightWidth,
        Self::BorderBottomWidth,
        Self::BorderLeftColor,
        Self::BorderTopColor,
        Self::BorderRightColor,
        Self::BorderBottomColor,
        Self::BorderTopLeftRadius,
        Self::BorderTopRightRadius,
        Self::BorderBottomRightRadius,
        Self::BorderBottomLeftRadius,
        Self::BackgroundColor,
        Self::BackgroundImage,
        Self::BackgroundImageTintColor,
        Self::BackgroundScaleMode,
        Self::SliceLeft,
        Self::SliceTop,
        Self::SliceRight,
        Self::SliceBottom,
        Self::SliceScale,
        Self::Color,
        Self::FontSize,
        Self::Font,
        Self::FontStyle,
        Self::TextAlign,
        Self::WhiteSpace,
        Self::TextOverflow,
        Self::LetterSpacing,
        Self::WordSpacing,
        Self::ParagraphSpacing,
        Self::TextOutlineWidth,
        Self::TextOutlineColor,
        Self::TextShadow,
        Self::Opacity,
        Self::Display,
        Self::Visibility,
        Self::Overflow,
        Self::Translate,
        Self::Scale,
        Self::Rotate,
        Self::TransformOrigin,
        Self::TransitionProperty,
        Self::TransitionDuration,
        Self::TransitionTimingFunction,
        Self::TransitionDelay,
    ];

    /// Canonical USS property name.
    pub const fn name(self) -> &'static str {
        match self {
            Self::Width => "width",
            Self::Height => "height",
            Self::MinWidth => "min-width",
            Self::MinHeight => "min-height",
            Self::MaxWidth => "max-width",
            Self::MaxHeight => "max-height",
            Self::FlexDirection => "flex-direction",
            Self::FlexWrap => "flex-wrap",
            Self::FlexGrow => "flex-grow",
            Self::FlexShrink => "flex-shrink",
            Self::FlexBasis => "flex-basis",
            Self::AlignItems => "align-items",
            Self::AlignContent => "align-content",
            Self::AlignSelf => "align-self",
            Self::JustifyContent => "justify-content",
            Self::Position => "position",
            Self::Left => "left",
            Self::Top => "top",
            Self::Right => "right",
            Self::Bottom => "bottom",
            Self::MarginLeft => "margin-left",
            Self::MarginTop => "margin-top",
            Self::MarginRight => "margin-right",
            Self::MarginBottom => "margin-bottom",
            Self::PaddingLeft => "padding-left",
            Self::PaddingTop => "padding-top",
            Self::PaddingRight => "padding-right",
            Self::PaddingBottom => "padding-bottom",
            Self::BorderLeftWidth => "border-left-width",
            Self::BorderTopWidth => "border-top-width",
            Self::BorderRightWidth => "border-right-width",
            Self::BorderBottomWidth => "border-bottom-width",
            Self::BorderLeftColor => "border-left-color",
            Self::BorderTopColor => "border-top-color",
            Self::BorderRightColor => "border-right-color",
            Self::BorderBottomColor => "border-bottom-color",
            Self::BorderTopLeftRadius => "border-top-left-radius",
            Self::BorderTopRightRadius => "border-top-right-radius",
            Self::BorderBottomRightRadius => "border-bottom-right-radius",
            Self::BorderBottomLeftRadius => "border-bottom-left-radius",
            Self::BackgroundColor => "background-color",
            Self::BackgroundImage => "background-image",
            Self::BackgroundImageTintColor => "-unity-background-image-tint-color",
            Self::BackgroundScaleMode => "-unity-background-scale-mode",
            Self::SliceLeft => "-unity-slice-left",
            Self::SliceTop => "-unity-slice-top",
            Self::SliceRight => "-unity-slice-right",
            Self::SliceBottom => "-unity-slice-bottom",
            Self::SliceScale => "-unity-slice-scale",
            Self::Color => "color",
            Self::FontSize => "font-size",
            Self::Font => "-unity-font-definition",
            Self::FontStyle => "-unity-font-style",
            Self::TextAlign => "-unity-text-align",
            Self::WhiteSpace => "white-space",
            Self::TextOverflow => "text-overflow",
            Self::LetterSpacing => "letter-spacing",
            Self::WordSpacing => "word-spacing",
            Self::ParagraphSpacing => "-unity-paragraph-spacing",
            Self::TextOutlineWidth => "-unity-text-outline-width",
            Self::TextOutlineColor => "-unity-text-outline-color",
            Self::TextShadow => "text-shadow",
            Self::Opacity => "opacity",
            Self::Display => "display",
            Self::Visibility => "visibility",
            Self::Overflow => "overflow",
            Self::Translate => "translate",
            Self::Scale => "scale",
            Self::Rotate => "rotate",
            Self::TransformOrigin => "transform-origin",
            Self::TransitionProperty => "transition-property",
            Self::TransitionDuration => "transition-duration",
            Self::TransitionTimingFunction => "transition-timing-function",
            Self::TransitionDelay => "transition-delay",
        }
    }

    /// Look up a property id from its USS name (including legacy `-unity-font`).
    pub fn from_uss_name(name: &str) -> Option<Self> {
        static BY_NAME: OnceLock<HashMap<&'static str, StylePropertyId>> = OnceLock::new();
        let map = BY_NAME.get_or_init(|| {
            let mut m = HashMap::with_capacity(STYLE_PROPERTY_COUNT + 1);
            for p in Self::ALL {
                m.insert(p.name(), p);
            }
            m.insert("-unity-font", Self::Font);
            m
        });
        map.get(name).copied()
    }

    /// Zero-based index into property arrays.
    #[inline]
    pub const fn index(self) -> usize {
        self as usize
    }

    /// FlatBuffers enum value (`mercury_fbs::StylePropertyId`).
    #[inline]
    pub const fn to_fbs(self) -> fbs::StylePropertyId {
        fbs::StylePropertyId(self as u8)
    }

    /// Enum keywords for keyword-typed properties (empty for non-enum properties).
    pub const fn keywords(self) -> &'static [&'static str] {
        match self {
            Self::FlexDirection => &["column", "column-reverse", "row", "row-reverse"],
            Self::FlexWrap => &["nowrap", "wrap", "wrap-reverse"],
            Self::AlignItems | Self::AlignContent | Self::AlignSelf => &[
                "auto",
                "flex-start",
                "center",
                "flex-end",
                "stretch",
                "space-between",
                "space-around",
            ],
            Self::JustifyContent => &[
                "flex-start",
                "center",
                "flex-end",
                "space-between",
                "space-around",
                "space-evenly",
            ],
            Self::Position => &["relative", "absolute"],
            Self::Display => &["flex", "none"],
            Self::Visibility => &["visible", "hidden"],
            Self::Overflow => &["visible", "hidden"],
            Self::TextAlign => &[
                "upper-left",
                "upper-center",
                "upper-right",
                "middle-left",
                "middle-center",
                "middle-right",
                "lower-left",
                "lower-center",
                "lower-right",
            ],
            Self::FontStyle => &["normal", "bold", "italic", "bold-and-italic"],
            Self::WhiteSpace => &["normal", "nowrap", "pre", "pre-wrap"],
            Self::TextOverflow => &["clip", "ellipsis"],
            Self::BackgroundScaleMode => &["stretch-to-fill", "scale-and-crop", "scale-to-fit"],
            _ => &[],
        }
    }

    /// UI Inspector widget kind matching `UiStylePropertyKind` in `mercury_editor_ffi.cc`.
    pub const fn ui_kind(self) -> &'static str {
        match self {
            Self::Color
            | Self::TextOutlineColor
            | Self::BackgroundColor
            | Self::BackgroundImageTintColor
            | Self::BorderLeftColor
            | Self::BorderTopColor
            | Self::BorderRightColor
            | Self::BorderBottomColor => "color",
            Self::Left
            | Self::Top
            | Self::Right
            | Self::Bottom
            | Self::FlexBasis
            | Self::Width
            | Self::Height
            | Self::MinWidth
            | Self::MinHeight
            | Self::MaxWidth
            | Self::MaxHeight
            | Self::MarginLeft
            | Self::MarginTop
            | Self::MarginRight
            | Self::MarginBottom
            | Self::PaddingLeft
            | Self::PaddingTop
            | Self::PaddingRight
            | Self::PaddingBottom
            | Self::FontSize
            | Self::LetterSpacing
            | Self::WordSpacing
            | Self::ParagraphSpacing
            | Self::TextOutlineWidth
            | Self::BorderLeftWidth
            | Self::BorderTopWidth
            | Self::BorderRightWidth
            | Self::BorderBottomWidth
            | Self::BorderTopLeftRadius
            | Self::BorderTopRightRadius
            | Self::BorderBottomRightRadius
            | Self::BorderBottomLeftRadius => "length",
            Self::Opacity
            | Self::FlexShrink
            | Self::FlexGrow
            | Self::SliceLeft
            | Self::SliceTop
            | Self::SliceRight
            | Self::SliceBottom
            | Self::SliceScale => "number",
            Self::Font | Self::BackgroundImage => "asset",
            Self::TransitionProperty
            | Self::TransitionDuration
            | Self::TransitionTimingFunction
            | Self::TransitionDelay => "list",
            _ => {
                if self.keywords().is_empty() {
                    "text"
                } else {
                    "enum"
                }
            }
        }
    }

    /// Default value matching `DefaultStyleValue` in `mercury/ui/style.h`.
    pub fn default_value(self) -> StyleValue {
        match self {
            Self::Width
            | Self::Height
            | Self::MinWidth
            | Self::MinHeight
            | Self::FlexBasis
            | Self::Left
            | Self::Top
            | Self::Right
            | Self::Bottom => StyleValue::Length(StyleLength::auto()),
            Self::MaxWidth | Self::MaxHeight => StyleValue::Length(StyleLength::none()),
            Self::MarginLeft
            | Self::MarginTop
            | Self::MarginRight
            | Self::MarginBottom
            | Self::PaddingLeft
            | Self::PaddingTop
            | Self::PaddingRight
            | Self::PaddingBottom
            | Self::BorderTopLeftRadius
            | Self::BorderTopRightRadius
            | Self::BorderBottomRightRadius
            | Self::BorderBottomLeftRadius => StyleValue::Length(StyleLength::px(0.0)),
            Self::FlexGrow
            | Self::BorderLeftWidth
            | Self::BorderTopWidth
            | Self::BorderRightWidth
            | Self::BorderBottomWidth
            | Self::SliceLeft
            | Self::SliceTop
            | Self::SliceRight
            | Self::SliceBottom
            | Self::LetterSpacing
            | Self::WordSpacing
            | Self::ParagraphSpacing
            | Self::TextOutlineWidth => StyleValue::Float(0.0),
            Self::FlexShrink | Self::SliceScale | Self::Opacity => StyleValue::Float(1.0),
            Self::FontSize => StyleValue::Float(12.0),
            Self::FlexDirection
            | Self::FlexWrap
            | Self::AlignSelf
            | Self::JustifyContent
            | Self::Position
            | Self::BackgroundScaleMode
            | Self::FontStyle
            | Self::TextAlign
            | Self::WhiteSpace
            | Self::TextOverflow
            | Self::Display
            | Self::Visibility
            | Self::Overflow => StyleValue::Enum(0),
            Self::AlignItems => StyleValue::Enum(4), // stretch
            Self::AlignContent => StyleValue::Enum(1), // flex-start
            Self::BorderLeftColor
            | Self::BorderTopColor
            | Self::BorderRightColor
            | Self::BorderBottomColor
            | Self::BackgroundColor
            | Self::TextOutlineColor => StyleValue::Color(StyleColor::clear()),
            Self::BackgroundImageTintColor => StyleValue::Color(StyleColor::white()),
            Self::Color => StyleValue::Color(StyleColor::black()),
            Self::BackgroundImage => StyleValue::Background {
                path: String::new(),
                texture_id: 0,
            },
            Self::Font => StyleValue::Font(String::new()),
            Self::TextShadow => StyleValue::TextShadow {
                offset_x: 0.0,
                offset_y: 0.0,
                blur_radius: 0.0,
                color: StyleColor::clear(),
            },
            Self::Translate => StyleValue::Translate {
                x: StyleLength::px(0.0),
                y: StyleLength::px(0.0),
            },
            Self::Scale => StyleValue::Scale { x: 1.0, y: 1.0 },
            Self::Rotate => StyleValue::Rotate(0.0),
            Self::TransformOrigin => StyleValue::TransformOrigin {
                x: StyleLength::percent(50.0),
                y: StyleLength::percent(50.0),
            },
            Self::TransitionProperty => StyleValue::PropertyNameList(vec!["all".into()]),
            Self::TransitionDuration | Self::TransitionDelay => StyleValue::TimeList(vec![0.0]),
            Self::TransitionTimingFunction => StyleValue::EasingList(vec![EasingMode::Ease]),
        }
    }
}

/// Named group of style properties in the Inspector, matching `UIBuilder::StyleGroups()`.
#[derive(Debug, Clone, Copy)]
pub struct StyleGroupDef {
    pub name: &'static str,
    pub properties: &'static [StylePropertyId],
}

/// Canonical Inspector style groups matching `editor/ui_builder.cc`.
pub fn style_groups() -> &'static [StyleGroupDef] {
    use StylePropertyId as P;
    static GROUPS: &[StyleGroupDef] = &[
        StyleGroupDef {
            name: "Display",
            properties: &[P::Opacity, P::Display, P::Visibility, P::Overflow],
        },
        StyleGroupDef {
            name: "Position",
            properties: &[P::Position, P::Left, P::Top, P::Right, P::Bottom],
        },
        StyleGroupDef {
            name: "Flex",
            properties: &[
                P::FlexBasis,
                P::FlexShrink,
                P::FlexGrow,
                P::FlexDirection,
                P::FlexWrap,
            ],
        },
        StyleGroupDef {
            name: "Align",
            properties: &[
                P::AlignItems,
                P::JustifyContent,
                P::AlignSelf,
                P::AlignContent,
            ],
        },
        StyleGroupDef {
            name: "Size",
            properties: &[
                P::Width,
                P::Height,
                P::MinWidth,
                P::MinHeight,
                P::MaxWidth,
                P::MaxHeight,
            ],
        },
        StyleGroupDef {
            name: "Margin & Padding",
            properties: &[
                P::MarginLeft,
                P::MarginTop,
                P::MarginRight,
                P::MarginBottom,
                P::PaddingLeft,
                P::PaddingTop,
                P::PaddingRight,
                P::PaddingBottom,
            ],
        },
        StyleGroupDef {
            name: "Text",
            properties: &[
                P::Font,
                P::FontStyle,
                P::FontSize,
                P::Color,
                P::TextAlign,
                P::WhiteSpace,
                P::TextOverflow,
                P::LetterSpacing,
                P::WordSpacing,
                P::ParagraphSpacing,
                P::TextOutlineWidth,
                P::TextOutlineColor,
                P::TextShadow,
            ],
        },
        StyleGroupDef {
            name: "Background",
            properties: &[
                P::BackgroundColor,
                P::BackgroundImage,
                P::BackgroundImageTintColor,
                P::BackgroundScaleMode,
                P::SliceLeft,
                P::SliceTop,
                P::SliceRight,
                P::SliceBottom,
                P::SliceScale,
            ],
        },
        StyleGroupDef {
            name: "Border",
            properties: &[
                P::BorderLeftColor,
                P::BorderTopColor,
                P::BorderRightColor,
                P::BorderBottomColor,
                P::BorderLeftWidth,
                P::BorderTopWidth,
                P::BorderRightWidth,
                P::BorderBottomWidth,
                P::BorderTopLeftRadius,
                P::BorderTopRightRadius,
                P::BorderBottomRightRadius,
                P::BorderBottomLeftRadius,
            ],
        },
        StyleGroupDef {
            name: "Transform",
            properties: &[P::TransformOrigin, P::Translate, P::Scale, P::Rotate],
        },
        StyleGroupDef {
            name: "Transition Animations",
            properties: &[
                P::TransitionProperty,
                P::TransitionDuration,
                P::TransitionTimingFunction,
                P::TransitionDelay,
            ],
        },
    ];
    GROUPS
}

// ============================================================================
// Built-in UXML Type Registry (1:1 with RegisterBuiltinControls)
// ============================================================================

/// Attribute field type matching `Mercury::FieldType` / `UiFieldTypeName`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum UxmlFieldType {
    String,
    Bool,
    Int,
    Float,
    Color,
    Asset,
    Enum,
}

impl UxmlFieldType {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::String => "string",
            Self::Bool => "bool",
            Self::Int => "int",
            Self::Float => "float",
            Self::Color => "color",
            Self::Asset => "asset",
            Self::Enum => "enum",
        }
    }
}

/// Description of one UXML attribute on a control type.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UxmlAttributeDesc {
    pub name: &'static str,
    pub field_type: UxmlFieldType,
    pub default_value: &'static str,
    pub enum_values: &'static [&'static str],
    pub tooltip: &'static str,
}

/// Registered built-in UXML control type metadata.
#[derive(Debug, Clone)]
pub struct UxmlTypeInfo {
    pub name: &'static str,
    pub category: &'static str,
    pub attributes: Vec<UxmlAttributeDesc>,
}

fn visual_element_attributes() -> Vec<UxmlAttributeDesc> {
    use UxmlFieldType as F;
    vec![
        UxmlAttributeDesc {
            name: "name",
            field_type: F::String,
            default_value: "",
            enum_values: &[],
            tooltip: "Used by #name selectors and Q()",
        },
        UxmlAttributeDesc {
            name: "class",
            field_type: F::String,
            default_value: "",
            enum_values: &[],
            tooltip: "Space-separated USS classes",
        },
        UxmlAttributeDesc {
            name: "style",
            field_type: F::String,
            default_value: "",
            enum_values: &[],
            tooltip: "Inline USS declarations",
        },
        UxmlAttributeDesc {
            name: "picking-mode",
            field_type: F::Enum,
            default_value: "Position",
            enum_values: &["Position", "Ignore"],
            tooltip: "Ignore lets pointer events pass through",
        },
        UxmlAttributeDesc {
            name: "tooltip",
            field_type: F::String,
            default_value: "",
            enum_values: &[],
            tooltip: "",
        },
        UxmlAttributeDesc {
            name: "focusable",
            field_type: F::Bool,
            default_value: "false",
            enum_values: &[],
            tooltip: "",
        },
        UxmlAttributeDesc {
            name: "tabindex",
            field_type: F::Int,
            default_value: "0",
            enum_values: &[],
            tooltip: "",
        },
        UxmlAttributeDesc {
            name: "enabled",
            field_type: F::Bool,
            default_value: "true",
            enum_values: &[],
            tooltip: "",
        },
        UxmlAttributeDesc {
            name: "data-source-path",
            field_type: F::String,
            default_value: "",
            enum_values: &[],
            tooltip: "Prefix for bindings below",
        },
    ]
}

/// Returns all built-in UXML control types in canonical registration order.
pub fn builtin_uxml_types() -> &'static [UxmlTypeInfo] {
    static TYPES: OnceLock<Vec<UxmlTypeInfo>> = OnceLock::new();
    TYPES.get_or_init(|| {
        use UxmlFieldType as F;
        let base = visual_element_attributes();
        let with = |extra: &[UxmlAttributeDesc]| -> Vec<UxmlAttributeDesc> {
            let mut all = base.clone();
            all.extend_from_slice(extra);
            all
        };
        let text = UxmlAttributeDesc {
            name: "text",
            field_type: F::String,
            default_value: "",
            enum_values: &[],
            tooltip: "Text to show",
        };
        let label = UxmlAttributeDesc {
            name: "label",
            field_type: F::String,
            default_value: "",
            enum_values: &[],
            tooltip: "Text before the field",
        };
        let rich = UxmlAttributeDesc {
            name: "enable-rich-text",
            field_type: F::Bool,
            default_value: "true",
            enum_values: &[],
            tooltip: "Allow <b>, <i>, <color> and <size> tags",
        };
        let slider_base = [
            label.clone(),
            UxmlAttributeDesc {
                name: "low-value",
                field_type: F::Float,
                default_value: "0",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "high-value",
                field_type: F::Float,
                default_value: "10",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "page-size",
                field_type: F::Float,
                default_value: "0",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "direction",
                field_type: F::Enum,
                default_value: "Horizontal",
                enum_values: &["Horizontal", "Vertical"],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "inverted",
                field_type: F::Bool,
                default_value: "false",
                enum_values: &[],
                tooltip: "",
            },
        ];

        let mut slider = with(&slider_base);
        slider.push(UxmlAttributeDesc {
            name: "value",
            field_type: F::Float,
            default_value: "0",
            enum_values: &[],
            tooltip: "",
        });
        let mut slider_int = with(&slider_base);
        slider_int.push(UxmlAttributeDesc {
            name: "value",
            field_type: F::Int,
            default_value: "0",
            enum_values: &[],
            tooltip: "",
        });
        let mut text_field = with(&[
            label.clone(),
            UxmlAttributeDesc {
                name: "max-length",
                field_type: F::Int,
                default_value: "-1",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "multiline",
                field_type: F::Bool,
                default_value: "false",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "password",
                field_type: F::Bool,
                default_value: "false",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "mask-character",
                field_type: F::String,
                default_value: "*",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "readonly",
                field_type: F::Bool,
                default_value: "false",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "is-delayed",
                field_type: F::Bool,
                default_value: "false",
                enum_values: &[],
                tooltip: "",
            },
            UxmlAttributeDesc {
                name: "placeholder-text",
                field_type: F::String,
                default_value: "",
                enum_values: &[],
                tooltip: "",
            },
        ]);
        text_field.push(UxmlAttributeDesc {
            name: "value",
            field_type: F::String,
            default_value: "",
            enum_values: &[],
            tooltip: "",
        });
        let mut int_field = with(std::slice::from_ref(&label));
        int_field.push(UxmlAttributeDesc {
            name: "value",
            field_type: F::Int,
            default_value: "0",
            enum_values: &[],
            tooltip: "",
        });
        let mut float_field = with(std::slice::from_ref(&label));
        float_field.push(UxmlAttributeDesc {
            name: "value",
            field_type: F::Float,
            default_value: "0",
            enum_values: &[],
            tooltip: "",
        });

        vec![
            UxmlTypeInfo {
                name: "VisualElement",
                category: "Containers",
                attributes: base.clone(),
            },
            UxmlTypeInfo {
                name: "ScrollView",
                category: "Containers",
                attributes: with(&[
                    UxmlAttributeDesc {
                        name: "mode",
                        field_type: F::Enum,
                        default_value: "Vertical",
                        enum_values: &["Vertical", "Horizontal", "VerticalAndHorizontal"],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "vertical-scroller-visibility",
                        field_type: F::Enum,
                        default_value: "Auto",
                        enum_values: &["Auto", "AlwaysVisible", "Hidden"],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "horizontal-scroller-visibility",
                        field_type: F::Enum,
                        default_value: "Auto",
                        enum_values: &["Auto", "AlwaysVisible", "Hidden"],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "mouse-wheel-scroll-size",
                        field_type: F::Float,
                        default_value: "18",
                        enum_values: &[],
                        tooltip: "",
                    },
                ]),
            },
            UxmlTypeInfo {
                name: "ListView",
                category: "Containers",
                attributes: with(&[
                    UxmlAttributeDesc {
                        name: "fixed-item-height",
                        field_type: F::Float,
                        default_value: "22",
                        enum_values: &[],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "selection-type",
                        field_type: F::Enum,
                        default_value: "Single",
                        enum_values: &["None", "Single", "Multiple"],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "item-count",
                        field_type: F::Int,
                        default_value: "0",
                        enum_values: &[],
                        tooltip: "",
                    },
                ]),
            },
            UxmlTypeInfo {
                name: "GroupBox",
                category: "Containers",
                attributes: with(std::slice::from_ref(&text)),
            },
            UxmlTypeInfo {
                name: "Foldout",
                category: "Containers",
                attributes: with(&[
                    text.clone(),
                    UxmlAttributeDesc {
                        name: "value",
                        field_type: F::Bool,
                        default_value: "true",
                        enum_values: &[],
                        tooltip: "Open",
                    },
                ]),
            },
            UxmlTypeInfo {
                name: "Box",
                category: "Containers",
                attributes: base.clone(),
            },
            UxmlTypeInfo {
                name: "TemplateContainer",
                category: "Containers",
                attributes: base.clone(),
            },
            UxmlTypeInfo {
                name: "Label",
                category: "Controls",
                attributes: with(&[text.clone(), rich.clone()]),
            },
            UxmlTypeInfo {
                name: "TextElement",
                category: "Controls",
                attributes: with(&[text.clone(), rich.clone()]),
            },
            UxmlTypeInfo {
                name: "Button",
                category: "Controls",
                attributes: with(&[text.clone(), rich]),
            },
            UxmlTypeInfo {
                name: "RepeatButton",
                category: "Controls",
                attributes: with(std::slice::from_ref(&text)),
            },
            UxmlTypeInfo {
                name: "Image",
                category: "Controls",
                attributes: with(&[
                    UxmlAttributeDesc {
                        name: "image",
                        field_type: F::Asset,
                        default_value: "",
                        enum_values: &[],
                        tooltip: "Texture to show",
                    },
                    UxmlAttributeDesc {
                        name: "scale-mode",
                        field_type: F::Enum,
                        default_value: "ScaleToFit",
                        enum_values: &["StretchToFill", "ScaleAndCrop", "ScaleToFit"],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "tint-color",
                        field_type: F::Color,
                        default_value: "#FFFFFF",
                        enum_values: &[],
                        tooltip: "",
                    },
                ]),
            },
            UxmlTypeInfo {
                name: "Toggle",
                category: "Controls",
                attributes: with(&[
                    label.clone(),
                    text.clone(),
                    UxmlAttributeDesc {
                        name: "value",
                        field_type: F::Bool,
                        default_value: "false",
                        enum_values: &[],
                        tooltip: "",
                    },
                ]),
            },
            UxmlTypeInfo {
                name: "RadioButton",
                category: "Controls",
                attributes: with(&[
                    label,
                    text,
                    UxmlAttributeDesc {
                        name: "value",
                        field_type: F::Bool,
                        default_value: "false",
                        enum_values: &[],
                        tooltip: "",
                    },
                ]),
            },
            UxmlTypeInfo {
                name: "Slider",
                category: "Controls",
                attributes: slider,
            },
            UxmlTypeInfo {
                name: "SliderInt",
                category: "Controls",
                attributes: slider_int,
            },
            UxmlTypeInfo {
                name: "ProgressBar",
                category: "Controls",
                attributes: with(&[
                    UxmlAttributeDesc {
                        name: "low-value",
                        field_type: F::Float,
                        default_value: "0",
                        enum_values: &[],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "high-value",
                        field_type: F::Float,
                        default_value: "100",
                        enum_values: &[],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "value",
                        field_type: F::Float,
                        default_value: "0",
                        enum_values: &[],
                        tooltip: "",
                    },
                    UxmlAttributeDesc {
                        name: "title",
                        field_type: F::String,
                        default_value: "",
                        enum_values: &[],
                        tooltip: "",
                    },
                ]),
            },
            UxmlTypeInfo {
                name: "TextField",
                category: "Controls",
                attributes: text_field,
            },
            UxmlTypeInfo {
                name: "IntegerField",
                category: "Controls",
                attributes: int_field,
            },
            UxmlTypeInfo {
                name: "FloatField",
                category: "Controls",
                attributes: float_field,
            },
            UxmlTypeInfo {
                name: "Scroller",
                category: "Controls",
                attributes: base,
            },
        ]
    })
}

/// Finds a built-in UXML type description by name.
pub fn find_uxml_type(name: &str) -> Option<&'static UxmlTypeInfo> {
    builtin_uxml_types().iter().find(|t| t.name == name)
}

/// Returns true if `type_name` is a container control (mirrors `UIBuilder::IsContainerType`).
pub fn is_container_type(type_name: &str) -> bool {
    if let Some(info) = find_uxml_type(type_name) {
        return info.category == "Containers";
    }
    matches!(
        type_name,
        "VisualElement"
            | "ScrollView"
            | "ListView"
            | "GroupBox"
            | "Foldout"
            | "Box"
            | "TemplateContainer"
    )
}

// ============================================================================
// USS Style Value Types, Formatting & Color Parsing
// ============================================================================

/// Length unit matching `Mercury::UI::Length::Unit` and `schemas/ui.fbs`.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum LengthUnit {
    #[default]
    Pixel,
    Percent,
    Auto,
    None,
}

impl LengthUnit {
    const fn to_fbs(self) -> fbs::LengthUnit {
        match self {
            Self::Pixel => fbs::LengthUnit::Pixel,
            Self::Percent => fbs::LengthUnit::Percent,
            Self::Auto => fbs::LengthUnit::Auto,
            Self::None => fbs::LengthUnit::None,
        }
    }
}

/// A USS size or offset (`px`, `%`, `auto`, `none`).
#[derive(Debug, Clone, Copy, Default, PartialEq, Serialize, Deserialize)]
pub struct StyleLength {
    pub value: f32,
    pub unit: LengthUnit,
}

impl StyleLength {
    pub const fn px(value: f32) -> Self {
        Self {
            value,
            unit: LengthUnit::Pixel,
        }
    }
    pub const fn percent(value: f32) -> Self {
        Self {
            value,
            unit: LengthUnit::Percent,
        }
    }
    pub const fn auto() -> Self {
        Self {
            value: 0.0,
            unit: LengthUnit::Auto,
        }
    }
    pub const fn none() -> Self {
        Self {
            value: 0.0,
            unit: LengthUnit::None,
        }
    }
    pub fn resolve(self, reference: f32) -> f32 {
        match self.unit {
            LengthUnit::Pixel => self.value,
            LengthUnit::Percent => self.value * reference / 100.0,
            LengthUnit::Auto | LengthUnit::None => 0.0,
        }
    }
    fn to_fbs(self) -> fbs::StyleLength {
        fbs::StyleLength::new(self.value, self.unit.to_fbs())
    }
}

/// Linear RGBA color in `0..=1`.
#[derive(Debug, Clone, Copy, Default, PartialEq, Serialize, Deserialize)]
pub struct StyleColor {
    pub r: f32,
    pub g: f32,
    pub b: f32,
    pub a: f32,
}

impl StyleColor {
    pub const fn new(r: f32, g: f32, b: f32, a: f32) -> Self {
        Self { r, g, b, a }
    }
    pub const fn clear() -> Self {
        Self::new(0.0, 0.0, 0.0, 0.0)
    }
    pub const fn white() -> Self {
        Self::new(1.0, 1.0, 1.0, 1.0)
    }
    pub const fn black() -> Self {
        Self::new(0.0, 0.0, 0.0, 1.0)
    }
    fn to_fbs(self) -> fbs::Color {
        fbs::Color::new(self.r, self.g, self.b, self.a)
    }
}

/// Transition easing mode matching `Mercury::UI::EasingMode` and `schemas/ui.fbs`.
#[repr(u8)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum EasingMode {
    #[default]
    Ease = 0,
    EaseIn = 1,
    EaseOut = 2,
    EaseInOut = 3,
    Linear = 4,
    EaseInSine = 5,
    EaseOutSine = 6,
    EaseInOutSine = 7,
    EaseInCubic = 8,
    EaseOutCubic = 9,
    EaseInOutCubic = 10,
    EaseInBack = 11,
    EaseOutBack = 12,
    EaseInOutBack = 13,
    EaseInBounce = 14,
    EaseOutBounce = 15,
    EaseInOutBounce = 16,
}

impl EasingMode {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Ease => "ease",
            Self::EaseIn => "ease-in",
            Self::EaseOut => "ease-out",
            Self::EaseInOut => "ease-in-out",
            Self::Linear => "linear",
            Self::EaseInSine => "ease-in-sine",
            Self::EaseOutSine => "ease-out-sine",
            Self::EaseInOutSine => "ease-in-out-sine",
            Self::EaseInCubic => "ease-in-cubic",
            Self::EaseOutCubic => "ease-out-cubic",
            Self::EaseInOutCubic => "ease-in-out-cubic",
            Self::EaseInBack => "ease-in-back",
            Self::EaseOutBack => "ease-out-back",
            Self::EaseInOutBack => "ease-in-out-back",
            Self::EaseInBounce => "ease-in-bounce",
            Self::EaseOutBounce => "ease-out-bounce",
            Self::EaseInOutBounce => "ease-in-out-bounce",
        }
    }

    pub fn from_uss(name: &str) -> Option<Self> {
        match name {
            "ease" => Some(Self::Ease),
            "ease-in" => Some(Self::EaseIn),
            "ease-out" => Some(Self::EaseOut),
            "ease-in-out" => Some(Self::EaseInOut),
            "linear" => Some(Self::Linear),
            "ease-in-sine" => Some(Self::EaseInSine),
            "ease-out-sine" => Some(Self::EaseOutSine),
            "ease-in-out-sine" => Some(Self::EaseInOutSine),
            "ease-in-cubic" => Some(Self::EaseInCubic),
            "ease-out-cubic" => Some(Self::EaseOutCubic),
            "ease-in-out-cubic" => Some(Self::EaseInOutCubic),
            "ease-in-back" => Some(Self::EaseInBack),
            "ease-out-back" => Some(Self::EaseOutBack),
            "ease-in-out-back" => Some(Self::EaseInOutBack),
            "ease-in-bounce" => Some(Self::EaseInBounce),
            "ease-out-bounce" => Some(Self::EaseOutBounce),
            "ease-in-out-bounce" => Some(Self::EaseInOutBounce),
            _ => None,
        }
    }

    const fn to_fbs(self) -> fbs::EasingMode {
        fbs::EasingMode(self as u8)
    }
}

/// Typed USS style value matching `Mercury::UI::StyleValue`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub enum StyleValue {
    Length(StyleLength),
    Float(f32),
    Color(StyleColor),
    Enum(i32),
    Background { path: String, texture_id: u32 },
    Font(String),
    Translate { x: StyleLength, y: StyleLength },
    Scale { x: f32, y: f32 },
    Rotate(f32),
    TransformOrigin { x: StyleLength, y: StyleLength },
    TextShadow {
        offset_x: f32,
        offset_y: f32,
        blur_radius: f32,
        color: StyleColor,
    },
    PropertyNameList(Vec<String>),
    TimeList(Vec<f32>),
    EasingList(Vec<EasingMode>),
}

impl StyleValue {
    /// Mirrors `UIBuilder::IsListValue`.
    pub const fn is_list(&self) -> bool {
        matches!(
            self,
            Self::PropertyNameList(_) | Self::TimeList(_) | Self::EasingList(_)
        )
    }

    /// Formats a typed value back to canonical USS text (`FormatStyleValue`).
    pub fn format(&self, id: StylePropertyId) -> String {
        match self {
            Self::Float(v) => {
                if matches!(
                    id,
                    StylePropertyId::FontSize
                        | StylePropertyId::LetterSpacing
                        | StylePropertyId::WordSpacing
                        | StylePropertyId::ParagraphSpacing
                        | StylePropertyId::TextOutlineWidth
                        | StylePropertyId::BorderLeftWidth
                        | StylePropertyId::BorderTopWidth
                        | StylePropertyId::BorderRightWidth
                        | StylePropertyId::BorderBottomWidth
                ) {
                    format!("{}px", format_float(*v))
                } else {
                    format_float(*v)
                }
            }
            Self::Length(l) => format_length(*l),
            Self::Color(c) => format_color(*c),
            Self::Enum(i) => {
                let kws = id.keywords();
                if *i >= 0 && (*i as usize) < kws.len() {
                    kws[*i as usize].to_string()
                } else {
                    i.to_string()
                }
            }
            Self::Background { path, .. } => {
                if path.is_empty() {
                    "none".to_string()
                } else {
                    format!("url(\"{path}\")")
                }
            }
            Self::Font(path) => {
                if path.is_empty() {
                    "initial".to_string()
                } else {
                    format!("url(\"{path}\")")
                }
            }
            Self::Translate { x, y } => format!("{} {}", format_length(*x), format_length(*y)),
            Self::Scale { x, y } => format!("{} {}", format_float(*x), format_float(*y)),
            Self::Rotate(deg) => format!("{}deg", format_float(*deg)),
            Self::TransformOrigin { x, y } => {
                format!("{} {}", format_length(*x), format_length(*y))
            }
            Self::TextShadow {
                offset_x,
                offset_y,
                blur_radius,
                color,
            } => format!(
                "{}px {}px {}px {}",
                format_float(*offset_x),
                format_float(*offset_y),
                format_float(*blur_radius),
                format_color(*color)
            ),
            Self::PropertyNameList(names) => names.join(", "),
            Self::TimeList(secs) => secs
                .iter()
                .map(|s| format!("{}s", format_float(*s)))
                .collect::<Vec<_>>()
                .join(", "),
            Self::EasingList(modes) => modes
                .iter()
                .map(|m| m.as_str())
                .collect::<Vec<_>>()
                .join(", "),
        }
    }
}

fn format_float(v: f32) -> String {
    if (v - v.round()).abs() < 1e-4 {
        format!("{}", v.round() as i32)
    } else {
        let mut s = format!("{v:.3}");
        while s.ends_with('0') {
            s.pop();
        }
        if s.ends_with('.') {
            s.pop();
        }
        s
    }
}

fn format_length(l: StyleLength) -> String {
    match l.unit {
        LengthUnit::Auto => "auto".to_string(),
        LengthUnit::None => "none".to_string(),
        LengthUnit::Percent => format!("{}%", format_float(l.value)),
        LengthUnit::Pixel => format!("{}px", format_float(l.value)),
    }
}

fn format_color(c: StyleColor) -> String {
    let byte = |f: f32| -> i32 { (f.clamp(0.0, 1.0) * 255.0).round() as i32 };
    if c.a >= 1.0 {
        format!("rgb({}, {}, {})", byte(c.r), byte(c.g), byte(c.b))
    } else {
        format!(
            "rgba({}, {}, {}, {})",
            byte(c.r),
            byte(c.g),
            byte(c.b),
            format_float(c.a)
        )
    }
}

// ============================================================================
// CSS Syntax Level 3 Tokenizer & USS Parser (1:1 with mercury/uss/uss.cc)
// ============================================================================

/// Style value token kind matching `Mercury::UI::StyleToken::Type` and `schemas/ui.fbs`.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum StyleTokenKind {
    #[default]
    Ident,
    Number,
    Dimension,
    Percentage,
    Hash,
    String,
    Function,
    Comma,
}

impl StyleTokenKind {
    const fn to_fbs(self) -> fbs::StyleTokenKind {
        match self {
            Self::Ident => fbs::StyleTokenKind::Ident,
            Self::Number => fbs::StyleTokenKind::Number,
            Self::Dimension => fbs::StyleTokenKind::Dimension,
            Self::Percentage => fbs::StyleTokenKind::Percentage,
            Self::Hash => fbs::StyleTokenKind::Hash,
            Self::String => fbs::StyleTokenKind::String,
            Self::Function => fbs::StyleTokenKind::Function,
            Self::Comma => fbs::StyleTokenKind::Comma,
        }
    }
}

/// A parsed USS style value token (nested `args` for function calls).
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct StyleToken {
    pub kind: StyleTokenKind,
    pub text: String,
    pub number: f32,
    pub unit: String,
    pub args: Vec<StyleToken>,
}

impl StyleToken {
    pub fn is_ident(&self, s: &str) -> bool {
        self.kind == StyleTokenKind::Ident && self.text == s
    }

    fn is_numeric(&self) -> bool {
        matches!(
            self.kind,
            StyleTokenKind::Number | StyleTokenKind::Dimension | StyleTokenKind::Percentage
        )
    }
}

/// Flattened DFS pre-order token matching `CookedStyleToken` in `schemas/ui.fbs`.
#[derive(Debug, Clone, PartialEq)]
pub struct FlatStyleToken {
    pub kind: StyleTokenKind,
    pub text: String,
    pub number: f32,
    pub unit: String,
    pub depth: u8,
}

/// Flattens nested `StyleToken`s into DFS pre-order entries with nesting depth.
pub fn flatten_tokens_dfs(tokens: &[StyleToken]) -> Vec<FlatStyleToken> {
    fn walk(tokens: &[StyleToken], depth: u8, out: &mut Vec<FlatStyleToken>) {
        if depth as u32 >= MAX_CSS_NESTING {
            return;
        }
        for t in tokens {
            out.push(FlatStyleToken {
                kind: t.kind,
                text: t.text.clone(),
                number: t.number,
                unit: t.unit.clone(),
                depth,
            });
            if !t.args.is_empty() {
                walk(&t.args, depth.saturating_add(1), out);
            }
        }
    }
    let mut out = Vec::new();
    walk(tokens, 0, &mut out);
    out
}

/// Formats tokens back to USS value text (`TokensToString`).
pub fn tokens_to_string(tokens: &[StyleToken]) -> String {
    fn write_impl(tokens: &[StyleToken], depth: usize, out: &mut String) {
        if depth >= 32 {
            return;
        }
        for t in tokens {
            if t.kind == StyleTokenKind::Comma {
                out.push(',');
                continue;
            }
            if !out.is_empty() && !out.ends_with('(') {
                out.push(' ');
            }
            match t.kind {
                StyleTokenKind::Hash => {
                    out.push('#');
                    out.push_str(&t.text);
                }
                StyleTokenKind::String => {
                    out.push('"');
                    for c in t.text.chars() {
                        if c == '\\' || c == '"' {
                            out.push('\\');
                        }
                        out.push(c);
                    }
                    out.push('"');
                }
                StyleTokenKind::Function => {
                    out.push_str(&t.text);
                    out.push('(');
                    write_impl(&t.args, depth + 1, out);
                    out.push(')');
                }
                _ => out.push_str(&t.text),
            }
        }
    }
    let mut out = String::new();
    write_impl(tokens, 0, &mut out);
    out
}

// --- Low-level CSS Syntax Level 3 lexer matching mercury/uss/uss.cc ---

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum CssTokKind {
    Ident,
    Function,
    AtKeyword,
    Hash,
    IdHash,
    QuotedString,
    BadString,
    UnquotedUrl,
    BadUrl,
    Delim,
    Number,
    Percentage,
    Dimension,
    WhiteSpace,
    Comment,
    Cdo,
    Cdc,
    Colon,
    Semicolon,
    Comma,
    OpenSquare,
    CloseSquare,
    OpenParen,
    CloseParen,
    OpenCurly,
    CloseCurly,
}

#[derive(Debug, Clone)]
struct CssTok {
    kind: CssTokKind,
    text: String,
    number: f32,
    int_value: Option<i32>,
    unit: String,
}

impl CssTok {
    fn simple(kind: CssTokKind) -> Self {
        Self {
            kind,
            text: String::new(),
            number: 0.0,
            int_value: None,
            unit: String::new(),
        }
    }
    fn with_text(kind: CssTokKind, text: String) -> Self {
        Self {
            kind,
            text,
            number: 0.0,
            int_value: None,
            unit: String::new(),
        }
    }
}

const DELIM_SEMICOLON: u8 = 1 << 0;
const DELIM_CURLY: u8 = 1 << 1;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum BlockType {
    None,
    Curly,
    Square,
    Paren,
}

fn opening_block_type(kind: CssTokKind) -> BlockType {
    match kind {
        CssTokKind::OpenCurly => BlockType::Curly,
        CssTokKind::OpenSquare => BlockType::Square,
        CssTokKind::OpenParen | CssTokKind::Function => BlockType::Paren,
        _ => BlockType::None,
    }
}

fn is_closing_of(kind: CssTokKind, block: BlockType) -> bool {
    matches!(
        (block, kind),
        (BlockType::Curly, CssTokKind::CloseCurly)
            | (BlockType::Square, CssTokKind::CloseSquare)
            | (BlockType::Paren, CssTokKind::CloseParen)
    )
}

fn matches_delimiter(kind: CssTokKind, delims: u8) -> bool {
    ((delims & DELIM_SEMICOLON) != 0 && kind == CssTokKind::Semicolon)
        || ((delims & DELIM_CURLY) != 0 && kind == CssTokKind::OpenCurly)
}

fn is_newline(b: u8) -> bool {
    matches!(b, b'\n' | b'\r' | b'\x0C')
}

fn is_css_ws(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | b'\r' | b'\x0C')
}

fn is_non_printable(cp: u32) -> bool {
    cp <= 0x08 || cp == 0x0B || (0x0E..=0x1F).contains(&cp) || cp == 0x7F
}

fn is_ident_start(ch: char) -> bool {
    ch.is_ascii_alphabetic() || ch == '_' || (ch as u32) >= 0x80
}

fn is_ident_char(ch: char) -> bool {
    is_ident_start(ch) || ch.is_ascii_digit() || ch == '-'
}

const CSS_WS_CHARS: [char; 6] = [' ', '\t', '\n', '\r', '\x0C', '\x0B'];

fn trim_css_ws(s: &str) -> &str {
    s.trim_matches(CSS_WS_CHARS)
}

fn number_text(value: f32, int_value: Option<i32>) -> String {
    if let Some(i) = int_value {
        i.to_string()
    } else {
        format!("{value}")
    }
}

struct CssParser<'a> {
    input: &'a str,
    pos: usize,
    line: u32,
    at_start_of: BlockType,
    stop_before_close: BlockType,
    stop_delimiters: u8,
}

impl<'a> CssParser<'a> {
    fn new(input: &'a str) -> Self {
        let stripped = input.strip_prefix('\u{FEFF}').unwrap_or(input);
        Self {
            input: stripped,
            pos: 0,
            line: 1,
            at_start_of: BlockType::None,
            stop_before_close: BlockType::None,
            stop_delimiters: 0,
        }
    }

    fn bytes(&self) -> &[u8] {
        self.input.as_bytes()
    }

    fn slice(&self, from: usize, to: usize) -> &'a str {
        if from > to || to > self.input.len() {
            ""
        } else {
            &self.input[from..to]
        }
    }

    fn slice_from(&self, from: usize) -> &'a str {
        self.slice(from, self.pos)
    }

    fn next(&mut self) -> Option<CssTok> {
        self.next_internal(true, true)
    }

    fn next_including_ws(&mut self) -> Option<CssTok> {
        self.next_internal(false, true)
    }

    fn next_including_ws_and_comments(&mut self) -> Option<CssTok> {
        self.next_internal(false, false)
    }

    fn consume_until(&mut self, delims: u8) {
        let saved = self.stop_delimiters;
        self.stop_delimiters = saved | delims;
        while self.next().is_some() {}
        self.stop_delimiters = saved;
    }

    fn parse_nested_block<F: FnOnce(&mut Self)>(&mut self, f: F) -> bool {
        let block = self.at_start_of;
        if block == BlockType::None {
            return false;
        }
        self.at_start_of = BlockType::None;
        let saved_close = self.stop_before_close;
        let saved_delims = self.stop_delimiters;
        self.stop_before_close = block;
        self.stop_delimiters = 0;

        f(self);

        if self.at_start_of != BlockType::None {
            let sub = self.at_start_of;
            self.at_start_of = BlockType::None;
            self.skip_block(sub);
        }
        self.skip_block(block);

        self.stop_before_close = saved_close;
        self.stop_delimiters = saved_delims;
        true
    }

    fn next_internal(&mut self, skip_ws: bool, skip_comments: bool) -> Option<CssTok> {
        if self.at_start_of != BlockType::None {
            let block = self.at_start_of;
            self.at_start_of = BlockType::None;
            self.skip_block(block);
        }
        loop {
            let saved_pos = self.pos;
            let saved_line = self.line;
            let tok = self.lex_next_raw()?;
            if skip_ws && tok.kind == CssTokKind::WhiteSpace {
                continue;
            }
            if skip_comments && tok.kind == CssTokKind::Comment {
                continue;
            }
            if is_closing_of(tok.kind, self.stop_before_close)
                || matches_delimiter(tok.kind, self.stop_delimiters)
            {
                self.pos = saved_pos;
                self.line = saved_line;
                return None;
            }
            self.at_start_of = opening_block_type(tok.kind);
            return Some(tok);
        }
    }

    fn skip_block(&mut self, block: BlockType) {
        let mut stack = vec![block];
        while let Some(&top) = stack.last() {
            let Some(tok) = self.lex_next_raw() else {
                break;
            };
            let open = opening_block_type(tok.kind);
            if open != BlockType::None {
                stack.push(open);
            } else if is_closing_of(tok.kind, top) {
                stack.pop();
            }
        }
    }

    fn advance_newline(&mut self) {
        let b = self.input.as_bytes();
        if self.pos >= b.len() {
            return;
        }
        if b[self.pos] == b'\r' {
            self.pos += 1;
            if self.pos < b.len() && b[self.pos] == b'\n' {
                self.pos += 1;
            }
            self.line += 1;
        } else if b[self.pos] == b'\n' || b[self.pos] == b'\x0C' {
            self.pos += 1;
            self.line += 1;
        }
    }

    fn peek_char_at(&self, p: usize) -> Option<(char, usize)> {
        let rest = self.input.get(p..)?;
        let ch = rest.chars().next()?;
        Some((ch, ch.len_utf8()))
    }

    fn starts_with_valid_escape(&self, p: usize) -> bool {
        let b = self.bytes();
        if p >= b.len() || b[p] != b'\\' {
            return false;
        }
        if p + 1 >= b.len() {
            return true;
        }
        !is_newline(b[p + 1])
    }

    fn would_start_ident(&self, p: usize) -> bool {
        let b = self.bytes();
        if p >= b.len() {
            return false;
        }
        let c0 = b[p];
        if c0 == b'-' {
            if p + 1 >= b.len() {
                return false;
            }
            let c1 = b[p + 1];
            if c1 == b'-' {
                return true;
            }
            if c1 == b'\\' {
                return self.starts_with_valid_escape(p + 1);
            }
            return self
                .peek_char_at(p + 1)
                .is_some_and(|(ch, _)| is_ident_start(ch));
        }
        if c0 == b'\\' {
            return self.starts_with_valid_escape(p);
        }
        self.peek_char_at(p)
            .is_some_and(|(ch, _)| is_ident_start(ch))
    }

    fn would_start_number(&self, p: usize) -> bool {
        let b = self.bytes();
        if p >= b.len() {
            return false;
        }
        let c0 = b[p];
        if c0.is_ascii_digit() {
            return true;
        }
        if c0 == b'.' {
            return p + 1 < b.len() && b[p + 1].is_ascii_digit();
        }
        if c0 == b'+' || c0 == b'-' {
            if p + 1 < b.len() && b[p + 1].is_ascii_digit() {
                return true;
            }
            if p + 2 < b.len() && b[p + 1] == b'.' && b[p + 2].is_ascii_digit() {
                return true;
            }
        }
        false
    }

    fn consume_escape(&mut self, out: &mut String) {
        let b = self.bytes();
        if self.pos >= b.len() {
            out.push('\u{FFFD}');
            return;
        }
        let c = b[self.pos];
        if c.is_ascii_hexdigit() {
            let mut cp: u32 = 0;
            let mut digits = 0;
            while self.pos < self.bytes().len() && digits < 6 {
                let ch = self.bytes()[self.pos];
                let Some(v) = (ch as char).to_digit(16) else {
                    break;
                };
                cp = (cp << 4) | v;
                self.pos += 1;
                digits += 1;
            }
            if self.pos < self.bytes().len() && is_css_ws(self.bytes()[self.pos]) {
                if is_newline(self.bytes()[self.pos]) {
                    self.advance_newline();
                } else {
                    self.pos += 1;
                }
            }
            if cp == 0 {
                out.push('\u{FFFD}');
            } else {
                out.push(char::from_u32(cp).unwrap_or('\u{FFFD}'));
            }
            return;
        }
        if is_newline(c) {
            self.advance_newline();
            out.push('\u{FFFD}');
            return;
        }
        if let Some((ch, len)) = self.peek_char_at(self.pos) {
            self.pos += len;
            out.push(ch);
        }
    }

    fn consume_ident(&mut self) -> String {
        let mut out = String::new();
        while self.pos < self.bytes().len() {
            if self.bytes()[self.pos] == b'\\' {
                if !self.starts_with_valid_escape(self.pos) {
                    break;
                }
                self.pos += 1;
                self.consume_escape(&mut out);
                continue;
            }
            let Some((ch, len)) = self.peek_char_at(self.pos) else {
                break;
            };
            if !is_ident_char(ch) {
                break;
            }
            self.pos += len;
            out.push(ch);
        }
        out
    }

    fn consume_string(&mut self, quote: u8) -> CssTok {
        self.pos += 1;
        let mut out = String::new();
        while self.pos < self.bytes().len() {
            let c = self.bytes()[self.pos];
            if c == quote {
                self.pos += 1;
                return CssTok::with_text(CssTokKind::QuotedString, out);
            }
            if is_newline(c) {
                return CssTok::simple(CssTokKind::BadString);
            }
            if c == b'\\' {
                self.pos += 1;
                if self.pos >= self.bytes().len() {
                    break;
                }
                if is_newline(self.bytes()[self.pos]) {
                    self.advance_newline();
                } else {
                    self.consume_escape(&mut out);
                }
                continue;
            }
            if let Some((ch, len)) = self.peek_char_at(self.pos) {
                self.pos += len;
                out.push(ch);
            }
        }
        CssTok::with_text(CssTokKind::QuotedString, out)
    }

    fn consume_bad_url_remnants(&mut self) {
        let mut discard = String::new();
        while self.pos < self.bytes().len() {
            let c = self.bytes()[self.pos];
            if c == b')' {
                self.pos += 1;
                return;
            }
            if c == b'\\' && self.starts_with_valid_escape(self.pos) {
                self.pos += 1;
                self.consume_escape(&mut discard);
                discard.clear();
                continue;
            }
            if is_newline(c) {
                self.advance_newline();
            } else {
                self.pos += 1;
            }
        }
    }

    fn consume_unquoted_url(&mut self) -> CssTok {
        while self.pos < self.bytes().len() && is_css_ws(self.bytes()[self.pos]) {
            if is_newline(self.bytes()[self.pos]) {
                self.advance_newline();
            } else {
                self.pos += 1;
            }
        }
        let mut out = String::new();
        while self.pos < self.bytes().len() {
            let c = self.bytes()[self.pos];
            if c == b')' {
                self.pos += 1;
                return CssTok::with_text(CssTokKind::UnquotedUrl, out);
            }
            if is_css_ws(c) {
                while self.pos < self.bytes().len() && is_css_ws(self.bytes()[self.pos]) {
                    if is_newline(self.bytes()[self.pos]) {
                        self.advance_newline();
                    } else {
                        self.pos += 1;
                    }
                }
                if self.pos >= self.bytes().len() {
                    return CssTok::with_text(CssTokKind::UnquotedUrl, out);
                }
                if self.bytes()[self.pos] == b')' {
                    self.pos += 1;
                    return CssTok::with_text(CssTokKind::UnquotedUrl, out);
                }
                self.consume_bad_url_remnants();
                return CssTok::simple(CssTokKind::BadUrl);
            }
            if matches!(c, b'"' | b'\'' | b'(') {
                self.consume_bad_url_remnants();
                return CssTok::simple(CssTokKind::BadUrl);
            }
            if c == b'\\' {
                if !self.starts_with_valid_escape(self.pos) {
                    self.consume_bad_url_remnants();
                    return CssTok::simple(CssTokKind::BadUrl);
                }
                self.pos += 1;
                self.consume_escape(&mut out);
                continue;
            }
            if let Some((ch, len)) = self.peek_char_at(self.pos) {
                if is_non_printable(ch as u32) {
                    self.consume_bad_url_remnants();
                    return CssTok::simple(CssTokKind::BadUrl);
                }
                self.pos += len;
                out.push(ch);
            }
        }
        CssTok::with_text(CssTokKind::UnquotedUrl, out)
    }

    fn consume_ident_like(&mut self) -> CssTok {
        let name = self.consume_ident();
        if self.pos < self.bytes().len() && self.bytes()[self.pos] == b'(' {
            self.pos += 1;
            if name.eq_ignore_ascii_case("url") {
                let mut peek = self.pos;
                while peek < self.bytes().len() && is_css_ws(self.bytes()[peek]) {
                    peek += 1;
                }
                if peek < self.bytes().len()
                    && (self.bytes()[peek] == b'"' || self.bytes()[peek] == b'\'')
                {
                    return CssTok::with_text(CssTokKind::Function, name);
                }
                return self.consume_unquoted_url();
            }
            return CssTok::with_text(CssTokKind::Function, name);
        }
        CssTok::with_text(CssTokKind::Ident, name)
    }

    fn consume_numeric(&mut self) -> CssTok {
        let start = self.pos;
        let mut is_int = true;
        if self.pos < self.bytes().len()
            && (self.bytes()[self.pos] == b'+' || self.bytes()[self.pos] == b'-')
        {
            self.pos += 1;
        }
        while self.pos < self.bytes().len() && self.bytes()[self.pos].is_ascii_digit() {
            self.pos += 1;
        }
        if self.pos + 1 < self.bytes().len()
            && self.bytes()[self.pos] == b'.'
            && self.bytes()[self.pos + 1].is_ascii_digit()
        {
            is_int = false;
            self.pos += 2;
            while self.pos < self.bytes().len() && self.bytes()[self.pos].is_ascii_digit() {
                self.pos += 1;
            }
        }
        if self.pos < self.bytes().len()
            && (self.bytes()[self.pos] == b'e' || self.bytes()[self.pos] == b'E')
        {
            let mut epos = self.pos + 1;
            if epos < self.bytes().len()
                && (self.bytes()[epos] == b'+' || self.bytes()[epos] == b'-')
            {
                epos += 1;
            }
            if epos < self.bytes().len() && self.bytes()[epos].is_ascii_digit() {
                is_int = false;
                self.pos = epos + 1;
                while self.pos < self.bytes().len() && self.bytes()[self.pos].is_ascii_digit() {
                    self.pos += 1;
                }
            }
        }
        let num_str = &self.input[start..self.pos];
        let int_value = if is_int {
            num_str.parse::<i32>().ok()
        } else {
            None
        };
        let value = num_str.parse::<f64>().unwrap_or(0.0) as f32;

        if self.would_start_ident(self.pos) {
            let unit = self.consume_ident();
            return CssTok {
                kind: CssTokKind::Dimension,
                text: String::new(),
                number: value,
                int_value,
                unit,
            };
        }
        if self.pos < self.bytes().len() && self.bytes()[self.pos] == b'%' {
            self.pos += 1;
            return CssTok {
                kind: CssTokKind::Percentage,
                text: String::new(),
                number: value,
                int_value,
                unit: String::new(),
            };
        }
        CssTok {
            kind: CssTokKind::Number,
            text: String::new(),
            number: value,
            int_value,
            unit: String::new(),
        }
    }

    fn lex_next_raw(&mut self) -> Option<CssTok> {
        if self.pos >= self.bytes().len() {
            return None;
        }
        let c = self.bytes()[self.pos];
        // Comments
        if c == b'/' && self.pos + 1 < self.bytes().len() && self.bytes()[self.pos + 1] == b'*' {
            self.pos += 2;
            while self.pos < self.bytes().len() {
                if self.bytes()[self.pos] == b'*'
                    && self.pos + 1 < self.bytes().len()
                    && self.bytes()[self.pos + 1] == b'/'
                {
                    self.pos += 2;
                    break;
                }
                if is_newline(self.bytes()[self.pos]) {
                    self.advance_newline();
                } else {
                    self.pos += 1;
                }
            }
            return Some(CssTok::simple(CssTokKind::Comment));
        }
        // Whitespace
        if is_css_ws(c) {
            while self.pos < self.bytes().len() && is_css_ws(self.bytes()[self.pos]) {
                if is_newline(self.bytes()[self.pos]) {
                    self.advance_newline();
                } else {
                    self.pos += 1;
                }
            }
            return Some(CssTok::simple(CssTokKind::WhiteSpace));
        }

        match c {
            b'"' | b'\'' => return Some(self.consume_string(c)),
            b'#' => {
                self.pos += 1;
                if let Some((ch, _)) = self.peek_char_at(self.pos)
                    && (is_ident_char(ch) || self.starts_with_valid_escape(self.pos))
                {
                    let is_id = self.would_start_ident(self.pos);
                    let val = self.consume_ident();
                    return Some(CssTok::with_text(
                        if is_id {
                            CssTokKind::IdHash
                        } else {
                            CssTokKind::Hash
                        },
                        val,
                    ));
                }
                return Some(CssTok::with_text(CssTokKind::Delim, "#".into()));
            }
            b'(' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::OpenParen));
            }
            b')' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::CloseParen));
            }
            b'[' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::OpenSquare));
            }
            b']' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::CloseSquare));
            }
            b'{' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::OpenCurly));
            }
            b'}' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::CloseCurly));
            }
            b',' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::Comma));
            }
            b':' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::Colon));
            }
            b';' => {
                self.pos += 1;
                return Some(CssTok::simple(CssTokKind::Semicolon));
            }
            b'+' => {
                if self.would_start_number(self.pos) {
                    return Some(self.consume_numeric());
                }
                self.pos += 1;
                return Some(CssTok::with_text(CssTokKind::Delim, "+".into()));
            }
            b'-' => {
                if self.would_start_number(self.pos) {
                    return Some(self.consume_numeric());
                }
                if self.pos + 2 < self.bytes().len()
                    && self.bytes()[self.pos + 1] == b'-'
                    && self.bytes()[self.pos + 2] == b'>'
                {
                    self.pos += 3;
                    return Some(CssTok::simple(CssTokKind::Cdc));
                }
                if self.would_start_ident(self.pos) {
                    return Some(self.consume_ident_like());
                }
                self.pos += 1;
                return Some(CssTok::with_text(CssTokKind::Delim, "-".into()));
            }
            b'.' => {
                if self.would_start_number(self.pos) {
                    return Some(self.consume_numeric());
                }
                self.pos += 1;
                return Some(CssTok::with_text(CssTokKind::Delim, ".".into()));
            }
            b'<' => {
                if self.pos + 3 < self.bytes().len()
                    && self.bytes()[self.pos + 1] == b'!'
                    && self.bytes()[self.pos + 2] == b'-'
                    && self.bytes()[self.pos + 3] == b'-'
                {
                    self.pos += 4;
                    return Some(CssTok::simple(CssTokKind::Cdo));
                }
                self.pos += 1;
                return Some(CssTok::with_text(CssTokKind::Delim, "<".into()));
            }
            b'@' => {
                self.pos += 1;
                if self.would_start_ident(self.pos) {
                    return Some(CssTok::with_text(CssTokKind::AtKeyword, self.consume_ident()));
                }
                return Some(CssTok::with_text(CssTokKind::Delim, "@".into()));
            }
            b'\\' => {
                if self.starts_with_valid_escape(self.pos) {
                    return Some(self.consume_ident_like());
                }
                self.pos += 1;
                return Some(CssTok::with_text(CssTokKind::Delim, "\\".into()));
            }
            _ => {}
        }

        if c.is_ascii_digit() {
            return Some(self.consume_numeric());
        }
        if let Some((ch, len)) = self.peek_char_at(self.pos) {
            if is_ident_start(ch) {
                return Some(self.consume_ident_like());
            }
            self.pos += len;
            return Some(CssTok::with_text(CssTokKind::Delim, ch.to_string()));
        }
        None
    }
}

fn tokenize_value_impl(parser: &mut CssParser<'_>, depth: u32, out: &mut Vec<StyleToken>) {
    if depth >= MAX_CSS_NESTING {
        return;
    }
    while let Some(tok) = parser.next() {
        match tok.kind {
            CssTokKind::Ident => out.push(StyleToken {
                kind: StyleTokenKind::Ident,
                text: tok.text,
                number: 0.0,
                unit: String::new(),
                args: Vec::new(),
            }),
            CssTokKind::Number => out.push(StyleToken {
                kind: StyleTokenKind::Number,
                text: number_text(tok.number, tok.int_value),
                number: tok.number,
                unit: String::new(),
                args: Vec::new(),
            }),
            CssTokKind::Percentage => {
                let num = tok.int_value.map_or(tok.number, |i| i as f32);
                let mut text = number_text(num, tok.int_value);
                text.push('%');
                out.push(StyleToken {
                    kind: StyleTokenKind::Percentage,
                    text,
                    number: num,
                    unit: String::new(),
                    args: Vec::new(),
                });
            }
            CssTokKind::Dimension => {
                let unit = tok.unit.to_ascii_lowercase();
                let mut text = number_text(tok.number, tok.int_value);
                text.push_str(&unit);
                out.push(StyleToken {
                    kind: StyleTokenKind::Dimension,
                    text,
                    number: tok.number,
                    unit,
                    args: Vec::new(),
                });
            }
            CssTokKind::Hash | CssTokKind::IdHash => out.push(StyleToken {
                kind: StyleTokenKind::Hash,
                text: tok.text,
                number: 0.0,
                unit: String::new(),
                args: Vec::new(),
            }),
            CssTokKind::QuotedString => out.push(StyleToken {
                kind: StyleTokenKind::String,
                text: tok.text,
                number: 0.0,
                unit: String::new(),
                args: Vec::new(),
            }),
            CssTokKind::Comma => out.push(StyleToken {
                kind: StyleTokenKind::Comma,
                text: ",".into(),
                number: 0.0,
                unit: String::new(),
                args: Vec::new(),
            }),
            CssTokKind::Function => {
                let name = tok.text.to_ascii_lowercase();
                let mut args = Vec::new();
                parser.parse_nested_block(|inner| {
                    if name == "url" || name == "resource" {
                        let entry = inner.pos;
                        let mut first: Option<(usize, CssTok)> = None;
                        while let Some(next) = {
                            let at = inner.pos;
                            inner.next_including_ws_and_comments().map(|t| (at, t))
                        } {
                            if matches!(next.1.kind, CssTokKind::WhiteSpace | CssTokKind::Comment) {
                                continue;
                            }
                            first = Some(next);
                            break;
                        }
                        if let Some((_, first_tok)) = first.as_ref()
                            && first_tok.kind == CssTokKind::QuotedString
                        {
                            args.push(StyleToken {
                                kind: StyleTokenKind::String,
                                text: first_tok.text.clone(),
                                number: 0.0,
                                unit: String::new(),
                                args: Vec::new(),
                            });
                            tokenize_value_impl(inner, depth + 1, &mut args);
                        } else {
                            let from = first.map_or(entry, |(at, _)| at);
                            while inner.next().is_some() {}
                            let raw = trim_css_ws(inner.slice(from, inner.pos)).to_string();
                            args.push(StyleToken {
                                kind: StyleTokenKind::String,
                                text: raw,
                                number: 0.0,
                                unit: String::new(),
                                args: Vec::new(),
                            });
                        }
                    } else {
                        tokenize_value_impl(inner, depth + 1, &mut args);
                    }
                });
                out.push(StyleToken {
                    kind: StyleTokenKind::Function,
                    text: name,
                    number: 0.0,
                    unit: String::new(),
                    args,
                });
            }
            CssTokKind::UnquotedUrl => out.push(StyleToken {
                kind: StyleTokenKind::Function,
                text: "url".into(),
                number: 0.0,
                unit: String::new(),
                args: vec![StyleToken {
                    kind: StyleTokenKind::String,
                    text: tok.text,
                    number: 0.0,
                    unit: String::new(),
                    args: Vec::new(),
                }],
            }),
            _ => {}
        }
    }
}

/// Tokenizes a USS declaration value string into structured tokens.
pub fn tokenize_style_value(text: &str) -> Vec<StyleToken> {
    let mut parser = CssParser::new(text);
    let mut out = Vec::new();
    tokenize_value_impl(&mut parser, 0, &mut out);
    out
}

fn describe_css_tok(tok: &CssTok) -> String {
    match tok.kind {
        CssTokKind::Ident => tok.text.clone(),
        CssTokKind::Number => number_text(tok.number, tok.int_value),
        CssTokKind::Percentage => format!("{}", tok.number),
        CssTokKind::Dimension => format!("{}{}", tok.number, tok.unit),
        CssTokKind::Hash | CssTokKind::IdHash => format!("#{}", tok.text),
        CssTokKind::QuotedString => format!("\"{}\"", tok.text),
        CssTokKind::Delim => tok.text.clone(),
        CssTokKind::Colon => ":".into(),
        CssTokKind::Comma => ",".into(),
        CssTokKind::Semicolon => ";".into(),
        CssTokKind::Function => format!("{}(", tok.text),
        CssTokKind::OpenCurly => "{".into(),
        CssTokKind::OpenSquare => "[".into(),
        CssTokKind::OpenParen => "(".into(),
        CssTokKind::UnquotedUrl => format!("url({})", tok.text),
        _ => "token".into(),
    }
}

// ============================================================================
// USS Selectors, Rules, Declarations, Document
// ============================================================================

/// One simple selector part (`Type#name.cls1.cls2:hover`).
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct SimpleSelector {
    pub type_name: String,
    pub name: String,
    pub classes: Vec<String>,
    pub pseudo: u32,
    pub not_pseudo: u32,
}

/// Combinator between adjacent `SimpleSelector` parts.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum SelectorCombinator {
    Descendant,
    Child,
}

impl SelectorCombinator {
    const fn to_fbs(self) -> fbs::SelectorCombinator {
        match self {
            Self::Descendant => fbs::SelectorCombinator::Descendant,
            Self::Child => fbs::SelectorCombinator::Child,
        }
    }
}

/// Complex USS selector (`#panel > Label.title:hover`) with specificity.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ComplexSelector {
    pub parts: Vec<SimpleSelector>,
    pub combinators: Vec<SelectorCombinator>,
    pub specificity: i32,
    pub text: String,
}

/// Parses a single USS selector (no top-level commas).
pub fn parse_selector(text: &str) -> Result<ComplexSelector, String> {
    let mut parser = CssParser::new(text);
    let mut parts: Vec<SimpleSelector> = Vec::new();
    let mut combinators: Vec<SelectorCombinator> = Vec::new();
    let trimmed_text = trim_css_ws(text).to_string();

    let mut pending_child = false;
    let mut trailing_space = false;

    loop {
        let mut had_space = trailing_space;
        trailing_space = false;
        let mut first: Option<CssTok> = None;
        while let Some(tok) = parser.next_including_ws() {
            if tok.kind == CssTokKind::WhiteSpace {
                had_space = true;
            } else if tok.kind == CssTokKind::Delim && tok.text == ">" {
                pending_child = true;
            } else {
                first = Some(tok);
                break;
            }
        }
        let Some(first_tok) = first else {
            break;
        };

        if !parts.is_empty() {
            if !had_space && !pending_child {
                return Err("unexpected character".into());
            }
            combinators.push(if pending_child {
                SelectorCombinator::Child
            } else {
                SelectorCombinator::Descendant
            });
        }
        pending_child = false;

        let mut part = SimpleSelector::default();
        let mut token = first_tok;
        loop {
            match token.kind {
                CssTokKind::Ident => part.type_name = token.text,
                CssTokKind::Hash | CssTokKind::IdHash => part.name = token.text,
                CssTokKind::Delim => {
                    if token.text == "*" {
                        part.type_name = "*".into();
                    } else if token.text == "." {
                        let Some(cls) = parser.next_including_ws() else {
                            return Err("expected a class name after '.'".into());
                        };
                        if cls.kind != CssTokKind::Ident {
                            return Err("expected a class name after '.'".into());
                        }
                        part.classes.push(cls.text);
                    } else if token.text == "#" {
                        return Err("expected a name after '#'".into());
                    } else {
                        return Err(format!("unexpected '{}' in selector", describe_css_tok(&token)));
                    }
                }
                CssTokKind::Colon => {
                    let Some(pseudo_tok) = parser.next_including_ws() else {
                        return Err("unknown pseudo-class :".into());
                    };
                    if pseudo_tok.kind == CssTokKind::Colon {
                        return Err("pseudo-elements are not supported".into());
                    }
                    if pseudo_tok.kind == CssTokKind::Ident {
                        match pseudo_tok.text.to_ascii_lowercase().as_str() {
                            "hover" => part.pseudo |= PSEUDO_HOVER,
                            "active" => part.pseudo |= PSEUDO_ACTIVE,
                            "inactive" => part.not_pseudo |= PSEUDO_ACTIVE,
                            "focus" => part.pseudo |= PSEUDO_FOCUS,
                            "checked" => part.pseudo |= PSEUDO_CHECKED,
                            "disabled" => part.pseudo |= PSEUDO_DISABLED,
                            "enabled" => part.not_pseudo |= PSEUDO_DISABLED,
                            "root" => part.pseudo |= PSEUDO_ROOT,
                            other => return Err(format!("unknown pseudo-class :{other}")),
                        }
                    } else {
                        return Err(format!(
                            "unknown pseudo-class :{}",
                            describe_css_tok(&pseudo_tok)
                        ));
                    }
                }
                CssTokKind::OpenSquare => return Err("attribute selectors are not supported".into()),
                _ => {
                    return Err(format!("unexpected '{}' in selector", describe_css_tok(&token)));
                }
            }

            let Some(next) = parser.next_including_ws() else {
                break;
            };
            if next.kind == CssTokKind::WhiteSpace {
                trailing_space = true;
                break;
            }
            if next.kind == CssTokKind::Delim && next.text == ">" {
                pending_child = true;
                break;
            }
            token = next;
        }

        parts.push(part);
        if parts.len() > MAX_SELECTOR_PARTS {
            return Err("selector has too many parts".into());
        }
    }

    if parts.is_empty() {
        return Err("empty selector".into());
    }
    if pending_child || combinators.len() + 1 != parts.len() {
        return Err("selector ends with a combinator".into());
    }

    let mut ids: i32 = 0;
    let mut classes: i32 = 0;
    let mut types: i32 = 0;
    for part in &parts {
        if !part.name.is_empty() {
            ids += 1;
        }
        classes += part.classes.len() as i32
            + part.pseudo.count_ones() as i32
            + part.not_pseudo.count_ones() as i32;
        if !part.type_name.is_empty() && part.type_name != "*" {
            types += 1;
        }
    }
    let specificity = ids * 10000 + classes * 100 + types;

    Ok(ComplexSelector {
        parts,
        combinators,
        specificity,
        text: trimmed_text,
    })
}

/// Validates a comma-separated list of USS selectors (`UIBuilder::ValidateSelectorList`).
pub fn validate_selector_list(text: &str) -> Result<Vec<ComplexSelector>, String> {
    if text.is_empty() {
        return Err("empty selector".into());
    }
    let mut out = Vec::new();
    for part in text.split(',') {
        out.push(parse_selector(part)?);
    }
    Ok(out)
}

/// A single USS declaration (`property: value;`).
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct UssDeclaration {
    pub property: String,
    pub value: String,
    pub tokens: Vec<StyleToken>,
    pub line: i32,
}

/// Alias matching C++ `StyleDeclaration`.
pub type StyleDeclaration = UssDeclaration;

/// A USS rule (`selector1, selector2 { decls... }`).
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct UssRule {
    pub selectors: Vec<ComplexSelector>,
    pub declarations: Vec<UssDeclaration>,
    pub line: i32,
}

/// Alias matching C++ `StyleRule`.
pub type StyleRule = UssRule;

impl UssRule {
    /// Returns the comma-joined selector text (`StyleRule::SelectorText`).
    pub fn selector_text(&self) -> String {
        self.selectors
            .iter()
            .map(|s| s.text.as_str())
            .collect::<Vec<_>>()
            .join(", ")
    }

    /// Finds a declaration by exact property name.
    pub fn find(&self, property: &str) -> Option<&UssDeclaration> {
        self.declarations.iter().find(|d| d.property == property)
    }

    /// Sets or appends a declaration, re-tokenizing `value`.
    pub fn set_declaration(&mut self, property: &str, value: &str) {
        for d in &mut self.declarations {
            if d.property == property {
                d.value = value.to_string();
                d.tokens = tokenize_style_value(value);
                return;
            }
        }
        self.declarations.push(UssDeclaration {
            property: property.to_string(),
            value: value.to_string(),
            tokens: tokenize_style_value(value),
            line: 0,
        });
    }

    /// Removes all declarations matching `property`.
    pub fn remove_declaration(&mut self, property: &str) {
        self.declarations.retain(|d| d.property != property);
    }
}

/// Parse diagnostic from a `.uss` stylesheet.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct UssParseError {
    pub line: i32,
    pub message: String,
}

/// Parsed `.uss` stylesheet document (`StyleSheet` in C++).
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct UssDocument {
    pub path: String,
    pub imports: Vec<String>,
    pub rules: Vec<UssRule>,
}

/// Alias matching C++ `StyleSheet`.
pub type StyleSheet = UssDocument;

fn strip_important(value: &mut String) {
    let trimmed = value.trim_end_matches(CSS_WS_CHARS);
    if let Some(bang) = trimmed.rfind('!')
        && trim_css_ws(&trimmed[bang + 1..]).eq_ignore_ascii_case("important")
    {
        let cleaned = trimmed[..bang].trim_end_matches(CSS_WS_CHARS).to_string();
        *value = cleaned;
    }
}

fn skip_to_semicolon(body: &mut CssParser<'_>) {
    while let Some(tok) = body.next_including_ws_and_comments() {
        if tok.kind == CssTokKind::Semicolon {
            return;
        }
    }
}

fn parse_declaration_list(body: &mut CssParser<'_>, out: &mut Vec<UssDeclaration>) {
    loop {
        let mut decl_line = 0;
        let mut name = String::new();
        let mut got_name = false;
        while !got_name {
            decl_line = body.line as i32;
            let Some(tok) = body.next_including_ws_and_comments() else {
                return;
            };
            match tok.kind {
                CssTokKind::Ident => {
                    name = tok.text;
                    got_name = true;
                }
                CssTokKind::WhiteSpace | CssTokKind::Comment | CssTokKind::Semicolon => continue,
                _ => skip_to_semicolon(body),
            }
        }
        let Some(colon) = body.next() else {
            return;
        };
        if colon.kind != CssTokKind::Colon {
            if colon.kind != CssTokKind::Semicolon {
                skip_to_semicolon(body);
            }
            continue;
        }
        let value_start = body.pos;
        body.consume_until(DELIM_SEMICOLON);
        let mut value = trim_css_ws(body.slice_from(value_start)).to_string();
        strip_important(&mut value);
        let tokens = tokenize_style_value(&value);
        out.push(UssDeclaration {
            property: name,
            value,
            tokens,
            line: decl_line,
        });
    }
}

/// Parses an inline `style="a: b; c: d;"` attribute into declarations.
pub fn parse_inline_style(text: &str) -> Vec<UssDeclaration> {
    let mut parser = CssParser::new(text);
    let mut out = Vec::new();
    parse_declaration_list(&mut parser, &mut out);
    for d in &mut out {
        if !d.property.starts_with("--") {
            d.property = d.property.to_ascii_lowercase();
        }
    }
    out
}

fn is_shorthand(property: &str) -> bool {
    matches!(
        property,
        "margin"
            | "padding"
            | "border-width"
            | "border-color"
            | "border-radius"
            | "flex"
            | "transition"
            | "-unity-text-outline"
    )
}

fn has_unsupported_unit(tokens: &[StyleToken]) -> Option<&str> {
    for t in tokens {
        if t.kind == StyleTokenKind::Dimension && (t.unit == "em" || t.unit == "rem") {
            return Some(&t.unit);
        }
        if let Some(u) = has_unsupported_unit(&t.args) {
            return Some(u);
        }
    }
    None
}

impl UssDocument {
    /// Parses a `.uss` stylesheet, returning the document and any diagnostics.
    pub fn parse(text: &str, path: impl Into<String>) -> (Self, Vec<UssParseError>) {
        let mut sheet = Self {
            path: path.into(),
            imports: Vec::new(),
            rules: Vec::new(),
        };
        let mut errors = Vec::new();
        let mut parser = CssParser::new(text);

        loop {
            // Next significant token (skip whitespace & comments)
            let sig = loop {
                let line = parser.line as i32;
                let start = parser.pos;
                let Some(tok) = parser.next_including_ws_and_comments() else {
                    break None;
                };
                if matches!(tok.kind, CssTokKind::WhiteSpace | CssTokKind::Comment) {
                    continue;
                }
                break Some((line, start, tok));
            };
            let Some((line, start, tok)) = sig else {
                break;
            };

            match tok.kind {
                CssTokKind::AtKeyword => {
                    let name = tok.text.to_ascii_lowercase();
                    let val_start = parser.pos;
                    parser.consume_until(DELIM_SEMICOLON | DELIM_CURLY);
                    let raw_val = trim_css_ws(parser.slice_from(val_start)).to_string();
                    if name == "import" {
                        let toks = tokenize_style_value(&raw_val);
                        if let Some(first) = toks.first() {
                            if let Some(resolved) = token_to_path(first, &sheet.path) {
                                sheet.imports.push(resolved);
                            } else {
                                errors.push(UssParseError {
                                    line,
                                    message: "@import needs url(\"...\") or a string".into(),
                                });
                            }
                        }
                    } else {
                        errors.push(UssParseError {
                            line,
                            message: format!("unsupported at-rule @{name}"),
                        });
                    }
                    // Consume remainder of at-rule
                    while let Some(t) = parser.next() {
                        match t.kind {
                            CssTokKind::Semicolon => break,
                            CssTokKind::OpenCurly => {
                                parser.parse_nested_block(|_| {});
                                break;
                            }
                            CssTokKind::OpenParen | CssTokKind::OpenSquare => {
                                parser.parse_nested_block(|_| {});
                            }
                            _ => {}
                        }
                    }
                }
                CssTokKind::OpenCurly => {
                    errors.push(UssParseError {
                        line,
                        message: "expected a selector before '{'".into(),
                    });
                    parser.parse_nested_block(|_| {});
                }
                CssTokKind::Semicolon => {}
                _ => {
                    parser.consume_until(DELIM_CURLY);
                    let selector_text = parser.slice_from(start).to_string();
                    if parser.next().is_none() {
                        errors.push(UssParseError {
                            line,
                            message: "expected '{'".into(),
                        });
                        continue;
                    }
                    let mut raw_decls = Vec::new();
                    parser.parse_nested_block(|body| {
                        parse_declaration_list(body, &mut raw_decls);
                    });

                    // Reject em/rem units
                    let mut bad_unit: Option<(i32, String)> = None;
                    for d in &raw_decls {
                        if let Some(u) = has_unsupported_unit(&d.tokens) {
                            bad_unit = Some((d.line, u.to_string()));
                            break;
                        }
                    }
                    if let Some((dline, unit)) = bad_unit {
                        errors.push(UssParseError {
                            line: dline,
                            message: format!("unsupported unit \"{unit}\""),
                        });
                        continue;
                    }

                    let mut selectors = Vec::new();
                    for part in selector_text.split(',') {
                        match parse_selector(part) {
                            Ok(sel) => selectors.push(sel),
                            Err(err) => errors.push(UssParseError {
                                line,
                                message: format!(
                                    "bad selector \"{}\": {err}",
                                    trim_css_ws(part)
                                ),
                            }),
                        }
                    }

                    let mut declarations = Vec::new();
                    for mut d in raw_decls {
                        if !d.property.starts_with("--") {
                            d.property = d.property.to_ascii_lowercase();
                        }
                        let custom = d.property.starts_with("--");
                        let shorthand = is_shorthand(&d.property);
                        if custom
                            || StylePropertyId::from_uss_name(&d.property).is_some()
                            || (shorthand && !expand_declaration(&d.property, &d.tokens).is_empty())
                        {
                            declarations.push(d);
                        } else if shorthand {
                            let prop = d.property.clone();
                            let dline = d.line;
                            declarations.push(d);
                            errors.push(UssParseError {
                                line: dline,
                                message: format!("invalid value for \"{prop}\""),
                            });
                        } else {
                            errors.push(UssParseError {
                                line: d.line,
                                message: format!("unknown property \"{}\"", d.property),
                            });
                        }
                    }

                    if !selectors.is_empty() {
                        sheet.rules.push(UssRule {
                            selectors,
                            declarations,
                            line,
                        });
                    }
                }
            }
        }

        errors.sort_by_key(|e| e.line);
        (sheet, errors)
    }

    /// Canonical `.uss` serialization matching `StyleSheet::Write()`.
    pub fn write(&self) -> String {
        let mut out = String::new();
        for import in &self.imports {
            let _ = writeln!(out, "@import url(\"{import}\");");
        }
        if !self.imports.is_empty() {
            out.push('\n');
        }
        for (i, rule) in self.rules.iter().enumerate() {
            let _ = writeln!(out, "{} {{", rule.selector_text());
            for d in &rule.declarations {
                let _ = writeln!(out, "    {}: {};", d.property, d.value);
            }
            out.push_str("}\n");
            if i + 1 < self.rules.len() {
                out.push('\n');
            }
        }
        out
    }

    /// Finds the first rule whose selector text matches `selector` (trimmed).
    pub fn find_rule(&self, selector: &str) -> Option<&UssRule> {
        let target = trim_css_ws(selector);
        self.rules.iter().find(|r| r.selector_text() == target)
    }

    /// Mutable lookup for `find_rule`.
    pub fn find_rule_mut(&mut self, selector: &str) -> Option<&mut UssRule> {
        let target = trim_css_ws(selector);
        self.rules.iter_mut().find(|r| r.selector_text() == target)
    }

    /// Appends a new rule parsed from a comma-separated selector string.
    pub fn add_rule(&mut self, selector: &str) -> &mut UssRule {
        let mut selectors = Vec::new();
        for part in selector.split(',') {
            if let Ok(sel) = parse_selector(part) {
                selectors.push(sel);
            }
        }
        self.rules.push(UssRule {
            selectors,
            declarations: Vec::new(),
            line: 0,
        });
        self.rules.last_mut().expect("just pushed")
    }

    /// Cooks this stylesheet in memory into a verified FlatBuffers
    /// `CookedStyleSheet` (`"MUSS"`) binary ready for `LoadCookedUi`.
    pub fn cook_to_fbs(&self) -> Vec<u8> {
        let mut fbb = FlatBufferBuilder::new();
        let source = make_resource_ref(&mut fbb, &self.path);
        let import_refs: Vec<_> = self
            .imports
            .iter()
            .map(|imp| make_resource_ref(&mut fbb, imp))
            .collect();
        let imports = if import_refs.is_empty() {
            None
        } else {
            Some(fbb.create_vector(&import_refs))
        };

        let mut fbs_rules = Vec::with_capacity(self.rules.len());
        for rule in &self.rules {
            let mut fbs_sels = Vec::with_capacity(rule.selectors.len());
            for sel in &rule.selectors {
                let mut fbs_parts = Vec::with_capacity(sel.parts.len());
                for p in &sel.parts {
                    let type_name = if p.type_name.is_empty() {
                        None
                    } else {
                        Some(fbb.create_string(&p.type_name))
                    };
                    let name = if p.name.is_empty() {
                        None
                    } else {
                        Some(fbb.create_string(&p.name))
                    };
                    let cls_strs: Vec<_> = p.classes.iter().map(|c| fbb.create_string(c)).collect();
                    let classes = if cls_strs.is_empty() {
                        None
                    } else {
                        Some(fbb.create_vector(&cls_strs))
                    };
                    fbs_parts.push(fbs::CookedSimpleSelector::create(
                        &mut fbb,
                        &fbs::CookedSimpleSelectorArgs {
                            type_name,
                            name,
                            classes,
                            pseudo: p.pseudo,
                            not_pseudo: p.not_pseudo,
                        },
                    ));
                }
                let parts_vec = fbb.create_vector(&fbs_parts);
                let combs: Vec<_> = sel.combinators.iter().map(|c| c.to_fbs()).collect();
                let combs_vec = if combs.is_empty() {
                    None
                } else {
                    Some(fbb.create_vector(&combs))
                };
                let text = Some(fbb.create_string(&sel.text));
                fbs_sels.push(fbs::CookedComplexSelector::create(
                    &mut fbb,
                    &fbs::CookedComplexSelectorArgs {
                        parts: Some(parts_vec),
                        combinators: combs_vec,
                        specificity: sel.specificity,
                        text,
                    },
                ));
            }
            let sels_vec = fbb.create_vector(&fbs_sels);

            let mut typed_decls = Vec::new();
            let mut var_decls = Vec::new();
            for d in &rule.declarations {
                if d.property.starts_with("--") || tokens_contain_var(&d.tokens) {
                    let prop = Some(fbb.create_string(&d.property));
                    let raw_value = Some(fbb.create_string(&d.value));
                    let flat = flatten_tokens_dfs(&d.tokens);
                    let fbs_toks: Vec<_> = flat
                        .iter()
                        .map(|ft| {
                            let text = Some(fbb.create_string(&ft.text));
                            let unit = if ft.unit.is_empty() {
                                None
                            } else {
                                Some(fbb.create_string(&ft.unit))
                            };
                            fbs::CookedStyleToken::create(
                                &mut fbb,
                                &fbs::CookedStyleTokenArgs {
                                    kind: ft.kind.to_fbs(),
                                    text,
                                    number: ft.number,
                                    unit,
                                    depth: ft.depth,
                                },
                            )
                        })
                        .collect();
                    let toks_vec = Some(fbb.create_vector(&fbs_toks));
                    var_decls.push(fbs::CookedVarDeclaration::create(
                        &mut fbb,
                        &fbs::CookedVarDeclarationArgs {
                            property: prop,
                            raw_value,
                            tokens: toks_vec,
                        },
                    ));
                } else {
                    for exp in expand_declaration(&d.property, &d.tokens) {
                        if let Some(cd) =
                            build_cooked_typed_declaration(&mut fbb, exp.id, &exp.tokens, &self.path)
                        {
                            typed_decls.push(cd);
                        }
                    }
                }
            }
            let decls_vec = if typed_decls.is_empty() {
                None
            } else {
                Some(fbb.create_vector(&typed_decls))
            };
            let vdecls_vec = if var_decls.is_empty() {
                None
            } else {
                Some(fbb.create_vector(&var_decls))
            };
            fbs_rules.push(fbs::CookedStyleRule::create(
                &mut fbb,
                &fbs::CookedStyleRuleArgs {
                    selectors: Some(sels_vec),
                    declarations: decls_vec,
                    var_declarations: vdecls_vec,
                    line: rule.line,
                },
            ));
        }
        let rules_vec = if fbs_rules.is_empty() {
            None
        } else {
            Some(fbb.create_vector(&fbs_rules))
        };

        let root = fbs::CookedStyleSheet::create(
            &mut fbb,
            &fbs::CookedStyleSheetArgs {
                format_version: 1,
                source: Some(source),
                imports,
                rules: rules_vec,
            },
        );
        fbs::finish_cooked_style_sheet_buffer(&mut fbb, root);
        fbb.finished_data().to_vec()
    }
}

fn tokens_contain_var(tokens: &[StyleToken]) -> bool {
    for t in tokens {
        if t.kind == StyleTokenKind::Function && t.text == "var" {
            return true;
        }
        if tokens_contain_var(&t.args) {
            return true;
        }
    }
    false
}

// ============================================================================
// Shorthand Expansion, Variable Substitution, Value & Color Parsing
// ============================================================================

/// One longhand property produced by shorthand expansion.
#[derive(Debug, Clone, PartialEq)]
pub struct ExpandedDeclaration {
    pub id: StylePropertyId,
    pub tokens: Vec<StyleToken>,
}

fn split_commas(tokens: &[StyleToken]) -> Vec<Vec<StyleToken>> {
    let mut parts = vec![Vec::new()];
    for t in tokens {
        if t.kind == StyleTokenKind::Comma {
            parts.push(Vec::new());
        } else {
            parts.last_mut().expect("non-empty").push(t.clone());
        }
    }
    parts
}

fn expand_box(
    tokens: &[StyleToken],
    top: StylePropertyId,
    right: StylePropertyId,
    bottom: StylePropertyId,
    left: StylePropertyId,
    out: &mut Vec<ExpandedDeclaration>,
) {
    if tokens.is_empty() || tokens.len() > 4 {
        return;
    }
    let n = tokens.len();
    let t = &tokens[0];
    let r = if n > 1 { &tokens[1] } else { t };
    let b = if n > 2 { &tokens[2] } else { t };
    let l = if n > 3 { &tokens[3] } else { r };
    out.push(ExpandedDeclaration {
        id: top,
        tokens: vec![t.clone()],
    });
    out.push(ExpandedDeclaration {
        id: right,
        tokens: vec![r.clone()],
    });
    out.push(ExpandedDeclaration {
        id: bottom,
        tokens: vec![b.clone()],
    });
    out.push(ExpandedDeclaration {
        id: left,
        tokens: vec![l.clone()],
    });
}

/// Expands USS shorthands (`margin`, `padding`, `border-width`, `border-color`,
/// `border-radius`, `flex`, `transition`, `-unity-text-outline`) into longhands.
pub fn expand_declaration(property: &str, tokens: &[StyleToken]) -> Vec<ExpandedDeclaration> {
    use StylePropertyId as P;
    let mut out = Vec::new();
    if let Some(id) = StylePropertyId::from_uss_name(property) {
        out.push(ExpandedDeclaration {
            id,
            tokens: tokens.to_vec(),
        });
        return out;
    }
    let initial = tokens.len() == 1 && tokens[0].is_ident("initial");
    let mut do_box = |top, right, bottom, left| {
        if initial {
            for id in [top, right, bottom, left] {
                out.push(ExpandedDeclaration {
                    id,
                    tokens: tokens.to_vec(),
                });
            }
        } else {
            expand_box(tokens, top, right, bottom, left, &mut out);
        }
    };
    match property {
        "margin" => do_box(P::MarginTop, P::MarginRight, P::MarginBottom, P::MarginLeft),
        "padding" => do_box(
            P::PaddingTop,
            P::PaddingRight,
            P::PaddingBottom,
            P::PaddingLeft,
        ),
        "border-width" => do_box(
            P::BorderTopWidth,
            P::BorderRightWidth,
            P::BorderBottomWidth,
            P::BorderLeftWidth,
        ),
        "border-color" => do_box(
            P::BorderTopColor,
            P::BorderRightColor,
            P::BorderBottomColor,
            P::BorderLeftColor,
        ),
        "border-radius" => do_box(
            P::BorderTopLeftRadius,
            P::BorderTopRightRadius,
            P::BorderBottomRightRadius,
            P::BorderBottomLeftRadius,
        ),
        "flex" => {
            if initial {
                for id in [P::FlexGrow, P::FlexShrink, P::FlexBasis] {
                    out.push(ExpandedDeclaration {
                        id,
                        tokens: tokens.to_vec(),
                    });
                }
            } else if tokens.len() == 1 && tokens[0].is_ident("none") {
                out.push(ExpandedDeclaration {
                    id: P::FlexGrow,
                    tokens: tokenize_style_value("0"),
                });
                out.push(ExpandedDeclaration {
                    id: P::FlexShrink,
                    tokens: tokenize_style_value("0"),
                });
                out.push(ExpandedDeclaration {
                    id: P::FlexBasis,
                    tokens: tokenize_style_value("auto"),
                });
            } else if tokens.len() == 1 && tokens[0].is_ident("auto") {
                out.push(ExpandedDeclaration {
                    id: P::FlexGrow,
                    tokens: tokenize_style_value("1"),
                });
                out.push(ExpandedDeclaration {
                    id: P::FlexShrink,
                    tokens: tokenize_style_value("1"),
                });
                out.push(ExpandedDeclaration {
                    id: P::FlexBasis,
                    tokens: tokenize_style_value("auto"),
                });
            } else if !tokens.is_empty() {
                let mut i = 0;
                if tokens[0].kind == StyleTokenKind::Number {
                    out.push(ExpandedDeclaration {
                        id: P::FlexGrow,
                        tokens: vec![tokens[0].clone()],
                    });
                    i = 1;
                    if i < tokens.len() && tokens[i].kind == StyleTokenKind::Number {
                        out.push(ExpandedDeclaration {
                            id: P::FlexShrink,
                            tokens: vec![tokens[i].clone()],
                        });
                        i += 1;
                    } else {
                        out.push(ExpandedDeclaration {
                            id: P::FlexShrink,
                            tokens: tokenize_style_value("1"),
                        });
                    }
                }
                if i < tokens.len() {
                    out.push(ExpandedDeclaration {
                        id: P::FlexBasis,
                        tokens: vec![tokens[i].clone()],
                    });
                } else {
                    out.push(ExpandedDeclaration {
                        id: P::FlexBasis,
                        tokens: tokenize_style_value("0px"),
                    });
                }
            }
        }
        "transition" => {
            let mut props = Vec::new();
            let mut durations = Vec::new();
            let mut easings = Vec::new();
            let mut delays = Vec::new();
            let append = |list: &mut Vec<StyleToken>, text: &str| {
                if !list.is_empty() {
                    list.push(StyleToken {
                        kind: StyleTokenKind::Comma,
                        text: ",".into(),
                        number: 0.0,
                        unit: String::new(),
                        args: Vec::new(),
                    });
                }
                list.extend(tokenize_style_value(text));
            };
            for part in split_commas(tokens) {
                let mut name = "all".to_string();
                let mut duration: Option<f32> = None;
                let mut delay: Option<f32> = None;
                let mut easing = "ease".to_string();
                for t in &part {
                    if t.is_numeric()
                        && let Some(secs) = token_to_seconds(t)
                    {
                        if duration.is_none() {
                            duration = Some(secs);
                        } else {
                            delay = Some(secs);
                        }
                    } else if token_to_easing(t).is_some() {
                        easing = t.text.clone();
                    } else if t.kind == StyleTokenKind::Ident {
                        name = t.text.clone();
                    }
                }
                append(&mut props, &name);
                append(&mut durations, &format!("{}s", duration.unwrap_or(0.0)));
                append(&mut easings, &easing);
                append(&mut delays, &format!("{}s", delay.unwrap_or(0.0)));
            }
            out.push(ExpandedDeclaration {
                id: P::TransitionProperty,
                tokens: props,
            });
            out.push(ExpandedDeclaration {
                id: P::TransitionDuration,
                tokens: durations,
            });
            out.push(ExpandedDeclaration {
                id: P::TransitionTimingFunction,
                tokens: easings,
            });
            out.push(ExpandedDeclaration {
                id: P::TransitionDelay,
                tokens: delays,
            });
        }
        "-unity-text-outline" => {
            for t in tokens {
                if token_to_color(t).is_some() {
                    out.push(ExpandedDeclaration {
                        id: P::TextOutlineColor,
                        tokens: vec![t.clone()],
                    });
                } else {
                    out.push(ExpandedDeclaration {
                        id: P::TextOutlineWidth,
                        tokens: vec![t.clone()],
                    });
                }
            }
        }
        _ => {}
    }
    out
}

/// Replaces `var(--name, fallback)` occurrences using `variables`.
pub fn substitute_variables(
    tokens: &[StyleToken],
    variables: &HashMap<String, Vec<StyleToken>>,
) -> Option<Vec<StyleToken>> {
    fn walk(
        tokens: &[StyleToken],
        variables: &HashMap<String, Vec<StyleToken>>,
        out: &mut Vec<StyleToken>,
        depth: usize,
    ) -> bool {
        if depth >= MAX_VAR_DEPTH {
            return false;
        }
        for t in tokens {
            if t.kind == StyleTokenKind::Function
                && t.text == "var"
                && !t.args.is_empty()
                && t.args[0].kind == StyleTokenKind::Ident
            {
                if let Some(val) = variables.get(&t.args[0].text) {
                    if !walk(val, variables, out, depth + 1) {
                        return false;
                    }
                    continue;
                }
                let Some(comma) = t.args.iter().position(|a| a.kind == StyleTokenKind::Comma)
                else {
                    return false;
                };
                let fallback = &t.args[comma + 1..];
                if !walk(fallback, variables, out, depth + 1) {
                    return false;
                }
                continue;
            }
            if t.kind == StyleTokenKind::Function {
                let mut copy = t.clone();
                copy.args.clear();
                if !walk(&t.args, variables, &mut copy.args, depth + 1) {
                    return false;
                }
                out.push(copy);
                continue;
            }
            out.push(t.clone());
        }
        true
    }
    let mut out = Vec::new();
    if walk(tokens, variables, &mut out, 0) {
        Some(out)
    } else {
        None
    }
}

fn token_to_length(t: &StyleToken) -> Option<StyleLength> {
    match t.kind {
        StyleTokenKind::Number => Some(StyleLength::px(t.number)),
        StyleTokenKind::Percentage => Some(StyleLength::percent(t.number)),
        StyleTokenKind::Dimension if t.unit == "px" => Some(StyleLength::px(t.number)),
        StyleTokenKind::Ident if t.text == "auto" => Some(StyleLength::auto()),
        StyleTokenKind::Ident if t.text == "none" => Some(StyleLength::none()),
        _ => None,
    }
}

fn token_to_float(t: &StyleToken) -> Option<f32> {
    match t.kind {
        StyleTokenKind::Number => Some(t.number),
        StyleTokenKind::Dimension if t.unit == "px" => Some(t.number),
        _ => None,
    }
}

fn token_to_seconds(t: &StyleToken) -> Option<f32> {
    match t.kind {
        StyleTokenKind::Number => Some(t.number),
        StyleTokenKind::Dimension if t.unit == "s" => Some(t.number),
        StyleTokenKind::Dimension if t.unit == "ms" => Some(t.number / 1000.0),
        _ => None,
    }
}

fn token_to_degrees(t: &StyleToken) -> Option<f32> {
    match t.kind {
        StyleTokenKind::Number => Some(t.number),
        StyleTokenKind::Dimension if t.unit == "deg" => Some(t.number),
        StyleTokenKind::Dimension if t.unit == "rad" => {
            Some(t.number * 180.0 / std::f32::consts::PI)
        }
        StyleTokenKind::Dimension if t.unit == "grad" => Some(t.number * 0.9),
        StyleTokenKind::Dimension if t.unit == "turn" => Some(t.number * 360.0),
        _ => None,
    }
}

fn token_to_color(t: &StyleToken) -> Option<StyleColor> {
    match t.kind {
        StyleTokenKind::Hash => parse_color(&format!("#{}", t.text)),
        StyleTokenKind::Ident => parse_color(&t.text),
        StyleTokenKind::Function => {
            let f = t.text.to_ascii_lowercase();
            if f == "rgb" || f == "rgba" {
                let mut vals = Vec::new();
                for a in &t.args {
                    if a.kind == StyleTokenKind::Comma {
                        continue;
                    }
                    if a.kind == StyleTokenKind::Percentage {
                        vals.push(if vals.len() == 3 {
                            a.number / 100.0
                        } else {
                            a.number / 100.0 * 255.0
                        });
                    } else if a.is_numeric() {
                        vals.push(a.number);
                    } else {
                        return None;
                    }
                }
                if vals.len() < 3 {
                    return None;
                }
                let alpha = if vals.len() >= 4 { vals[3] } else { 1.0 };
                return Some(StyleColor::new(
                    vals[0] / 255.0,
                    vals[1] / 255.0,
                    vals[2] / 255.0,
                    alpha,
                ));
            }
            None
        }
        _ => None,
    }
}

fn token_to_path(t: &StyleToken, base: &str) -> Option<String> {
    if t.kind == StyleTokenKind::Function
        && (t.text == "url" || t.text == "resource")
        && let Some(arg) = t.args.first()
    {
        if t.text == "resource" {
            if arg.text.starts_with("res://") {
                return Some(arg.text.clone());
            }
            return Some(format!("res://{}", arg.text));
        }
        return Some(resolve_relative_path(base, &arg.text));
    }
    if t.kind == StyleTokenKind::String {
        return Some(resolve_relative_path(base, &t.text));
    }
    None
}

fn token_to_keyword(id: StylePropertyId, t: &StyleToken) -> Option<i32> {
    if t.kind != StyleTokenKind::Ident {
        return None;
    }
    id.keywords()
        .iter()
        .position(|&kw| kw == t.text)
        .map(|i| i as i32)
}

fn token_to_easing(t: &StyleToken) -> Option<EasingMode> {
    if t.kind != StyleTokenKind::Ident {
        return None;
    }
    EasingMode::from_uss(&t.text)
}

/// Parses `#rgb`, `#rgba`, `#rrggbb`, `#rrggbbaa`, `rgb(...)`, `rgba(...)`,
/// `transparent`, `clear`, and all standard CSS named colors.
pub fn parse_color(text: &str) -> Option<StyleColor> {
    let text = trim_css_ws(text);
    if let Some(hex) = text.strip_prefix('#') {
        let nibble = |c: u8| -> Option<u8> {
            match c {
                b'0'..=b'9' => Some(c - b'0'),
                b'a'..=b'f' => Some(c - b'a' + 10),
                b'A'..=b'F' => Some(c - b'A' + 10),
                _ => None,
            }
        };
        let b = hex.as_bytes();
        let mut ch = Vec::with_capacity(4);
        match b.len() {
            3 | 4 => {
                for &c in b {
                    ch.push(f32::from(nibble(c)? * 17) / 255.0);
                }
            }
            6 | 8 => {
                for pair in b.chunks_exact(2) {
                    ch.push(f32::from(nibble(pair[0])? * 16 + nibble(pair[1])?) / 255.0);
                }
            }
            _ => return None,
        }
        if ch.len() == 3 {
            ch.push(1.0);
        }
        return Some(StyleColor::new(ch[0], ch[1], ch[2], ch[3]));
    }
    let lower = text.to_ascii_lowercase();
    if lower.starts_with("rgb") {
        let toks = tokenize_style_value(&lower);
        if toks.len() == 1 {
            return token_to_color(&toks[0]);
        }
        return None;
    }
    if lower == "transparent" || lower == "clear" {
        return Some(StyleColor::clear());
    }
    let rgb = named_css_color(&lower)?;
    Some(StyleColor::new(
        ((rgb >> 16) & 0xFF) as f32 / 255.0,
        ((rgb >> 8) & 0xFF) as f32 / 255.0,
        (rgb & 0xFF) as f32 / 255.0,
        1.0,
    ))
}

fn named_css_color(name: &str) -> Option<u32> {
    static NAMED: &[(&str, u32)] = &[
        ("aliceblue", 0xF0F8FF),
        ("antiquewhite", 0xFAEBD7),
        ("aqua", 0x00FFFF),
        ("aquamarine", 0x7FFFD4),
        ("azure", 0xF0FFFF),
        ("beige", 0xF5F5DC),
        ("bisque", 0xFFE4C4),
        ("black", 0x000000),
        ("blanchedalmond", 0xFFEBCD),
        ("blue", 0x0000FF),
        ("blueviolet", 0x8A2BE2),
        ("brown", 0xA52A2A),
        ("burlywood", 0xDEB887),
        ("cadetblue", 0x5F9EA0),
        ("chartreuse", 0x7FFF00),
        ("chocolate", 0xD2691E),
        ("coral", 0xFF7F50),
        ("cornflowerblue", 0x6495ED),
        ("cornsilk", 0xFFF8DC),
        ("crimson", 0xDC143C),
        ("cyan", 0x00FFFF),
        ("darkblue", 0x00008B),
        ("darkcyan", 0x008B8B),
        ("darkgoldenrod", 0xB8860B),
        ("darkgray", 0xA9A9A9),
        ("darkgreen", 0x006400),
        ("darkgrey", 0xA9A9A9),
        ("darkkhaki", 0xBDB76B),
        ("darkmagenta", 0x8B008B),
        ("darkolivegreen", 0x556B2F),
        ("darkorange", 0xFF8C00),
        ("darkorchid", 0x9932CC),
        ("darkred", 0x8B0000),
        ("darksalmon", 0xE9967A),
        ("darkseagreen", 0x8FBC8F),
        ("darkslateblue", 0x483D8B),
        ("darkslategray", 0x2F4F4F),
        ("darkslategrey", 0x2F4F4F),
        ("darkturquoise", 0x00CED1),
        ("darkviolet", 0x9400D3),
        ("deeppink", 0xFF1493),
        ("deepskyblue", 0x00BFFF),
        ("dimgray", 0x696969),
        ("dimgrey", 0x696969),
        ("dodgerblue", 0x1E90FF),
        ("firebrick", 0xB22222),
        ("floralwhite", 0xFFFAF0),
        ("forestgreen", 0x228B22),
        ("fuchsia", 0xFF00FF),
        ("gainsboro", 0xDCDCDC),
        ("ghostwhite", 0xF8F8FF),
        ("gold", 0xFFD700),
        ("goldenrod", 0xDAA520),
        ("gray", 0x808080),
        ("green", 0x008000),
        ("greenyellow", 0xADFF2F),
        ("grey", 0x808080),
        ("honeydew", 0xF0FFF0),
        ("hotpink", 0xFF69B4),
        ("indianred", 0xCD5C5C),
        ("indigo", 0x4B0082),
        ("ivory", 0xFFFFF0),
        ("khaki", 0xF0E68C),
        ("lavender", 0xE6E6FA),
        ("lavenderblush", 0xFFF0F5),
        ("lawngreen", 0x7CFC00),
        ("lemonchiffon", 0xFFFACD),
        ("lightblue", 0xADD8E6),
        ("lightcoral", 0xF08080),
        ("lightcyan", 0xE0FFFF),
        ("lightgoldenrodyellow", 0xFAFAD2),
        ("lightgray", 0xD3D3D3),
        ("lightgreen", 0x90EE90),
        ("lightgrey", 0xD3D3D3),
        ("lightpink", 0xFFB6C1),
        ("lightsalmon", 0xFFA07A),
        ("lightseagreen", 0x20B2AA),
        ("lightskyblue", 0x87CEFA),
        ("lightslategray", 0x778899),
        ("lightslategrey", 0x778899),
        ("lightsteelblue", 0xB0C4DE),
        ("lightyellow", 0xFFFFE0),
        ("lime", 0x00FF00),
        ("limegreen", 0x32CD32),
        ("linen", 0xFAF0E6),
        ("magenta", 0xFF00FF),
        ("maroon", 0x800000),
        ("mediumaquamarine", 0x66CDAA),
        ("mediumblue", 0x0000CD),
        ("mediumorchid", 0xBA55D3),
        ("mediumpurple", 0x9370DB),
        ("mediumseagreen", 0x3CB371),
        ("mediumslateblue", 0x7B68EE),
        ("mediumspringgreen", 0x00FA9A),
        ("mediumturquoise", 0x48D1CC),
        ("mediumvioletred", 0xC71585),
        ("midnightblue", 0x191970),
        ("mintcream", 0xF5FFFA),
        ("mistyrose", 0xFFE4E1),
        ("moccasin", 0xFFE4B5),
        ("navajowhite", 0xFFDEAD),
        ("navy", 0x000080),
        ("oldlace", 0xFDF5E6),
        ("olive", 0x808000),
        ("olivedrab", 0x6B8E23),
        ("orange", 0xFFA500),
        ("orangered", 0xFF4500),
        ("orchid", 0xDA70D6),
        ("palegoldenrod", 0xEEE8AA),
        ("palegreen", 0x98FB98),
        ("paleturquoise", 0xAFEEEE),
        ("palevioletred", 0xDB7093),
        ("papayawhip", 0xFFEFD5),
        ("peachpuff", 0xFFDAB9),
        ("peru", 0xCD853F),
        ("pink", 0xFFC0CB),
        ("plum", 0xDDA0DD),
        ("powderblue", 0xB0E0E6),
        ("purple", 0x800080),
        ("rebeccapurple", 0x663399),
        ("red", 0xFF0000),
        ("rosybrown", 0xBC8F8F),
        ("royalblue", 0x4169E1),
        ("saddlebrown", 0x8B4513),
        ("salmon", 0xFA8072),
        ("sandybrown", 0xF4A460),
        ("seagreen", 0x2E8B57),
        ("seashell", 0xFFF5EE),
        ("sienna", 0xA0522D),
        ("silver", 0xC0C0C0),
        ("skyblue", 0x87CEEB),
        ("slateblue", 0x6A5ACD),
        ("slategray", 0x708090),
        ("slategrey", 0x708090),
        ("snow", 0xFFFAFA),
        ("springgreen", 0x00FF7F),
        ("steelblue", 0x4682B4),
        ("tan", 0xD2B48C),
        ("teal", 0x008080),
        ("thistle", 0xD8BFD8),
        ("tomato", 0xFF6347),
        ("turquoise", 0x40E0D0),
        ("violet", 0xEE82EE),
        ("wheat", 0xF5DEB3),
        ("white", 0xFFFFFF),
        ("whitesmoke", 0xF5F5F5),
        ("yellow", 0xFFFF00),
        ("yellowgreen", 0x9ACD32),
    ];
    NAMED
        .binary_search_by_key(&name, |&(k, _)| k)
        .ok()
        .map(|i| NAMED[i].1)
}

/// Joins a relative path onto the directory of `base` (`ResolveRelativePath`).
pub fn resolve_relative_path(base: &str, path: &str) -> String {
    if path.is_empty() {
        return String::new();
    }
    if path.starts_with("res://")
        || path.starts_with('/')
        || path.contains(":/")
        || path.contains(":\\")
    {
        return path.to_string();
    }
    if let Some(rest) = path.strip_prefix("project://database/") {
        return format!("res://{rest}");
    }
    let (prefix, dir_raw) = if let Some(rest) = base.strip_prefix("res://") {
        ("res://", rest)
    } else {
        ("", base)
    };
    let dir = match dir_raw.rfind(['/', '\\']) {
        Some(idx) => &dir_raw[..idx],
        None => "",
    };
    let mut parts: Vec<&str> = Vec::new();
    for src in [dir, path] {
        for seg in src.split(['/', '\\']) {
            if seg == ".." {
                if let Some(&last) = parts.last()
                    && last != ".."
                {
                    parts.pop();
                } else {
                    parts.push("..");
                }
            } else if !seg.is_empty() && seg != "." {
                parts.push(seg);
            }
        }
    }
    let joined = parts.join("/");
    let abs_dir = !base.starts_with("res://") && base.starts_with('/');
    format!("{prefix}{}{joined}", if abs_dir { "/" } else { "" })
}

/// Converts a token list to a typed `StyleValue` for `id` (`ParseStyleValue`).
pub fn parse_style_value(
    id: StylePropertyId,
    tokens: &[StyleToken],
    base_path: &str,
) -> Option<StyleValue> {
    let first = tokens.first()?;
    if tokens.len() == 1 && (first.is_ident("initial") || first.is_ident("unset")) {
        return Some(id.default_value());
    }
    match id.default_value() {
        StyleValue::Length(_) => token_to_length(first).map(StyleValue::Length),
        StyleValue::Float(_) => {
            if let Some(f) = token_to_float(first) {
                return Some(StyleValue::Float(f));
            }
            if first.kind == StyleTokenKind::Percentage && id == StylePropertyId::Opacity {
                return Some(StyleValue::Float(first.number / 100.0));
            }
            None
        }
        StyleValue::Color(_) => token_to_color(first).map(StyleValue::Color),
        StyleValue::Enum(_) => token_to_keyword(id, first).map(StyleValue::Enum),
        StyleValue::Background { .. } => {
            if first.is_ident("none") {
                return Some(StyleValue::Background {
                    path: String::new(),
                    texture_id: 0,
                });
            }
            token_to_path(first, base_path).map(|path| StyleValue::Background {
                path,
                texture_id: 0,
            })
        }
        StyleValue::Font(_) => token_to_path(first, base_path).map(StyleValue::Font),
        StyleValue::Translate { .. } => {
            if first.is_ident("none") {
                return Some(StyleValue::Translate {
                    x: StyleLength::px(0.0),
                    y: StyleLength::px(0.0),
                });
            }
            let x = token_to_length(first)?;
            let y = tokens
                .get(1)
                .map_or(Some(StyleLength::px(0.0)), token_to_length)?;
            Some(StyleValue::Translate { x, y })
        }
        StyleValue::Scale { .. } => {
            if first.is_ident("none") {
                return Some(StyleValue::Scale { x: 1.0, y: 1.0 });
            }
            if first.kind != StyleTokenKind::Number {
                return None;
            }
            let y = tokens
                .get(1)
                .filter(|t| t.kind == StyleTokenKind::Number)
                .map_or(first.number, |t| t.number);
            Some(StyleValue::Scale { x: first.number, y })
        }
        StyleValue::Rotate(_) => {
            if first.is_ident("none") {
                return Some(StyleValue::Rotate(0.0));
            }
            token_to_degrees(first).map(StyleValue::Rotate)
        }
        StyleValue::TransformOrigin { .. } => {
            let keyword = |t: &StyleToken| -> Option<StyleLength> {
                if t.is_ident("left") || t.is_ident("top") {
                    Some(StyleLength::percent(0.0))
                } else if t.is_ident("center") {
                    Some(StyleLength::percent(50.0))
                } else if t.is_ident("right") || t.is_ident("bottom") {
                    Some(StyleLength::percent(100.0))
                } else {
                    token_to_length(t)
                }
            };
            let mut x = keyword(first)?;
            let mut y = tokens
                .get(1)
                .map_or(Some(StyleLength::percent(50.0)), keyword)?;
            if first.is_ident("top") || first.is_ident("bottom") {
                std::mem::swap(&mut x, &mut y);
            }
            Some(StyleValue::TransformOrigin { x, y })
        }
        StyleValue::TextShadow { .. } => {
            let mut color = StyleColor::clear();
            let mut lengths = Vec::new();
            for t in tokens {
                if let Some(c) = token_to_color(t) {
                    color = c;
                } else if let Some(f) = token_to_float(t) {
                    lengths.push(f);
                } else if t.is_ident("none") {
                    return Some(StyleValue::TextShadow {
                        offset_x: 0.0,
                        offset_y: 0.0,
                        blur_radius: 0.0,
                        color: StyleColor::clear(),
                    });
                } else {
                    return None;
                }
            }
            let (ox, oy) = if lengths.len() >= 2 {
                (lengths[0], lengths[1])
            } else {
                (0.0, 0.0)
            };
            let blur = lengths.get(2).copied().unwrap_or(0.0);
            if color == StyleColor::clear() && lengths.len() >= 2 {
                color = StyleColor::black();
            }
            Some(StyleValue::TextShadow {
                offset_x: ox,
                offset_y: oy,
                blur_radius: blur,
                color,
            })
        }
        StyleValue::PropertyNameList(_) => {
            let mut names = Vec::new();
            for part in split_commas(tokens) {
                if part.len() != 1 || part[0].kind != StyleTokenKind::Ident {
                    return None;
                }
                names.push(part[0].text.clone());
            }
            Some(StyleValue::PropertyNameList(names))
        }
        StyleValue::TimeList(_) => {
            let mut secs = Vec::new();
            for part in split_commas(tokens) {
                if part.len() != 1 {
                    return None;
                }
                secs.push(token_to_seconds(&part[0])?);
            }
            Some(StyleValue::TimeList(secs))
        }
        StyleValue::EasingList(_) => {
            let mut modes = Vec::new();
            for part in split_commas(tokens) {
                if part.len() != 1 {
                    return None;
                }
                modes.push(token_to_easing(&part[0])?);
            }
            Some(StyleValue::EasingList(modes))
        }
    }
}

// ============================================================================
// FlatBuffers Helpers for In-Memory Cooked UI Export
// ============================================================================

fn make_resource_ref<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    path: &str,
) -> flatbuffers::WIPOffset<fbs::ResourceRef<'a>> {
    let debug_path = fbb.create_string(path);
    fbs::ResourceRef::create(
        fbb,
        &fbs::ResourceRefArgs {
            path_hash: fbs::fnv1a_64(path.as_bytes()),
            debug_path: Some(debug_path),
        },
    )
}

fn build_cooked_typed_declaration<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    id: StylePropertyId,
    tokens: &[StyleToken],
    base_path: &str,
) -> Option<flatbuffers::WIPOffset<fbs::CookedTypedDeclaration<'a>>> {
    if tokens.is_empty() {
        return None;
    }
    if tokens.len() == 1 && tokens[0].is_ident("inherit") {
        let v = fbs::StyleInheritValue::create(fbb, &fbs::StyleInheritValueArgs {});
        return Some(fbs::CookedTypedDeclaration::create(
            fbb,
            &fbs::CookedTypedDeclarationArgs {
                property_id: id.to_fbs(),
                value_type: fbs::StyleValue::StyleInheritValue,
                value: Some(v.as_union_value()),
            },
        ));
    }
    if tokens.len() == 1 && (tokens[0].is_ident("initial") || tokens[0].is_ident("unset")) {
        let v = fbs::StyleInitialValue::create(fbb, &fbs::StyleInitialValueArgs {});
        return Some(fbs::CookedTypedDeclaration::create(
            fbb,
            &fbs::CookedTypedDeclarationArgs {
                property_id: id.to_fbs(),
                value_type: fbs::StyleValue::StyleInitialValue,
                value: Some(v.as_union_value()),
            },
        ));
    }
    let parsed = parse_style_value(id, tokens, base_path)?;
    let (vtype, voff) = match parsed {
        StyleValue::Length(l) => {
            let sl = l.to_fbs();
            let o = fbs::StyleLengthValue::create(fbb, &fbs::StyleLengthValueArgs { v: Some(&sl) });
            (fbs::StyleValue::StyleLengthValue, o.as_union_value())
        }
        StyleValue::Float(v) => {
            let o = fbs::StyleFloatValue::create(fbb, &fbs::StyleFloatValueArgs { v });
            (fbs::StyleValue::StyleFloatValue, o.as_union_value())
        }
        StyleValue::Color(c) => {
            let sc = c.to_fbs();
            let o = fbs::StyleColorValue::create(fbb, &fbs::StyleColorValueArgs { v: Some(&sc) });
            (fbs::StyleValue::StyleColorValue, o.as_union_value())
        }
        StyleValue::Enum(v) => {
            let o = fbs::StyleEnumValue::create(fbb, &fbs::StyleEnumValueArgs { v });
            (fbs::StyleValue::StyleEnumValue, o.as_union_value())
        }
        StyleValue::Background { path, texture_id } => {
            let pref = if path.is_empty() {
                None
            } else {
                Some(make_resource_ref(fbb, &path))
            };
            let o = fbs::StyleBackgroundValue::create(
                fbb,
                &fbs::StyleBackgroundValueArgs {
                    path: pref,
                    texture_id,
                },
            );
            (fbs::StyleValue::StyleBackgroundValue, o.as_union_value())
        }
        StyleValue::Font(path) => {
            let pref = if path.is_empty() {
                None
            } else {
                Some(make_resource_ref(fbb, &path))
            };
            let o = fbs::StyleFontValue::create(fbb, &fbs::StyleFontValueArgs { path: pref });
            (fbs::StyleValue::StyleFontValue, o.as_union_value())
        }
        StyleValue::Translate { x, y } => {
            let sx = x.to_fbs();
            let sy = y.to_fbs();
            let o = fbs::StyleTranslateValue::create(
                fbb,
                &fbs::StyleTranslateValueArgs {
                    x: Some(&sx),
                    y: Some(&sy),
                },
            );
            (fbs::StyleValue::StyleTranslateValue, o.as_union_value())
        }
        StyleValue::Scale { x, y } => {
            let sv = fbs::Vec2::new(x, y);
            let o = fbs::StyleScaleValue::create(fbb, &fbs::StyleScaleValueArgs { v: Some(&sv) });
            (fbs::StyleValue::StyleScaleValue, o.as_union_value())
        }
        StyleValue::Rotate(degrees) => {
            let o = fbs::StyleRotateValue::create(fbb, &fbs::StyleRotateValueArgs { degrees });
            (fbs::StyleValue::StyleRotateValue, o.as_union_value())
        }
        StyleValue::TransformOrigin { x, y } => {
            let sx = x.to_fbs();
            let sy = y.to_fbs();
            let o = fbs::StyleTransformOriginValue::create(
                fbb,
                &fbs::StyleTransformOriginValueArgs {
                    x: Some(&sx),
                    y: Some(&sy),
                },
            );
            (fbs::StyleValue::StyleTransformOriginValue, o.as_union_value())
        }
        StyleValue::TextShadow {
            offset_x,
            offset_y,
            blur_radius,
            color,
        } => {
            let off = fbs::Vec2::new(offset_x, offset_y);
            let col = color.to_fbs();
            let o = fbs::StyleTextShadowValue::create(
                fbb,
                &fbs::StyleTextShadowValueArgs {
                    offset: Some(&off),
                    blur_radius,
                    color: Some(&col),
                },
            );
            (fbs::StyleValue::StyleTextShadowValue, o.as_union_value())
        }
        StyleValue::PropertyNameList(names) => {
            let strs: Vec<_> = names.iter().map(|n| fbb.create_string(n)).collect();
            let vec = fbb.create_vector(&strs);
            let o = fbs::StylePropertyNameListValue::create(
                fbb,
                &fbs::StylePropertyNameListValueArgs { names: Some(vec) },
            );
            (
                fbs::StyleValue::StylePropertyNameListValue,
                o.as_union_value(),
            )
        }
        StyleValue::TimeList(secs) => {
            let vec = fbb.create_vector(&secs);
            let o = fbs::StyleTimeListValue::create(
                fbb,
                &fbs::StyleTimeListValueArgs { seconds: Some(vec) },
            );
            (fbs::StyleValue::StyleTimeListValue, o.as_union_value())
        }
        StyleValue::EasingList(modes) => {
            let m: Vec<_> = modes.iter().map(|e| e.to_fbs()).collect();
            let vec = fbb.create_vector(&m);
            let o = fbs::StyleEasingListValue::create(
                fbb,
                &fbs::StyleEasingListValueArgs { modes: Some(vec) },
            );
            (fbs::StyleValue::StyleEasingListValue, o.as_union_value())
        }
    };
    Some(fbs::CookedTypedDeclaration::create(
        fbb,
        &fbs::CookedTypedDeclarationArgs {
            property_id: id.to_fbs(),
            value_type: vtype,
            value: Some(voff),
        },
    ))
}

// ============================================================================
// UXML AST (`UiDocument` / `UiElement`) via `roxmltree` + Canonical XML Writer
// ============================================================================

/// A single XML attribute on a `UiElement`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct UxmlAttribute {
    pub name: String,
    pub value: String,
}

/// Data binding direction matching `Mercury::UI::BindingMode` and `schemas/ui.fbs`.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum BindingMode {
    TwoWay,
    ToSource,
    #[default]
    ToTarget,
    ToTargetOnce,
}

impl BindingMode {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::TwoWay => "TwoWay",
            Self::ToSource => "ToSource",
            Self::ToTarget => "ToTarget",
            Self::ToTargetOnce => "ToTargetOnce",
        }
    }

    pub fn from_str_exact(s: &str) -> Option<Self> {
        match s {
            "TwoWay" => Some(Self::TwoWay),
            "ToSource" => Some(Self::ToSource),
            "ToTarget" => Some(Self::ToTarget),
            "ToTargetOnce" => Some(Self::ToTargetOnce),
            _ => None,
        }
    }

    const fn to_fbs(self) -> fbs::UxmlBindingMode {
        match self {
            Self::TwoWay => fbs::UxmlBindingMode::TwoWay,
            Self::ToSource => fbs::UxmlBindingMode::ToSource,
            Self::ToTarget => fbs::UxmlBindingMode::ToTarget,
            Self::ToTargetOnce => fbs::UxmlBindingMode::ToTargetOnce,
        }
    }
}

/// A `<ui:DataBinding ... />` entry on a `UiElement`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UxmlBindingDesc {
    pub property: String,
    pub data_source_path: String,
    pub mode: BindingMode,
}

/// An `<ui:AttributeOverrides element-name="..." ... />` entry on an `<ui:Instance>`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UxmlAttributeOverride {
    pub element_name: String,
    pub attributes: Vec<UxmlAttribute>,
}

/// A `<ui:Template name="..." src="..." />` reference on a `UiDocument`.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UxmlTemplateRef {
    pub name: String,
    pub src: String,
}

/// Parse diagnostic from a `.uxml` document.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct UxmlError {
    pub line: i32,
    pub message: String,
}

/// One node in a `.uxml` visual tree (`UxmlNode` in C++).
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiElement {
    pub node_type: String,
    pub attributes: Vec<UxmlAttribute>,
    pub style_sheets: Vec<String>,
    pub bindings: Vec<UxmlBindingDesc>,
    pub overrides: Vec<UxmlAttributeOverride>,
    pub children: Vec<UiElement>,
    pub line: i32,
}

/// Alias matching C++ `UxmlNode`.
pub type UxmlNode = UiElement;

impl UiElement {
    /// Creates a blank element of `node_type`.
    pub fn new(node_type: impl Into<String>) -> Self {
        Self {
            node_type: node_type.into(),
            ..Default::default()
        }
    }

    /// Finds an attribute value by exact name.
    pub fn find_attribute(&self, name: &str) -> Option<&str> {
        self.attributes
            .iter()
            .find(|a| a.name == name)
            .map(|a| a.value.as_str())
    }

    /// Sets an existing attribute in place or appends a new one.
    pub fn set_attribute(&mut self, name: &str, value: impl Into<String>) {
        let val = value.into();
        for a in &mut self.attributes {
            if a.name == name {
                a.value = val;
                return;
            }
        }
        self.attributes.push(UxmlAttribute {
            name: name.to_string(),
            value: val,
        });
    }

    /// Removes all attributes named `name`.
    pub fn remove_attribute(&mut self, name: &str) {
        self.attributes.retain(|a| a.name != name);
    }

    /// Returns the `name` attribute or `""`.
    pub fn name(&self) -> &str {
        self.find_attribute("name").unwrap_or("")
    }

    /// Returns whitespace-separated USS class names on this element.
    pub fn classes(&self) -> Vec<&str> {
        self.find_attribute("class")
            .map(|c| c.split_whitespace().collect())
            .unwrap_or_default()
    }

    /// Parses the inline `style="..."` attribute into declarations.
    pub fn inline_declarations(&self) -> Vec<UssDeclaration> {
        self.find_attribute("style")
            .map(parse_inline_style)
            .unwrap_or_default()
    }

    /// Writes `declarations` back to the `style="..."` attribute (or removes it if empty).
    pub fn set_inline_declarations(&mut self, declarations: &[UssDeclaration]) {
        let mut text = String::new();
        for d in declarations {
            if !text.is_empty() {
                text.push(' ');
            }
            let _ = write!(text, "{}: {};", d.property, d.value);
        }
        if text.is_empty() {
            self.remove_attribute("style");
        } else {
            self.set_attribute("style", text);
        }
    }

    /// Human-readable hierarchy label matching `UIBuilder::NodeLabel`.
    pub fn node_label(&self) -> String {
        let mut label = if self.node_type == "Instance" {
            if let Some(t) = self.find_attribute("template") {
                format!("Instance of {t}")
            } else {
                self.node_type.clone()
            }
        } else {
            self.node_type.clone()
        };
        if let Some(name) = self.find_attribute("name")
            && !name.is_empty()
        {
            let _ = write!(label, "  #{name}");
        }
        if let Some(cls) = self.find_attribute("class") {
            for c in cls.split_whitespace() {
                let _ = write!(label, " .{c}");
            }
        }
        label
    }
}

/// Parsed `.uxml` visual tree asset (`VisualTreeAsset` in C++).
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiDocument {
    pub path: String,
    pub templates: Vec<UxmlTemplateRef>,
    pub root: UiElement,
}

/// Alias matching C++ `VisualTreeAsset`.
pub type VisualTreeAsset = UiDocument;

impl Default for UiDocument {
    fn default() -> Self {
        Self {
            path: String::new(),
            templates: Vec::new(),
            root: UiElement::new("UXML"),
        }
    }
}

fn type_name_of_tag(local: &str) -> String {
    let after_colon = local.rsplit(':').next().unwrap_or(local);
    after_colon
        .rsplit('.')
        .next()
        .unwrap_or(after_colon)
        .to_string()
}

fn collect_element_attrs(
    xml_node: roxmltree::Node<'_, '_>,
    include_namespaces: bool,
) -> Vec<UxmlAttribute> {
    let mut attrs = Vec::new();
    if include_namespaces {
        for ns in xml_node.namespaces() {
            let attr_name = match ns.name() {
                Some("xml") => continue,
                Some(prefix) => format!("xmlns:{prefix}"),
                None => "xmlns".to_string(),
            };
            if !attrs.iter().any(|a: &UxmlAttribute| a.name == attr_name) {
                attrs.push(UxmlAttribute {
                    name: attr_name,
                    value: ns.uri().to_string(),
                });
            }
        }
    }
    for a in xml_node.attributes() {
        let name = if let Some(uri) = a.namespace() {
            if let Some(prefix) = xml_node.lookup_prefix(uri) {
                format!("{prefix}:{}", a.name())
            } else {
                a.name().to_string()
            }
        } else {
            a.name().to_string()
        };
        attrs.push(UxmlAttribute {
            name,
            value: a.value().to_string(),
        });
    }
    attrs
}

fn parse_uxml_element(
    doc: &roxmltree::Document<'_>,
    xml_node: roxmltree::Node<'_, '_>,
    errors: &mut Vec<UxmlError>,
) -> UiElement {
    let mut elem = UiElement {
        node_type: type_name_of_tag(xml_node.tag_name().name()),
        attributes: collect_element_attrs(xml_node, false),
        style_sheets: Vec::new(),
        bindings: Vec::new(),
        overrides: Vec::new(),
        children: Vec::new(),
        line: doc.text_pos_at(xml_node.range().start).row as i32,
    };

    for child in xml_node.children().filter(|n| n.is_element()) {
        let ctype = type_name_of_tag(child.tag_name().name());
        match ctype.as_str() {
            "Style" => {
                if let Some(src) = child.attribute("src").or_else(|| child.attribute("path")) {
                    elem.style_sheets.push(src.to_string());
                }
            }
            "Bindings" => {
                for b in child.children().filter(|n| n.is_element()) {
                    let prop = b.attribute("property").unwrap_or("").to_string();
                    let path = b.attribute("data-source-path").unwrap_or("").to_string();
                    let mode = b
                        .attribute("binding-mode")
                        .and_then(BindingMode::from_str_exact)
                        .unwrap_or(BindingMode::ToTarget);
                    if prop.is_empty() {
                        errors.push(UxmlError {
                            line: doc.text_pos_at(b.range().start).row as i32,
                            message: "DataBinding needs a property".into(),
                        });
                        continue;
                    }
                    elem.bindings.push(UxmlBindingDesc {
                        property: prop,
                        data_source_path: path,
                        mode,
                    });
                }
            }
            "AttributeOverrides" => {
                let mut ov = UxmlAttributeOverride::default();
                for a in child.attributes() {
                    if a.name() == "element-name" {
                        ov.element_name = a.value().to_string();
                    } else {
                        ov.attributes.push(UxmlAttribute {
                            name: a.name().to_string(),
                            value: a.value().to_string(),
                        });
                    }
                }
                elem.overrides.push(ov);
            }
            _ => {
                elem.children.push(parse_uxml_element(doc, child, errors));
            }
        }
    }
    elem
}

fn xml_escape_attr(value: &str, out: &mut String) {
    for ch in value.chars() {
        match ch {
            '&' => out.push_str("&amp;"),
            '"' => out.push_str("&quot;"),
            '<' => out.push_str("&lt;"),
            '>' => out.push_str("&gt;"),
            _ => out.push(ch),
        }
    }
}

fn write_indent(out: &mut String, depth: usize) {
    for _ in 0..depth {
        out.push_str("    ");
    }
}

fn write_uxml_element(node: &UiElement, depth: usize, out: &mut String) {
    let known = node.node_type == "Instance" || find_uxml_type(&node.node_type).is_some();
    let tag = if known {
        format!("ui:{}", node.node_type)
    } else {
        node.node_type.clone()
    };
    write_indent(out, depth);
    out.push('<');
    out.push_str(&tag);
    for a in &node.attributes {
        out.push(' ');
        out.push_str(&a.name);
        out.push_str("=\"");
        xml_escape_attr(&a.value, out);
        out.push('"');
    }

    let has_body = !node.style_sheets.is_empty()
        || !node.overrides.is_empty()
        || !node.bindings.is_empty()
        || !node.children.is_empty();
    if !has_body {
        out.push_str("/>\n");
        return;
    }
    out.push_str(">\n");
    for sheet in &node.style_sheets {
        write_indent(out, depth + 1);
        out.push_str("<Style src=\"");
        xml_escape_attr(sheet, out);
        out.push_str("\"/>\n");
    }
    for o in &node.overrides {
        write_indent(out, depth + 1);
        out.push_str("<ui:AttributeOverrides element-name=\"");
        xml_escape_attr(&o.element_name, out);
        out.push('"');
        for a in &o.attributes {
            out.push(' ');
            out.push_str(&a.name);
            out.push_str("=\"");
            xml_escape_attr(&a.value, out);
            out.push('"');
        }
        out.push_str("/>\n");
    }
    if !node.bindings.is_empty() {
        write_indent(out, depth + 1);
        out.push_str("<Bindings>\n");
        for b in &node.bindings {
            write_indent(out, depth + 2);
            out.push_str("<ui:DataBinding property=\"");
            xml_escape_attr(&b.property, out);
            out.push_str("\" data-source-path=\"");
            xml_escape_attr(&b.data_source_path, out);
            out.push('"');
            if b.mode != BindingMode::ToTarget {
                out.push_str(" binding-mode=\"");
                out.push_str(b.mode.as_str());
                out.push('"');
            }
            out.push_str("/>\n");
        }
        write_indent(out, depth + 1);
        out.push_str("</Bindings>\n");
    }
    for child in &node.children {
        write_uxml_element(child, depth + 1, out);
    }
    write_indent(out, depth);
    let _ = writeln!(out, "</{tag}>");
}

impl UiDocument {
    /// Parses a `.uxml` document via `roxmltree`.
    pub fn parse(xml: &str, path: impl Into<String>) -> (Self, Vec<UxmlError>) {
        let mut asset = Self {
            path: path.into(),
            templates: Vec::new(),
            root: UiElement::new("UXML"),
        };
        let mut errors = Vec::new();
        let opts = roxmltree::ParsingOptions {
            allow_dtd: true,
            ..Default::default()
        };
        let doc = match roxmltree::Document::parse_with_options(xml, opts) {
            Ok(d) => d,
            Err(e) => {
                errors.push(UxmlError {
                    line: e.pos().row as i32,
                    message: e.to_string(),
                });
                return (asset, errors);
            }
        };

        let root_node = doc.root_element();
        if type_name_of_tag(root_node.tag_name().name()) != "UXML" {
            errors.push(UxmlError {
                line: doc.text_pos_at(root_node.range().start).row as i32,
                message: "the root must be <ui:UXML>".into(),
            });
            return (asset, errors);
        }

        asset.root.attributes = collect_element_attrs(root_node, true);
        asset.root.line = doc.text_pos_at(root_node.range().start).row as i32;

        for child in root_node.children().filter(|n| n.is_element()) {
            let ctype = type_name_of_tag(child.tag_name().name());
            if ctype == "Style" {
                if let Some(src) = child.attribute("src").or_else(|| child.attribute("path")) {
                    asset.root.style_sheets.push(src.to_string());
                }
            } else if ctype == "Template" {
                let name = child.attribute("name").unwrap_or("").to_string();
                let src = child
                    .attribute("src")
                    .or_else(|| child.attribute("path"))
                    .unwrap_or("")
                    .to_string();
                asset.templates.push(UxmlTemplateRef { name, src });
            } else {
                asset
                    .root
                    .children
                    .push(parse_uxml_element(&doc, child, &mut errors));
            }
        }

        (asset, errors)
    }

    /// Canonical `.uxml` serialization matching `VisualTreeAsset::Write()`.
    pub fn write(&self) -> String {
        let mut out = String::new();
        out.push_str("<ui:UXML");
        if self.root.find_attribute("xmlns:ui").is_none() {
            out.push_str(" xmlns:ui=\"Mercury.UI\"");
        }
        for a in &self.root.attributes {
            out.push(' ');
            out.push_str(&a.name);
            out.push_str("=\"");
            xml_escape_attr(&a.value, &mut out);
            out.push('"');
        }
        let has_body = !self.root.style_sheets.is_empty()
            || !self.templates.is_empty()
            || !self.root.children.is_empty();
        if !has_body {
            out.push_str("/>\n");
            return out;
        }
        out.push_str(">\n");
        for sheet in &self.root.style_sheets {
            write_indent(&mut out, 1);
            out.push_str("<Style src=\"");
            xml_escape_attr(sheet, &mut out);
            out.push_str("\"/>\n");
        }
        for t in &self.templates {
            write_indent(&mut out, 1);
            out.push_str("<ui:Template name=\"");
            xml_escape_attr(&t.name, &mut out);
            out.push_str("\" src=\"");
            xml_escape_attr(&t.src, &mut out);
            out.push_str("\"/>\n");
        }
        for child in &self.root.children {
            write_uxml_element(child, 1, &mut out);
        }
        out.push_str("</ui:UXML>\n");
        out
    }

    /// Looks up a template reference by name.
    pub fn find_template(&self, name: &str) -> Option<&UxmlTemplateRef> {
        self.templates.iter().find(|t| t.name == name)
    }

    /// Cooks this UXML document in memory into a verified FlatBuffers
    /// `CookedVisualTree` (`"MUIX"`) binary ready for `LoadCookedUi`.
    pub fn cook_to_fbs(&self) -> Vec<u8> {
        let mut fbb = FlatBufferBuilder::new();
        let source = make_resource_ref(&mut fbb, &self.path);

        let fbs_templates: Vec<_> = self
            .templates
            .iter()
            .map(|t| {
                let name = Some(fbb.create_string(&t.name));
                let resolved = resolve_relative_path(&self.path, &t.src);
                let src = Some(make_resource_ref(&mut fbb, &resolved));
                fbs::CookedUxmlTemplateRef::create(
                    &mut fbb,
                    &fbs::CookedUxmlTemplateRefArgs { name, src },
                )
            })
            .collect();
        let templates = if fbs_templates.is_empty() {
            None
        } else {
            Some(fbb.create_vector(&fbs_templates))
        };

        // Flatten tree in pre-order (nodes[0] = root with parent_idx = -1).
        let mut flat: Vec<(i32, &UiElement)> = Vec::new();
        fn flatten<'a>(node: &'a UiElement, parent_idx: i32, out: &mut Vec<(i32, &'a UiElement)>) {
            let my_idx = out.len() as i32;
            out.push((parent_idx, node));
            for c in &node.children {
                flatten(c, my_idx, out);
            }
        }
        flatten(&self.root, -1, &mut flat);

        let mut fbs_nodes = Vec::with_capacity(flat.len());
        for (parent_idx, node) in flat {
            let type_name = Some(fbb.create_string(&node.node_type));
            let attr_offs: Vec<_> = node
                .attributes
                .iter()
                .map(|a| {
                    let name = Some(fbb.create_string(&a.name));
                    let value = Some(fbb.create_string(&a.value));
                    fbs::CookedUxmlAttribute::create(
                        &mut fbb,
                        &fbs::CookedUxmlAttributeArgs { name, value },
                    )
                })
                .collect();
            let attributes = if attr_offs.is_empty() {
                None
            } else {
                Some(fbb.create_vector(&attr_offs))
            };

            let sheet_offs: Vec<_> = node
                .style_sheets
                .iter()
                .map(|s| {
                    let resolved = resolve_relative_path(&self.path, s);
                    make_resource_ref(&mut fbb, &resolved)
                })
                .collect();
            let style_sheets = if sheet_offs.is_empty() {
                None
            } else {
                Some(fbb.create_vector(&sheet_offs))
            };

            let mut inline_offs = Vec::new();
            for d in node.inline_declarations() {
                for exp in expand_declaration(&d.property, &d.tokens) {
                    if let Some(cd) =
                        build_cooked_typed_declaration(&mut fbb, exp.id, &exp.tokens, &self.path)
                    {
                        inline_offs.push(cd);
                    }
                }
            }
            let inline_style = if inline_offs.is_empty() {
                None
            } else {
                Some(fbb.create_vector(&inline_offs))
            };

            let binding_offs: Vec<_> = node
                .bindings
                .iter()
                .map(|b| {
                    let property = Some(fbb.create_string(&b.property));
                    let data_source_path = Some(fbb.create_string(&b.data_source_path));
                    fbs::CookedUxmlBinding::create(
                        &mut fbb,
                        &fbs::CookedUxmlBindingArgs {
                            property,
                            data_source_path,
                            mode: b.mode.to_fbs(),
                        },
                    )
                })
                .collect();
            let bindings = if binding_offs.is_empty() {
                None
            } else {
                Some(fbb.create_vector(&binding_offs))
            };

            let override_offs: Vec<_> = node
                .overrides
                .iter()
                .map(|ov| {
                    let element_name = Some(fbb.create_string(&ov.element_name));
                    let oa: Vec<_> = ov
                        .attributes
                        .iter()
                        .map(|a| {
                            let name = Some(fbb.create_string(&a.name));
                            let value = Some(fbb.create_string(&a.value));
                            fbs::CookedUxmlAttribute::create(
                                &mut fbb,
                                &fbs::CookedUxmlAttributeArgs { name, value },
                            )
                        })
                        .collect();
                    let oattrs = if oa.is_empty() {
                        None
                    } else {
                        Some(fbb.create_vector(&oa))
                    };
                    fbs::CookedUxmlOverride::create(
                        &mut fbb,
                        &fbs::CookedUxmlOverrideArgs {
                            element_name,
                            attributes: oattrs,
                        },
                    )
                })
                .collect();
            let overrides = if override_offs.is_empty() {
                None
            } else {
                Some(fbb.create_vector(&override_offs))
            };

            fbs_nodes.push(fbs::CookedUxmlNode::create(
                &mut fbb,
                &fbs::CookedUxmlNodeArgs {
                    parent_idx,
                    type_name,
                    attributes,
                    style_sheets,
                    inline_style,
                    bindings,
                    overrides,
                    line: node.line,
                },
            ));
        }
        let nodes = Some(fbb.create_vector(&fbs_nodes));

        let root = fbs::CookedVisualTree::create(
            &mut fbb,
            &fbs::CookedVisualTreeArgs {
                format_version: 1,
                source: Some(source),
                templates,
                nodes,
            },
        );
        fbs::finish_cooked_visual_tree_buffer(&mut fbb, root);
        fbb.finished_data().to_vec()
    }
}

/// Complete in-memory cooked payload ready to transmit over IPC (`LoadCookedUi`).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CookedUiBundle {
    /// Document `res://` path.
    pub uxml_path: String,
    /// FlatBuffers `CookedVisualTree` (`"MUIX"`).
    pub uxml_bytes: Vec<u8>,
    /// Attached stylesheets as `(res_path, CookedStyleSheet "MUSS" bytes)`.
    pub sheets: Vec<(String, Vec<u8>)>,
}

// ============================================================================
// Layout Rects, Interactive Canvas Handles & Overlay Primitives
// ============================================================================

/// Axis-aligned 2D rectangle in canvas or local layout coordinates.
#[derive(Debug, Clone, Copy, Default, PartialEq, Serialize, Deserialize)]
pub struct UiRect {
    pub x: f32,
    pub y: f32,
    pub width: f32,
    pub height: f32,
}

impl UiRect {
    pub const fn new(x: f32, y: f32, width: f32, height: f32) -> Self {
        Self {
            x,
            y,
            width,
            height,
        }
    }

    #[inline]
    pub fn x_max(self) -> f32 {
        self.x + self.width
    }

    #[inline]
    pub fn y_max(self) -> f32 {
        self.y + self.height
    }

    #[inline]
    pub fn contains(self, px: f32, py: f32) -> bool {
        px >= self.x && px <= self.x_max() && py >= self.y && py <= self.y_max()
    }
}

/// Computed layout rectangle for one element in the live UI preview,
/// received from `mercury_runtime_host` (`LoadCookedUi`) or approximated
/// locally from inline styles + USS rules.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct ElementLayoutRect {
    /// Path of child indices from the document root (matches `UiBuilderSelection::Element`).
    pub element_path: Vec<usize>,
    /// World-space (canvas-space) bounding box.
    pub world_bound: UiRect,
    /// Local layout box (`x`, `y`, `width`, `height`) relative to parent.
    pub layout_rect: UiRect,
    /// Content box relative to `world_bound` (for padding overlay visualization).
    pub content_rect: UiRect,
    /// Resolved margins in pixels `[left, top, right, bottom]`.
    pub margins: [f32; 4],
    /// Whether `position: absolute` resolved on this element.
    pub is_absolute: bool,
    /// Whether `display: none` resolved on this element.
    pub display_none: bool,
}

impl ElementLayoutRect {
    /// Convenience constructor for tests and simple IPC payloads where
    /// `layout_rect` defaults to `world_bound` and `content_rect` covers the full box.
    pub fn from_bounds(element_path: Vec<usize>, world_bound: UiRect, is_absolute: bool) -> Self {
        Self {
            element_path,
            world_bound,
            layout_rect: world_bound,
            content_rect: UiRect::new(0.0, 0.0, world_bound.width, world_bound.height),
            margins: [0.0; 4],
            is_absolute,
            display_none: false,
        }
    }
}

/// Interactive handle on the UI Builder canvas (`UIBuilder::Handle` in C++).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum CanvasHandle {
    #[default]
    None,
    Move,
    Left,
    Top,
    Right,
    Bottom,
    TopLeft,
    TopRight,
    BottomLeft,
    Corner,
    Pan,
}

/// One 8x8 interactive resize handle box in screen space.
#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize)]
pub struct OverlayHandle {
    pub handle: CanvasHandle,
    pub center: [f32; 2],
    pub rect_min: [f32; 2],
    pub rect_max: [f32; 2],
}

/// Size pill badge rendered below the selected element's bounding box.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct SizePillOverlay {
    pub min: [f32; 2],
    pub max: [f32; 2],
    pub text: String,
}

/// Computed screen-space selection box, margin/padding strips, resize handles,
/// and size pill for the current canvas state.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct CanvasOverlayGeometry {
    pub artboard_min: [f32; 2],
    pub artboard_max: [f32; 2],
    pub hovered_rect: Option<([f32; 2], [f32; 2])>,
    pub selected_rect: Option<([f32; 2], [f32; 2])>,
    pub margin_rects: Vec<([f32; 2], [f32; 2])>,
    pub padding_rects: Vec<([f32; 2], [f32; 2])>,
    pub handles: Vec<OverlayHandle>,
    pub size_pill: Option<SizePillOverlay>,
}

/// Draw command emitted by [`UiBuilder::render_canvas_overlay`].
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub enum UiOverlayCmd {
    Rect {
        min: [f32; 2],
        max: [f32; 2],
        color: [u8; 4],
        rounding: f32,
        thickness: f32,
    },
    RectFilled {
        min: [f32; 2],
        max: [f32; 2],
        color: [u8; 4],
        rounding: f32,
    },
    Text {
        pos: [f32; 2],
        color: [u8; 4],
        text: String,
    },
}

/// Batch of canvas overlay draw commands matching `RecordingOverlayCanvas` / `OverlayBatch`.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct UiOverlayBatch {
    pub commands: Vec<UiOverlayCmd>,
}

impl UiOverlayBatch {
    pub fn rect_count(&self) -> usize {
        self.commands
            .iter()
            .filter(|c| matches!(c, UiOverlayCmd::Rect { .. }))
            .count()
    }

    pub fn rect_filled_count(&self) -> usize {
        self.commands
            .iter()
            .filter(|c| matches!(c, UiOverlayCmd::RectFilled { .. }))
            .count()
    }

    pub fn text_count(&self) -> usize {
        self.commands
            .iter()
            .filter(|c| matches!(c, UiOverlayCmd::Text { .. }))
            .count()
    }

    pub fn texts(&self) -> Vec<&str> {
        self.commands
            .iter()
            .filter_map(|c| match c {
                UiOverlayCmd::Text { text, .. } => Some(text.as_str()),
                _ => None,
            })
            .collect()
    }
}

// ============================================================================
// UI Builder State Types (`SheetEntry`, `Selection`, `MatchingRuleInfo`)
// ============================================================================

/// One attached stylesheet entry (`UIBuilder::SheetEntry`).
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct SheetEntry {
    pub src: String,
    pub res_path: String,
    pub sheet: UssDocument,
    pub dirty: bool,
}

/// Current selection kind (`UIBuilder::Selection::Kind`).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum SelectionKind {
    #[default]
    None,
    Document,
    Element,
    Selector,
}

impl SelectionKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::None => "none",
            Self::Document => "document",
            Self::Element => "element",
            Self::Selector => "selector",
        }
    }
}

/// Selection state (`UIBuilder::Selection`).
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiBuilderSelection {
    pub kind: SelectionKind,
    pub element: Vec<usize>,
    pub sheet: i32,
    pub rule: i32,
}

impl Default for UiBuilderSelection {
    fn default() -> Self {
        Self {
            kind: SelectionKind::None,
            element: Vec::new(),
            sheet: -1,
            rule: -1,
        }
    }
}

impl UiBuilderSelection {
    pub fn none() -> Self {
        Self::default()
    }
    pub fn document() -> Self {
        Self {
            kind: SelectionKind::Document,
            element: Vec::new(),
            sheet: -1,
            rule: -1,
        }
    }
    pub fn element(path: Vec<usize>) -> Self {
        Self {
            kind: SelectionKind::Element,
            element: path,
            sheet: -1,
            rule: -1,
        }
    }
    pub fn selector(sheet: i32, rule: i32) -> Self {
        Self {
            kind: SelectionKind::Selector,
            element: Vec::new(),
            sheet,
            rule,
        }
    }
}

/// One USS rule matching the currently selected element (`UIBuilder::MatchingRuleInfo`).
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct MatchingRuleInfo {
    pub selector_text: String,
    pub sheet_file: String,
    pub sheet_index: i32,
    pub rule_order: i32,
    pub tooltip: String,
}

/// Encodes an element path `[0, 2, 1]` as `"0,2,1"`.
pub fn encode_path_csv(path: &[usize]) -> String {
    path.iter()
        .map(usize::to_string)
        .collect::<Vec<_>>()
        .join(",")
}

/// Parses a CSV element path `"0,2,1"` into `vec![0, 2, 1]`.
pub fn parse_path_csv(csv: &str) -> Vec<usize> {
    let trimmed = csv.trim();
    if trimmed.is_empty() {
        return Vec::new();
    }
    trimmed
        .split(',')
        .filter_map(|s| s.trim().parse::<usize>().ok())
        .collect()
}

// ============================================================================
// Pure-Rust Selector Matching Against `UiDocument` AST
// ============================================================================

fn match_simple_on_element(part: &SimpleSelector, elem: &UiElement, is_root: bool) -> bool {
    if !part.type_name.is_empty() && part.type_name != "*" && part.type_name != elem.node_type {
        return false;
    }
    if !part.name.is_empty() && part.name != elem.name() {
        return false;
    }
    if !part.classes.is_empty() {
        let classes = elem.classes();
        for cls in &part.classes {
            if !classes.iter().any(|c| c == cls) {
                return false;
            }
        }
    }
    // Authoring-time static pseudo state: only :root and :disabled (from enabled="false")
    let mut states = PSEUDO_NONE;
    if is_root {
        states |= PSEUDO_ROOT;
    }
    if elem
        .find_attribute("enabled")
        .is_some_and(|v| v.eq_ignore_ascii_case("false") || v == "0")
    {
        states |= PSEUDO_DISABLED;
    }
    if (states & part.pseudo) != part.pseudo {
        return false;
    }
    if (states & part.not_pseudo) != 0 {
        return false;
    }
    true
}

fn match_complex_on_chain(
    sel: &ComplexSelector,
    part_idx: usize,
    chain: &[(&UiElement, bool)],
    chain_idx: usize,
) -> bool {
    let (elem, is_root) = chain[chain_idx];
    if !match_simple_on_element(&sel.parts[part_idx], elem, is_root) {
        return false;
    }
    if part_idx == 0 {
        return true;
    }
    if chain_idx == 0 {
        return false;
    }
    let combinator = sel.combinators[part_idx - 1];
    match combinator {
        SelectorCombinator::Child => match_complex_on_chain(sel, part_idx - 1, chain, chain_idx - 1),
        SelectorCombinator::Descendant => {
            for parent_idx in (0..chain_idx).rev() {
                if match_complex_on_chain(sel, part_idx - 1, chain, parent_idx) {
                    return true;
                }
            }
            false
        }
    }
}

fn selector_matches_chain(sel: &ComplexSelector, chain: &[(&UiElement, bool)]) -> bool {
    if sel.parts.is_empty() || chain.is_empty() {
        return false;
    }
    match_complex_on_chain(sel, sel.parts.len() - 1, chain, chain.len() - 1)
}

// ============================================================================
// UI Builder Controller (`UiBuilder`)
// ============================================================================

#[derive(Debug, Clone, Default, PartialEq, Eq)]
struct Snapshot {
    uxml: String,
    sheets: Vec<(String, String)>,
    selection: UiBuilderSelection,
}

/// Pure-Rust UI Builder controller (1:1 port of `Mercury::UIBuilder`).
#[derive(Debug, Clone)]
pub struct UiBuilder {
    project_root: Option<PathBuf>,

    doc: Option<UiDocument>,
    doc_path: String,
    sheets: Vec<SheetEntry>,
    active_sheet: usize,
    dirty: bool,
    selection: UiBuilderSelection,

    undo: Vec<Snapshot>,
    redo: Vec<Snapshot>,
    last_committed: Snapshot,
    saved_snapshot: Snapshot,
    edit_open: bool,

    doc_revision: u64,
    selection_revision: u64,
    preview_revision: u64,

    preview_dirty: bool,
    preview_mode: bool,
    canvas_size: [i32; 2],
    zoom: f32,
    fit_on_open: bool,
    pan: [f32; 2],
    background: [f32; 4],
    theme: String,

    drag: CanvasHandle,
    drag_start_mouse: [f32; 2],
    drag_start_size: [f32; 2],
    drag_start_pos: [f32; 2],
    hovered_path: Option<Vec<usize>>,

    layout_rects: Vec<ElementLayoutRect>,
    diagnostics: Vec<String>,
}

impl Default for UiBuilder {
    fn default() -> Self {
        Self::new()
    }
}

impl UiBuilder {
    /// Creates a new closed `UiBuilder` with default viewport settings.
    pub fn new() -> Self {
        Self {
            project_root: None,
            doc: None,
            doc_path: String::new(),
            sheets: Vec::new(),
            active_sheet: 0,
            dirty: false,
            selection: UiBuilderSelection::none(),
            undo: Vec::new(),
            redo: Vec::new(),
            last_committed: Snapshot::default(),
            saved_snapshot: Snapshot::default(),
            edit_open: false,
            doc_revision: 1,
            selection_revision: 1,
            preview_revision: 1,
            preview_dirty: true,
            preview_mode: false,
            canvas_size: [1280, 720],
            zoom: 0.5,
            fit_on_open: true,
            pan: [0.0, 0.0],
            background: [0.32, 0.33, 0.36, 1.0],
            theme: String::new(),
            drag: CanvasHandle::None,
            drag_start_mouse: [0.0, 0.0],
            drag_start_size: [0.0, 0.0],
            drag_start_pos: [0.0, 0.0],
            hovered_path: None,
            layout_rects: Vec::new(),
            diagnostics: Vec::new(),
        }
    }

    /// Sets the active project root directory, closing any currently open document.
    pub fn set_project_root(&mut self, root: Option<PathBuf>) {
        self.close();
        self.project_root = root;
    }

    /// Returns the configured project root, if any.
    pub fn project_root(&self) -> Option<&Path> {
        self.project_root.as_deref()
    }

    /// Returns diagnostics logged during open/parse/edit/save operations.
    pub fn diagnostics(&self) -> &[String] {
        &self.diagnostics
    }

    /// Clears logged diagnostics.
    pub fn clear_diagnostics(&mut self) {
        self.diagnostics.clear();
    }

    /// Revision counters for UI invalidation.
    pub const fn doc_revision(&self) -> u64 {
        self.doc_revision
    }
    pub const fn selection_revision(&self) -> u64 {
        self.selection_revision
    }
    pub const fn preview_revision(&self) -> u64 {
        self.preview_revision
    }
    pub fn touch_preview(&mut self) {
        self.preview_revision += 1;
    }
    pub const fn is_preview_dirty(&self) -> bool {
        self.preview_dirty
    }

    // -------------------------------------------------------------- Document

    /// Opens a `.uxml` document from `res_path` inside `project_root`.
    pub fn open(&mut self, res_path: &str) -> bool {
        let Some(root) = self.project_root.as_deref() else {
            return false;
        };
        let Some(abs) = resolve_res_path(root, res_path) else {
            self.diagnostics
                .push(format!("UI Builder: could not read {res_path}"));
            return false;
        };
        let Ok(text) = fs::read_to_string(&abs) else {
            self.diagnostics
                .push(format!("UI Builder: could not read {res_path}"));
            return false;
        };
        let (doc, errors) = UiDocument::parse(&text, res_path);
        for e in errors {
            self.diagnostics
                .push(format!("{res_path}:{}: {}", e.line, e.message));
        }
        self.hovered_path = None;
        self.doc = Some(doc);
        self.doc_path = res_path.to_string();
        self.dirty = false;
        self.undo.clear();
        self.redo.clear();
        self.selection = UiBuilderSelection::document();
        self.active_sheet = 0;
        self.load_sheets();
        self.last_committed = self.take_snapshot();
        self.saved_snapshot = self.last_committed.clone();
        self.edit_open = false;
        self.preview_dirty = true;
        self.fit_on_open = true;
        self.layout_rects.clear();
        self.doc_revision += 1;
        self.selection_revision += 1;
        self.preview_revision += 1;
        true
    }

    /// Opens a `.uxml` document and optional in-memory `.uss` sheets without touching disk.
    pub fn open_from_memory(
        &mut self,
        res_path: &str,
        uxml_text: &str,
        sheets: &[(&str, &str)],
    ) {
        let (doc, errors) = UiDocument::parse(uxml_text, res_path);
        for e in errors {
            self.diagnostics
                .push(format!("{res_path}:{}: {}", e.line, e.message));
        }
        self.hovered_path = None;
        self.doc = Some(doc);
        self.doc_path = res_path.to_string();
        self.dirty = false;
        self.undo.clear();
        self.redo.clear();
        self.selection = UiBuilderSelection::document();
        self.active_sheet = 0;

        self.sheets.clear();
        let sheet_map: HashMap<&str, &str> = sheets.iter().copied().collect();
        if let Some(doc_ref) = &self.doc {
            for src in &doc_ref.root.style_sheets {
                let resolved = resolve_relative_path(&self.doc_path, src);
                let text = sheet_map
                    .get(src.as_str())
                    .or_else(|| sheet_map.get(resolved.as_str()))
                    .copied()
                    .unwrap_or("");
                let (parsed, errs) = UssDocument::parse(text, &resolved);
                for e in errs {
                    self.diagnostics
                        .push(format!("{resolved}:{}: {}", e.line, e.message));
                }
                self.sheets.push(SheetEntry {
                    src: src.clone(),
                    res_path: resolved,
                    sheet: parsed,
                    dirty: false,
                });
            }
        }
        self.last_committed = self.take_snapshot();
        self.saved_snapshot = self.last_committed.clone();
        self.edit_open = false;
        self.preview_dirty = true;
        self.fit_on_open = true;
        self.layout_rects.clear();
        self.doc_revision += 1;
        self.selection_revision += 1;
        self.preview_revision += 1;
    }

    /// Closes the open document and resets all authoring state.
    pub fn close(&mut self) {
        self.doc = None;
        self.doc_path.clear();
        self.sheets.clear();
        self.undo.clear();
        self.redo.clear();
        self.last_committed = Snapshot::default();
        self.saved_snapshot = Snapshot::default();
        self.dirty = false;
        self.edit_open = false;
        self.selection = UiBuilderSelection::none();
        self.hovered_path = None;
        self.drag = CanvasHandle::None;
        self.layout_rects.clear();
        self.doc_revision += 1;
        self.selection_revision += 1;
        self.preview_revision += 1;
    }

    /// Reverts all unsaved edits by reopening the document from disk.
    pub fn revert(&mut self) -> bool {
        if !self.is_open() {
            return false;
        }
        let path = self.doc_path.clone();
        self.open(&path)
    }

    pub const fn is_open(&self) -> bool {
        self.doc.is_some()
    }
    pub fn path(&self) -> &str {
        &self.doc_path
    }
    pub const fn is_dirty(&self) -> bool {
        self.dirty
    }
    pub fn doc(&self) -> Option<&UiDocument> {
        self.doc.as_ref()
    }
    pub fn sheets(&self) -> &[SheetEntry] {
        &self.sheets
    }
    pub fn sheets_mut(&mut self) -> &mut [SheetEntry] {
        &mut self.sheets
    }
    pub const fn active_sheet_index(&self) -> usize {
        self.active_sheet
    }

    fn load_sheets(&mut self) {
        self.sheets.clear();
        let Some(doc) = &self.doc else {
            return;
        };
        let srcs = doc.root.style_sheets.clone();
        for src in srcs {
            let res_path = resolve_relative_path(&self.doc_path, &src);
            let text = self
                .project_root
                .as_deref()
                .and_then(|root| resolve_res_path(root, &res_path))
                .and_then(|p| fs::read_to_string(p).ok());
            let content = match text {
                Some(t) => t,
                None => {
                    self.diagnostics
                        .push(format!("UI Builder: could not read {res_path}"));
                    String::new()
                }
            };
            let (sheet, errors) = UssDocument::parse(&content, &res_path);
            for e in errors {
                self.diagnostics
                    .push(format!("{res_path}:{}: {}", e.line, e.message));
            }
            self.sheets.push(SheetEntry {
                src,
                res_path,
                sheet,
                dirty: false,
            });
        }
    }

    /// Atomically saves the open `.uxml` document and all dirty `.uss` sheets to disk.
    pub fn save(&mut self) -> bool {
        let Some(root) = self.project_root.clone() else {
            return false;
        };
        if self.doc.is_none() {
            return false;
        }
        self.commit_edit();
        let uxml_text = self.write_uxml();
        let mut ok = match resolve_res_path(&root, &self.doc_path) {
            Some(abs) => write_file_atomic(&abs, &uxml_text).is_ok(),
            None => false,
        };
        if !ok {
            self.diagnostics
                .push(format!("UI Builder: could not write {}", self.doc_path));
        }
        for sheet in &mut self.sheets {
            if !sheet.dirty {
                continue;
            }
            let wrote = match resolve_res_path(&root, &sheet.res_path) {
                Some(abs) => write_file_atomic(&abs, &sheet.sheet.write()).is_ok(),
                None => false,
            };
            if wrote {
                sheet.dirty = false;
            } else {
                self.diagnostics
                    .push(format!("UI Builder: could not write {}", sheet.res_path));
                ok = false;
            }
        }
        if ok {
            self.saved_snapshot = self.take_snapshot();
            self.dirty = false;
            self.doc_revision += 1;
        }
        ok
    }

    pub fn set_active_sheet(&mut self, index: usize) {
        if index < self.sheets.len() && self.active_sheet != index {
            self.active_sheet = index;
            self.selection_revision += 1;
        }
    }

    /// Attaches an existing or new `.uss` sheet `src` to the open document.
    pub fn add_sheet(&mut self, src: &str) -> usize {
        if self.doc.is_none() {
            return 0;
        }
        if let Some(existing) = self.sheets.iter().position(|s| s.src == src) {
            return existing;
        }
        self.begin_edit();
        if let Some(doc) = &mut self.doc {
            doc.root.style_sheets.push(src.to_string());
        }
        let res_path = resolve_relative_path(&self.doc_path, src);
        let entry = if let Some(text) = self
            .project_root
            .as_deref()
            .and_then(|root| resolve_res_path(root, &res_path))
            .and_then(|p| fs::read_to_string(p).ok())
        {
            let (sheet, _) = UssDocument::parse(&text, &res_path);
            SheetEntry {
                src: src.to_string(),
                res_path,
                sheet,
                dirty: false,
            }
        } else {
            SheetEntry {
                src: src.to_string(),
                res_path: res_path.clone(),
                sheet: UssDocument {
                    path: res_path,
                    ..Default::default()
                },
                dirty: true,
            }
        };
        self.sheets.push(entry);
        self.mark_changed(false);
        self.commit_edit();
        self.sheets.len() - 1
    }

    /// Creates a new `.uss` sheet alongside the open `.uxml` document.
    pub fn create_new_sheet_next_to_doc(&mut self) -> usize {
        if self.doc.is_none() {
            return 0;
        }
        let stem = Path::new(&self.doc_path)
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("style")
            .to_string();
        let mut name = format!("{stem}.uss");
        let mut idx = 2usize;
        while let Some(root) = self.project_root.as_deref() {
            let res = resolve_relative_path(&self.doc_path, &name);
            let exists_disk = resolve_res_path(root, &res).is_some_and(|p| p.exists());
            let exists_attached = self.sheets.iter().any(|s| s.src == name);
            if !exists_disk && !exists_attached {
                break;
            }
            name = format!("{stem}{idx}.uss");
            idx += 1;
        }
        let added = self.add_sheet(&name);
        self.active_sheet = added;
        self.selection_revision += 1;
        self.active_sheet
    }

    /// Detaches stylesheet at `sheet_idx` from the document.
    pub fn remove_sheet(&mut self, sheet_idx: usize) {
        if self.doc.is_none() || sheet_idx >= self.sheets.len() {
            return;
        }
        self.begin_edit();
        let src = self.sheets[sheet_idx].src.clone();
        if let Some(doc) = &mut self.doc {
            doc.root.style_sheets.retain(|s| s != &src);
        }
        self.sheets.remove(sheet_idx);
        self.active_sheet = 0;
        self.selection = UiBuilderSelection::document();
        self.mark_changed(false);
        self.commit_edit();
        self.selection_revision += 1;
    }

    fn ensure_active_sheet_in_edit(&mut self) {
        if !self.sheets.is_empty() {
            if self.active_sheet >= self.sheets.len() {
                self.active_sheet = 0;
            }
            return;
        }
        let stem = Path::new(&self.doc_path)
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("style");
        let src = format!("{stem}.uss");
        if let Some(doc) = &mut self.doc {
            doc.root.style_sheets.push(src.clone());
        }
        let res_path = resolve_relative_path(&self.doc_path, &src);
        let entry = if let Some(text) = self
            .project_root
            .as_deref()
            .and_then(|root| resolve_res_path(root, &res_path))
            .and_then(|p| fs::read_to_string(p).ok())
        {
            let (sheet, _) = UssDocument::parse(&text, &res_path);
            SheetEntry {
                src,
                res_path,
                sheet,
                dirty: false,
            }
        } else {
            SheetEntry {
                src,
                res_path: res_path.clone(),
                sheet: UssDocument {
                    path: res_path,
                    ..Default::default()
                },
                dirty: true,
            }
        };
        self.sheets.push(entry);
        self.active_sheet = 0;
    }

    /// Adds a rule with `selector_text` to the active sheet (creating a default sheet if none).
    pub fn add_rule_to_active_sheet(&mut self, selector_text: &str) -> Result<(), String> {
        if self.doc.is_none() {
            return Err("No UI document is open".into());
        }
        validate_selector_list(selector_text)?;
        self.begin_edit();
        self.ensure_active_sheet_in_edit();
        let active = self.active_sheet;
        let sheet = &mut self.sheets[active];
        sheet.sheet.add_rule(selector_text);
        sheet.dirty = true;
        let rule_idx = sheet.sheet.rules.len().saturating_sub(1) as i32;
        self.selection = UiBuilderSelection::selector(active as i32, rule_idx);
        self.mark_changed(false);
        self.commit_edit();
        self.selection_revision += 1;
        Ok(())
    }

    /// Duplicates a USS rule in place and selects the duplicate.
    pub fn duplicate_rule(&mut self, sheet_idx: usize, rule_idx: usize) {
        if sheet_idx >= self.sheets.len() || rule_idx >= self.sheets[sheet_idx].sheet.rules.len() {
            return;
        }
        self.begin_edit();
        let copy = self.sheets[sheet_idx].sheet.rules[rule_idx].clone();
        self.sheets[sheet_idx]
            .sheet
            .rules
            .insert(rule_idx + 1, copy);
        self.sheets[sheet_idx].dirty = true;
        self.selection = UiBuilderSelection::selector(sheet_idx as i32, (rule_idx + 1) as i32);
        self.mark_changed(false);
        self.commit_edit();
        self.selection_revision += 1;
    }

    /// Deletes a USS rule, shifting selector selection if needed (`UIBuilder::DeleteRule`).
    pub fn delete_rule(&mut self, sheet_idx: usize, rule_idx: usize) {
        if sheet_idx >= self.sheets.len() || rule_idx >= self.sheets[sheet_idx].sheet.rules.len() {
            return;
        }
        self.begin_edit();
        self.sheets[sheet_idx].sheet.rules.remove(rule_idx);
        self.sheets[sheet_idx].dirty = true;
        if self.selection.kind == SelectionKind::Selector && self.selection.sheet == sheet_idx as i32
        {
            if self.selection.rule == rule_idx as i32 {
                self.selection = UiBuilderSelection::document();
                self.selection_revision += 1;
            } else if self.selection.rule > rule_idx as i32 {
                self.selection.rule -= 1;
                self.selection_revision += 1;
            }
        }
        self.mark_changed(false);
        self.commit_edit();
    }

    /// Renames a USS rule's selector list after validating syntax.
    pub fn rename_rule(&mut self, sheet_idx: usize, rule_idx: usize, selector_text: &str) -> bool {
        if sheet_idx >= self.sheets.len() || rule_idx >= self.sheets[sheet_idx].sheet.rules.len() {
            return false;
        }
        let Ok(selectors) = validate_selector_list(selector_text) else {
            self.diagnostics
                .push(format!("\"{selector_text}\" is not a valid selector"));
            return false;
        };
        if selectors.is_empty() {
            self.diagnostics
                .push(format!("\"{selector_text}\" is not a valid selector"));
            return false;
        }
        self.begin_edit();
        self.sheets[sheet_idx].sheet.rules[rule_idx].selectors = selectors;
        self.sheets[sheet_idx].dirty = true;
        self.mark_changed(false);
        self.commit_edit();
        true
    }

    /// Computes a path relative to the currently open document (`UIBuilder::RelativeToDocument`).
    pub fn relative_to_document(&self, res_path: &str) -> String {
        let (Some(target_rel), Some(doc_rel)) = (
            res_path.strip_prefix("res://"),
            self.doc_path.strip_prefix("res://"),
        ) else {
            return res_path.to_string();
        };
        let target_parts: Vec<&str> = target_rel.split('/').filter(|s| !s.is_empty()).collect();
        let base_parts: Vec<&str> = Path::new(doc_rel)
            .parent()
            .map(|p| {
                p.components()
                    .filter_map(|c| match c {
                        Component::Normal(os) => os.to_str(),
                        _ => None,
                    })
                    .collect()
            })
            .unwrap_or_default();

        let mut common = 0;
        while common < target_parts.len()
            && common < base_parts.len()
            && target_parts[common] == base_parts[common]
        {
            common += 1;
        }
        let mut out = vec![".."; base_parts.len() - common];
        for seg in &target_parts[common..] {
            out.push(*seg);
        }
        out.join("/")
    }

    pub fn write_uxml(&self) -> String {
        self.doc.as_ref().map_or_else(String::new, UiDocument::write)
    }

    pub fn write_sheet(&self, index: usize) -> String {
        self.sheets
            .get(index)
            .map_or_else(String::new, |s| s.sheet.write())
    }

    // ------------------------------------------------------------- Undo/Redo

    fn take_snapshot(&self) -> Snapshot {
        if self.doc.is_none() {
            return Snapshot::default();
        }
        Snapshot {
            uxml: self.write_uxml(),
            sheets: self
                .sheets
                .iter()
                .map(|s| (s.src.clone(), s.sheet.write()))
                .collect(),
            selection: self.selection.clone(),
        }
    }

    fn restore_snapshot(&mut self, snapshot: &Snapshot) {
        self.hovered_path = None;
        let (doc, _) = UiDocument::parse(&snapshot.uxml, &self.doc_path);
        self.doc = Some(doc);

        let mut next_sheets = Vec::with_capacity(snapshot.sheets.len());
        for (src, text) in &snapshot.sheets {
            let res_path = resolve_relative_path(&self.doc_path, src);
            if let Some(old) = self
                .sheets
                .iter()
                .find(|s| s.src == *src && s.sheet.write() == *text)
            {
                next_sheets.push(old.clone());
            } else {
                let (sheet, _) = UssDocument::parse(text, &res_path);
                next_sheets.push(SheetEntry {
                    src: src.clone(),
                    res_path,
                    sheet,
                    dirty: true,
                });
            }
        }
        self.sheets = next_sheets;
        self.selection = snapshot.selection.clone();
        if self.selection.kind == SelectionKind::Element
            && self.node_at(&self.selection.element).is_none()
        {
            self.selection = UiBuilderSelection::document();
        }
        if self.selection.kind == SelectionKind::Selector && self.selected_rule().is_none() {
            self.selection = UiBuilderSelection::document();
        }
        if self.sheets.is_empty() {
            self.active_sheet = 0;
        } else {
            self.active_sheet = self.active_sheet.min(self.sheets.len() - 1);
        }
        self.update_dirty_from_saved();
        self.preview_dirty = true;
        self.doc_revision += 1;
        self.selection_revision += 1;
        self.preview_revision += 1;
    }

    fn update_dirty_from_saved(&mut self) {
        if self.doc.is_none() {
            self.dirty = false;
            return;
        }
        let current = self.take_snapshot();
        let uxml_dirty = current.uxml != self.saved_snapshot.uxml;
        let mut any_sheet_dirty = false;
        for entry in &mut self.sheets {
            let saved = self
                .saved_snapshot
                .sheets
                .iter()
                .find(|(src, _)| src == &entry.src);
            let cur_text = entry.sheet.write();
            entry.dirty = match saved {
                Some((_, saved_text)) => saved_text != &cur_text,
                None => true,
            };
            any_sheet_dirty |= entry.dirty;
        }
        let sheets_changed = current.sheets.len() != self.saved_snapshot.sheets.len();
        self.dirty = uxml_dirty || any_sheet_dirty || sheets_changed;
    }

    /// Starts an edit transaction (coalescing subsequent mutations until `commit_edit`).
    pub fn begin_edit(&mut self) {
        if !self.edit_open && self.doc.is_some() {
            self.last_committed = self.take_snapshot();
            self.edit_open = true;
        }
    }

    /// Commits an open edit transaction to the undo stack if anything changed.
    pub fn commit_edit(&mut self) {
        if !self.edit_open || self.doc.is_none() {
            return;
        }
        let current = self.take_snapshot();
        if current.uxml != self.last_committed.uxml || current.sheets != self.last_committed.sheets
        {
            self.undo.push(std::mem::take(&mut self.last_committed));
            if self.undo.len() > MAX_UNDO_STEPS {
                self.undo.remove(0);
            }
            self.redo.clear();
            self.last_committed = current;
            self.update_dirty_from_saved();
        }
        self.edit_open = false;
    }

    fn mark_changed(&mut self, coalesced: bool) {
        if !self.edit_open {
            self.undo.push(self.last_committed.clone());
            if self.undo.len() > MAX_UNDO_STEPS {
                self.undo.remove(0);
            }
            self.redo.clear();
            if coalesced {
                self.edit_open = true;
            } else {
                self.last_committed = self.take_snapshot();
            }
        }
        self.dirty = true;
        self.preview_dirty = true;
        self.doc_revision += 1;
        self.preview_revision += 1;
    }

    pub fn can_undo(&self) -> bool {
        !self.undo.is_empty()
    }

    pub fn can_redo(&self) -> bool {
        !self.redo.is_empty()
    }

    pub fn undo(&mut self) {
        if self.doc.is_none() {
            return;
        }
        self.drag = CanvasHandle::None;
        self.hovered_path = None;
        self.commit_edit();
        let Some(prev) = self.undo.pop() else {
            return;
        };
        self.redo.push(self.last_committed.clone());
        self.last_committed = prev.clone();
        self.restore_snapshot(&prev);
    }

    pub fn redo(&mut self) {
        if self.doc.is_none() {
            return;
        }
        self.drag = CanvasHandle::None;
        self.hovered_path = None;
        self.commit_edit();
        let Some(next) = self.redo.pop() else {
            return;
        };
        self.undo.push(self.last_committed.clone());
        self.last_committed = next.clone();
        self.restore_snapshot(&next);
    }

    // ------------------------------------------------------------- Selection

    pub fn current_selection(&self) -> &UiBuilderSelection {
        &self.selection
    }

    pub fn select(&mut self, selection: UiBuilderSelection) {
        if self.selection != selection {
            self.commit_edit();
            self.selection = selection;
            if self.selection.kind == SelectionKind::Selector
                && self.selection.sheet >= 0
                && (self.selection.sheet as usize) < self.sheets.len()
            {
                self.active_sheet = self.selection.sheet as usize;
            }
            self.selection_revision += 1;
        }
    }

    pub fn node_at(&self, path: &[usize]) -> Option<&UiElement> {
        let mut node = &self.doc.as_ref()?.root;
        for &idx in path {
            node = node.children.get(idx)?;
        }
        Some(node)
    }

    pub fn node_at_mut(&mut self, path: &[usize]) -> Option<&mut UiElement> {
        let mut node = &mut self.doc.as_mut()?.root;
        for &idx in path {
            node = node.children.get_mut(idx)?;
        }
        Some(node)
    }

    pub fn selected_node(&self) -> Option<&UiElement> {
        if self.selection.kind != SelectionKind::Element {
            return None;
        }
        self.node_at(&self.selection.element)
    }

    pub fn selected_rule(&self) -> Option<&UssRule> {
        if self.selection.kind != SelectionKind::Selector {
            return None;
        }
        let si = usize::try_from(self.selection.sheet).ok()?;
        let ri = usize::try_from(self.selection.rule).ok()?;
        self.sheets.get(si)?.sheet.rules.get(ri)
    }

    pub fn select_parent(&mut self) {
        match self.selection.kind {
            SelectionKind::Element => {
                if self.selection.element.len() <= 1 {
                    self.select(UiBuilderSelection::document());
                } else {
                    let parent = self.selection.element[..self.selection.element.len() - 1].to_vec();
                    self.select(UiBuilderSelection::element(parent));
                }
            }
            SelectionKind::Selector => self.select(UiBuilderSelection::document()),
            _ => {}
        }
    }

    // ------------------------------------------------------------- Hierarchy

    /// Creates a new element with sensible default attributes (`UIBuilder::NewNode`).
    pub fn new_node(type_name: &str) -> UiElement {
        let mut node = UiElement::new(type_name);
        match type_name {
            "Label" | "Button" | "RepeatButton" | "Foldout" | "GroupBox" => {
                node.attributes.push(UxmlAttribute {
                    name: "text".into(),
                    value: type_name.into(),
                });
            }
            "Toggle" | "Slider" | "SliderInt" | "TextField" | "IntegerField" | "FloatField"
            | "RadioButton" => {
                node.attributes.push(UxmlAttribute {
                    name: "label".into(),
                    value: type_name.into(),
                });
            }
            "ProgressBar" => {
                node.attributes.push(UxmlAttribute {
                    name: "title".into(),
                    value: "Progress".into(),
                });
                node.attributes.push(UxmlAttribute {
                    name: "value".into(),
                    value: "50".into(),
                });
            }
            _ => {}
        }
        node
    }

    /// Inserts `node` as a child of `parent_path` at `index` (clamped).
    pub fn insert_node(&mut self, parent_path: &[usize], index: usize, node: UiElement) {
        if self.node_at(parent_path).is_none() {
            return;
        }
        self.begin_edit();
        let Some(parent) = self.node_at_mut(parent_path) else {
            self.commit_edit();
            return;
        };
        let clamped = index.min(parent.children.len());
        parent.children.insert(clamped, node);
        let mut new_path = parent_path.to_vec();
        new_path.push(clamped);
        self.selection = UiBuilderSelection::element(new_path);
        self.hovered_path = None;
        self.mark_changed(false);
        self.commit_edit();
        self.selection_revision += 1;
    }

    /// Smart element insertion mirroring `me_ui_add_element`:
    /// if `parent_path` is empty and a leaf element is selected, inserts as its next sibling.
    pub fn add_element_smart(&mut self, type_name: &str, parent_path_csv: &str) {
        if !self.is_open() {
            return;
        }
        let mut parent = parse_path_csv(parent_path_csv);
        let mut insert_idx: Option<usize> = None;
        if parent.is_empty()
            && parent_path_csv.is_empty()
            && self.selection.kind == SelectionKind::Element
            && !self.selection.element.is_empty()
        {
            let sel_path = self.selection.element.clone();
            if let Some(sel_node) = self.node_at(&sel_path)
                && !is_container_type(&sel_node.node_type)
            {
                parent = sel_path[..sel_path.len() - 1].to_vec();
                insert_idx = Some(sel_path[sel_path.len() - 1] + 1);
            } else {
                parent = sel_path;
            }
        }
        let idx = insert_idx.unwrap_or_else(|| {
            self.node_at(&parent)
                .map_or(0, |parent_node| parent_node.children.len())
        });
        self.insert_node(&parent, idx, Self::new_node(type_name));
    }

    /// Removes and returns the element at `path`.
    pub fn remove_node(&mut self, path: &[usize]) -> Option<UiElement> {
        if path.is_empty() {
            return None;
        }
        let parent_path = &path[..path.len() - 1];
        let child_idx = *path.last()?;
        let parent = self.node_at_mut(parent_path)?;
        if child_idx >= parent.children.len() {
            return None;
        }
        let removed = parent.children.remove(child_idx);
        self.hovered_path = None;
        self.mark_changed(true);
        Some(removed)
    }

    /// Moves element at `from` into `parent_path` at `index` (`UIBuilder::MoveNode`).
    pub fn move_node(&mut self, from: &[usize], parent_path: &[usize], mut index: usize) {
        if from.is_empty() {
            return;
        }
        // Cannot move into self or descendant
        if parent_path.len() >= from.len() && parent_path[..from.len()] == *from {
            return;
        }
        let from_parent = &from[..from.len() - 1];
        let from_idx = from[from.len() - 1];
        // No-op move
        if from_parent == parent_path && (index == from_idx || index == from_idx + 1) {
            return;
        }
        if self.node_at(from).is_none() || self.node_at(parent_path).is_none() {
            return;
        }
        self.begin_edit();
        let mut target = parent_path.to_vec();
        if from.len() <= target.len() {
            let depth = from.len() - 1;
            if from[..depth] == target[..depth] && target[depth] > from_idx {
                target[depth] -= 1;
            }
        }
        if from_parent == parent_path && index > from_idx {
            index -= 1;
        }
        let Some(node) = self.remove_node(from) else {
            self.commit_edit();
            return;
        };
        let Some(parent) = self.node_at_mut(&target) else {
            self.commit_edit();
            return;
        };
        let clamped = index.min(parent.children.len());
        parent.children.insert(clamped, node);
        let mut new_path = target;
        new_path.push(clamped);
        self.selection = UiBuilderSelection::element(new_path);
        self.hovered_path = None;
        self.mark_changed(false);
        self.commit_edit();
        self.selection_revision += 1;
    }

    /// Reorders element at `path` among its siblings by `delta` (`-1` up, `+1` down).
    pub fn move_sibling(&mut self, path: &[usize], delta: i32) {
        if path.is_empty() || delta == 0 {
            return;
        }
        let parent_path = &path[..path.len() - 1];
        let Some(parent) = self.node_at(parent_path) else {
            return;
        };
        let cur = path[path.len() - 1] as i32;
        let count = parent.children.len() as i32;
        if cur < 0 || cur >= count {
            return;
        }
        let target_idx = (cur + delta).clamp(0, count - 1);
        if target_idx == cur {
            return;
        }
        let insert_pos = if delta > 0 {
            (target_idx + 1) as usize
        } else {
            target_idx as usize
        };
        self.move_node(path, parent_path, insert_pos);
    }

    /// Wraps the element at `path` inside a new `VisualElement`.
    pub fn wrap_in_visual_element(&mut self, path: &[usize]) {
        if path.is_empty() {
            return;
        }
        self.begin_edit();
        let Some(removed) = self.remove_node(path) else {
            self.commit_edit();
            return;
        };
        let parent = &path[..path.len() - 1];
        let mut wrapper = Self::new_node("VisualElement");
        wrapper.children.push(removed);
        self.insert_node(parent, path[path.len() - 1], wrapper);
    }

    /// Replaces container at `path` with its own children.
    pub fn unwrap_element(&mut self, path: &[usize]) {
        if path.is_empty() {
            return;
        }
        if self.node_at(path).is_none_or(|n| n.children.is_empty()) {
            return;
        }
        self.begin_edit();
        let Some(removed) = self.remove_node(path) else {
            self.commit_edit();
            return;
        };
        let parent_path = path[..path.len() - 1].to_vec();
        let Some(parent) = self.node_at_mut(&parent_path) else {
            self.commit_edit();
            return;
        };
        let index = path[path.len() - 1].min(parent.children.len());
        for (i, child) in removed.children.into_iter().enumerate() {
            parent.children.insert(index + i, child);
        }
        let mut new_path = parent_path;
        new_path.push(index);
        self.selection = UiBuilderSelection::element(new_path);
        self.hovered_path = None;
        self.mark_changed(false);
        self.commit_edit();
        self.selection_revision += 1;
    }

    /// Deletes the currently selected element or USS rule (`UIBuilder::DeleteSelected`).
    pub fn delete_selected(&mut self) {
        match self.selection.kind {
            SelectionKind::Element => {
                if self.selection.element.is_empty()
                    || self.node_at(&self.selection.element).is_none()
                {
                    return;
                }
                let path = self.selection.element.clone();
                self.begin_edit();
                self.remove_node(&path);
                self.selection = UiBuilderSelection::document();
                self.mark_changed(false);
                self.commit_edit();
                self.selection_revision += 1;
            }
            SelectionKind::Selector if self.selected_rule().is_some() => {
                let si = self.selection.sheet as usize;
                let ri = self.selection.rule as usize;
                self.delete_rule(si, ri);
            }
            _ => {}
        }
    }

    /// Duplicates the currently selected element or USS rule (`UIBuilder::DuplicateSelected`).
    pub fn duplicate_selected(&mut self) {
        if self.selection.kind == SelectionKind::Selector && self.selected_rule().is_some() {
            let si = self.selection.sheet as usize;
            let ri = self.selection.rule as usize;
            self.duplicate_rule(si, ri);
            return;
        }
        if self.selection.kind != SelectionKind::Element || self.selection.element.is_empty() {
            return;
        }
        let path = self.selection.element.clone();
        let Some(mut copy) = self.node_at(&path).cloned() else {
            return;
        };
        if let Some(name) = copy.find_attribute("name").map(str::to_string)
            && !name.is_empty()
        {
            copy.set_attribute("name", format!("{name}-copy"));
        }
        let parent = &path[..path.len() - 1];
        self.insert_node(parent, path[path.len() - 1] + 1, copy);
    }

    /// Removes a `<ui:Template>` reference by index.
    pub fn remove_template(&mut self, index: usize) {
        if self
            .doc
            .as_ref()
            .is_none_or(|d| index >= d.templates.len())
        {
            return;
        }
        self.begin_edit();
        if let Some(doc) = &mut self.doc {
            doc.templates.remove(index);
        }
        self.mark_changed(false);
        self.commit_edit();
    }

    // --------------------------------------------------------- Styles & Attrs

    /// Resolves declared styles for either a selected rule or a selected element.
    pub fn resolve_declared_styles(
        &self,
        element_path: Option<&[usize]>,
        rule_ref: Option<(usize, usize)>,
    ) -> (Vec<Option<StyleValue>>, Vec<String>) {
        let mut declared = vec![None; STYLE_PROPERTY_COUNT];
        let mut declared_text = vec![String::new(); STYLE_PROPERTY_COUNT];

        let (decls, base): (Vec<UssDeclaration>, &str) = if let Some((si, ri)) = rule_ref {
            let Some(entry) = self.sheets.get(si) else {
                return (declared, declared_text);
            };
            let Some(rule) = entry.sheet.rules.get(ri) else {
                return (declared, declared_text);
            };
            (rule.declarations.clone(), entry.res_path.as_str())
        } else if let Some(path) = element_path {
            let Some(node) = self.node_at(path) else {
                return (declared, declared_text);
            };
            (node.inline_declarations(), self.doc_path.as_str())
        } else {
            return (declared, declared_text);
        };

        let variables = HashMap::new();
        for d in &decls {
            for exp in expand_declaration(&d.property, &d.tokens) {
                let idx = exp.id.index();
                declared_text[idx] = tokens_to_string(&exp.tokens);
                let Some(tokens) = substitute_variables(&exp.tokens, &variables) else {
                    continue;
                };
                if let Some(val) = parse_style_value(exp.id, &tokens, base) {
                    declared[idx] = Some(val);
                }
            }
        }
        (declared, declared_text)
    }

    /// Sets a style property on the currently selected element or USS rule.
    /// No-op if `kDocument` or `kNone` is selected (`UndoToSavedStateClearsDirtyAndGuardsDocumentStyleEdits`).
    pub fn set_style_selected(&mut self, property: &str, value: &str, coalesced: bool) {
        match self.selection.kind {
            SelectionKind::Selector => {
                let Ok(si) = usize::try_from(self.selection.sheet) else {
                    return;
                };
                let Ok(ri) = usize::try_from(self.selection.rule) else {
                    return;
                };
                if si >= self.sheets.len() || ri >= self.sheets[si].sheet.rules.len() {
                    return;
                }
                if !coalesced {
                    self.begin_edit();
                }
                self.sheets[si].sheet.rules[ri].set_declaration(property, value);
                self.sheets[si].dirty = true;
                self.mark_changed(coalesced);
                if !coalesced {
                    self.commit_edit();
                }
            }
            SelectionKind::Element => {
                let path = self.selection.element.clone();
                self.set_inline_style(&path, property, value, coalesced);
            }
            SelectionKind::None | SelectionKind::Document => {}
        }
    }

    /// Sets an inline style property on the element at `element_path`.
    pub fn set_inline_style(
        &mut self,
        element_path: &[usize],
        property: &str,
        value: &str,
        coalesced: bool,
    ) {
        if self.node_at(element_path).is_none() {
            return;
        }
        if !coalesced {
            self.begin_edit();
        }
        if let Some(node) = self.node_at_mut(element_path) {
            let mut decls = node.inline_declarations();
            let mut found = false;
            for d in &mut decls {
                if d.property == property {
                    d.value = value.to_string();
                    d.tokens = tokenize_style_value(value);
                    found = true;
                }
            }
            if !found {
                decls.push(UssDeclaration {
                    property: property.to_string(),
                    value: value.to_string(),
                    tokens: tokenize_style_value(value),
                    line: 0,
                });
            }
            node.set_inline_declarations(&decls);
        }
        self.mark_changed(coalesced);
        if !coalesced {
            self.commit_edit();
        }
    }

    /// Unsets a style property (including any shorthand expanding to it) on the selection.
    pub fn unset_style_selected(&mut self, property: &str) {
        let covers = |d: &UssDeclaration| -> bool {
            if d.property == property {
                return true;
            }
            expand_declaration(&d.property, &d.tokens)
                .iter()
                .any(|e| e.id.name() == property)
        };
        match self.selection.kind {
            SelectionKind::Selector => {
                let Ok(si) = usize::try_from(self.selection.sheet) else {
                    return;
                };
                let Ok(ri) = usize::try_from(self.selection.rule) else {
                    return;
                };
                if si >= self.sheets.len() || ri >= self.sheets[si].sheet.rules.len() {
                    return;
                }
                self.begin_edit();
                self.sheets[si].sheet.rules[ri]
                    .declarations
                    .retain(|d| !covers(d));
                self.sheets[si].dirty = true;
                self.mark_changed(false);
                self.commit_edit();
            }
            SelectionKind::Element => {
                let path = self.selection.element.clone();
                if self.node_at(&path).is_none() {
                    return;
                }
                self.begin_edit();
                if let Some(node) = self.node_at_mut(&path) {
                    let mut decls = node.inline_declarations();
                    decls.retain(|d| !covers(d));
                    node.set_inline_declarations(&decls);
                }
                self.mark_changed(false);
                self.commit_edit();
            }
            SelectionKind::None | SelectionKind::Document => {}
        }
    }

    /// Sets a CSS custom property (`--var`) on a rule.
    pub fn set_variable(
        &mut self,
        sheet_idx: usize,
        rule_idx: usize,
        property: &str,
        value: &str,
        coalesced: bool,
    ) {
        if sheet_idx >= self.sheets.len() || rule_idx >= self.sheets[sheet_idx].sheet.rules.len() {
            return;
        }
        if !coalesced {
            self.begin_edit();
        }
        self.sheets[sheet_idx].sheet.rules[rule_idx].set_declaration(property, value);
        self.sheets[sheet_idx].dirty = true;
        self.mark_changed(coalesced);
        if !coalesced {
            self.commit_edit();
        }
    }

    /// Removes a declaration by index from a rule.
    pub fn remove_variable(&mut self, sheet_idx: usize, rule_idx: usize, decl_index: usize) {
        if sheet_idx >= self.sheets.len() || rule_idx >= self.sheets[sheet_idx].sheet.rules.len() {
            return;
        }
        if decl_index >= self.sheets[sheet_idx].sheet.rules[rule_idx].declarations.len() {
            return;
        }
        self.begin_edit();
        self.sheets[sheet_idx].sheet.rules[rule_idx]
            .declarations
            .remove(decl_index);
        self.sheets[sheet_idx].dirty = true;
        self.mark_changed(false);
        self.commit_edit();
    }

    /// Adds a new `--*` custom property initialized to `"0"` on a rule.
    pub fn add_variable(&mut self, sheet_idx: usize, rule_idx: usize, property: &str) -> bool {
        if sheet_idx >= self.sheets.len() || rule_idx >= self.sheets[sheet_idx].sheet.rules.len() {
            return false;
        }
        if !property.starts_with("--") || property.len() <= 2 {
            return false;
        }
        self.begin_edit();
        self.sheets[sheet_idx].sheet.rules[rule_idx].set_declaration(property, "0");
        self.sheets[sheet_idx].dirty = true;
        self.mark_changed(false);
        self.commit_edit();
        true
    }

    /// Extracts all inline `style="..."` declarations on `element_path` into a
    /// `.class_name` rule in the active stylesheet (creating one if none exists),
    /// removes `style`, and appends `class_name` to the element's `class` attribute.
    pub fn extract_to_class(&mut self, element_path: &[usize], class_name: &str) -> bool {
        let clean = class_name.trim().trim_start_matches('.');
        if clean.is_empty() || parse_selector(&format!(".{clean}")).is_err() {
            self.diagnostics
                .push(format!("\"{class_name}\" is not a valid class name"));
            return false;
        }
        let Some(inline_decls) = self.node_at(element_path).map(UiElement::inline_declarations)
        else {
            return false;
        };
        self.begin_edit();
        self.ensure_active_sheet_in_edit();
        let active = self.active_sheet;
        let sel = format!(".{clean}");
        {
            let sheet_entry = &mut self.sheets[active];
            let rule = if sheet_entry.sheet.find_rule(&sel).is_some() {
                sheet_entry.sheet.find_rule_mut(&sel).expect("exists")
            } else {
                sheet_entry.sheet.add_rule(&sel)
            };
            for d in &inline_decls {
                rule.set_declaration(&d.property, &d.value);
            }
            sheet_entry.dirty = true;
        }
        if let Some(node) = self.node_at_mut(element_path) {
            node.remove_attribute("style");
            let existing = node.find_attribute("class").unwrap_or("").to_string();
            let already_has = existing.split_whitespace().any(|c| c == clean);
            let next_classes = if existing.is_empty() {
                clean.to_string()
            } else if already_has {
                existing
            } else {
                format!("{existing} {clean}")
            };
            node.set_attribute("class", next_classes);
        }
        self.mark_changed(false);
        self.commit_edit();
        true
    }

    /// Extracts inline styles on the currently selected element to `class_name`.
    pub fn extract_selected_to_class(&mut self, class_name: &str) -> bool {
        if self.selection.kind != SelectionKind::Element {
            return false;
        }
        let path = self.selection.element.clone();
        self.extract_to_class(&path, class_name)
    }

    /// Returns all USS rules from attached sheets matching `element_path`,
    /// ordered highest-priority first (`UIBuilder::MatchingSelectors`).
    pub fn matching_selectors(&self, element_path: &[usize]) -> Vec<MatchingRuleInfo> {
        let Some(doc) = &self.doc else {
            return Vec::new();
        };
        let mut chain: Vec<(&UiElement, bool)> = vec![(&doc.root, true)];
        let mut cur = &doc.root;
        for &idx in element_path {
            let Some(child) = cur.children.get(idx) else {
                return Vec::new();
            };
            chain.push((child, false));
            cur = child;
        }
        struct Matched<'a> {
            sheet_idx: usize,
            rule_order: usize,
            specificity: i32,
            selector: &'a ComplexSelector,
            rule: &'a UssRule,
            sheet_path: &'a str,
        }
        let mut matches: Vec<Matched<'_>> = Vec::new();
        for (si, entry) in self.sheets.iter().enumerate() {
            for (ri, rule) in entry.sheet.rules.iter().enumerate() {
                let mut best: Option<&ComplexSelector> = None;
                for sel in &rule.selectors {
                    if selector_matches_chain(sel, &chain)
                        && best.is_none_or(|b| sel.specificity > b.specificity)
                    {
                        best = Some(sel);
                    }
                }
                if let Some(sel) = best {
                    matches.push(Matched {
                        sheet_idx: si,
                        rule_order: ri,
                        specificity: sel.specificity,
                        selector: sel,
                        rule,
                        sheet_path: &entry.sheet.path,
                    });
                }
            }
        }
        matches.sort_by_key(|m| (m.specificity, m.sheet_idx, m.rule_order));
        matches
            .into_iter()
            .rev()
            .map(|m| {
                let sheet_file = Path::new(m.sheet_path)
                    .file_name()
                    .and_then(|n| n.to_str())
                    .unwrap_or(m.sheet_path)
                    .to_string();
                let mut tooltip = String::new();
                for d in &m.rule.declarations {
                    let _ = writeln!(tooltip, "{}: {};", d.property, d.value);
                }
                MatchingRuleInfo {
                    selector_text: m.selector.text.clone(),
                    sheet_file,
                    sheet_index: m.sheet_idx as i32,
                    rule_order: m.rule_order as i32,
                    tooltip,
                }
            })
            .collect()
    }

    /// Sets an attribute on the element at `element_path` (`UIBuilder::SetAttribute`).
    pub fn set_attribute(
        &mut self,
        element_path: &[usize],
        name: &str,
        value: &str,
        default_value: &str,
        coalesced: bool,
    ) {
        if self.node_at(element_path).is_none() {
            return;
        }
        if !coalesced {
            self.begin_edit();
        }
        if let Some(node) = self.node_at_mut(element_path) {
            if value == default_value && name != "text" {
                node.remove_attribute(name);
            } else {
                node.set_attribute(name, value);
            }
        }
        self.mark_changed(coalesced);
        if !coalesced {
            self.commit_edit();
        }
    }

    /// Sets an attribute on the currently selected element, automatically resolving
    /// its default value from the built-in control registry (`me_ui_set_attribute`).
    pub fn set_attribute_selected(&mut self, name: &str, value: &str) {
        if self.selection.kind != SelectionKind::Element {
            return;
        }
        let path = self.selection.element.clone();
        let default_val = self
            .node_at(&path)
            .and_then(|n| find_uxml_type(&n.node_type))
            .and_then(|t| t.attributes.iter().find(|a| a.name == name))
            .map_or("", |a| a.default_value)
            .to_string();
        self.set_attribute(&path, name, value, &default_val, false);
    }

    /// Removes an attribute from the element at `element_path`.
    pub fn unset_attribute(&mut self, element_path: &[usize], name: &str) {
        if self.node_at(element_path).is_none() {
            return;
        }
        self.begin_edit();
        if let Some(node) = self.node_at_mut(element_path) {
            node.remove_attribute(name);
        }
        self.mark_changed(false);
        self.commit_edit();
    }

    /// Sets the `class` attribute from a list of class names.
    pub fn set_class_list(&mut self, element_path: &[usize], classes: &[&str]) {
        if self.node_at(element_path).is_none() {
            return;
        }
        self.begin_edit();
        let joined = classes.join(" ");
        if let Some(node) = self.node_at_mut(element_path) {
            if joined.is_empty() {
                node.remove_attribute("class");
            } else {
                node.set_attribute("class", joined);
            }
        }
        self.mark_changed(false);
        self.commit_edit();
    }

    /// Sets classes on the selected element from a whitespace-separated string (`me_ui_set_classes`).
    pub fn set_classes_selected(&mut self, classes_ws: &str) {
        if self.selection.kind != SelectionKind::Element {
            return;
        }
        let path = self.selection.element.clone();
        let classes: Vec<&str> = classes_ws.split_whitespace().collect();
        self.set_class_list(&path, &classes);
    }

    /// Adds a default `<ui:DataBinding>` on the element at `element_path`.
    pub fn add_binding(&mut self, element_path: &[usize]) {
        let Some(prop) = self.node_at(element_path).map(|node| {
            let t = find_uxml_type(&node.node_type);
            if node.find_attribute("value").is_some()
                || t.is_some_and(|ti| ti.name != "Label" && ti.name != "Button")
            {
                "value".to_string()
            } else {
                "text".to_string()
            }
        }) else {
            return;
        };
        self.begin_edit();
        if let Some(node) = self.node_at_mut(element_path) {
            node.bindings.push(UxmlBindingDesc {
                property: prop,
                data_source_path: String::new(),
                mode: BindingMode::ToTarget,
            });
        }
        self.mark_changed(false);
        self.commit_edit();
    }

    /// Removes a data binding by index.
    pub fn remove_binding(&mut self, element_path: &[usize], idx: usize) {
        if self
            .node_at(element_path)
            .is_none_or(|n| idx >= n.bindings.len())
        {
            return;
        }
        self.begin_edit();
        if let Some(node) = self.node_at_mut(element_path) {
            node.bindings.remove(idx);
        }
        self.mark_changed(false);
        self.commit_edit();
    }

    /// Updates a data binding by index.
    pub fn update_binding(
        &mut self,
        element_path: &[usize],
        idx: usize,
        binding: UxmlBindingDesc,
        coalesced: bool,
    ) {
        if self
            .node_at(element_path)
            .is_none_or(|n| idx >= n.bindings.len())
        {
            return;
        }
        if !coalesced {
            self.begin_edit();
        }
        if let Some(node) = self.node_at_mut(element_path) {
            node.bindings[idx] = binding;
        }
        self.mark_changed(coalesced);
        if !coalesced {
            self.commit_edit();
        }
    }

    // --------------------------------------------------- In-Memory Cooking

    /// Cooks the currently open `.uxml` (`"MUIX"`) and all attached `.uss`
    /// stylesheets (`"MUSS"`) directly to in-memory FlatBuffers byte buffers
    /// ready to transmit to `mercury_runtime_host` (`LoadCookedUi`) with zero disk I/O.
    pub fn cook_in_memory(&self) -> Option<CookedUiBundle> {
        let doc = self.doc.as_ref()?;
        let uxml_bytes = doc.cook_to_fbs();
        let sheets = self
            .sheets
            .iter()
            .map(|se| (se.res_path.clone(), se.sheet.cook_to_fbs()))
            .collect();
        Some(CookedUiBundle {
            uxml_path: self.doc_path.clone(),
            uxml_bytes,
            sheets,
        })
    }

    // ------------------------------------------------- Layout Rects & Canvas

    /// Stores layout rectangles received from `mercury_runtime_host` (`LoadCookedUi`).
    pub fn set_layout_rects(&mut self, rects: Vec<ElementLayoutRect>) {
        self.layout_rects = rects;
        self.preview_dirty = false;
    }

    /// Returns the currently stored layout rectangles.
    pub fn layout_rects(&self) -> &[ElementLayoutRect] {
        &self.layout_rects
    }

    /// Looks up the layout rectangle for an element path.
    pub fn layout_rect_for(&self, path: &[usize]) -> Option<&ElementLayoutRect> {
        self.layout_rects.iter().find(|r| r.element_path == path)
    }

    /// Computes approximate layout rectangles locally from matched USS rules
    /// and inline styles (useful for offline authoring & tests before a runtime
    /// host pushes exact Yoga/Flexbox rects).
    pub fn update_layout_from_styles(&mut self) {
        let Some(doc) = self.doc.clone() else {
            self.layout_rects.clear();
            return;
        };
        let canvas_w = self.canvas_size[0].max(1) as f32;
        let canvas_h = self.canvas_size[1].max(1) as f32;
        let mut rects = Vec::new();
        let mut path = Vec::new();
        let root_box = UiRect::new(0.0, 0.0, canvas_w, canvas_h);
        self.compute_children_layout(&doc.root.children, root_box, &mut path, &mut rects);
        self.layout_rects = rects;
        self.preview_dirty = false;
    }

    fn resolved_style_for_path(&self, path: &[usize]) -> Vec<Option<StyleValue>> {
        let mut resolved = vec![None; STYLE_PROPERTY_COUNT];
        let matched = self.matching_selectors(path);
        // Apply from lowest priority to highest priority
        for info in matched.into_iter().rev() {
            if let Ok(si) = usize::try_from(info.sheet_index)
                && let Ok(ri) = usize::try_from(info.rule_order)
                && let Some(entry) = self.sheets.get(si)
                && let Some(rule) = entry.sheet.rules.get(ri)
            {
                for d in &rule.declarations {
                    for exp in expand_declaration(&d.property, &d.tokens) {
                        if let Some(v) = parse_style_value(exp.id, &exp.tokens, &entry.res_path) {
                            resolved[exp.id.index()] = Some(v);
                        }
                    }
                }
            }
        }
        if let Some(node) = self.node_at(path) {
            for d in node.inline_declarations() {
                for exp in expand_declaration(&d.property, &d.tokens) {
                    if let Some(v) = parse_style_value(exp.id, &exp.tokens, &self.doc_path) {
                        resolved[exp.id.index()] = Some(v);
                    }
                }
            }
        }
        resolved
    }

    fn compute_children_layout(
        &self,
        children: &[UiElement],
        parent_content: UiRect,
        path: &mut Vec<usize>,
        out: &mut Vec<ElementLayoutRect>,
    ) {
        use StylePropertyId as P;
        let mut flow_y = 0.0f32;
        for (i, child) in children.iter().enumerate() {
            path.push(i);
            let st = self.resolved_style_for_path(path);

            let display_none = matches!(st[P::Display.index()], Some(StyleValue::Enum(1)));
            let is_absolute = matches!(st[P::Position.index()], Some(StyleValue::Enum(1)));

            let resolve_len = |pid: StylePropertyId, reference: f32| -> Option<f32> {
                match st[pid.index()] {
                    Some(StyleValue::Length(l)) => match l.unit {
                        LengthUnit::Pixel => Some(l.value),
                        LengthUnit::Percent => Some(l.value * reference / 100.0),
                        LengthUnit::Auto | LengthUnit::None => None,
                    },
                    _ => None,
                }
            };

            let ml = resolve_len(P::MarginLeft, parent_content.width).unwrap_or(0.0);
            let mt = resolve_len(P::MarginTop, parent_content.width).unwrap_or(0.0);
            let mr = resolve_len(P::MarginRight, parent_content.width).unwrap_or(0.0);
            let mb = resolve_len(P::MarginBottom, parent_content.width).unwrap_or(0.0);

            let pl = resolve_len(P::PaddingLeft, parent_content.width).unwrap_or(0.0);
            let pt = resolve_len(P::PaddingTop, parent_content.width).unwrap_or(0.0);
            let pr = resolve_len(P::PaddingRight, parent_content.width).unwrap_or(0.0);
            let pb = resolve_len(P::PaddingBottom, parent_content.width).unwrap_or(0.0);

            let default_h = match child.node_type.as_str() {
                "Label" | "TextElement" => 20.0,
                "Button" | "RepeatButton" | "TextField" | "Toggle" => 24.0,
                _ => {
                    if child.children.is_empty() {
                        24.0
                    } else {
                        parent_content.height
                    }
                }
            };
            let w = resolve_len(P::Width, parent_content.width)
                .unwrap_or((parent_content.width - ml - mr).max(0.0))
                .max(0.0);
            let h = resolve_len(P::Height, parent_content.height)
                .unwrap_or(default_h)
                .max(0.0);

            let (local_x, local_y) = if is_absolute {
                let lx = resolve_len(P::Left, parent_content.width).unwrap_or(0.0) + ml;
                let ly = resolve_len(P::Top, parent_content.height).unwrap_or(0.0) + mt;
                (lx, ly)
            } else {
                let lx = ml;
                let ly = flow_y + mt;
                if !display_none {
                    flow_y += mt + h + mb;
                }
                (lx, ly)
            };

            let world = UiRect::new(
                parent_content.x + local_x,
                parent_content.y + local_y,
                w,
                h,
            );
            let local = UiRect::new(local_x, local_y, w, h);
            let content = UiRect::new(pl, pt, (w - pl - pr).max(0.0), (h - pt - pb).max(0.0));

            out.push(ElementLayoutRect {
                element_path: path.clone(),
                world_bound: world,
                layout_rect: local,
                content_rect: content,
                margins: [ml, mt, mr, mb],
                is_absolute,
                display_none,
            });

            if !display_none && !child.children.is_empty() {
                let child_origin = UiRect::new(
                    world.x + content.x,
                    world.y + content.y,
                    content.width,
                    content.height,
                );
                self.compute_children_layout(&child.children, child_origin, path, out);
            }
            path.pop();
        }
    }

    pub const fn canvas_size(&self) -> [i32; 2] {
        self.canvas_size
    }

    pub fn set_canvas_size(&mut self, size: [i32; 2], fit: bool) {
        let clamped = [size[0].clamp(16, 8192), size[1].clamp(16, 8192)];
        if self.canvas_size != clamped {
            self.canvas_size = clamped;
            self.preview_revision += 1;
        }
        if fit {
            self.fit_on_open = true;
        }
    }

    pub const fn zoom(&self) -> f32 {
        self.zoom
    }
    pub fn set_zoom(&mut self, zoom: f32) {
        self.zoom = zoom.clamp(0.1, 4.0);
    }

    pub const fn pan(&self) -> [f32; 2] {
        self.pan
    }
    pub fn set_pan(&mut self, pan: [f32; 2]) {
        self.pan = pan;
    }

    pub const fn background(&self) -> [f32; 4] {
        self.background
    }
    pub fn set_background(&mut self, bg: [f32; 4]) {
        if self.background != bg {
            self.background = bg;
            self.preview_revision += 1;
        }
    }

    pub fn theme(&self) -> &str {
        &self.theme
    }
    pub fn set_theme(&mut self, theme: &str) {
        if self.theme != theme {
            self.theme = theme.to_string();
            self.preview_revision += 1;
        }
    }

    pub const fn preview_mode(&self) -> bool {
        self.preview_mode
    }
    pub fn set_preview_mode(&mut self, preview: bool) {
        if self.preview_mode != preview {
            self.preview_mode = preview;
            self.drag = CanvasHandle::None;
            self.hovered_path = None;
            self.selection_revision += 1;
            self.preview_revision += 1;
        }
    }

    pub fn request_fit(&mut self) {
        self.fit_on_open = true;
    }

    pub fn fit_if_requested(&mut self, viewport_size: [f32; 2]) -> bool {
        if !self.fit_on_open || viewport_size[0] < 8.0 || viewport_size[1] < 8.0 {
            return false;
        }
        self.fit_to_viewport(viewport_size);
        self.fit_on_open = false;
        true
    }

    pub fn fit_to_viewport(&mut self, viewport_size: [f32; 2]) {
        if viewport_size[0] < 8.0 || viewport_size[1] < 8.0 {
            return;
        }
        let zx = (viewport_size[0] - 40.0) / self.canvas_size[0] as f32;
        let zy = (viewport_size[1] - 40.0) / self.canvas_size[1] as f32;
        self.zoom = zx.min(zy).clamp(0.1, 4.0);
        self.pan = [0.0, 0.0];
    }

    pub fn reset_zoom_1_to_1(&mut self) {
        self.zoom = 1.0;
        self.pan = [0.0, 0.0];
    }

    /// Computes `(origin_x, origin_y, draw_w, draw_h, zoom, pan_x, pan_y)` matching `me_ui_canvas_layout`.
    pub fn canvas_layout(&mut self, vw: f32, vh: f32) -> (f32, f32, f32, f32, f32, f32, f32) {
        if vw > 1.0 && vh > 1.0 {
            self.fit_if_requested([vw, vh]);
        }
        let origin = self.compute_canvas_origin([vw, vh]);
        let draw_w = (self.canvas_size[0] as f32 * self.zoom).round();
        let draw_h = (self.canvas_size[1] as f32 * self.zoom).round();
        (
            origin[0],
            origin[1],
            draw_w,
            draw_h,
            self.zoom,
            self.pan[0],
            self.pan[1],
        )
    }

    pub fn compute_canvas_origin(&self, viewport_size: [f32; 2]) -> [f32; 2] {
        let canvas_px = [
            (self.canvas_size[0] as f32 * self.zoom).round(),
            (self.canvas_size[1] as f32 * self.zoom).round(),
        ];
        [
            ((viewport_size[0] - canvas_px[0]) * 0.5 + self.pan[0]).round(),
            ((viewport_size[1] - canvas_px[1]) * 0.5 + self.pan[1]).round(),
        ]
    }

    pub fn screen_to_canvas(&self, local_mouse: [f32; 2], origin: [f32; 2]) -> [f32; 2] {
        let safe_zoom = self.zoom.max(0.05);
        [
            (local_mouse[0] - origin[0]) / safe_zoom,
            (local_mouse[1] - origin[1]) / safe_zoom,
        ]
    }

    pub fn canvas_to_screen(&self, canvas_point: [f32; 2], origin: [f32; 2]) -> [f32; 2] {
        [
            origin[0] + canvas_point[0] * self.zoom,
            origin[1] + canvas_point[1] * self.zoom,
        ]
    }

    pub fn set_zoom_anchored(
        &mut self,
        new_zoom: f32,
        local_mouse: Option<[f32; 2]>,
        viewport_size: Option<[f32; 2]>,
    ) {
        let old_zoom = self.zoom.max(0.05);
        let clamped = new_zoom.clamp(0.1, 4.0);
        if (clamped - old_zoom).abs() < 1e-6 {
            return;
        }
        if let (Some(mouse), Some(vp)) = (local_mouse, viewport_size) {
            let old_origin = self.compute_canvas_origin(vp);
            let doc_pt = [
                (mouse[0] - old_origin[0]) / old_zoom,
                (mouse[1] - old_origin[1]) / old_zoom,
            ];
            self.zoom = clamped;
            let new_canvas_px = [
                (self.canvas_size[0] as f32 * self.zoom).round(),
                (self.canvas_size[1] as f32 * self.zoom).round(),
            ];
            self.pan = [
                mouse[0] - doc_pt[0] * self.zoom - (vp[0] - new_canvas_px[0]) * 0.5,
                mouse[1] - doc_pt[1] * self.zoom - (vp[1] - new_canvas_px[1]) * 0.5,
            ];
        } else {
            let ratio = clamped / old_zoom;
            self.zoom = clamped;
            self.pan[0] *= ratio;
            self.pan[1] *= ratio;
        }
    }

    pub fn zoom_by(
        &mut self,
        factor: f32,
        local_mouse: Option<[f32; 2]>,
        viewport_size: Option<[f32; 2]>,
    ) {
        if factor <= 0.0 {
            return;
        }
        self.set_zoom_anchored(self.zoom * factor, local_mouse, viewport_size);
    }

    /// Hit-tests layout rects at canvas coordinates `(x, y)` returning the
    /// topmost (deepest/last in pre-order) visible element path.
    pub fn hit_test_element(&self, x: f32, y: f32) -> Option<Vec<usize>> {
        let mut found: Option<&Vec<usize>> = None;
        for r in &self.layout_rects {
            if !r.display_none && !r.element_path.is_empty() && r.world_bound.contains(x, y) {
                found = Some(&r.element_path);
            }
        }
        found.cloned()
    }

    /// Cycles through overlapping/nested elements under canvas `(x, y)` (`CyclePickForEditing`).
    pub fn cycle_pick_for_editing(&self, x: f32, y: f32) -> Option<Vec<usize>> {
        let hits: Vec<&Vec<usize>> = self
            .layout_rects
            .iter()
            .filter(|r| !r.display_none && !r.element_path.is_empty() && r.world_bound.contains(x, y))
            .map(|r| &r.element_path)
            .collect();
        if hits.is_empty() {
            return None;
        }
        if self.selection.kind == SelectionKind::Element {
            for i in (0..hits.len()).rev() {
                if hits[i] == &self.selection.element {
                    let next = if i == 0 { hits.len() - 1 } else { i - 1 };
                    return Some(hits[next].clone());
                }
            }
        }
        Some(hits[hits.len() - 1].clone())
    }

    /// Hit-tests the 8-point resize handles and move body of the selected element.
    pub fn hit_test_handle(&self, local_mouse: [f32; 2], origin: [f32; 2]) -> CanvasHandle {
        if self.preview_mode || self.selection.kind != SelectionKind::Element {
            return CanvasHandle::None;
        }
        let Some(rect) = self.layout_rect_for(&self.selection.element) else {
            return CanvasHandle::None;
        };
        let b = rect.world_bound;
        let min = self.canvas_to_screen([b.x, b.y], origin);
        let max = self.canvas_to_screen([b.x_max(), b.y_max()], origin);
        let mid = [(min[0] + max[0]) * 0.5, (min[1] + max[1]) * 0.5];
        let is_abs = rect.is_absolute;
        const HIT_RADIUS: f32 = 8.0;
        let near_pt = |p: [f32; 2]| -> bool {
            (local_mouse[0] - p[0]).abs() <= HIT_RADIUS
                && (local_mouse[1] - p[1]).abs() <= HIT_RADIUS
        };

        if near_pt(max) {
            return CanvasHandle::Corner;
        }
        if is_abs {
            if near_pt(min) {
                return CanvasHandle::TopLeft;
            }
            if near_pt([max[0], min[1]]) {
                return CanvasHandle::TopRight;
            }
            if near_pt([min[0], max[1]]) {
                return CanvasHandle::BottomLeft;
            }
        }
        if near_pt([max[0], mid[1]]) {
            return CanvasHandle::Right;
        }
        if near_pt([mid[0], max[1]]) {
            return CanvasHandle::Bottom;
        }
        if is_abs {
            if near_pt([min[0], mid[1]]) {
                return CanvasHandle::Left;
            }
            if near_pt([mid[0], min[1]]) {
                return CanvasHandle::Top;
            }
        }
        if is_abs
            && local_mouse[0] >= min[0]
            && local_mouse[1] >= min[1]
            && local_mouse[0] <= max[0]
            && local_mouse[1] <= max[1]
        {
            return CanvasHandle::Move;
        }
        CanvasHandle::None
    }

    /// Computes screen-space selection box, margin/padding strips, 8-point resize
    /// handles (or 3 handles for relative elements), and size pill geometry.
    pub fn compute_overlay_handles(&self, origin: [f32; 2]) -> Option<CanvasOverlayGeometry> {
        if self.preview_mode || self.zoom <= 0.0 {
            return None;
        }
        let artboard_min = self.canvas_to_screen([0.0, 0.0], origin);
        let artboard_max = self.canvas_to_screen(
            [self.canvas_size[0] as f32, self.canvas_size[1] as f32],
            origin,
        );
        let mut geom = CanvasOverlayGeometry {
            artboard_min,
            artboard_max,
            ..Default::default()
        };

        let sel_path = if self.selection.kind == SelectionKind::Element {
            Some(self.selection.element.as_slice())
        } else {
            None
        };

        if let Some(hp) = &self.hovered_path
            && sel_path != Some(hp.as_slice())
            && let Some(hr) = self.layout_rect_for(hp)
        {
            let b = hr.world_bound;
            geom.hovered_rect = Some((
                self.canvas_to_screen([b.x, b.y], origin),
                self.canvas_to_screen([b.x_max(), b.y_max()], origin),
            ));
        }

        if let Some(sp) = sel_path
            && let Some(sr) = self.layout_rect_for(sp)
        {
            let b = sr.world_bound;
            let [ml, mt, mr, mb] = sr.margins;
            let outer_min = self.canvas_to_screen([b.x - ml, b.y - mt], origin);
            let outer_max = self.canvas_to_screen([b.x_max() + mr, b.y_max() + mb], origin);
            let min = self.canvas_to_screen([b.x, b.y], origin);
            let max = self.canvas_to_screen([b.x_max(), b.y_max()], origin);

            geom.margin_rects = vec![
                (outer_min, [outer_max[0], min[1]]),
                ([outer_min[0], max[1]], outer_max),
                ([outer_min[0], min[1]], [min[0], max[1]]),
                ([max[0], min[1]], [outer_max[0], max[1]]),
            ];

            let c = sr.content_rect;
            let cmin = self.canvas_to_screen([b.x + c.x, b.y + c.y], origin);
            let cmax = self.canvas_to_screen([b.x + c.x_max(), b.y + c.y_max()], origin);
            geom.padding_rects = vec![
                (min, [max[0], cmin[1]]),
                ([min[0], cmax[1]], max),
                ([min[0], cmin[1]], [cmin[0], cmax[1]]),
                ([cmax[0], cmin[1]], [max[0], cmax[1]]),
            ];

            geom.selected_rect = Some((min, max));

            let mid = [(min[0] + max[0]) * 0.5, (min[1] + max[1]) * 0.5];
            let mk = |handle: CanvasHandle, center: [f32; 2]| OverlayHandle {
                handle,
                center,
                rect_min: [center[0] - 4.0, center[1] - 4.0],
                rect_max: [center[0] + 4.0, center[1] + 4.0],
            };
            geom.handles.push(mk(CanvasHandle::Corner, max));
            geom.handles.push(mk(CanvasHandle::Right, [max[0], mid[1]]));
            geom.handles
                .push(mk(CanvasHandle::Bottom, [mid[0], max[1]]));
            if sr.is_absolute {
                geom.handles.push(mk(CanvasHandle::TopLeft, min));
                geom.handles
                    .push(mk(CanvasHandle::TopRight, [max[0], min[1]]));
                geom.handles
                    .push(mk(CanvasHandle::BottomLeft, [min[0], max[1]]));
                geom.handles.push(mk(CanvasHandle::Left, [min[0], mid[1]]));
                geom.handles.push(mk(CanvasHandle::Top, [mid[0], min[1]]));
            }

            let size_label = format!("{} × {}", b.width.round() as i32, b.height.round() as i32);
            let pill_w = (size_label.len() as f32 * 7.0 + 12.0).max(54.0);
            let pill_min = [min[0], max[1] + 5.0];
            let pill_max = [min[0] + pill_w, max[1] + 23.0];
            geom.size_pill = Some(SizePillOverlay {
                min: pill_min,
                max: pill_max,
                text: size_label,
            });
        }

        Some(geom)
    }

    /// Emits draw commands matching `UIBuilder::RenderCanvasOverlay`.
    pub fn render_canvas_overlay(&self, origin: [f32; 2]) -> UiOverlayBatch {
        let mut batch = UiOverlayBatch::default();
        let Some(geom) = self.compute_overlay_handles(origin) else {
            return batch;
        };

        batch.commands.push(UiOverlayCmd::Rect {
            min: geom.artboard_min,
            max: geom.artboard_max,
            color: ARTBOARD_BORDER_COLOR,
            rounding: 0.0,
            thickness: 1.0,
        });

        if let Some((min, max)) = geom.hovered_rect {
            batch.commands.push(UiOverlayCmd::Rect {
                min,
                max,
                color: HOVER_COLOR,
                rounding: 0.0,
                thickness: 1.0,
            });
        }

        if let Some((min, max)) = geom.selected_rect {
            for (rmin, rmax) in geom.margin_rects {
                batch.commands.push(UiOverlayCmd::RectFilled {
                    min: rmin,
                    max: rmax,
                    color: MARGIN_COLOR,
                    rounding: 0.0,
                });
            }
            for (rmin, rmax) in geom.padding_rects {
                batch.commands.push(UiOverlayCmd::RectFilled {
                    min: rmin,
                    max: rmax,
                    color: PADDING_COLOR,
                    rounding: 0.0,
                });
            }
            batch.commands.push(UiOverlayCmd::Rect {
                min,
                max,
                color: SELECTION_COLOR,
                rounding: 0.0,
                thickness: 2.0,
            });
            for h in geom.handles {
                batch.commands.push(UiOverlayCmd::RectFilled {
                    min: h.rect_min,
                    max: h.rect_max,
                    color: WHITE_COLOR,
                    rounding: 0.0,
                });
                batch.commands.push(UiOverlayCmd::Rect {
                    min: h.rect_min,
                    max: h.rect_max,
                    color: SELECTION_COLOR,
                    rounding: 0.0,
                    thickness: 1.0,
                });
            }
            if let Some(pill) = geom.size_pill {
                batch.commands.push(UiOverlayCmd::RectFilled {
                    min: pill.min,
                    max: pill.max,
                    color: SIZE_PILL_BG_COLOR,
                    rounding: 4.0,
                });
                batch.commands.push(UiOverlayCmd::Rect {
                    min: pill.min,
                    max: pill.max,
                    color: SELECTION_COLOR,
                    rounding: 4.0,
                    thickness: 1.0,
                });
                batch.commands.push(UiOverlayCmd::Text {
                    pos: [pill.min[0] + 6.0, pill.min[1] + 3.0],
                    color: WHITE_COLOR,
                    text: pill.text,
                });
            }
        }

        batch
    }

    pub fn on_canvas_wheel(
        &mut self,
        wheel_delta: f32,
        wheel_h: f32,
        ctrl_down: bool,
        local_mouse: Option<[f32; 2]>,
        viewport_size: Option<[f32; 2]>,
    ) {
        if ctrl_down && wheel_delta != 0.0 {
            self.set_zoom_anchored(
                self.zoom * 1.15_f32.powf(wheel_delta),
                local_mouse,
                viewport_size,
            );
        } else if wheel_delta != 0.0 || wheel_h != 0.0 {
            self.pan[1] += wheel_delta * 40.0;
            self.pan[0] += wheel_h * 40.0;
        }
    }

    pub fn on_canvas_mouse_down(
        &mut self,
        local_mouse: [f32; 2],
        origin: [f32; 2],
        button: i32,
        alt_down: bool,
    ) {
        self.drag_start_mouse = local_mouse;
        if button == 1 || alt_down {
            self.drag = CanvasHandle::Pan;
            return;
        }
        if self.preview_mode || button != 0 {
            return;
        }

        let pt = self.screen_to_canvas(local_mouse, origin);
        let hover = self.hit_test_element(pt[0], pt[1]);
        let current_elem = if self.selection.kind == SelectionKind::Element {
            Some(self.selection.element.clone())
        } else {
            None
        };
        self.drag = self.hit_test_handle(local_mouse, origin);
        if self.drag == CanvasHandle::None
            || (self.drag == CanvasHandle::Move && hover.is_some() && hover != current_elem)
        {
            if let Some(path) = hover {
                self.select(UiBuilderSelection::element(path));
            } else {
                self.select(UiBuilderSelection::document());
            }
            self.drag = CanvasHandle::None;
            if self.selection.kind == SelectionKind::Element
                && self
                    .layout_rect_for(&self.selection.element)
                    .is_some_and(|r| r.is_absolute)
            {
                self.drag = CanvasHandle::Move;
            }
        }
        if self.drag != CanvasHandle::None && self.drag != CanvasHandle::Pan {
            if self.selection.kind == SelectionKind::Element
                && let Some(rect) = self.layout_rect_for(&self.selection.element).cloned()
            {
                self.drag_start_size = [rect.layout_rect.width, rect.layout_rect.height];
                self.drag_start_pos = [rect.layout_rect.x, rect.layout_rect.y];
                self.begin_edit();
            } else {
                self.drag = CanvasHandle::None;
            }
        }
    }

    pub fn on_canvas_double_click(&mut self, local_mouse: [f32; 2], origin: [f32; 2]) {
        if self.preview_mode {
            return;
        }
        let pt = self.screen_to_canvas(local_mouse, origin);
        if let Some(target) = self.cycle_pick_for_editing(pt[0], pt[1]) {
            self.select(UiBuilderSelection::element(target));
        }
    }

    pub fn on_canvas_mouse_drag(&mut self, local_mouse: [f32; 2], mouse_delta: [f32; 2]) {
        if self.drag == CanvasHandle::None {
            return;
        }
        if self.drag == CanvasHandle::Pan {
            self.pan[0] += mouse_delta[0];
            self.pan[1] += mouse_delta[1];
            return;
        }
        if self.selection.kind != SelectionKind::Element {
            return;
        }
        let path = self.selection.element.clone();
        if self.node_at(&path).is_none() {
            return;
        }
        let delta = [
            local_mouse[0] - self.drag_start_mouse[0],
            local_mouse[1] - self.drag_start_mouse[1],
        ];
        if delta[0] == 0.0 && delta[1] == 0.0 {
            return;
        }
        let safe_zoom = self.zoom.max(0.05);
        let doc_delta = [delta[0] / safe_zoom, delta[1] / safe_zoom];
        let px_str = |v: f32| format!("{}px", v.round() as i32);
        let dim_str = |v: f32| px_str(v.max(0.0));

        let new_w_right = (self.drag_start_size[0] + doc_delta[0]).max(0.0);
        let new_h_bottom = (self.drag_start_size[1] + doc_delta[1]).max(0.0);
        let clamped_dx_left = doc_delta[0].min(self.drag_start_size[0].max(0.0));
        let clamped_dy_top = doc_delta[1].min(self.drag_start_size[1].max(0.0));

        match self.drag {
            CanvasHandle::Right => {
                self.set_inline_style(&path, "width", &dim_str(new_w_right), true);
            }
            CanvasHandle::Bottom => {
                self.set_inline_style(&path, "height", &dim_str(new_h_bottom), true);
            }
            CanvasHandle::Corner => {
                self.set_inline_style(&path, "width", &dim_str(new_w_right), true);
                self.set_inline_style(&path, "height", &dim_str(new_h_bottom), true);
            }
            CanvasHandle::Left => {
                self.set_inline_style(
                    &path,
                    "left",
                    &px_str(self.drag_start_pos[0] + clamped_dx_left),
                    true,
                );
                self.set_inline_style(
                    &path,
                    "width",
                    &dim_str(self.drag_start_size[0] - clamped_dx_left),
                    true,
                );
            }
            CanvasHandle::Top => {
                self.set_inline_style(
                    &path,
                    "top",
                    &px_str(self.drag_start_pos[1] + clamped_dy_top),
                    true,
                );
                self.set_inline_style(
                    &path,
                    "height",
                    &dim_str(self.drag_start_size[1] - clamped_dy_top),
                    true,
                );
            }
            CanvasHandle::TopLeft => {
                self.set_inline_style(
                    &path,
                    "left",
                    &px_str(self.drag_start_pos[0] + clamped_dx_left),
                    true,
                );
                self.set_inline_style(
                    &path,
                    "top",
                    &px_str(self.drag_start_pos[1] + clamped_dy_top),
                    true,
                );
                self.set_inline_style(
                    &path,
                    "width",
                    &dim_str(self.drag_start_size[0] - clamped_dx_left),
                    true,
                );
                self.set_inline_style(
                    &path,
                    "height",
                    &dim_str(self.drag_start_size[1] - clamped_dy_top),
                    true,
                );
            }
            CanvasHandle::TopRight => {
                self.set_inline_style(
                    &path,
                    "top",
                    &px_str(self.drag_start_pos[1] + clamped_dy_top),
                    true,
                );
                self.set_inline_style(&path, "width", &dim_str(new_w_right), true);
                self.set_inline_style(
                    &path,
                    "height",
                    &dim_str(self.drag_start_size[1] - clamped_dy_top),
                    true,
                );
            }
            CanvasHandle::BottomLeft => {
                self.set_inline_style(
                    &path,
                    "left",
                    &px_str(self.drag_start_pos[0] + clamped_dx_left),
                    true,
                );
                self.set_inline_style(
                    &path,
                    "width",
                    &dim_str(self.drag_start_size[0] - clamped_dx_left),
                    true,
                );
                self.set_inline_style(&path, "height", &dim_str(new_h_bottom), true);
            }
            CanvasHandle::Move => {
                if delta[0].abs() + delta[1].abs() < 3.0 {
                    return;
                }
                self.set_inline_style(
                    &path,
                    "left",
                    &px_str(self.drag_start_pos[0] + doc_delta[0]),
                    true,
                );
                self.set_inline_style(
                    &path,
                    "top",
                    &px_str(self.drag_start_pos[1] + doc_delta[1]),
                    true,
                );
            }
            CanvasHandle::None | CanvasHandle::Pan => {}
        }
    }

    pub fn on_canvas_mouse_up(&mut self) {
        if self.drag != CanvasHandle::None && self.drag != CanvasHandle::Pan {
            self.commit_edit();
        }
        self.drag = CanvasHandle::None;
    }

    pub const fn is_dragging_canvas(&self) -> bool {
        !matches!(self.drag, CanvasHandle::None)
    }

    pub const fn active_drag_handle(&self) -> CanvasHandle {
        self.drag
    }

    pub fn update_hovered_element(&mut self, local_mouse: [f32; 2], origin: [f32; 2]) -> bool {
        let prev = self.hovered_path.clone();
        if self.preview_mode {
            self.hovered_path = None;
            return self.hovered_path != prev;
        }
        let pt = self.screen_to_canvas(local_mouse, origin);
        self.hovered_path = self.hit_test_element(pt[0], pt[1]);
        self.hovered_path != prev
    }

    pub fn set_hovered_path(&mut self, path: Option<Vec<usize>>) {
        self.hovered_path = path;
    }

    pub fn hovered_path(&self) -> Option<&[usize]> {
        self.hovered_path.as_deref()
    }

    /// Drops a newly created control of `type_name` at the container under `local_mouse`.
    pub fn drop_new_type_at_point(
        &mut self,
        type_name: &str,
        local_mouse: [f32; 2],
        origin: [f32; 2],
    ) {
        if !self.is_open() {
            return;
        }
        let pt = self.screen_to_canvas(local_mouse, origin);
        let mut parent = self.hit_test_element(pt[0], pt[1]).unwrap_or_default();
        if !parent.is_empty()
            && self
                .node_at(&parent)
                .is_some_and(|n| !is_container_type(&n.node_type))
        {
            parent.pop();
        }
        let index = self.node_at(&parent).map_or(0, |n| n.children.len());
        self.insert_node(&parent, index, Self::new_node(type_name));
    }

    /// Drops a `<ui:Instance>` of `template_res_path` at the container under `local_mouse`.
    pub fn drop_template_at_point(
        &mut self,
        template_res_path: &str,
        local_mouse: [f32; 2],
        origin: [f32; 2],
    ) {
        if !self.is_open() {
            return;
        }
        let pt = self.screen_to_canvas(local_mouse, origin);
        let mut parent = self.hit_test_element(pt[0], pt[1]).unwrap_or_default();
        if !parent.is_empty()
            && self
                .node_at(&parent)
                .is_some_and(|n| !is_container_type(&n.node_type))
        {
            parent.pop();
        }
        let index = self.node_at(&parent).map_or(0, |n| n.children.len());
        let name = Path::new(template_res_path)
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("Template")
            .to_string();
        let rel = self.relative_to_document(template_res_path);
        self.begin_edit();
        if let Some(doc) = &mut self.doc
            && doc.find_template(&name).is_none()
        {
            doc.templates.push(UxmlTemplateRef {
                name: name.clone(),
                src: rel,
            });
        }
        let mut instance = UiElement::new("Instance");
        instance.attributes.push(UxmlAttribute {
            name: "template".into(),
            value: name,
        });
        self.insert_node(&parent, index, instance);
    }

    // --------------------------------------------------- State JSON Snapshot

    fn list_project_files_with_ext(&self, ext: &str) -> Vec<String> {
        let Some(root) = self.project_root.as_deref() else {
            return Vec::new();
        };
        let mut out = Vec::new();
        fn walk(root: &Path, dir: &Path, ext: &str, out: &mut Vec<String>) {
            let Ok(rd) = fs::read_dir(dir) else {
                return;
            };
            for entry in rd.flatten() {
                let p = entry.path();
                let name = entry.file_name();
                let name_s = name.to_string_lossy();
                if p.is_dir() {
                    if name_s.starts_with('.')
                        || name_s == "build"
                        || name_s == "target"
                        || name_s == "node_modules"
                    {
                        continue;
                    }
                    walk(root, &p, ext, out);
                } else if name_s.to_ascii_lowercase().ends_with(ext)
                    && let Ok(rel) = p.strip_prefix(root)
                {
                    let rel_str = rel.to_string_lossy().replace('\\', "/");
                    out.push(format!("res://{rel_str}"));
                }
            }
        }
        walk(root, root, ext, &mut out);
        out.sort();
        out
    }

    fn append_hierarchy_json(
        &self,
        node: &UiElement,
        path: &mut Vec<usize>,
        depth: usize,
        out: &mut Vec<JsonValue>,
    ) {
        let classes = node.find_attribute("class").unwrap_or("");
        let is_abs = if let Some(lr) = self.layout_rect_for(path) {
            lr.is_absolute
        } else if let Some(st) = node.find_attribute("style") {
            st.contains("position: absolute") || st.contains("position:absolute")
        } else {
            false
        };
        out.push(json!({
            "path": encode_path_csv(path),
            "depth": depth,
            "type": node.node_type,
            "label": node.node_label(),
            "name": node.name(),
            "classes": classes,
            "has_children": !node.children.is_empty(),
            "child_count": node.children.len(),
            "is_container": is_container_type(&node.node_type),
            "is_absolute": is_abs,
        }));
        for (i, child) in node.children.iter().enumerate() {
            path.push(i);
            self.append_hierarchy_json(child, path, depth + 1, out);
            path.pop();
        }
    }

    /// Produces the complete UI Builder JSON state snapshot matching
    /// `me_ui_get_state_json` in `editor/ffi/mercury_editor_ffi.cc` and
    /// `UiBuilderState` in `editor_gpui/crates/mercury-editor/src/ffi.rs`.
    pub fn state_json(&self) -> JsonValue {
        let uxml_files = self.list_project_files_with_ext(UXML_EXTENSION);
        let uss_files = self.list_project_files_with_ext(USS_EXTENSION);
        let library: Vec<JsonValue> = builtin_uxml_types()
            .iter()
            .map(|t| json!({ "name": t.name, "category": t.category }))
            .collect();

        let Some(doc) = &self.doc else {
            return json!({
                "open": false,
                "uxml_files": uxml_files,
                "uss_files": uss_files,
                "library": library,
            });
        };

        let sheets: Vec<JsonValue> = self
            .sheets
            .iter()
            .enumerate()
            .map(|(si, se)| {
                let rules: Vec<JsonValue> = se
                    .sheet
                    .rules
                    .iter()
                    .enumerate()
                    .map(|(ri, r)| {
                        json!({
                            "index": ri,
                            "selector": r.selector_text(),
                            "decl_count": r.declarations.len(),
                        })
                    })
                    .collect();
                json!({
                    "index": si,
                    "src": se.src,
                    "res_path": se.res_path,
                    "dirty": se.dirty,
                    "code": se.sheet.write(),
                    "rules": rules,
                })
            })
            .collect();

        let mut hierarchy = Vec::new();
        for (i, child) in doc.root.children.iter().enumerate() {
            let mut path = vec![i];
            self.append_hierarchy_json(child, &mut path, 0, &mut hierarchy);
        }

        let sel_node = self.selected_node();
        let sel_rule = self.selected_rule();

        let mut attrs = Vec::new();
        let mut classes_str = String::new();
        let mut sel_type = String::new();
        let mut sel_name = String::new();
        let mut sel_selector_text = String::new();
        let mut matching_rules = Vec::new();
        let mut inline_count = 0usize;
        let mut selected_variables = Vec::new();

        if let Some(node) = sel_node {
            sel_type = node.node_type.clone();
            sel_name = node.name().to_string();
            if let Some(c) = node.find_attribute("class") {
                classes_str = c.to_string();
            }
            let mut emitted = HashSet::new();
            if let Some(tinfo) = find_uxml_type(&node.node_type) {
                for ad in &tinfo.attributes {
                    if ad.name == "class" || ad.name == "style" {
                        continue;
                    }
                    let cur = node.find_attribute(ad.name);
                    attrs.push(json!({
                        "name": ad.name,
                        "value": cur.unwrap_or(ad.default_value),
                        "default_value": ad.default_value,
                        "is_set": cur.is_some(),
                        "type": ad.field_type.as_str(),
                        "tooltip": ad.tooltip,
                        "enum_values": ad.enum_values,
                    }));
                    emitted.insert(ad.name.to_string());
                }
            }
            for a in &node.attributes {
                if a.name == "class" || a.name == "style" || emitted.contains(&a.name) {
                    continue;
                }
                attrs.push(json!({
                    "name": a.name,
                    "value": a.value,
                    "default_value": "",
                    "is_set": true,
                    "type": "string",
                    "tooltip": "",
                    "enum_values": [],
                }));
            }
            inline_count = node.inline_declarations().len();
            for mr in self.matching_selectors(&self.selection.element) {
                matching_rules.push(json!({
                    "selector": mr.selector_text,
                    "sheet_file": mr.sheet_file,
                    "sheet_index": mr.sheet_index,
                    "rule_order": mr.rule_order,
                    "tooltip": mr.tooltip,
                }));
            }
        } else if let Some(rule) = sel_rule {
            sel_selector_text = rule.selector_text();
            for (di, d) in rule.declarations.iter().enumerate() {
                if d.property.starts_with("--") {
                    selected_variables.push(json!({
                        "decl_index": di,
                        "property": d.property,
                        "value": d.value,
                    }));
                }
            }
        }

        let mut style_groups_json = Vec::new();
        if sel_node.is_some() || sel_rule.is_some() {
            let elem_arg = if sel_node.is_some() {
                Some(self.selection.element.as_slice())
            } else {
                None
            };
            let rule_arg = if sel_rule.is_some() {
                Some((self.selection.sheet as usize, self.selection.rule as usize))
            } else {
                None
            };
            let (declared, declared_text) = self.resolve_declared_styles(elem_arg, rule_arg);
            for grp in style_groups() {
                let props: Vec<JsonValue> = grp
                    .properties
                    .iter()
                    .map(|&pid| {
                        let idx = pid.index();
                        let is_set = declared[idx].is_some();
                        let val_text = if !declared_text[idx].is_empty() {
                            declared_text[idx].clone()
                        } else if let Some(v) = &declared[idx] {
                            v.format(pid)
                        } else {
                            String::new()
                        };
                        json!({
                            "name": pid.name(),
                            "value": val_text,
                            "is_set": is_set,
                            "kind": pid.ui_kind(),
                            "keywords": pid.keywords(),
                        })
                    })
                    .collect();
                style_groups_json.push(json!({
                    "name": grp.name,
                    "properties": props,
                }));
            }
        }

        let is_elem = self.selection.kind == SelectionKind::Element
            && sel_node.is_some()
            && !self.selection.element.is_empty();
        let is_rule = self.selection.kind == SelectionKind::Selector && sel_rule.is_some();

        json!({
            "open": true,
            "path": self.doc_path,
            "dirty": self.dirty,
            "can_undo": self.can_undo(),
            "can_redo": self.can_redo(),
            "preview_mode": self.preview_mode,
            "canvas_w": self.canvas_size[0],
            "canvas_h": self.canvas_size[1],
            "zoom": self.zoom,
            "pan_x": self.pan[0],
            "pan_y": self.pan[1],
            "bg_r": self.background[0],
            "bg_g": self.background[1],
            "bg_b": self.background[2],
            "bg_a": self.background[3],
            "theme": self.theme,
            "active_sheet": self.active_sheet as i32,
            "uxml_code": self.write_uxml(),
            "uxml_files": uxml_files,
            "uss_files": uss_files,
            "library": library,
            "sheets": sheets,
            "hierarchy": hierarchy,
            "selection": {
                "kind": self.selection.kind.as_str(),
                "element_path": encode_path_csv(&self.selection.element),
                "sheet": self.selection.sheet,
                "rule": self.selection.rule,
            },
            "selected_type": sel_type,
            "selected_name": sel_name,
            "selected_classes": classes_str,
            "selected_selector": sel_selector_text,
            "selected_inline_count": inline_count,
            "can_wrap": is_elem,
            "can_unwrap": is_elem && sel_node.is_some_and(|n| !n.children.is_empty()),
            "can_duplicate": is_elem || is_rule,
            "can_delete": is_elem || is_rule,
            "matching_rules": matching_rules,
            "selected_variables": selected_variables,
            "attributes": attrs,
            "style_groups": style_groups_json,
        })
    }

    /// Serializes [`Self::state_json`] as a JSON string.
    pub fn state_json_string(&self) -> String {
        self.state_json().to_string()
    }
}
