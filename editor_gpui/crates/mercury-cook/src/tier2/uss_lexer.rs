// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust CSS Syntax Level 3 tokenizer and USS stylesheet parser matching `mercury/uss/uss.cc`.

pub const PSEUDO_HOVER: u32 = 1 << 0;
pub const PSEUDO_ACTIVE: u32 = 1 << 1;
pub const PSEUDO_FOCUS: u32 = 1 << 2;
pub const PSEUDO_CHECKED: u32 = 1 << 3;
pub const PSEUDO_DISABLED: u32 = 1 << 4;
pub const PSEUDO_ROOT: u32 = 1 << 5;

const MAX_NESTING: u32 = 32;
const MAX_PARTS: usize = 32;

/// Flat DFS pre-order USS value token (1:1 with `Mercury::uss::UssToken` and `CookedStyleToken`).
#[derive(Debug, Clone, PartialEq)]
pub enum FlatTokenKind {
    Ident,
    Number,
    Dimension,
    Percentage,
    Hash,
    String,
    Function,
    Comma,
}

#[derive(Debug, Clone, PartialEq)]
pub struct FlatToken {
    pub kind: FlatTokenKind,
    pub text: String,
    pub number: f32,
    pub unit: String,
    pub depth: u8,
}

/// Tree-structured style token (matching `Mercury::UI::StyleToken`).
#[derive(Debug, Clone, PartialEq)]
pub struct StyleToken {
    pub kind: FlatTokenKind,
    pub text: String,
    pub number: f32,
    pub unit: String,
    pub args: Vec<StyleToken>,
}

impl StyleToken {
    pub fn is_ident(&self, s: &str) -> bool {
        self.kind == FlatTokenKind::Ident && self.text == s
    }

    pub fn is_numeric(&self) -> bool {
        matches!(
            self.kind,
            FlatTokenKind::Number | FlatTokenKind::Dimension | FlatTokenKind::Percentage
        )
    }

    /// Returns `true` if this token or any nested function argument is `var(...)`.
    pub fn contains_var(&self) -> bool {
        if self.kind == FlatTokenKind::Function && self.text.eq_ignore_ascii_case("var") {
            return true;
        }
        self.args.iter().any(Self::contains_var)
    }
}

/// Rebuilds a tree-structured `Vec<StyleToken>` from flattened DFS pre-order `FlatToken`s.
pub fn unflatten_tokens(flat: &[FlatToken]) -> Vec<StyleToken> {
    let mut stack: Vec<Vec<StyleToken>> = Vec::new();
    for raw in flat {
        let depth = raw.depth as usize;
        while stack.len() > depth + 1 {
            let args = stack.pop().unwrap();
            if let Some(parent_list) = stack.last_mut()
                && let Some(parent_tok) = parent_list.last_mut()
            {
                parent_tok.args = args;
            }
        }
        while stack.len() <= depth {
            stack.push(Vec::new());
        }
        stack.last_mut().unwrap().push(StyleToken {
            kind: raw.kind.clone(),
            text: raw.text.clone(),
            number: raw.number,
            unit: raw.unit.clone(),
            args: Vec::new(),
        });
    }
    while stack.len() > 1 {
        let args = stack.pop().unwrap();
        if let Some(parent_list) = stack.last_mut()
            && let Some(parent_tok) = parent_list.last_mut()
        {
            parent_tok.args = args;
        }
    }
    stack.into_iter().next().unwrap_or_default()
}

