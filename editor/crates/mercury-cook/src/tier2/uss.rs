// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! USS property resolution, shorthand expansion, typed value evaluation, and
//! `CookedStyleSheet` (`"MUSS"`) FlatBuffers emission.

use std::f32::consts::PI;
use std::path::Path;

use flatbuffers::{FlatBufferBuilder, WIPOffset};
use mercury_fbs::{
    Color, CookedComplexSelector, CookedComplexSelectorArgs, CookedSimpleSelector,
    CookedSimpleSelectorArgs, CookedStyleRule, CookedStyleRuleArgs, CookedStyleSheet,
    CookedStyleSheetArgs, CookedStyleToken, CookedStyleTokenArgs, CookedTypedDeclaration,
    CookedTypedDeclarationArgs, CookedVarDeclaration, CookedVarDeclarationArgs, EasingMode,
    LengthUnit, SelectorCombinator, StyleBackgroundValue, StyleBackgroundValueArgs,
    StyleColorValue, StyleColorValueArgs, StyleEasingListValue, StyleEasingListValueArgs,
    StyleEnumValue, StyleEnumValueArgs, StyleFloatValue, StyleFloatValueArgs, StyleFontValue,
    StyleFontValueArgs, StyleInheritValue, StyleInheritValueArgs, StyleInitialValue,
    StyleInitialValueArgs, StyleLength, StyleLengthValue, StyleLengthValueArgs, StylePropertyId,
    StylePropertyNameListValue, StylePropertyNameListValueArgs, StyleRotateValue,
    StyleRotateValueArgs, StyleScaleValue, StyleScaleValueArgs, StyleTextShadowValue,
    StyleTextShadowValueArgs, StyleTimeListValue, StyleTimeListValueArgs, StyleTokenKind,
    StyleTransformOriginValue, StyleTransformOriginValueArgs, StyleTranslateValue,
    StyleTranslateValueArgs, StyleValue, Vec2, cooked_style_sheet_buffer_has_identifier,
    finish_cooked_style_sheet_buffer, root_as_cooked_style_sheet,
};

use crate::error::{CookError, Result};
use crate::fbs_util::make_resource_ref;
use crate::tier2::uss_lexer::{
    Combinator, FlatToken, FlatTokenKind, StyleToken, parse_declarations, parse_sheet,
    tokenize_value,
};

/// Resolves a relative USS/UXML asset path against `base` (matching `Mercury::UI::ResolveRelativePath`).
pub fn resolve_relative_path(base: &str, path: &str) -> String {
    if path.is_empty() {
        return String::new();
    }
    if path.starts_with("res://")
        || path.starts_with('/')
        || path.contains(":/")
        || path.contains(":\\")
    {
        if let Some(rest) = path.strip_prefix("project://database/") {
            return format!("res://{rest}");
        }
        return path.to_owned();
    }

    let (prefix, base_body) = match base.strip_prefix("res://") {
        Some(rest) => ("res://", rest),
        None => ("", base),
    };
    let dir = match base_body.rfind(['/', '\\']) {
        Some(idx) => &base_body[..idx],
        None => "",
    };

    let mut parts: Vec<&str> = Vec::new();
    for segment_str in [dir, path] {
        for part in segment_str.split(['/', '\\']) {
            if part == ".." {
                if let Some(last) = parts.last()
                    && *last != ".."
                {
                    parts.pop();
                } else {
                    parts.push("..");
                }
            } else if !part.is_empty() && part != "." {
                parts.push(part);
            }
        }
    }
    let joined = parts.join("/");
    let abs_dir = !base.starts_with("res://") && base.starts_with('/');
    format!("{prefix}{}{joined}", if abs_dir { "/" } else { "" })
}