/// Flattens tree-structured `StyleToken`s back to DFS pre-order `FlatToken`s.
pub fn flatten_tokens(tokens: &[StyleToken], depth: u8, out: &mut Vec<FlatToken>) {
    if depth as u32 >= MAX_NESTING {
        return;
    }
    for t in tokens {
        out.push(FlatToken {
            kind: t.kind.clone(),
            text: t.text.clone(),
            number: t.number,
            unit: t.unit.clone(),
            depth,
        });
        if !t.args.is_empty() {
            flatten_tokens(&t.args, depth + 1, out);
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Combinator {
    Descendant,
    Child,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct SimpleSelector {
    pub type_name: String,
    pub name: String,
    pub classes: Vec<String>,
    pub pseudo: u32,
    pub not_pseudo: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ComplexSelector {
    pub parts: Vec<SimpleSelector>,
    pub combinators: Vec<Combinator>,
    pub specificity: i32,
    pub text: String,
}

impl ComplexSelector {
    /// Unity/Mercury specificity: `ids * 10000 + classes * 100 + types`.
    pub fn compute_specificity(parts: &[SimpleSelector]) -> i32 {
        let mut ids = 0i32;
        let mut classes = 0i32;
        let mut types = 0i32;
        for part in parts {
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
        ids * 10_000 + classes * 100 + types
    }
}

#[derive(Debug, Clone)]
pub struct ParsedDeclaration {
    pub property: String,
    pub raw_value: String,
    pub flat_tokens: Vec<FlatToken>,
    pub tokens: Vec<StyleToken>,
    pub line: i32,
}

#[derive(Debug, Clone)]
pub struct ParsedRule {
    pub selectors: Vec<ComplexSelector>,
    pub declarations: Vec<ParsedDeclaration>,
    pub line: i32,
}

#[derive(Debug, Clone)]
pub struct ParsedImport {
    pub raw: String,
    pub line: i32,
}

#[derive(Debug, Clone)]
pub struct UssParseError {
    pub line: i32,
    pub message: String,
}

#[derive(Debug, Clone, Default)]
pub struct ParsedSheet {
    pub imports: Vec<ParsedImport>,
    pub rules: Vec<ParsedRule>,
    pub errors: Vec<UssParseError>,
}

// ------------------------------------------------ CSS Syntax Level 3 Lexer --

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum CssTokenKind {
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
struct CssToken {
    kind: CssTokenKind,
    text: String,
    number: f32,
    int_value: Option<i32>,
    unit: String,
}

impl CssToken {
    fn simple(kind: CssTokenKind) -> Self {
        Self {
            kind,
            text: String::new(),
            number: 0.0,
            int_value: None,
            unit: String::new(),
        }
    }

    fn with_text(kind: CssTokenKind, text: String) -> Self {
        Self {
            kind,
            text,
            number: 0.0,
            int_value: None,
            unit: String::new(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum BlockType {
    None,
    Curly,
    Square,
    Paren,
}

const DELIM_SEMICOLON: u8 = 1 << 0;
const DELIM_CURLY: u8 = 1 << 1;

fn opening_block_type(kind: CssTokenKind) -> BlockType {
    match kind {
        CssTokenKind::OpenCurly => BlockType::Curly,
        CssTokenKind::OpenSquare => BlockType::Square,
        CssTokenKind::OpenParen | CssTokenKind::Function => BlockType::Paren,
        _ => BlockType::None,
    }
}

fn is_closing_of(kind: CssTokenKind, block: BlockType) -> bool {
    matches!(
        (kind, block),
        (CssTokenKind::CloseCurly, BlockType::Curly)
            | (CssTokenKind::CloseSquare, BlockType::Square)
            | (CssTokenKind::CloseParen, BlockType::Paren)
    )
}

fn matches_delim(kind: CssTokenKind, delims: u8) -> bool {
    ((delims & DELIM_SEMICOLON) != 0 && kind == CssTokenKind::Semicolon)
        || ((delims & DELIM_CURLY) != 0 && kind == CssTokenKind::OpenCurly)
}

fn is_newline(b: u8) -> bool {
    matches!(b, b'\n' | b'\r' | 0x0C)
}

fn is_css_ws(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | b'\r' | 0x0C)
}

fn is_non_printable(cp: char) -> bool {
    let c = cp as u32;
    c <= 0x08 || c == 0x0B || (0x0E..=0x1F).contains(&c) || c == 0x7F
}

fn is_ident_start(cp: char) -> bool {
    cp.is_ascii_alphabetic() || cp == '_' || (cp as u32) >= 0x80
}

fn is_ident_char(cp: char) -> bool {
    is_ident_start(cp) || cp.is_ascii_digit() || cp == '-'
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
    bytes: &'a [u8],
    pos: usize,
    line: i32,
    at_start_of: BlockType,
    stop_before_close: BlockType,
    stop_delimiters: u8,
}

impl<'a> CssParser<'a> {
    fn new(input: &'a str) -> Self {
        let input = input.strip_prefix('\u{FEFF}').unwrap_or(input);
        Self {
            input,
            bytes: input.as_bytes(),
            pos: 0,
            line: 1,
            at_start_of: BlockType::None,
            stop_before_close: BlockType::None,
            stop_delimiters: 0,
        }
    }

    fn position(&self) -> usize {
        self.pos
    }

    fn line(&self) -> i32 {
        self.line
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

    fn next_token(&mut self) -> Option<CssToken> {
        self.next_internal(true, true)
    }

    fn next_including_ws(&mut self) -> Option<CssToken> {
        self.next_internal(false, true)
    }

    fn next_including_ws_and_comments(&mut self) -> Option<CssToken> {
        self.next_internal(false, false)
    }

    fn consume_until(&mut self, delims: u8) {
        let saved = self.stop_delimiters;
        self.stop_delimiters = saved | delims;
        while self.next_token().is_some() {}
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

    fn next_internal(&mut self, skip_ws: bool, skip_comments: bool) -> Option<CssToken> {
        if self.at_start_of != BlockType::None {
            let block = self.at_start_of;
            self.at_start_of = BlockType::None;
            self.skip_block(block);
        }
        loop {
            let saved_pos = self.pos;
            let saved_line = self.line;
            let tok = self.lex_next_raw()?;
            if skip_ws && tok.kind == CssTokenKind::WhiteSpace {
                continue;
            }
            if skip_comments && tok.kind == CssTokenKind::Comment {
                continue;
            }
            if is_closing_of(tok.kind, self.stop_before_close)
                || matches_delim(tok.kind, self.stop_delimiters)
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
        while let Some(top) = stack.last().copied() {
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

    fn peek_char(&self, p: usize) -> Option<(char, usize)> {
        let s = self.input.get(p..)?;
        let ch = s.chars().next()?;
        Some((ch, ch.len_utf8()))
    }

    fn advance_newline(&mut self) {
        if self.pos >= self.bytes.len() {
            return;
        }
        if self.bytes[self.pos] == b'\r' {
            self.pos += 1;
            if self.pos < self.bytes.len() && self.bytes[self.pos] == b'\n' {
                self.pos += 1;
            }
            self.line += 1;
        } else if self.bytes[self.pos] == b'\n' || self.bytes[self.pos] == 0x0C {
            self.pos += 1;
            self.line += 1;
        }
    }

    fn starts_with_valid_escape(&self, p: usize) -> bool {
        if p >= self.bytes.len() || self.bytes[p] != b'\\' {
            return false;
        }
        if p + 1 >= self.bytes.len() {
            return true;
        }
        !is_newline(self.bytes[p + 1])
    }

    fn would_start_ident(&self, p: usize) -> bool {
        if p >= self.bytes.len() {
            return false;
        }
        let b0 = self.bytes[p];
        if b0 == b'-' {
            if p + 1 >= self.bytes.len() {
                return false;
            }
            let b1 = self.bytes[p + 1];
            if b1 == b'-' {
                return true;
            }
            if b1 == b'\\' {
                return self.starts_with_valid_escape(p + 1);
            }
            return self.peek_char(p + 1).is_some_and(|(c, _)| is_ident_start(c));
        }
        if b0 == b'\\' {
            return self.starts_with_valid_escape(p);
        }
        self.peek_char(p).is_some_and(|(c, _)| is_ident_start(c))
    }

    fn would_start_number(&self, p: usize) -> bool {
        if p >= self.bytes.len() {
            return false;
        }
        let b0 = self.bytes[p];
        if b0.is_ascii_digit() {
            return true;
        }
        if b0 == b'.' {
            return p + 1 < self.bytes.len() && self.bytes[p + 1].is_ascii_digit();
        }
        if b0 == b'+' || b0 == b'-' {
            if p + 1 < self.bytes.len() && self.bytes[p + 1].is_ascii_digit() {
                return true;
            }
            if p + 2 < self.bytes.len()
                && self.bytes[p + 1] == b'.'
                && self.bytes[p + 2].is_ascii_digit()
            {
                return true;
            }
        }
        false
    }

    fn consume_escape(&mut self, out: &mut String) {
        if self.pos >= self.bytes.len() {
            out.push('\u{FFFD}');
            return;
        }
        let b = self.bytes[self.pos];
        if b.is_ascii_hexdigit() {
            let mut cp = 0u32;
            let mut digits = 0;
            while self.pos < self.bytes.len()
                && digits < 6
                && self.bytes[self.pos].is_ascii_hexdigit()
            {
                let d = match self.bytes[self.pos] {
                    x @ b'0'..=b'9' => (x - b'0') as u32,
                    x @ b'a'..=b'f' => (x - b'a' + 10) as u32,
                    x @ b'A'..=b'F' => (x - b'A' + 10) as u32,
                    _ => 0,
                };
                cp = (cp << 4) | d;
                self.pos += 1;
                digits += 1;
            }
            if self.pos < self.bytes.len() && is_css_ws(self.bytes[self.pos]) {
                if is_newline(self.bytes[self.pos]) {
                    self.advance_newline();
                } else {
                    self.pos += 1;
                }
            }
            let ch = if cp == 0 || cp > 0x10_FFFF {
                '\u{FFFD}'
            } else {
                char::from_u32(cp).unwrap_or('\u{FFFD}')
            };
            out.push(ch);
            return;
        }
        if is_newline(b) {
            self.advance_newline();
            out.push('\u{FFFD}');
            return;
        }
        if let Some((ch, len)) = self.peek_char(self.pos) {
            self.pos += len;
            out.push(ch);
        }
    }

    fn consume_ident(&mut self) -> String {
        let mut out = String::new();
        while self.pos < self.bytes.len() {
            if self.bytes[self.pos] == b'\\' {
                if !self.starts_with_valid_escape(self.pos) {
                    break;
                }
                self.pos += 1;
                self.consume_escape(&mut out);
                continue;
            }
            let Some((ch, len)) = self.peek_char(self.pos) else {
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

    fn consume_string(&mut self, quote: u8) -> CssToken {
        self.pos += 1; // opening quote
        let mut out = String::new();
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b == quote {
                self.pos += 1;
                return CssToken::with_text(CssTokenKind::QuotedString, out);
            }
            if is_newline(b) {
                return CssToken::simple(CssTokenKind::BadString);
            }
            if b == b'\\' {
                self.pos += 1;
                if self.pos >= self.bytes.len() {
                    break;
                }
                if is_newline(self.bytes[self.pos]) {
                    self.advance_newline();
                } else {
                    self.consume_escape(&mut out);
                }
                continue;
            }
            if let Some((ch, len)) = self.peek_char(self.pos) {
                self.pos += len;
                out.push(ch);
            }
        }
        CssToken::with_text(CssTokenKind::QuotedString, out)
    }

    fn consume_bad_url_remnants(&mut self) {
        let mut discard = String::new();
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b == b')' {
                self.pos += 1;
                return;
            }
            if b == b'\\' && self.starts_with_valid_escape(self.pos) {
                self.pos += 1;
                self.consume_escape(&mut discard);
                discard.clear();
                continue;
            }
            if is_newline(b) {
                self.advance_newline();
            } else {
                self.pos += 1;
            }
        }
    }

    fn consume_unquoted_url(&mut self) -> CssToken {
        while self.pos < self.bytes.len() && is_css_ws(self.bytes[self.pos]) {
            if is_newline(self.bytes[self.pos]) {
                self.advance_newline();
            } else {
                self.pos += 1;
            }
        }
        let mut out = String::new();
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b == b')' {
                self.pos += 1;
                return CssToken::with_text(CssTokenKind::UnquotedUrl, out);
            }
            if is_css_ws(b) {
                while self.pos < self.bytes.len() && is_css_ws(self.bytes[self.pos]) {
                    if is_newline(self.bytes[self.pos]) {
                        self.advance_newline();
                    } else {
                        self.pos += 1;
                    }
                }
                if self.pos >= self.bytes.len() {
                    return CssToken::with_text(CssTokenKind::UnquotedUrl, out);
                }
                if self.bytes[self.pos] == b')' {
                    self.pos += 1;
                    return CssToken::with_text(CssTokenKind::UnquotedUrl, out);
                }
                self.consume_bad_url_remnants();
                return CssToken::simple(CssTokenKind::BadUrl);
            }
            if matches!(b, b'"' | b'\'' | b'(') {
                self.consume_bad_url_remnants();
                return CssToken::simple(CssTokenKind::BadUrl);
            }
            if b == b'\\' {
                if !self.starts_with_valid_escape(self.pos) {
                    self.consume_bad_url_remnants();
                    return CssToken::simple(CssTokenKind::BadUrl);
                }
                self.pos += 1;
                self.consume_escape(&mut out);
                continue;
            }
            if let Some((ch, len)) = self.peek_char(self.pos) {
                if is_non_printable(ch) {
                    self.consume_bad_url_remnants();
                    return CssToken::simple(CssTokenKind::BadUrl);
                }
                self.pos += len;
                out.push(ch);
            }
        }
        CssToken::with_text(CssTokenKind::UnquotedUrl, out)
    }

    fn consume_ident_like(&mut self) -> CssToken {
        let name = self.consume_ident();
        if self.pos < self.bytes.len() && self.bytes[self.pos] == b'(' {
            self.pos += 1;
            if name.eq_ignore_ascii_case("url") {
                let mut peek = self.pos;
                while peek < self.bytes.len() && is_css_ws(self.bytes[peek]) {
                    peek += 1;
                }
                if peek < self.bytes.len()
                    && (self.bytes[peek] == b'"' || self.bytes[peek] == b'\'')
                {
                    return CssToken::with_text(CssTokenKind::Function, name);
                }
                return self.consume_unquoted_url();
            }
            return CssToken::with_text(CssTokenKind::Function, name);
        }
        CssToken::with_text(CssTokenKind::Ident, name)
    }

    fn consume_numeric(&mut self) -> CssToken {
        let start = self.pos;
        let mut is_int = true;
        if self.pos < self.bytes.len()
            && (self.bytes[self.pos] == b'+' || self.bytes[self.pos] == b'-')
        {
            self.pos += 1;
        }
        while self.pos < self.bytes.len() && self.bytes[self.pos].is_ascii_digit() {
            self.pos += 1;
        }
        if self.pos + 1 < self.bytes.len()
            && self.bytes[self.pos] == b'.'
            && self.bytes[self.pos + 1].is_ascii_digit()
        {
            is_int = false;
            self.pos += 2;
            while self.pos < self.bytes.len() && self.bytes[self.pos].is_ascii_digit() {
                self.pos += 1;
            }
        }
        if self.pos < self.bytes.len()
            && (self.bytes[self.pos] == b'e' || self.bytes[self.pos] == b'E')
        {
            let mut epos = self.pos + 1;
            if epos < self.bytes.len() && (self.bytes[epos] == b'+' || self.bytes[epos] == b'-') {
                epos += 1;
            }
            if epos < self.bytes.len() && self.bytes[epos].is_ascii_digit() {
                is_int = false;
                self.pos = epos + 1;
                while self.pos < self.bytes.len() && self.bytes[self.pos].is_ascii_digit() {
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
            return CssToken {
                kind: CssTokenKind::Dimension,
                text: String::new(),
                number: value,
                int_value,
                unit,
            };
        }
        if self.pos < self.bytes.len() && self.bytes[self.pos] == b'%' {
            self.pos += 1;
            return CssToken {
                kind: CssTokenKind::Percentage,
                text: String::new(),
                number: value,
                int_value,
                unit: String::new(),
            };
        }
        CssToken {
            kind: CssTokenKind::Number,
            text: String::new(),
            number: value,
            int_value,
            unit: String::new(),
        }
    }

    fn lex_next_raw(&mut self) -> Option<CssToken> {
        if self.pos >= self.bytes.len() {
            return None;
        }
        let b = self.bytes[self.pos];

        // /* comment */
        if b == b'/' && self.pos + 1 < self.bytes.len() && self.bytes[self.pos + 1] == b'*' {
            self.pos += 2;
            while self.pos < self.bytes.len() {
                if self.bytes[self.pos] == b'*'
                    && self.pos + 1 < self.bytes.len()
                    && self.bytes[self.pos + 1] == b'/'
                {
                    self.pos += 2;
                    break;
                }
                if is_newline(self.bytes[self.pos]) {
                    self.advance_newline();
                } else {
                    self.pos += 1;
                }
            }
            return Some(CssToken::simple(CssTokenKind::Comment));
        }

        // Whitespace
        if is_css_ws(b) {
            while self.pos < self.bytes.len() && is_css_ws(self.bytes[self.pos]) {
                if is_newline(self.bytes[self.pos]) {
                    self.advance_newline();
                } else {
                    self.pos += 1;
                }
            }
            return Some(CssToken::simple(CssTokenKind::WhiteSpace));
        }

        match b {
            b'"' | b'\'' => return Some(self.consume_string(b)),
            b'#' => {
                self.pos += 1;
                if let Some((ch, _)) = self.peek_char(self.pos)
                    && (is_ident_char(ch) || self.starts_with_valid_escape(self.pos))
                {
                    let is_id = self.would_start_ident(self.pos);
                    let val = self.consume_ident();
                    return Some(CssToken::with_text(
                        if is_id {
                            CssTokenKind::IdHash
                        } else {
                            CssTokenKind::Hash
                        },
                        val,
                    ));
                }
                return Some(CssToken::with_text(CssTokenKind::Delim, "#".to_owned()));
            }
            b'(' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::OpenParen));
            }
            b')' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::CloseParen));
            }
            b'[' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::OpenSquare));
            }
            b']' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::CloseSquare));
            }
            b'{' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::OpenCurly));
            }
            b'}' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::CloseCurly));
            }
            b',' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::Comma));
            }
            b':' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::Colon));
            }
            b';' => {
                self.pos += 1;
                return Some(CssToken::simple(CssTokenKind::Semicolon));
            }
            b'+' => {
                if self.would_start_number(self.pos) {
                    return Some(self.consume_numeric());
                }
                self.pos += 1;
                return Some(CssToken::with_text(CssTokenKind::Delim, "+".to_owned()));
            }
            b'-' => {
                if self.would_start_number(self.pos) {
                    return Some(self.consume_numeric());
                }
                if self.pos + 2 < self.bytes.len()
                    && self.bytes[self.pos + 1] == b'-'
                    && self.bytes[self.pos + 2] == b'>'
                {
                    self.pos += 3;
                    return Some(CssToken::simple(CssTokenKind::Cdc));
                }
                if self.would_start_ident(self.pos) {
                    return Some(self.consume_ident_like());
                }
                self.pos += 1;
                return Some(CssToken::with_text(CssTokenKind::Delim, "-".to_owned()));
            }
            b'.' => {
                if self.would_start_number(self.pos) {
                    return Some(self.consume_numeric());
                }
                self.pos += 1;
                return Some(CssToken::with_text(CssTokenKind::Delim, ".".to_owned()));
            }
            b'<' => {
                if self.pos + 3 < self.bytes.len()
                    && self.bytes[self.pos + 1] == b'!'
                    && self.bytes[self.pos + 2] == b'-'
                    && self.bytes[self.pos + 3] == b'-'
                {
                    self.pos += 4;
                    return Some(CssToken::simple(CssTokenKind::Cdo));
                }
                self.pos += 1;
                return Some(CssToken::with_text(CssTokenKind::Delim, "<".to_owned()));
            }
            b'@' => {
                self.pos += 1;
                if self.would_start_ident(self.pos) {
                    let ident = self.consume_ident();
                    return Some(CssToken::with_text(CssTokenKind::AtKeyword, ident));
                }
                return Some(CssToken::with_text(CssTokenKind::Delim, "@".to_owned()));
            }
            b'\\' => {
                if self.starts_with_valid_escape(self.pos) {
                    return Some(self.consume_ident_like());
                }
                self.pos += 1;
                return Some(CssToken::with_text(CssTokenKind::Delim, "\\".to_owned()));
            }
            _ => {}
        }

        if b.is_ascii_digit() {
            return Some(self.consume_numeric());
        }
        let (ch, len) = self.peek_char(self.pos)?;
        if is_ident_start(ch) {
            return Some(self.consume_ident_like());
        }
        self.pos += len;
        Some(CssToken::with_text(CssTokenKind::Delim, ch.to_string()))
    }
}