/// Maps a lowercase USS longhand property name to its `StylePropertyId` (all 75 properties).
pub fn find_style_property(name: &str) -> Option<StylePropertyId> {
    use StylePropertyId as P;
    match name {
        "width" => Some(P::Width),
        "height" => Some(P::Height),
        "min-width" => Some(P::MinWidth),
        "min-height" => Some(P::MinHeight),
        "max-width" => Some(P::MaxWidth),
        "max-height" => Some(P::MaxHeight),
        "flex-direction" => Some(P::FlexDirection),
        "flex-wrap" => Some(P::FlexWrap),
        "flex-grow" => Some(P::FlexGrow),
        "flex-shrink" => Some(P::FlexShrink),
        "flex-basis" => Some(P::FlexBasis),
        "align-items" => Some(P::AlignItems),
        "align-content" => Some(P::AlignContent),
        "align-self" => Some(P::AlignSelf),
        "justify-content" => Some(P::JustifyContent),
        "position" => Some(P::Position),
        "left" => Some(P::Left),
        "top" => Some(P::Top),
        "right" => Some(P::Right),
        "bottom" => Some(P::Bottom),
        "margin-left" => Some(P::MarginLeft),
        "margin-top" => Some(P::MarginTop),
        "margin-right" => Some(P::MarginRight),
        "margin-bottom" => Some(P::MarginBottom),
        "padding-left" => Some(P::PaddingLeft),
        "padding-top" => Some(P::PaddingTop),
        "padding-right" => Some(P::PaddingRight),
        "padding-bottom" => Some(P::PaddingBottom),
        "border-left-width" => Some(P::BorderLeftWidth),
        "border-top-width" => Some(P::BorderTopWidth),
        "border-right-width" => Some(P::BorderRightWidth),
        "border-bottom-width" => Some(P::BorderBottomWidth),
        "border-left-color" => Some(P::BorderLeftColor),
        "border-top-color" => Some(P::BorderTopColor),
        "border-right-color" => Some(P::BorderRightColor),
        "border-bottom-color" => Some(P::BorderBottomColor),
        "border-top-left-radius" => Some(P::BorderTopLeftRadius),
        "border-top-right-radius" => Some(P::BorderTopRightRadius),
        "border-bottom-right-radius" => Some(P::BorderBottomRightRadius),
        "border-bottom-left-radius" => Some(P::BorderBottomLeftRadius),
        "background-color" => Some(P::BackgroundColor),
        "background-image" => Some(P::BackgroundImage),
        "-unity-background-image-tint-color" => Some(P::BackgroundImageTintColor),
        "-unity-background-scale-mode" => Some(P::BackgroundScaleMode),
        "-unity-slice-left" => Some(P::SliceLeft),
        "-unity-slice-top" => Some(P::SliceTop),
        "-unity-slice-right" => Some(P::SliceRight),
        "-unity-slice-bottom" => Some(P::SliceBottom),
        "-unity-slice-scale" => Some(P::SliceScale),
        "color" => Some(P::Color),
        "font-size" => Some(P::FontSize),
        "-unity-font-definition" => Some(P::Font),
        "-unity-font-style" => Some(P::FontStyle),
        "-unity-text-align" => Some(P::TextAlign),
        "white-space" => Some(P::WhiteSpace),
        "text-overflow" => Some(P::TextOverflow),
        "letter-spacing" => Some(P::LetterSpacing),
        "word-spacing" => Some(P::WordSpacing),
        "-unity-paragraph-spacing" => Some(P::ParagraphSpacing),
        "-unity-text-outline-width" => Some(P::TextOutlineWidth),
        "-unity-text-outline-color" => Some(P::TextOutlineColor),
        "text-shadow" => Some(P::TextShadow),
        "opacity" => Some(P::Opacity),
        "display" => Some(P::Display),
        "visibility" => Some(P::Visibility),
        "overflow" => Some(P::Overflow),
        "translate" => Some(P::Translate),
        "scale" => Some(P::Scale),
        "rotate" => Some(P::Rotate),
        "transform-origin" => Some(P::TransformOrigin),
        "transition-property" => Some(P::TransitionProperty),
        "transition-duration" => Some(P::TransitionDuration),
        "transition-timing-function" => Some(P::TransitionTimingFunction),
        "transition-delay" => Some(P::TransitionDelay),
        "cursor" => Some(P::Cursor),
        _ => None,
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ValueDomain {
    Length,
    Float,
    Color,
    Enum(&'static [&'static str]),
    Background,
    Font,
    Translate,
    Scale,
    Rotate,
    TransformOrigin,
    TextShadow,
    PropertyNameList,
    TimeList,
    EasingList,
}

const FLEX_DIR_KW: &[&str] = &["column", "column-reverse", "row", "row-reverse"];
const FLEX_WRAP_KW: &[&str] = &["nowrap", "wrap", "wrap-reverse"];
const ALIGN_KW: &[&str] = &[
    "auto",
    "flex-start",
    "center",
    "flex-end",
    "stretch",
    "space-between",
    "space-around",
];
const JUSTIFY_KW: &[&str] = &[
    "flex-start",
    "center",
    "flex-end",
    "space-between",
    "space-around",
    "space-evenly",
];
const POSITION_KW: &[&str] = &["relative", "absolute"];
const DISPLAY_KW: &[&str] = &["flex", "none"];
const VISIBILITY_KW: &[&str] = &["visible", "hidden"];
const OVERFLOW_KW: &[&str] = &["visible", "hidden"];
const TEXT_ALIGN_KW: &[&str] = &[
    "upper-left",
    "upper-center",
    "upper-right",
    "middle-left",
    "middle-center",
    "middle-right",
    "lower-left",
    "lower-center",
    "lower-right",
];
const FONT_STYLE_KW: &[&str] = &["normal", "bold", "italic", "bold-and-italic"];
const WHITE_SPACE_KW: &[&str] = &["normal", "nowrap", "pre", "pre-wrap"];
const TEXT_OVERFLOW_KW: &[&str] = &["clip", "ellipsis"];
const SCALE_MODE_KW: &[&str] = &["stretch-to-fill", "scale-and-crop", "scale-to-fit"];
const CURSOR_KW: &[&str] = &[
    "auto",
    "default",
    "pointer",
    "text",
    "crosshair",
    "move",
    "ew-resize",
    "ns-resize",
    "nwse-resize",
    "nesw-resize",
    "not-allowed",
];

fn property_domain(id: StylePropertyId) -> ValueDomain {
    use StylePropertyId as P;
    match id {
        P::Width
        | P::Height
        | P::MinWidth
        | P::MinHeight
        | P::MaxWidth
        | P::MaxHeight
        | P::FlexBasis
        | P::Left
        | P::Top
        | P::Right
        | P::Bottom
        | P::MarginLeft
        | P::MarginTop
        | P::MarginRight
        | P::MarginBottom
        | P::PaddingLeft
        | P::PaddingTop
        | P::PaddingRight
        | P::PaddingBottom
        | P::BorderTopLeftRadius
        | P::BorderTopRightRadius
        | P::BorderBottomRightRadius
        | P::BorderBottomLeftRadius => ValueDomain::Length,

        P::FlexGrow
        | P::FlexShrink
        | P::BorderLeftWidth
        | P::BorderTopWidth
        | P::BorderRightWidth
        | P::BorderBottomWidth
        | P::SliceLeft
        | P::SliceTop
        | P::SliceRight
        | P::SliceBottom
        | P::SliceScale
        | P::FontSize
        | P::LetterSpacing
        | P::WordSpacing
        | P::ParagraphSpacing
        | P::TextOutlineWidth
        | P::Opacity => ValueDomain::Float,

        P::BorderLeftColor
        | P::BorderTopColor
        | P::BorderRightColor
        | P::BorderBottomColor
        | P::BackgroundColor
        | P::BackgroundImageTintColor
        | P::Color
        | P::TextOutlineColor => ValueDomain::Color,

        P::FlexDirection => ValueDomain::Enum(FLEX_DIR_KW),
        P::FlexWrap => ValueDomain::Enum(FLEX_WRAP_KW),
        P::AlignItems | P::AlignContent | P::AlignSelf => ValueDomain::Enum(ALIGN_KW),
        P::JustifyContent => ValueDomain::Enum(JUSTIFY_KW),
        P::Position => ValueDomain::Enum(POSITION_KW),
        P::BackgroundScaleMode => ValueDomain::Enum(SCALE_MODE_KW),
        P::FontStyle => ValueDomain::Enum(FONT_STYLE_KW),
        P::TextAlign => ValueDomain::Enum(TEXT_ALIGN_KW),
        P::WhiteSpace => ValueDomain::Enum(WHITE_SPACE_KW),
        P::TextOverflow => ValueDomain::Enum(TEXT_OVERFLOW_KW),
        P::Display => ValueDomain::Enum(DISPLAY_KW),
        P::Visibility => ValueDomain::Enum(VISIBILITY_KW),
        P::Overflow => ValueDomain::Enum(OVERFLOW_KW),
        P::Cursor => ValueDomain::Enum(CURSOR_KW),

        P::BackgroundImage => ValueDomain::Background,
        P::Font => ValueDomain::Font,
        P::Translate => ValueDomain::Translate,
        P::Scale => ValueDomain::Scale,
        P::Rotate => ValueDomain::Rotate,
        P::TransformOrigin => ValueDomain::TransformOrigin,
        P::TextShadow => ValueDomain::TextShadow,
        P::TransitionProperty => ValueDomain::PropertyNameList,
        P::TransitionDuration | P::TransitionDelay => ValueDomain::TimeList,
        P::TransitionTimingFunction => ValueDomain::EasingList,
        _ => ValueDomain::Float,
    }
}

/// Typed intermediate style value before FlatBuffers serialization.
#[derive(Debug, Clone, PartialEq)]
pub enum TypedStyleValue {
    Length(f32, LengthUnit),
    Float(f32),
    Color(f32, f32, f32, f32),
    Enum(i32),
    Background(String),
    Font(String),
    Translate((f32, LengthUnit), (f32, LengthUnit)),
    Scale(f32, f32),
    Rotate(f32),
    TransformOrigin((f32, LengthUnit), (f32, LengthUnit)),
    TextShadow {
        offset: (f32, f32),
        blur_radius: f32,
        color: (f32, f32, f32, f32),
    },
    PropertyNameList(Vec<String>),
    TimeList(Vec<f32>),
    EasingList(Vec<EasingMode>),
    Inherit,
    Initial,
}

#[derive(Debug, Clone, PartialEq)]
pub struct TypedDeclaration {
    pub property_id: StylePropertyId,
    pub value: TypedStyleValue,
}

fn split_commas(tokens: &[StyleToken]) -> Vec<Vec<StyleToken>> {
    let mut parts = vec![Vec::new()];
    for t in tokens {
        if t.kind == FlatTokenKind::Comma {
            parts.push(Vec::new());
        } else {
            parts.last_mut().unwrap().push(t.clone());
        }
    }
    parts
}

fn to_length(t: &StyleToken) -> Option<(f32, LengthUnit)> {
    match t.kind {
        FlatTokenKind::Number => Some((t.number, LengthUnit::Pixel)),
        FlatTokenKind::Percentage => Some((t.number, LengthUnit::Percent)),
        FlatTokenKind::Dimension if t.unit == "px" => Some((t.number, LengthUnit::Pixel)),
        FlatTokenKind::Ident if t.text == "auto" => Some((0.0, LengthUnit::Auto)),
        FlatTokenKind::Ident if t.text == "none" => Some((0.0, LengthUnit::None)),
        _ => None,
    }
}

fn to_float(t: &StyleToken) -> Option<f32> {
    match t.kind {
        FlatTokenKind::Number => Some(t.number),
        FlatTokenKind::Dimension if t.unit == "px" => Some(t.number),
        _ => None,
    }
}

fn to_seconds(t: &StyleToken) -> Option<f32> {
    match t.kind {
        FlatTokenKind::Number => Some(t.number),
        FlatTokenKind::Dimension if t.unit == "s" => Some(t.number),
        FlatTokenKind::Dimension if t.unit == "ms" => Some(t.number / 1000.0),
        _ => None,
    }
}

fn to_degrees(t: &StyleToken) -> Option<f32> {
    match t.kind {
        FlatTokenKind::Number => Some(t.number),
        FlatTokenKind::Dimension if t.unit == "deg" => Some(t.number),
        FlatTokenKind::Dimension if t.unit == "rad" => Some(t.number * 180.0 / PI),
        FlatTokenKind::Dimension if t.unit == "grad" => Some(t.number * 0.9),
        FlatTokenKind::Dimension if t.unit == "turn" => Some(t.number * 360.0),
        _ => None,
    }
}

fn to_easing(t: &StyleToken) -> Option<EasingMode> {
    if t.kind != FlatTokenKind::Ident {
        return None;
    }
    match t.text.as_str() {
        "ease" => Some(EasingMode::Ease),
        "ease-in" => Some(EasingMode::EaseIn),
        "ease-out" => Some(EasingMode::EaseOut),
        "ease-in-out" => Some(EasingMode::EaseInOut),
        "linear" => Some(EasingMode::Linear),
        "ease-in-sine" => Some(EasingMode::EaseInSine),
        "ease-out-sine" => Some(EasingMode::EaseOutSine),
        "ease-in-out-sine" => Some(EasingMode::EaseInOutSine),
        "ease-in-cubic" => Some(EasingMode::EaseInCubic),
        "ease-out-cubic" => Some(EasingMode::EaseOutCubic),
        "ease-in-out-cubic" => Some(EasingMode::EaseInOutCubic),
        "ease-in-back" => Some(EasingMode::EaseInBack),
        "ease-out-back" => Some(EasingMode::EaseOutBack),
        "ease-in-out-back" => Some(EasingMode::EaseInOutBack),
        "ease-in-bounce" => Some(EasingMode::EaseInBounce),
        "ease-out-bounce" => Some(EasingMode::EaseOutBounce),
        "ease-in-out-bounce" => Some(EasingMode::EaseInOutBounce),
        _ => None,
    }
}

const NAMED_COLORS: &[(&str, u32)] = &[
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

/// Parses a CSS/USS color literal (`#rgb`, `#rgba`, `#rrggbb`, `#rrggbbaa`, `rgb(...)`, `rgba(...)`, named colors).
pub fn parse_color(text: &str) -> Option<(f32, f32, f32, f32)> {
    let text = text.trim();
    if let Some(hex) = text.strip_prefix('#') {
        let nibble = |b: u8| -> Option<u8> {
            match b {
                b'0'..=b'9' => Some(b - b'0'),
                b'a'..=b'f' => Some(b - b'a' + 10),
                b'A'..=b'F' => Some(b - b'A' + 10),
                _ => None,
            }
        };
        let bytes = hex.as_bytes();
        let mut ch = Vec::with_capacity(4);
        match bytes.len() {
            3 | 4 => {
                for &b in bytes {
                    ch.push(f32::from(nibble(b)? * 17) / 255.0);
                }
            }
            6 | 8 => {
                for pair in bytes.chunks_exact(2) {
                    let v = (nibble(pair[0])? << 4) | nibble(pair[1])?;
                    ch.push(f32::from(v) / 255.0);
                }
            }
            _ => return None,
        }
        if ch.len() == 3 {
            ch.push(1.0);
        }
        return Some((ch[0], ch[1], ch[2], ch[3]));
    }
    let lower = text.to_ascii_lowercase();
    if lower.starts_with("rgb") {
        let toks = tokenize_value(&lower);
        if toks.len() == 1 {
            return to_color(&toks[0]);
        }
        return None;
    }
    if lower == "transparent" || lower == "clear" {
        return Some((0.0, 0.0, 0.0, 0.0));
    }
    NAMED_COLORS
        .binary_search_by_key(&lower.as_str(), |(n, _)| *n)
        .ok()
        .map(|idx| {
            let rgb = NAMED_COLORS[idx].1;
            (
                ((rgb >> 16) & 0xFF) as f32 / 255.0,
                ((rgb >> 8) & 0xFF) as f32 / 255.0,
                (rgb & 0xFF) as f32 / 255.0,
                1.0,
            )
        })
}

fn to_color(t: &StyleToken) -> Option<(f32, f32, f32, f32)> {
    match t.kind {
        FlatTokenKind::Hash => parse_color(&format!("#{}", t.text)),
        FlatTokenKind::Ident => parse_color(&t.text),
        FlatTokenKind::Function => {
            let f = t.text.to_ascii_lowercase();
            if f == "rgb" || f == "rgba" {
                let mut vals = Vec::new();
                for a in &t.args {
                    if a.kind == FlatTokenKind::Comma {
                        continue;
                    }
                    if a.kind == FlatTokenKind::Percentage {
                        if vals.len() == 3 {
                            vals.push(a.number / 100.0);
                        } else {
                            vals.push(a.number / 100.0 * 255.0);
                        }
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
                return Some((vals[0] / 255.0, vals[1] / 255.0, vals[2] / 255.0, alpha));
            }
            None
        }
        _ => None,
    }
}

fn to_path(t: &StyleToken, base: &str) -> Option<String> {
    if t.kind == FlatTokenKind::Function && (t.text == "url" || t.text == "resource") {
        let first = t.args.first()?;
        if t.text == "resource" {
            if first.text.starts_with("res://") {
                return Some(first.text.clone());
            }
            return Some(format!("res://{}", first.text));
        }
        return Some(resolve_relative_path(base, &first.text));
    }
    if t.kind == FlatTokenKind::String {
        return Some(resolve_relative_path(base, &t.text));
    }
    None
}

fn expand_box(
    tokens: &[StyleToken],
    top: StylePropertyId,
    right: StylePropertyId,
    bottom: StylePropertyId,
    left: StylePropertyId,
    out: &mut Vec<(StylePropertyId, Vec<StyleToken>)>,
) {
    if tokens.is_empty() || tokens.len() > 4 {
        return;
    }
    let n = tokens.len();
    let t = &tokens[0];
    let r = if n > 1 { &tokens[1] } else { t };
    let b = if n > 2 { &tokens[2] } else { t };
    let l = if n > 3 { &tokens[3] } else { r };
    out.push((top, vec![t.clone()]));
    out.push((right, vec![r.clone()]));
    out.push((bottom, vec![b.clone()]));
    out.push((left, vec![l.clone()]));
}

/// Expands USS shorthands (`margin`, `padding`, `border-width`, `border-color`,
/// `border-radius`, `flex`, `transition`, `-unity-text-outline`) into longhand properties.
pub fn expand_declaration(
    property: &str,
    tokens: &[StyleToken],
) -> Vec<(StylePropertyId, Vec<StyleToken>)> {
    use StylePropertyId as P;
    if let Some(id) = find_style_property(property) {
        return vec![(id, tokens.to_vec())];
    }
    let mut out = Vec::new();
    let is_initial = tokens.len() == 1 && (tokens[0].is_ident("initial") || tokens[0].is_ident("unset"));
    let is_inherit = tokens.len() == 1 && tokens[0].is_ident("inherit");
    let is_kw = is_initial || is_inherit;

    let mut box_expand = |top: P, right: P, bottom: P, left: P| {
        if is_kw {
            for p in [top, right, bottom, left] {
                out.push((p, tokens.to_vec()));
            }
        } else {
            expand_box(tokens, top, right, bottom, left, &mut out);
        }
    };

    match property {
        "margin" => box_expand(P::MarginTop, P::MarginRight, P::MarginBottom, P::MarginLeft),
        "padding" => box_expand(
            P::PaddingTop,
            P::PaddingRight,
            P::PaddingBottom,
            P::PaddingLeft,
        ),
        "border-width" => box_expand(
            P::BorderTopWidth,
            P::BorderRightWidth,
            P::BorderBottomWidth,
            P::BorderLeftWidth,
        ),
        "border-color" => box_expand(
            P::BorderTopColor,
            P::BorderRightColor,
            P::BorderBottomColor,
            P::BorderLeftColor,
        ),
        "border-radius" => box_expand(
            P::BorderTopLeftRadius,
            P::BorderTopRightRadius,
            P::BorderBottomRightRadius,
            P::BorderBottomLeftRadius,
        ),
        "flex" => {
            if is_kw {
                for p in [P::FlexGrow, P::FlexShrink, P::FlexBasis] {
                    out.push((p, tokens.to_vec()));
                }
            } else if tokens.len() == 1 && tokens[0].is_ident("none") {
                out.push((P::FlexGrow, tokenize_value("0")));
                out.push((P::FlexShrink, tokenize_value("0")));
                out.push((P::FlexBasis, tokenize_value("auto")));
            } else if tokens.len() == 1 && tokens[0].is_ident("auto") {
                out.push((P::FlexGrow, tokenize_value("1")));
                out.push((P::FlexShrink, tokenize_value("1")));
                out.push((P::FlexBasis, tokenize_value("auto")));
            } else if !tokens.is_empty() {
                let mut i = 0;
                if tokens[0].kind == FlatTokenKind::Number {
                    out.push((P::FlexGrow, vec![tokens[0].clone()]));
                    i = 1;
                    if i < tokens.len() && tokens[i].kind == FlatTokenKind::Number {
                        out.push((P::FlexShrink, vec![tokens[i].clone()]));
                        i += 1;
                    } else {
                        out.push((P::FlexShrink, tokenize_value("1")));
                    }
                }
                if i < tokens.len() {
                    out.push((P::FlexBasis, vec![tokens[i].clone()]));
                } else {
                    out.push((P::FlexBasis, tokenize_value("0px")));
                }
            }
        }
        "transition" => {
            let mut props = Vec::new();
            let mut durations = Vec::new();
            let mut easings = Vec::new();
            let mut delays = Vec::new();
            let comma = StyleToken {
                kind: FlatTokenKind::Comma,
                text: ",".to_owned(),
                number: 0.0,
                unit: String::new(),
                args: Vec::new(),
            };
            for part in split_commas(tokens) {
                let mut name = "all".to_owned();
                let mut duration: Option<f32> = None;
                let mut delay: Option<f32> = None;
                let mut easing = "ease".to_owned();
                for t in &part {
                    if t.is_numeric()
                        && let Some(secs) = to_seconds(t)
                    {
                        if duration.is_none() {
                            duration = Some(secs);
                        } else {
                            delay = Some(secs);
                        }
                    } else if to_easing(t).is_some() {
                        easing = t.text.clone();
                    } else if t.kind == FlatTokenKind::Ident {
                        name = t.text.clone();
                    }
                }
                if !props.is_empty() {
                    props.push(comma.clone());
                    durations.push(comma.clone());
                    easings.push(comma.clone());
                    delays.push(comma.clone());
                }
                props.extend(tokenize_value(&name));
                durations.extend(tokenize_value(&format!("{}s", duration.unwrap_or(0.0))));
                easings.extend(tokenize_value(&easing));
                delays.extend(tokenize_value(&format!("{}s", delay.unwrap_or(0.0))));
            }
            out.push((P::TransitionProperty, props));
            out.push((P::TransitionDuration, durations));
            out.push((P::TransitionTimingFunction, easings));
            out.push((P::TransitionDelay, delays));
        }
        "-unity-text-outline" => {
            for t in tokens {
                if to_color(t).is_some() {
                    out.push((P::TextOutlineColor, vec![t.clone()]));
                } else {
                    out.push((P::TextOutlineWidth, vec![t.clone()]));
                }
            }
        }
        _ => {}
    }
    out
}

/// Evaluates tokens for `id` into a typed `TypedStyleValue` (matching `Mercury::UI::ParseStyleValue`).
pub fn parse_style_value(
    id: StylePropertyId,
    tokens: &[StyleToken],
    base_path: &str,
) -> Option<TypedStyleValue> {
    if tokens.is_empty() {
        return None;
    }
    if tokens.len() == 1 {
        if tokens[0].is_ident("inherit") {
            return Some(TypedStyleValue::Inherit);
        }
        if tokens[0].is_ident("initial") || tokens[0].is_ident("unset") {
            return Some(TypedStyleValue::Initial);
        }
    }
    let first = &tokens[0];
    match property_domain(id) {
        ValueDomain::Length => {
            let (v, u) = to_length(first)?;
            Some(TypedStyleValue::Length(v, u))
        }
        ValueDomain::Float => {
            if let Some(f) = to_float(first) {
                return Some(TypedStyleValue::Float(f));
            }
            if first.kind == FlatTokenKind::Percentage && id == StylePropertyId::Opacity {
                return Some(TypedStyleValue::Float(first.number / 100.0));
            }
            None
        }
        ValueDomain::Color => {
            let (r, g, b, a) = to_color(first)?;
            Some(TypedStyleValue::Color(r, g, b, a))
        }
        ValueDomain::Enum(keywords) => {
            if first.kind != FlatTokenKind::Ident {
                return None;
            }
            let idx = keywords.iter().position(|k| *k == first.text)?;
            Some(TypedStyleValue::Enum(idx as i32))
        }
        ValueDomain::Background => {
            if first.is_ident("none") {
                return Some(TypedStyleValue::Background(String::new()));
            }
            Some(TypedStyleValue::Background(to_path(first, base_path)?))
        }
        ValueDomain::Font => Some(TypedStyleValue::Font(to_path(first, base_path)?)),
        ValueDomain::Translate => {
            if first.is_ident("none") {
                return Some(TypedStyleValue::Translate(
                    (0.0, LengthUnit::Pixel),
                    (0.0, LengthUnit::Pixel),
                ));
            }
            let x = to_length(first)?;
            let y = if tokens.len() > 1 {
                to_length(&tokens[1])?
            } else {
                (0.0, LengthUnit::Pixel)
            };
            Some(TypedStyleValue::Translate(x, y))
        }
        ValueDomain::Scale => {
            if first.is_ident("none") {
                return Some(TypedStyleValue::Scale(1.0, 1.0));
            }
            if first.kind != FlatTokenKind::Number {
                return None;
            }
            let y = if tokens.len() > 1 && tokens[1].kind == FlatTokenKind::Number {
                tokens[1].number
            } else {
                first.number
            };
            Some(TypedStyleValue::Scale(first.number, y))
        }
        ValueDomain::Rotate => {
            if first.is_ident("none") {
                return Some(TypedStyleValue::Rotate(0.0));
            }
            Some(TypedStyleValue::Rotate(to_degrees(first)?))
        }
        ValueDomain::TransformOrigin => {
            let keyword = |t: &StyleToken| -> Option<(f32, LengthUnit)> {
                if t.is_ident("left") || t.is_ident("top") {
                    Some((0.0, LengthUnit::Percent))
                } else if t.is_ident("center") {
                    Some((50.0, LengthUnit::Percent))
                } else if t.is_ident("right") || t.is_ident("bottom") {
                    Some((100.0, LengthUnit::Percent))
                } else {
                    to_length(t)
                }
            };
            let mut x = keyword(first)?;
            let mut y = if tokens.len() > 1 {
                keyword(&tokens[1])?
            } else {
                (50.0, LengthUnit::Percent)
            };
            if first.is_ident("top") || first.is_ident("bottom") {
                std::mem::swap(&mut x, &mut y);
            }
            Some(TypedStyleValue::TransformOrigin(x, y))
        }
        ValueDomain::TextShadow => {
            let mut lengths = Vec::new();
            let mut color = (0.0, 0.0, 0.0, 0.0);
            for t in tokens {
                if let Some(c) = to_color(t) {
                    color = c;
                } else if let Some(f) = to_float(t) {
                    lengths.push(f);
                } else if t.is_ident("none") {
                    return Some(TypedStyleValue::TextShadow {
                        offset: (0.0, 0.0),
                        blur_radius: 0.0,
                        color: (0.0, 0.0, 0.0, 0.0),
                    });
                } else {
                    return None;
                }
            }
            let offset = if lengths.len() >= 2 {
                (lengths[0], lengths[1])
            } else {
                (0.0, 0.0)
            };
            let blur_radius = if lengths.len() >= 3 { lengths[2] } else { 0.0 };
            if color == (0.0, 0.0, 0.0, 0.0) && lengths.len() >= 2 {
                color = (0.0, 0.0, 0.0, 1.0);
            }
            Some(TypedStyleValue::TextShadow {
                offset,
                blur_radius,
                color,
            })
        }
        ValueDomain::PropertyNameList => {
            let mut names = Vec::new();
            for part in split_commas(tokens) {
                if part.len() != 1 || part[0].kind != FlatTokenKind::Ident {
                    return None;
                }
                names.push(part[0].text.clone());
            }
            Some(TypedStyleValue::PropertyNameList(names))
        }
        ValueDomain::TimeList => {
            let mut seconds = Vec::new();
            for part in split_commas(tokens) {
                if part.len() != 1 {
                    return None;
                }
                seconds.push(to_seconds(&part[0])?);
            }
            Some(TypedStyleValue::TimeList(seconds))
        }
        ValueDomain::EasingList => {
            let mut modes = Vec::new();
            for part in split_commas(tokens) {
                if part.len() != 1 {
                    return None;
                }
                modes.push(to_easing(&part[0])?);
            }
            Some(TypedStyleValue::EasingList(modes))
        }
    }
}

/// Parses an inline `style="..."` attribute string into expanded `TypedDeclaration`s.
pub fn parse_inline_style_typed(text: &str, base_path: &str) -> Vec<TypedDeclaration> {
    let decls = parse_declarations(text);
    let mut out = Vec::new();
    for decl in decls {
        if decl.property.starts_with("--") || decl.tokens.iter().any(StyleToken::contains_var) {
            continue;
        }
        for (id, toks) in expand_declaration(&decl.property, &decl.tokens) {
            if let Some(value) = parse_style_value(id, &toks, base_path) {
                out.push(TypedDeclaration {
                    property_id: id,
                    value,
                });
            }
        }
    }
    out
}

/// Serializes a slice of `TypedDeclaration` into `CookedTypedDeclaration` FlatBuffers offsets.
pub fn build_typed_declarations<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    decls: &[TypedDeclaration],
) -> Vec<WIPOffset<CookedTypedDeclaration<'a>>> {
    let mut out = Vec::with_capacity(decls.len());
    for d in decls {
        let (value_type, value_off) = match &d.value {
            TypedStyleValue::Length(v, u) => {
                let len = StyleLength::new(*v, *u);
                let tbl = StyleLengthValue::create(fbb, &StyleLengthValueArgs { v: Some(&len) });
                (StyleValue::StyleLengthValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Float(v) => {
                let tbl = StyleFloatValue::create(fbb, &StyleFloatValueArgs { v: *v });
                (StyleValue::StyleFloatValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Color(r, g, b, a) => {
                let c = Color::new(*r, *g, *b, *a);
                let tbl = StyleColorValue::create(fbb, &StyleColorValueArgs { v: Some(&c) });
                (StyleValue::StyleColorValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Enum(v) => {
                let tbl = StyleEnumValue::create(fbb, &StyleEnumValueArgs { v: *v });
                (StyleValue::StyleEnumValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Background(path) => {
                let p = make_resource_ref(fbb, path);
                let tbl = StyleBackgroundValue::create(
                    fbb,
                    &StyleBackgroundValueArgs {
                        path: p,
                        texture_id: 0,
                    },
                );
                (StyleValue::StyleBackgroundValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Font(path) => {
                let p = make_resource_ref(fbb, path);
                let tbl = StyleFontValue::create(fbb, &StyleFontValueArgs { path: p });
                (StyleValue::StyleFontValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Translate((xv, xu), (yv, yu)) => {
                let x = StyleLength::new(*xv, *xu);
                let y = StyleLength::new(*yv, *yu);
                let tbl = StyleTranslateValue::create(
                    fbb,
                    &StyleTranslateValueArgs {
                        x: Some(&x),
                        y: Some(&y),
                    },
                );
                (StyleValue::StyleTranslateValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Scale(x, y) => {
                let v = Vec2::new(*x, *y);
                let tbl = StyleScaleValue::create(fbb, &StyleScaleValueArgs { v: Some(&v) });
                (StyleValue::StyleScaleValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Rotate(deg) => {
                let tbl =
                    StyleRotateValue::create(fbb, &StyleRotateValueArgs { degrees: *deg });
                (StyleValue::StyleRotateValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::TransformOrigin((xv, xu), (yv, yu)) => {
                let x = StyleLength::new(*xv, *xu);
                let y = StyleLength::new(*yv, *yu);
                let tbl = StyleTransformOriginValue::create(
                    fbb,
                    &StyleTransformOriginValueArgs {
                        x: Some(&x),
                        y: Some(&y),
                    },
                );
                (
                    StyleValue::StyleTransformOriginValue,
                    Some(tbl.as_union_value()),
                )
            }
            TypedStyleValue::TextShadow {
                offset: (ox, oy),
                blur_radius,
                color: (r, g, b, a),
            } => {
                let off = Vec2::new(*ox, *oy);
                let c = Color::new(*r, *g, *b, *a);
                let tbl = StyleTextShadowValue::create(
                    fbb,
                    &StyleTextShadowValueArgs {
                        offset: Some(&off),
                        blur_radius: *blur_radius,
                        color: Some(&c),
                    },
                );
                (StyleValue::StyleTextShadowValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::PropertyNameList(names) => {
                let v: Vec<_> = names.iter().map(|s| fbb.create_string(s)).collect();
                let vec = fbb.create_vector(&v);
                let tbl = StylePropertyNameListValue::create(
                    fbb,
                    &StylePropertyNameListValueArgs { names: Some(vec) },
                );
                (
                    StyleValue::StylePropertyNameListValue,
                    Some(tbl.as_union_value()),
                )
            }
            TypedStyleValue::TimeList(secs) => {
                let vec = fbb.create_vector(secs);
                let tbl = StyleTimeListValue::create(
                    fbb,
                    &StyleTimeListValueArgs { seconds: Some(vec) },
                );
                (StyleValue::StyleTimeListValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::EasingList(modes) => {
                let vec = fbb.create_vector(modes);
                let tbl = StyleEasingListValue::create(
                    fbb,
                    &StyleEasingListValueArgs { modes: Some(vec) },
                );
                (StyleValue::StyleEasingListValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Inherit => {
                let tbl = StyleInheritValue::create(fbb, &StyleInheritValueArgs {});
                (StyleValue::StyleInheritValue, Some(tbl.as_union_value()))
            }
            TypedStyleValue::Initial => {
                let tbl = StyleInitialValue::create(fbb, &StyleInitialValueArgs {});
                (StyleValue::StyleInitialValue, Some(tbl.as_union_value()))
            }
        };
        out.push(CookedTypedDeclaration::create(
            fbb,
            &CookedTypedDeclarationArgs {
                property_id: d.property_id,
                value_type,
                value: value_off,
            },
        ));
    }
    out
}

fn build_flat_tokens<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    tokens: &[FlatToken],
) -> Vec<WIPOffset<CookedStyleToken<'a>>> {
    let mut out = Vec::with_capacity(tokens.len());
    for t in tokens {
        let kind = match t.kind {
            FlatTokenKind::Ident => StyleTokenKind::Ident,
            FlatTokenKind::Number => StyleTokenKind::Number,
            FlatTokenKind::Dimension => StyleTokenKind::Dimension,
            FlatTokenKind::Percentage => StyleTokenKind::Percentage,
            FlatTokenKind::Hash => StyleTokenKind::Hash,
            FlatTokenKind::String => StyleTokenKind::String,
            FlatTokenKind::Function => StyleTokenKind::Function,
            FlatTokenKind::Comma => StyleTokenKind::Comma,
        };
        let text = (!t.text.is_empty()).then(|| fbb.create_string(&t.text));
        let unit = (!t.unit.is_empty()).then(|| fbb.create_string(&t.unit));
        out.push(CookedStyleToken::create(
            fbb,
            &CookedStyleTokenArgs {
                kind,
                text,
                number: t.number,
                unit,
                depth: t.depth,
            },
        ));
    }
    out
}

/// Output of cooking a `.uss` stylesheet.
#[derive(Debug, Clone)]
pub struct CookedStyleSheetOutput {
    pub bytes: Vec<u8>,
    pub imports: Vec<String>,
    pub rule_count: usize,
}

/// Cooks a `.uss` stylesheet string into a verified `CookedStyleSheet` (`"MUSS"`) FlatBuffers binary.
pub fn cook_uss(
    source: &str,
    res_path: &str,
    source_path: &Path,
) -> Result<CookedStyleSheetOutput> {
    let sheet = parse_sheet(source);

    // Resolve @import targets
    let mut imports = Vec::new();
    for imp in &sheet.imports {
        let toks = tokenize_value(&imp.raw);
        if let Some(first) = toks.first()
            && let Some(resolved) = to_path(first, res_path)
        {
            imports.push(resolved);
        }
    }

    let mut fbb = FlatBufferBuilder::with_capacity(2048);
    let source_ref = make_resource_ref(&mut fbb, res_path);
    let imports_vec = (!imports.is_empty()).then(|| {
        let v: Vec<_> = imports
            .iter()
            .filter_map(|p| make_resource_ref(&mut fbb, p))
            .collect();
        fbb.create_vector(&v)
    });

    let mut fbs_rules = Vec::with_capacity(sheet.rules.len());
    for rule in &sheet.rules {
        // Selectors
        let mut fbs_sels = Vec::with_capacity(rule.selectors.len());
        for sel in &rule.selectors {
            let mut fbs_parts = Vec::with_capacity(sel.parts.len());
            for part in &sel.parts {
                let type_name =
                    (!part.type_name.is_empty()).then(|| fbb.create_string(&part.type_name));
                let name = (!part.name.is_empty()).then(|| fbb.create_string(&part.name));
                let classes = (!part.classes.is_empty()).then(|| {
                    let v: Vec<_> = part.classes.iter().map(|c| fbb.create_string(c)).collect();
                    fbb.create_vector(&v)
                });
                fbs_parts.push(CookedSimpleSelector::create(
                    &mut fbb,
                    &CookedSimpleSelectorArgs {
                        type_name,
                        name,
                        classes,
                        pseudo: part.pseudo,
                        not_pseudo: part.not_pseudo,
                    },
                ));
            }
            let parts_vec = fbb.create_vector(&fbs_parts);
            let combinators_vec = (!sel.combinators.is_empty()).then(|| {
                let v: Vec<SelectorCombinator> = sel
                    .combinators
                    .iter()
                    .map(|c| match c {
                        Combinator::Descendant => SelectorCombinator::Descendant,
                        Combinator::Child => SelectorCombinator::Child,
                    })
                    .collect();
                fbb.create_vector(&v)
            });
            let text_off = (!sel.text.is_empty()).then(|| fbb.create_string(&sel.text));
            fbs_sels.push(CookedComplexSelector::create(
                &mut fbb,
                &CookedComplexSelectorArgs {
                    parts: Some(parts_vec),
                    combinators: combinators_vec,
                    specificity: sel.specificity,
                    text: text_off,
                },
            ));
        }
        let selectors_vec = fbb.create_vector(&fbs_sels);

        // Partition declarations into typed vs var_declarations (--* or var(...))
        let mut typed_list: Vec<TypedDeclaration> = Vec::new();
        let mut fbs_vars: Vec<WIPOffset<CookedVarDeclaration<'_>>> = Vec::new();

        for decl in &rule.declarations {
            let is_custom = decl.property.starts_with("--");
            let has_var = decl.tokens.iter().any(StyleToken::contains_var);
            if is_custom || has_var {
                let prop_off = fbb.create_string(&decl.property);
                let raw_off = fbb.create_string(&decl.raw_value);
                let toks = build_flat_tokens(&mut fbb, &decl.flat_tokens);
                let toks_vec = (!toks.is_empty()).then(|| fbb.create_vector(&toks));
                fbs_vars.push(CookedVarDeclaration::create(
                    &mut fbb,
                    &CookedVarDeclarationArgs {
                        property: Some(prop_off),
                        raw_value: Some(raw_off),
                        tokens: toks_vec,
                    },
                ));
                continue;
            }
            for (id, toks) in expand_declaration(&decl.property, &decl.tokens) {
                if let Some(val) = parse_style_value(id, &toks, res_path) {
                    typed_list.push(TypedDeclaration {
                        property_id: id,
                        value: val,
                    });
                }
            }
        }

        let fbs_decls = build_typed_declarations(&mut fbb, &typed_list);
        let declarations_vec = (!fbs_decls.is_empty()).then(|| fbb.create_vector(&fbs_decls));
        let var_decls_vec = (!fbs_vars.is_empty()).then(|| fbb.create_vector(&fbs_vars));

        fbs_rules.push(CookedStyleRule::create(
            &mut fbb,
            &CookedStyleRuleArgs {
                selectors: Some(selectors_vec),
                declarations: declarations_vec,
                var_declarations: var_decls_vec,
                line: rule.line,
            },
        ));
    }

    let rules_vec = (!fbs_rules.is_empty()).then(|| fbb.create_vector(&fbs_rules));
    let root = CookedStyleSheet::create(
        &mut fbb,
        &CookedStyleSheetArgs {
            format_version: 1,
            source: source_ref,
            imports: imports_vec,
            rules: rules_vec,
        },
    );
    finish_cooked_style_sheet_buffer(&mut fbb, root);
    let bytes = fbb.finished_data().to_vec();

    if !cooked_style_sheet_buffer_has_identifier(&bytes) {
        return Err(CookError::FlatBufferVerify {
            kind: "uss",
            path: source_path.to_path_buf(),
            message: "missing MUSS file identifier".to_owned(),
        });
    }
    root_as_cooked_style_sheet(&bytes).map_err(|e| CookError::FlatBufferVerify {
        kind: "uss",
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    Ok(CookedStyleSheetOutput {
        bytes,
        imports,
        rule_count: sheet.rules.len(),
    })
}