// ------------------------------------------------------- Value Tokenizer --

fn tokenize_value_impl(parser: &mut CssParser<'_>, depth: u32, out: &mut Vec<FlatToken>) {
    if depth >= MAX_NESTING {
        return;
    }
    while let Some(tok) = parser.next_token() {
        let d = depth as u8;
        match tok.kind {
            CssTokenKind::Ident => out.push(FlatToken {
                kind: FlatTokenKind::Ident,
                text: tok.text,
                number: 0.0,
                unit: String::new(),
                depth: d,
            }),
            CssTokenKind::Number => out.push(FlatToken {
                kind: FlatTokenKind::Number,
                text: number_text(tok.number, tok.int_value),
                number: tok.number,
                unit: String::new(),
                depth: d,
            }),
            CssTokenKind::Percentage => {
                let number = tok.int_value.map(|i| i as f32).unwrap_or(tok.number);
                out.push(FlatToken {
                    kind: FlatTokenKind::Percentage,
                    text: format!("{}%", number_text(number, tok.int_value)),
                    number,
                    unit: String::new(),
                    depth: d,
                });
            }
            CssTokenKind::Dimension => {
                let unit = tok.unit.to_ascii_lowercase();
                let text = format!("{}{unit}", number_text(tok.number, tok.int_value));
                out.push(FlatToken {
                    kind: FlatTokenKind::Dimension,
                    text,
                    number: tok.number,
                    unit,
                    depth: d,
                });
            }
            CssTokenKind::Hash | CssTokenKind::IdHash => out.push(FlatToken {
                kind: FlatTokenKind::Hash,
                text: tok.text,
                number: 0.0,
                unit: String::new(),
                depth: d,
            }),
            CssTokenKind::QuotedString => out.push(FlatToken {
                kind: FlatTokenKind::String,
                text: tok.text,
                number: 0.0,
                unit: String::new(),
                depth: d,
            }),
            CssTokenKind::Comma => out.push(FlatToken {
                kind: FlatTokenKind::Comma,
                text: ",".to_owned(),
                number: 0.0,
                unit: String::new(),
                depth: d,
            }),
            CssTokenKind::Function => {
                let name = tok.text.to_ascii_lowercase();
                out.push(FlatToken {
                    kind: FlatTokenKind::Function,
                    text: name.clone(),
                    number: 0.0,
                    unit: String::new(),
                    depth: d,
                });
                let mut args = Vec::new();
                parser.parse_nested_block(|inner| {
                    if name == "url" || name == "resource" {
                        let entry = inner.position();
                        let mut first: Option<(usize, CssToken)> = None;
                        while let Some(next) = {
                            let at = inner.position();
                            inner.next_including_ws_and_comments().map(|t| (at, t))
                        } {
                            if matches!(
                                next.1.kind,
                                CssTokenKind::WhiteSpace | CssTokenKind::Comment
                            ) {
                                continue;
                            }
                            first = Some(next);
                            break;
                        }
                        if let Some((_, tok)) = first.as_ref()
                            && tok.kind == CssTokenKind::QuotedString
                        {
                            args.push(FlatToken {
                                kind: FlatTokenKind::String,
                                text: tok.text.clone(),
                                number: 0.0,
                                unit: String::new(),
                                depth: (depth + 1) as u8,
                            });
                            tokenize_value_impl(inner, depth + 1, &mut args);
                        } else {
                            let from = first.map(|(at, _)| at).unwrap_or(entry);
                            while inner.next_token().is_some() {}
                            let raw = inner.slice(from, inner.position()).trim().to_owned();
                            args.push(FlatToken {
                                kind: FlatTokenKind::String,
                                text: raw,
                                number: 0.0,
                                unit: String::new(),
                                depth: (depth + 1) as u8,
                            });
                        }
                    } else {
                        tokenize_value_impl(inner, depth + 1, &mut args);
                    }
                });
                out.extend(args);
            }
            CssTokenKind::UnquotedUrl => {
                out.push(FlatToken {
                    kind: FlatTokenKind::Function,
                    text: "url".to_owned(),
                    number: 0.0,
                    unit: String::new(),
                    depth: d,
                });
                out.push(FlatToken {
                    kind: FlatTokenKind::String,
                    text: tok.text,
                    number: 0.0,
                    unit: String::new(),
                    depth: (depth + 1) as u8,
                });
            }
            _ => {}
        }
    }
}

/// Tokenizes a declaration value string into flat DFS pre-order tokens.
pub fn tokenize_value_flat(text: &str) -> Vec<FlatToken> {
    let mut parser = CssParser::new(text);
    let mut out = Vec::new();
    tokenize_value_impl(&mut parser, 0, &mut out);
    out
}

/// Tokenizes a declaration value string into a tree of `StyleToken`s.
pub fn tokenize_value(text: &str) -> Vec<StyleToken> {
    let flat = tokenize_value_flat(text);
    unflatten_tokens(&flat)
}

// --------------------------------------------------------- USS Selectors --

fn describe_token(tok: &CssToken) -> String {
    match tok.kind {
        CssTokenKind::Ident | CssTokenKind::Delim => tok.text.clone(),
        CssTokenKind::Number => number_text(tok.number, tok.int_value),
        CssTokenKind::Percentage => format!("{}%", tok.number),
        CssTokenKind::Dimension => format!("{}{}", tok.number, tok.unit),
        CssTokenKind::Hash | CssTokenKind::IdHash => format!("#{}", tok.text),
        CssTokenKind::QuotedString => format!("\"{}\"", tok.text),
        CssTokenKind::Colon => ":".to_owned(),
        CssTokenKind::Comma => ",".to_owned(),
        CssTokenKind::Semicolon => ";".to_owned(),
        CssTokenKind::Function => format!("{}(", tok.text),
        CssTokenKind::OpenCurly => "{".to_owned(),
        CssTokenKind::OpenSquare => "[".to_owned(),
        CssTokenKind::OpenParen => "(".to_owned(),
        CssTokenKind::UnquotedUrl => format!("url({})", tok.text),
        _ => "token".to_owned(),
    }
}

/// Parses a single complex selector (no comma lists).
pub fn parse_selector(text: &str) -> Result<ComplexSelector, String> {
    let mut parser = CssParser::new(text);
    let mut parts: Vec<SimpleSelector> = Vec::new();
    let mut combinators: Vec<Combinator> = Vec::new();
    let trimmed = text.trim().to_owned();

    let mut pending_child = false;
    let mut trailing_space = false;

    loop {
        let mut had_space = trailing_space;
        trailing_space = false;
        let mut first: Option<CssToken> = None;
        while let Some(tok) = parser.next_including_ws() {
            if tok.kind == CssTokenKind::WhiteSpace {
                had_space = true;
            } else if tok.kind == CssTokenKind::Delim && tok.text == ">" {
                pending_child = true;
            } else {
                first = Some(tok);
                break;
            }
        }
        let Some(mut token) = first else {
            break;
        };

        if !parts.is_empty() {
            if !had_space && !pending_child {
                return Err("unexpected character".to_owned());
            }
            combinators.push(if pending_child {
                Combinator::Child
            } else {
                Combinator::Descendant
            });
        }
        pending_child = false;

        let mut part = SimpleSelector::default();
        loop {
            match token.kind {
                CssTokenKind::Ident => part.type_name = token.text,
                CssTokenKind::Hash | CssTokenKind::IdHash => part.name = token.text,
                CssTokenKind::Delim => {
                    if token.text == "*" {
                        part.type_name = "*".to_owned();
                    } else if token.text == "." {
                        let Some(cls) = parser.next_including_ws() else {
                            return Err("expected a class name after '.'".to_owned());
                        };
                        if cls.kind != CssTokenKind::Ident {
                            return Err("expected a class name after '.'".to_owned());
                        }
                        part.classes.push(cls.text);
                    } else if token.text == "#" {
                        return Err("expected a name after '#'".to_owned());
                    } else {
                        return Err(format!("unexpected '{}' in selector", describe_token(&token)));
                    }
                }
                CssTokenKind::Colon => {
                    let Some(ptok) = parser.next_including_ws() else {
                        return Err("unknown pseudo-class :".to_owned());
                    };
                    if ptok.kind == CssTokenKind::Colon {
                        return Err("pseudo-elements are not supported".to_owned());
                    }
                    if ptok.kind != CssTokenKind::Ident {
                        return Err(format!("unknown pseudo-class :{}", describe_token(&ptok)));
                    }
                    match ptok.text.to_ascii_lowercase().as_str() {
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
                }
                CssTokenKind::OpenSquare => {
                    return Err("attribute selectors are not supported".to_owned());
                }
                _ => {
                    return Err(format!("unexpected '{}' in selector", describe_token(&token)));
                }
            }

            let Some(next) = parser.next_including_ws() else {
                break;
            };
            if next.kind == CssTokenKind::WhiteSpace {
                trailing_space = true;
                break;
            }
            if next.kind == CssTokenKind::Delim && next.text == ">" {
                pending_child = true;
                break;
            }
            token = next;
        }

        parts.push(part);
        if parts.len() > MAX_PARTS {
            return Err("selector has too many parts".to_owned());
        }
    }

    if parts.is_empty() {
        return Err("empty selector".to_owned());
    }
    if pending_child || combinators.len() + 1 != parts.len() {
        return Err("selector ends with a combinator".to_owned());
    }

    let specificity = ComplexSelector::compute_specificity(&parts);
    Ok(ComplexSelector {
        parts,
        combinators,
        specificity,
        text: trimmed,
    })
}

// ------------------------------------------------------ USS Declarations --

fn strip_important(value: &mut String) {
    let trimmed = value.trim_end();
    if let Some(bang) = trimmed.rfind('!')
        && trimmed[bang + 1..].trim().eq_ignore_ascii_case("important")
    {
        *value = trimmed[..bang].trim_end().to_owned();
    }
}

fn skip_to_semicolon(body: &mut CssParser<'_>) {
    while let Some(tok) = body.next_including_ws_and_comments() {
        if tok.kind == CssTokenKind::Semicolon {
            return;
        }
    }
}

fn parse_declaration_list(body: &mut CssParser<'_>, out: &mut Vec<ParsedDeclaration>) {
    loop {
        let (decl_line, name) = loop {
            let line = body.line();
            let Some(tok) = body.next_including_ws_and_comments() else {
                return;
            };
            match tok.kind {
                CssTokenKind::Ident => break (line, tok.text),
                CssTokenKind::WhiteSpace | CssTokenKind::Comment | CssTokenKind::Semicolon => {
                    continue;
                }
                _ => skip_to_semicolon(body),
            }
        };

        let Some(colon) = body.next_token() else {
            return;
        };
        if colon.kind != CssTokenKind::Colon {
            if colon.kind != CssTokenKind::Semicolon {
                skip_to_semicolon(body);
            }
            continue;
        }

        let value_start = body.position();
        body.consume_until(DELIM_SEMICOLON);
        let mut raw_value = body.slice_from(value_start).trim().to_owned();
        strip_important(&mut raw_value);
        let flat_tokens = tokenize_value_flat(&raw_value);
        let tokens = unflatten_tokens(&flat_tokens);

        let property = if name.starts_with("--") {
            name
        } else {
            name.to_ascii_lowercase()
        };
        out.push(ParsedDeclaration {
            property,
            raw_value,
            flat_tokens,
            tokens,
            line: decl_line,
        });
    }
}

/// Parses an inline `style="a: b; c: d"` declaration list.
pub fn parse_declarations(text: &str) -> Vec<ParsedDeclaration> {
    let mut parser = CssParser::new(text);
    let mut out = Vec::new();
    parse_declaration_list(&mut parser, &mut out);
    out
}

// -------------------------------------------------------- USS Stylesheet --

struct SigToken {
    line: i32,
    start: usize,
    token: CssToken,
}

fn next_significant(parser: &mut CssParser<'_>) -> Option<SigToken> {
    loop {
        let line = parser.line();
        let start = parser.position();
        let tok = parser.next_including_ws_and_comments()?;
        if matches!(tok.kind, CssTokenKind::WhiteSpace | CssTokenKind::Comment) {
            continue;
        }
        return Some(SigToken {
            line,
            start,
            token: tok,
        });
    }
}

fn parse_at_rule(parser: &mut CssParser<'_>, sheet: &mut ParsedSheet, name: &str, line: i32) {
    let value_start = parser.position();
    parser.consume_until(DELIM_SEMICOLON | DELIM_CURLY);
    let value = parser.slice_from(value_start).trim().to_owned();
    if name == "import" {
        sheet.imports.push(ParsedImport { raw: value, line });
    } else {
        sheet.errors.push(UssParseError {
            line,
            message: format!("unsupported at-rule @{name}"),
        });
    }

    while let Some(tok) = parser.next_token() {
        match tok.kind {
            CssTokenKind::Semicolon => break,
            CssTokenKind::OpenCurly => {
                parser.parse_nested_block(|_| {});
                break;
            }
            CssTokenKind::OpenParen | CssTokenKind::OpenSquare => {
                parser.parse_nested_block(|_| {});
            }
            _ => {}
        }
    }
}

fn parse_rule(parser: &mut CssParser<'_>, sheet: &mut ParsedSheet, start: usize, line: i32) {
    parser.consume_until(DELIM_CURLY);
    let selector_text = parser.slice_from(start).to_owned();
    if parser.next_token().is_none() {
        sheet.errors.push(UssParseError {
            line,
            message: "expected '{'".to_owned(),
        });
        return;
    }

    let mut declarations = Vec::new();
    parser.parse_nested_block(|body| {
        parse_declaration_list(body, &mut declarations);
    });

    // Reject unsupported em/rem units (matching mercury/uss/uss.cc)
    for decl in &declarations {
        for tok in &decl.flat_tokens {
            if tok.kind == FlatTokenKind::Dimension && (tok.unit == "em" || tok.unit == "rem") {
                sheet.errors.push(UssParseError {
                    line: decl.line,
                    message: format!("unsupported unit \"{}\"", tok.unit),
                });
                return;
            }
        }
    }

    let mut selectors = Vec::new();
    for part in selector_text.split(',') {
        match parse_selector(part) {
            Ok(sel) => selectors.push(sel),
            Err(err) => sheet.errors.push(UssParseError {
                line,
                message: format!("bad selector \"{}\": {err}", part.trim()),
            }),
        }
    }

    if !selectors.is_empty() {
        sheet.rules.push(ParsedRule {
            selectors,
            declarations,
            line,
        });
    }
}

/// Parses an entire USS stylesheet into structured imports, rules, selectors, declarations, and errors.
pub fn parse_sheet(text: &str) -> ParsedSheet {
    let mut parser = CssParser::new(text);
    let mut sheet = ParsedSheet::default();
    while let Some(sig) = next_significant(&mut parser) {
        match sig.token.kind {
            CssTokenKind::AtKeyword => {
                let name = sig.token.text.to_ascii_lowercase();
                parse_at_rule(&mut parser, &mut sheet, &name, sig.line);
            }
            CssTokenKind::OpenCurly => {
                sheet.errors.push(UssParseError {
                    line: sig.line,
                    message: "expected a selector before '{'".to_owned(),
                });
                parser.parse_nested_block(|_| {});
            }
            CssTokenKind::Semicolon => {}
            _ => parse_rule(&mut parser, &mut sheet, sig.start, sig.line),
        }
    }
    sheet
}
