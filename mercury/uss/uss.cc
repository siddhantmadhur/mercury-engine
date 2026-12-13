// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * uss.cc
 *
 * Pure C++20 CSS Syntax Level 3 tokenizer and USS stylesheet parser.
 */

#include "uss/uss.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Mercury::uss {

namespace {

// Pseudo-state bits, mirroring PseudoState in mercury/ui/style_sheet.h.
constexpr uint32_t kPseudoHover = 1u << 0;
constexpr uint32_t kPseudoActive = 1u << 1;
constexpr uint32_t kPseudoFocus = 1u << 2;
constexpr uint32_t kPseudoChecked = 1u << 3;
constexpr uint32_t kPseudoDisabled = 1u << 4;
constexpr uint32_t kPseudoRoot = 1u << 5;

// A real value never nests this far; beyond it the rest of the value is
// skipped instead of trying to recover.
constexpr uint32_t kMaxNesting = 32;
// A selector longer than this is not something a real sheet needs.
constexpr size_t kMaxParts = 32;

constexpr std::string_view kUtf8Replacement = "\xEF\xBF\xBD";

bool IsAsciiDigit(unsigned char c) { return c >= '0' && c <= '9'; }

bool IsAsciiHexDigit(unsigned char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

uint32_t HexValue(unsigned char c) {
  if (c >= '0' && c <= '9') return static_cast<uint32_t>(c - '0');
  if (c >= 'a' && c <= 'f') return static_cast<uint32_t>(c - 'a' + 10);
  return static_cast<uint32_t>(c - 'A' + 10);
}

bool IsAsciiAlpha(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool IsNewline(unsigned char c) { return c == '\n' || c == '\r' || c == '\f'; }

bool IsCssWhitespace(unsigned char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

bool IsTrimWhitespace(unsigned char c) {
  return IsCssWhitespace(c) || c == '\v';
}

bool IsNonPrintable(uint32_t cp) {
  return cp <= 0x08 || cp == 0x0B || (cp >= 0x0E && cp <= 0x1F) || cp == 0x7F;
}

bool IsIdentStart(uint32_t cp) {
  return (cp < 0x80 && (IsAsciiAlpha(static_cast<unsigned char>(cp)) ||
                        cp == '_')) ||
         cp >= 0x80;
}

bool IsIdentCodePoint(uint32_t cp) {
  return IsIdentStart(cp) ||
         (cp < 0x80 &&
          (IsAsciiDigit(static_cast<unsigned char>(cp)) || cp == '-'));
}

char AsciiLowerChar(char c) {
  if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
  return c;
}

std::string AsciiLower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = AsciiLowerChar(c);
  return out;
}

bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (AsciiLowerChar(a[i]) != AsciiLowerChar(b[i])) return false;
  }
  return true;
}

std::string_view TrimTrailingWhitespace(std::string_view s) {
  while (!s.empty() && IsTrimWhitespace(static_cast<unsigned char>(s.back()))) {
    s.remove_suffix(1);
  }
  return s;
}

std::string_view TrimWhitespace(std::string_view s) {
  while (!s.empty() &&
         IsTrimWhitespace(static_cast<unsigned char>(s.front()))) {
    s.remove_prefix(1);
  }
  return TrimTrailingWhitespace(s);
}

void AppendUtf8(std::string& out, uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
    out.append(kUtf8Replacement);
    return;
  }
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

// Decodes one UTF-8 code point from already-sanitized UTF-8 text.
uint32_t DecodeUtf8(std::string_view s, size_t pos, size_t& byte_len) {
  const unsigned char b0 = static_cast<unsigned char>(s[pos]);
  if (b0 < 0x80) {
    byte_len = 1;
    return b0;
  }
  if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
    byte_len = 2;
    return ((static_cast<uint32_t>(b0 & 0x1F)) << 6) |
           static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F);
  }
  if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
    byte_len = 3;
    return ((static_cast<uint32_t>(b0 & 0x0F)) << 12) |
           ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) &
                                   0x3F))
            << 6) |
           static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2]) & 0x3F);
  }
  if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
    byte_len = 4;
    return ((static_cast<uint32_t>(b0 & 0x07)) << 18) |
           ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) &
                                   0x3F))
            << 12) |
           ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2]) &
                                   0x3F))
            << 6) |
           static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 3]) & 0x3F);
  }
  byte_len = 1;
  return 0xFFFD;
}

bool IsUtf8Continuation(unsigned char b) { return (b & 0xC0) == 0x80; }

// Strips a leading UTF-8 BOM and replaces any invalid UTF-8 maximal subparts
// with U+FFFD, matching String::from_utf8_lossy semantics.
std::string SanitizeUtf8(std::string_view input, bool* had_invalid = nullptr) {
  if (input.size() >= 3 && static_cast<unsigned char>(input[0]) == 0xEF &&
      static_cast<unsigned char>(input[1]) == 0xBB &&
      static_cast<unsigned char>(input[2]) == 0xBF) {
    input.remove_prefix(3);
  }

  std::string out;
  out.reserve(input.size());
  bool invalid = false;

  const size_t n = input.size();
  size_t i = 0;
  while (i < n) {
    const unsigned char b0 = static_cast<unsigned char>(input[i]);
    if (b0 < 0x80) {
      out.push_back(static_cast<char>(b0));
      ++i;
      continue;
    }
    if (b0 >= 0xC2 && b0 <= 0xDF) {
      if (i + 1 < n &&
          IsUtf8Continuation(static_cast<unsigned char>(input[i + 1]))) {
        out.append(input.substr(i, 2));
        i += 2;
      } else {
        invalid = true;
        out.append(kUtf8Replacement);
        ++i;
      }
      continue;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
      const unsigned char min_b1 = (b0 == 0xE0) ? 0xA0 : 0x80;
      const unsigned char max_b1 = (b0 == 0xED) ? 0x9F : 0xBF;
      if (i + 1 < n) {
        const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
        if (b1 >= min_b1 && b1 <= max_b1) {
          if (i + 2 < n &&
              IsUtf8Continuation(static_cast<unsigned char>(input[i + 2]))) {
            out.append(input.substr(i, 3));
            i += 3;
          } else {
            invalid = true;
            out.append(kUtf8Replacement);
            i += 2;
          }
          continue;
        }
      }
      invalid = true;
      out.append(kUtf8Replacement);
      ++i;
      continue;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
      const unsigned char min_b1 = (b0 == 0xF0) ? 0x90 : 0x80;
      const unsigned char max_b1 = (b0 == 0xF4) ? 0x8F : 0xBF;
      if (i + 1 < n) {
        const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
        if (b1 >= min_b1 && b1 <= max_b1) {
          if (i + 2 < n &&
              IsUtf8Continuation(static_cast<unsigned char>(input[i + 2]))) {
            if (i + 3 < n &&
                IsUtf8Continuation(static_cast<unsigned char>(input[i + 3]))) {
              out.append(input.substr(i, 4));
              i += 4;
            } else {
              invalid = true;
              out.append(kUtf8Replacement);
              i += 3;
            }
          } else {
            invalid = true;
            out.append(kUtf8Replacement);
            i += 2;
          }
          continue;
        }
      }
      invalid = true;
      out.append(kUtf8Replacement);
      ++i;
      continue;
    }
    invalid = true;
    out.append(kUtf8Replacement);
    ++i;
  }

  if (had_invalid) *had_invalid = invalid;
  return out;
}

// Formats a number as close to source as the parsed value allows (integer form
// when exact integer, shortest round-trip float representation otherwise).
std::string NumberText(float value, std::optional<int32_t> int_value) {
  if (int_value.has_value()) {
    return std::to_string(*int_value);
  }
  return std::format("{}", value);
}

UssToken MakeToken(uint8_t kind, std::string text, uint32_t depth) {
  UssToken tok;
  tok.kind = kind;
  tok.text = std::move(text);
  tok.number = 0.0f;
  tok.depth = static_cast<uint8_t>(depth);
  return tok;
}

// ------------------------------------------------ CSS Syntax Level 3 Lexer --

enum class CssTokenKind : uint8_t {
  kIdent,
  kFunction,
  kAtKeyword,
  kHash,
  kIDHash,
  kQuotedString,
  kBadString,
  kUnquotedUrl,
  kBadUrl,
  kDelim,
  kNumber,
  kPercentage,
  kDimension,
  kWhiteSpace,
  kComment,
  kCDO,
  kCDC,
  kColon,
  kSemicolon,
  kComma,
  kOpenSquare,
  kCloseSquare,
  kOpenParen,
  kCloseParen,
  kOpenCurly,
  kCloseCurly,
};

struct CssToken {
  CssTokenKind kind = CssTokenKind::kIdent;
  std::string text;
  float number = 0.0f;
  std::optional<int32_t> int_value;
  std::string unit;

  CssToken() = default;
  explicit CssToken(CssTokenKind k) : kind(k) {}
  CssToken(CssTokenKind k, std::string t) : kind(k), text(std::move(t)) {}
};

constexpr uint8_t kDelimSemicolon = 1u << 0;
constexpr uint8_t kDelimCurly = 1u << 1;

enum class BlockType : uint8_t {
  kNone,
  kCurly,
  kSquare,
  kParen,
};

BlockType OpeningBlockType(CssTokenKind kind) {
  switch (kind) {
    case CssTokenKind::kOpenCurly:
      return BlockType::kCurly;
    case CssTokenKind::kOpenSquare:
      return BlockType::kSquare;
    case CssTokenKind::kOpenParen:
    case CssTokenKind::kFunction:
      return BlockType::kParen;
    default:
      return BlockType::kNone;
  }
}

bool IsClosingOf(CssTokenKind kind, BlockType block) {
  switch (block) {
    case BlockType::kCurly:
      return kind == CssTokenKind::kCloseCurly;
    case BlockType::kSquare:
      return kind == CssTokenKind::kCloseSquare;
    case BlockType::kParen:
      return kind == CssTokenKind::kCloseParen;
    case BlockType::kNone:
      return false;
  }
  return false;
}

bool MatchesDelimiter(CssTokenKind kind, uint8_t delims) {
  if ((delims & kDelimSemicolon) && kind == CssTokenKind::kSemicolon) {
    return true;
  }
  if ((delims & kDelimCurly) && kind == CssTokenKind::kOpenCurly) {
    return true;
  }
  return false;
}

class CssParser {
 public:
  explicit CssParser(std::string_view input) : input_(input) {}

  size_t Position() const { return pos_; }
  uint32_t Line() const { return line_; }

  std::string_view Slice(size_t from, size_t to) const {
    if (from > to || to > input_.size()) return {};
    return input_.substr(from, to - from);
  }

  std::string_view SliceFrom(size_t from) const { return Slice(from, pos_); }

  std::optional<CssToken> Next() { return NextInternal(true, true); }

  std::optional<CssToken> NextIncludingWhitespace() {
    return NextInternal(false, true);
  }

  std::optional<CssToken> NextIncludingWhitespaceAndComments() {
    return NextInternal(false, false);
  }

  // Consumes all tokens up to (but not past) one of `delims` or the enclosing
  // block's closing delimiter. Nested blocks encountered along the way are
  // skipped whole.
  void ConsumeUntil(uint8_t delims) {
    const uint8_t saved = stop_delimiters_;
    stop_delimiters_ = static_cast<uint8_t>(saved | delims);
    while (Next().has_value()) {
    }
    stop_delimiters_ = saved;
  }

  // Parses the contents of the block just opened by the previous token
  // (`{`, `[`, `(`, or `fn(`), draining any unread tokens and consuming the
  // matching closing delimiter when `fn` returns.
  template <typename Fn>
  bool ParseNestedBlock(Fn&& fn) {
    const BlockType block = at_start_of_;
    if (block == BlockType::kNone) return false;
    at_start_of_ = BlockType::kNone;

    const BlockType saved_close = stop_before_close_;
    const uint8_t saved_delims = stop_delimiters_;
    stop_before_close_ = block;
    stop_delimiters_ = 0;

    fn(*this);

    if (at_start_of_ != BlockType::kNone) {
      const BlockType sub = at_start_of_;
      at_start_of_ = BlockType::kNone;
      SkipBlock(sub);
    }
    SkipBlock(block);

    stop_before_close_ = saved_close;
    stop_delimiters_ = saved_delims;
    return true;
  }

 private:
  std::optional<CssToken> NextInternal(bool skip_whitespace,
                                       bool skip_comments) {
    if (at_start_of_ != BlockType::kNone) {
      const BlockType block = at_start_of_;
      at_start_of_ = BlockType::kNone;
      SkipBlock(block);
    }
    while (true) {
      const size_t saved_pos = pos_;
      const uint32_t saved_line = line_;
      auto tok = LexNextRaw();
      if (!tok) return std::nullopt;
      if (skip_whitespace && tok->kind == CssTokenKind::kWhiteSpace) {
        continue;
      }
      if (skip_comments && tok->kind == CssTokenKind::kComment) {
        continue;
      }
      if (IsClosingOf(tok->kind, stop_before_close_) ||
          MatchesDelimiter(tok->kind, stop_delimiters_)) {
        pos_ = saved_pos;
        line_ = saved_line;
        return std::nullopt;
      }
      at_start_of_ = OpeningBlockType(tok->kind);
      return tok;
    }
  }

  void SkipBlock(BlockType block) {
    std::vector<BlockType> stack;
    stack.push_back(block);
    while (!stack.empty()) {
      auto tok = LexNextRaw();
      if (!tok) break;
      const BlockType open = OpeningBlockType(tok->kind);
      if (open != BlockType::kNone) {
        stack.push_back(open);
      } else if (IsClosingOf(tok->kind, stack.back())) {
        stack.pop_back();
      }
    }
  }

  void AdvanceNewline() {
    if (pos_ >= input_.size()) return;
    if (input_[pos_] == '\r') {
      ++pos_;
      if (pos_ < input_.size() && input_[pos_] == '\n') ++pos_;
      ++line_;
    } else if (input_[pos_] == '\n' || input_[pos_] == '\f') {
      ++pos_;
      ++line_;
    }
  }

  bool StartsWithValidEscape(size_t p) const {
    if (p >= input_.size() || input_[p] != '\\') return false;
    if (p + 1 >= input_.size()) return true;
    return !IsNewline(static_cast<unsigned char>(input_[p + 1]));
  }

  bool WouldStartIdent(size_t p) const {
    if (p >= input_.size()) return false;
    const unsigned char c0 = static_cast<unsigned char>(input_[p]);
    if (c0 == '-') {
      if (p + 1 >= input_.size()) return false;
      const unsigned char c1 = static_cast<unsigned char>(input_[p + 1]);
      if (c1 == '-') return true;
      if (c1 == '\\') return StartsWithValidEscape(p + 1);
      size_t len = 0;
      const uint32_t cp1 = DecodeUtf8(input_, p + 1, len);
      return IsIdentStart(cp1);
    }
    if (c0 == '\\') return StartsWithValidEscape(p);
    size_t len = 0;
    const uint32_t cp0 = DecodeUtf8(input_, p, len);
    return IsIdentStart(cp0);
  }

  bool WouldStartNumber(size_t p) const {
    if (p >= input_.size()) return false;
    const unsigned char c0 = static_cast<unsigned char>(input_[p]);
    if (IsAsciiDigit(c0)) return true;
    if (c0 == '.') {
      return p + 1 < input_.size() &&
             IsAsciiDigit(static_cast<unsigned char>(input_[p + 1]));
    }
    if (c0 == '+' || c0 == '-') {
      if (p + 1 < input_.size() &&
          IsAsciiDigit(static_cast<unsigned char>(input_[p + 1]))) {
        return true;
      }
      if (p + 2 < input_.size() && input_[p + 1] == '.' &&
          IsAsciiDigit(static_cast<unsigned char>(input_[p + 2]))) {
        return true;
      }
    }
    return false;
  }

  // Called after the leading '\\' has already been consumed.
  void ConsumeEscape(std::string& out) {
    if (pos_ >= input_.size()) {
      out.append(kUtf8Replacement);
      return;
    }
    const unsigned char c = static_cast<unsigned char>(input_[pos_]);
    if (IsAsciiHexDigit(c)) {
      uint32_t cp = 0;
      int digits = 0;
      while (pos_ < input_.size() && digits < 6 &&
             IsAsciiHexDigit(static_cast<unsigned char>(input_[pos_]))) {
        cp = (cp << 4) | HexValue(static_cast<unsigned char>(input_[pos_]));
        ++pos_;
        ++digits;
      }
      // Consume one optional trailing whitespace character (CRLF counts as
      // one).
      if (pos_ < input_.size() &&
          IsCssWhitespace(static_cast<unsigned char>(input_[pos_]))) {
        if (IsNewline(static_cast<unsigned char>(input_[pos_]))) {
          AdvanceNewline();
        } else {
          ++pos_;
        }
      }
      AppendUtf8(out, cp);
      return;
    }
    if (IsNewline(c)) {
      AdvanceNewline();
      out.append(kUtf8Replacement);
      return;
    }
    size_t len = 0;
    const uint32_t cp = DecodeUtf8(input_, pos_, len);
    pos_ += len;
    AppendUtf8(out, cp);
  }

  std::string ConsumeIdent() {
    std::string out;
    while (pos_ < input_.size()) {
      const unsigned char c = static_cast<unsigned char>(input_[pos_]);
      if (c == '\\') {
        if (!StartsWithValidEscape(pos_)) break;
        ++pos_;
        ConsumeEscape(out);
        continue;
      }
      size_t len = 0;
      const uint32_t cp = DecodeUtf8(input_, pos_, len);
      if (!IsIdentCodePoint(cp)) break;
      pos_ += len;
      AppendUtf8(out, cp);
    }
    return out;
  }

  CssToken ConsumeString(char quote) {
    ++pos_;  // opening quote
    std::string out;
    while (pos_ < input_.size()) {
      const char c = input_[pos_];
      if (c == quote) {
        ++pos_;
        return CssToken{CssTokenKind::kQuotedString, std::move(out)};
      }
      if (IsNewline(static_cast<unsigned char>(c))) {
        // Do not consume the newline; it belongs to the next token.
        return CssToken{CssTokenKind::kBadString};
      }
      if (c == '\\') {
        ++pos_;
        if (pos_ >= input_.size()) {
          // EOF after backslash in a string is ignored.
          break;
        }
        if (IsNewline(static_cast<unsigned char>(input_[pos_]))) {
          AdvanceNewline();
        } else {
          ConsumeEscape(out);
        }
        continue;
      }
      size_t len = 0;
      const uint32_t cp = DecodeUtf8(input_, pos_, len);
      pos_ += len;
      AppendUtf8(out, cp);
    }
    return CssToken{CssTokenKind::kQuotedString, std::move(out)};
  }

  void ConsumeBadUrlRemnants() {
    std::string discard;
    while (pos_ < input_.size()) {
      const char c = input_[pos_];
      if (c == ')') {
        ++pos_;
        return;
      }
      if (c == '\\' && StartsWithValidEscape(pos_)) {
        ++pos_;
        ConsumeEscape(discard);
        discard.clear();
        continue;
      }
      if (IsNewline(static_cast<unsigned char>(c))) {
        AdvanceNewline();
      } else {
        ++pos_;
      }
    }
  }

  // Called right after `url(` has been consumed and we confirmed the first
  // non-whitespace character is not a quote.
  CssToken ConsumeUnquotedUrl() {
    while (pos_ < input_.size() &&
           IsCssWhitespace(static_cast<unsigned char>(input_[pos_]))) {
      if (IsNewline(static_cast<unsigned char>(input_[pos_]))) {
        AdvanceNewline();
      } else {
        ++pos_;
      }
    }
    std::string out;
    while (pos_ < input_.size()) {
      const char c = input_[pos_];
      if (c == ')') {
        ++pos_;
        return CssToken{CssTokenKind::kUnquotedUrl, std::move(out)};
      }
      if (IsCssWhitespace(static_cast<unsigned char>(c))) {
        while (pos_ < input_.size() &&
               IsCssWhitespace(static_cast<unsigned char>(input_[pos_]))) {
          if (IsNewline(static_cast<unsigned char>(input_[pos_]))) {
            AdvanceNewline();
          } else {
            ++pos_;
          }
        }
        if (pos_ >= input_.size()) {
          return CssToken{CssTokenKind::kUnquotedUrl, std::move(out)};
        }
        if (input_[pos_] == ')') {
          ++pos_;
          return CssToken{CssTokenKind::kUnquotedUrl, std::move(out)};
        }
        ConsumeBadUrlRemnants();
        return CssToken{CssTokenKind::kBadUrl};
      }
      if (c == '"' || c == '\'' || c == '(') {
        ConsumeBadUrlRemnants();
        return CssToken{CssTokenKind::kBadUrl};
      }
      if (c == '\\') {
        if (!StartsWithValidEscape(pos_)) {
          ConsumeBadUrlRemnants();
          return CssToken{CssTokenKind::kBadUrl};
        }
        ++pos_;
        ConsumeEscape(out);
        continue;
      }
      size_t len = 0;
      const uint32_t cp = DecodeUtf8(input_, pos_, len);
      if (IsNonPrintable(cp)) {
        ConsumeBadUrlRemnants();
        return CssToken{CssTokenKind::kBadUrl};
      }
      pos_ += len;
      AppendUtf8(out, cp);
    }
    return CssToken{CssTokenKind::kUnquotedUrl, std::move(out)};
  }

  CssToken ConsumeIdentLike() {
    std::string name = ConsumeIdent();
    if (pos_ < input_.size() && input_[pos_] == '(') {
      ++pos_;
      if (AsciiEqualsIgnoreCase(name, "url")) {
        size_t peek = pos_;
        while (peek < input_.size() &&
               IsCssWhitespace(static_cast<unsigned char>(input_[peek]))) {
          ++peek;
        }
        if (peek < input_.size() &&
            (input_[peek] == '"' || input_[peek] == '\'')) {
          return CssToken{CssTokenKind::kFunction, std::move(name)};
        }
        return ConsumeUnquotedUrl();
      }
      return CssToken{CssTokenKind::kFunction, std::move(name)};
    }
    return CssToken{CssTokenKind::kIdent, std::move(name)};
  }

  CssToken ConsumeNumeric() {
    const size_t start = pos_;
    bool is_int = true;
    bool negative = false;
    if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
      negative = (input_[pos_] == '-');
      ++pos_;
    }
    while (pos_ < input_.size() &&
           IsAsciiDigit(static_cast<unsigned char>(input_[pos_]))) {
      ++pos_;
    }
    if (pos_ + 1 < input_.size() && input_[pos_] == '.' &&
        IsAsciiDigit(static_cast<unsigned char>(input_[pos_ + 1]))) {
      is_int = false;
      pos_ += 2;
      while (pos_ < input_.size() &&
             IsAsciiDigit(static_cast<unsigned char>(input_[pos_]))) {
        ++pos_;
      }
    }
    if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
      size_t epos = pos_ + 1;
      if (epos < input_.size() &&
          (input_[epos] == '+' || input_[epos] == '-')) {
        ++epos;
      }
      if (epos < input_.size() &&
          IsAsciiDigit(static_cast<unsigned char>(input_[epos]))) {
        is_int = false;
        pos_ = epos + 1;
        while (pos_ < input_.size() &&
               IsAsciiDigit(static_cast<unsigned char>(input_[pos_]))) {
          ++pos_;
        }
      }
    }

    std::string_view num_str = input_.substr(start, pos_ - start);
    // std::from_chars does not allow a leading '+'.
    if (!num_str.empty() && num_str.front() == '+') {
      num_str.remove_prefix(1);
    }

    std::optional<int32_t> int_value;
    if (is_int) {
      int32_t parsed_int = 0;
      const auto res = std::from_chars(
          num_str.data(), num_str.data() + num_str.size(), parsed_int, 10);
      if (res.ec == std::errc{}) {
        int_value = parsed_int;
      } else if (res.ec == std::errc::result_out_of_range) {
        int_value = negative ? std::numeric_limits<int32_t>::min()
                             : std::numeric_limits<int32_t>::max();
      }
    }

    double parsed_double = 0.0;
    const auto dres = std::from_chars(
        num_str.data(), num_str.data() + num_str.size(), parsed_double);
    float value = 0.0f;
    if (dres.ec == std::errc{}) {
      value = static_cast<float>(parsed_double);
    } else if (dres.ec == std::errc::result_out_of_range) {
      // Distinguish overflow from underflow by checking for a negative
      // exponent.
      const size_t e_idx = num_str.find_first_of("eE");
      const bool has_neg_exp =
          e_idx != std::string_view::npos && e_idx + 1 < num_str.size() &&
          num_str[e_idx + 1] == '-';
      if (has_neg_exp) {
        value = negative ? -0.0f : 0.0f;
      } else {
        value = negative ? -std::numeric_limits<float>::infinity()
                         : std::numeric_limits<float>::infinity();
      }
    }

    if (WouldStartIdent(pos_)) {
      CssToken tok;
      tok.kind = CssTokenKind::kDimension;
      tok.number = value;
      tok.int_value = int_value;
      tok.unit = ConsumeIdent();
      return tok;
    }
    if (pos_ < input_.size() && input_[pos_] == '%') {
      ++pos_;
      CssToken tok;
      tok.kind = CssTokenKind::kPercentage;
      tok.number = value;
      tok.int_value = int_value;
      return tok;
    }
    CssToken tok;
    tok.kind = CssTokenKind::kNumber;
    tok.number = value;
    tok.int_value = int_value;
    return tok;
  }

  std::optional<CssToken> LexNextRaw() {
    if (pos_ >= input_.size()) return std::nullopt;

    const unsigned char c = static_cast<unsigned char>(input_[pos_]);

    // Comments: /* ... */ (unclosed comments run to EOF).
    if (c == '/' && pos_ + 1 < input_.size() && input_[pos_ + 1] == '*') {
      pos_ += 2;
      while (pos_ < input_.size()) {
        if (input_[pos_] == '*' && pos_ + 1 < input_.size() &&
            input_[pos_ + 1] == '/') {
          pos_ += 2;
          break;
        }
        if (IsNewline(static_cast<unsigned char>(input_[pos_]))) {
          AdvanceNewline();
        } else {
          ++pos_;
        }
      }
      return CssToken{CssTokenKind::kComment};
    }

    // Whitespace.
    if (IsCssWhitespace(c)) {
      while (pos_ < input_.size() &&
             IsCssWhitespace(static_cast<unsigned char>(input_[pos_]))) {
        if (IsNewline(static_cast<unsigned char>(input_[pos_]))) {
          AdvanceNewline();
        } else {
          ++pos_;
        }
      }
      return CssToken{CssTokenKind::kWhiteSpace};
    }

    switch (c) {
      case '"':
      case '\'':
        return ConsumeString(static_cast<char>(c));
      case '#': {
        ++pos_;
        if (pos_ < input_.size()) {
          size_t len = 0;
          const uint32_t cp = DecodeUtf8(input_, pos_, len);
          if (IsIdentCodePoint(cp) || StartsWithValidEscape(pos_)) {
            const bool is_id = WouldStartIdent(pos_);
            std::string val = ConsumeIdent();
            return CssToken{
                is_id ? CssTokenKind::kIDHash : CssTokenKind::kHash,
                std::move(val)};
          }
        }
        return CssToken{CssTokenKind::kDelim, "#"};
      }
      case '(':
        ++pos_;
        return CssToken{CssTokenKind::kOpenParen};
      case ')':
        ++pos_;
        return CssToken{CssTokenKind::kCloseParen};
      case '[':
        ++pos_;
        return CssToken{CssTokenKind::kOpenSquare};
      case ']':
        ++pos_;
        return CssToken{CssTokenKind::kCloseSquare};
      case '{':
        ++pos_;
        return CssToken{CssTokenKind::kOpenCurly};
      case '}':
        ++pos_;
        return CssToken{CssTokenKind::kCloseCurly};
      case ',':
        ++pos_;
        return CssToken{CssTokenKind::kComma};
      case ':':
        ++pos_;
        return CssToken{CssTokenKind::kColon};
      case ';':
        ++pos_;
        return CssToken{CssTokenKind::kSemicolon};
      case '+':
        if (WouldStartNumber(pos_)) return ConsumeNumeric();
        ++pos_;
        return CssToken{CssTokenKind::kDelim, "+"};
      case '-':
        if (WouldStartNumber(pos_)) return ConsumeNumeric();
        if (pos_ + 2 < input_.size() && input_[pos_ + 1] == '-' &&
            input_[pos_ + 2] == '>') {
          pos_ += 3;
          return CssToken{CssTokenKind::kCDC};
        }
        if (WouldStartIdent(pos_)) return ConsumeIdentLike();
        ++pos_;
        return CssToken{CssTokenKind::kDelim, "-"};
      case '.':
        if (WouldStartNumber(pos_)) return ConsumeNumeric();
        ++pos_;
        return CssToken{CssTokenKind::kDelim, "."};
      case '<':
        if (pos_ + 3 < input_.size() && input_[pos_ + 1] == '!' &&
            input_[pos_ + 2] == '-' && input_[pos_ + 3] == '-') {
          pos_ += 4;
          return CssToken{CssTokenKind::kCDO};
        }
        ++pos_;
        return CssToken{CssTokenKind::kDelim, "<"};
      case '@':
        ++pos_;
        if (WouldStartIdent(pos_)) {
          return CssToken{CssTokenKind::kAtKeyword, ConsumeIdent()};
        }
        return CssToken{CssTokenKind::kDelim, "@"};
      case '\\':
        if (StartsWithValidEscape(pos_)) return ConsumeIdentLike();
        ++pos_;
        return CssToken{CssTokenKind::kDelim, "\\"};
      default:
        break;
    }

    if (IsAsciiDigit(c)) return ConsumeNumeric();

    size_t len = 0;
    const uint32_t cp = DecodeUtf8(input_, pos_, len);
    if (IsIdentStart(cp)) return ConsumeIdentLike();

    pos_ += len;
    std::string delim;
    AppendUtf8(delim, cp);
    return CssToken{CssTokenKind::kDelim, std::move(delim)};
  }

  std::string_view input_;
  size_t pos_ = 0;
  uint32_t line_ = 1;
  BlockType at_start_of_ = BlockType::kNone;
  BlockType stop_before_close_ = BlockType::kNone;
  uint8_t stop_delimiters_ = 0;
};

// --------------------------------------------------- USS Value Tokenizer --

void TokenizeValueImpl(CssParser& parser, uint32_t depth,
                       std::vector<UssToken>& out) {
  if (depth >= kMaxNesting) return;

  while (true) {
    auto tok = parser.Next();
    if (!tok) return;

    switch (tok->kind) {
      case CssTokenKind::kIdent:
        out.push_back(MakeToken(kKindIdent, std::move(tok->text), depth));
        break;
      case CssTokenKind::kNumber: {
        UssToken t;
        t.kind = kKindNumber;
        t.text = NumberText(tok->number, tok->int_value);
        t.number = tok->number;
        t.depth = static_cast<uint8_t>(depth);
        out.push_back(std::move(t));
        break;
      }
      case CssTokenKind::kPercentage: {
        const float number = tok->int_value.has_value()
                                 ? static_cast<float>(*tok->int_value)
                                 : tok->number;
        std::string text = NumberText(number, tok->int_value);
        text.push_back('%');
        UssToken t;
        t.kind = kKindPercentage;
        t.text = std::move(text);
        t.number = number;
        t.depth = static_cast<uint8_t>(depth);
        out.push_back(std::move(t));
        break;
      }
      case CssTokenKind::kDimension: {
        std::string unit = AsciiLower(tok->unit);
        std::string text = NumberText(tok->number, tok->int_value);
        text.append(unit);
        UssToken t;
        t.kind = kKindDimension;
        t.text = std::move(text);
        t.number = tok->number;
        t.unit = std::move(unit);
        t.depth = static_cast<uint8_t>(depth);
        out.push_back(std::move(t));
        break;
      }
      case CssTokenKind::kHash:
      case CssTokenKind::kIDHash:
        out.push_back(MakeToken(kKindHash, std::move(tok->text), depth));
        break;
      case CssTokenKind::kQuotedString:
        out.push_back(MakeToken(kKindString, std::move(tok->text), depth));
        break;
      case CssTokenKind::kComma:
        out.push_back(MakeToken(kKindComma, ",", depth));
        break;
      case CssTokenKind::kFunction: {
        // Function names are matched case-insensitively.
        std::string name = AsciiLower(tok->text);
        out.push_back(MakeToken(kKindFunction, name, depth));
        std::vector<UssToken> args;
        parser.ParseNestedBlock([&](CssParser& inner) {
          if (name == "url" || name == "resource") {
            // A quoted string is tokenized normally; an unquoted path —
            // url(a/b.png), resource(Fonts/Inter) — is one raw string argument
            // up to ')'.
            const size_t entry = inner.Position();
            std::optional<std::pair<size_t, CssToken>> first;
            while (true) {
              const size_t at = inner.Position();
              auto next = inner.NextIncludingWhitespaceAndComments();
              if (!next) break;
              if (next->kind == CssTokenKind::kWhiteSpace ||
                  next->kind == CssTokenKind::kComment) {
                continue;
              }
              first = std::make_pair(at, std::move(*next));
              break;
            }
            if (first && first->second.kind == CssTokenKind::kQuotedString) {
              args.push_back(MakeToken(
                  kKindString, std::move(first->second.text), depth + 1));
              TokenizeValueImpl(inner, depth + 1, args);
            } else {
              const size_t from = first ? first->first : entry;
              while (inner.Next().has_value()) {
              }
              std::string raw(
                  TrimWhitespace(inner.Slice(from, inner.Position())));
              args.push_back(
                  MakeToken(kKindString, std::move(raw), depth + 1));
            }
          } else {
            TokenizeValueImpl(inner, depth + 1, args);
          }
        });
        out.insert(out.end(), std::make_move_iterator(args.begin()),
                   std::make_move_iterator(args.end()));
        break;
      }
      case CssTokenKind::kUnquotedUrl:
        // url(foo.png) without quotes: the function carries the path as its
        // single string argument.
        out.push_back(MakeToken(kKindFunction, "url", depth));
        out.push_back(MakeToken(kKindString, std::move(tok->text), depth + 1));
        break;
      default:
        // Whitespace and comments are skipped by Next(); delimiters, stray
        // closing brackets, and bad tokens are ignored.
        break;
    }
  }
}

std::vector<UssToken> TokenizeValueText(std::string_view text) {
  CssParser parser(text);
  std::vector<UssToken> out;
  TokenizeValueImpl(parser, 0, out);
  return out;
}

// --------------------------------------------------------- USS Selectors --

std::string DescribeToken(const CssToken& tok) {
  switch (tok.kind) {
    case CssTokenKind::kIdent:
      return tok.text;
    case CssTokenKind::kNumber:
      return NumberText(tok.number, tok.int_value);
    case CssTokenKind::kPercentage:
      return std::format("{}", tok.number);
    case CssTokenKind::kDimension:
      return std::format("{}{}", tok.number, tok.unit);
    case CssTokenKind::kHash:
    case CssTokenKind::kIDHash:
      return "#" + tok.text;
    case CssTokenKind::kQuotedString:
      return "\"" + tok.text + "\"";
    case CssTokenKind::kDelim:
      return tok.text;
    case CssTokenKind::kColon:
      return ":";
    case CssTokenKind::kComma:
      return ",";
    case CssTokenKind::kSemicolon:
      return ";";
    case CssTokenKind::kFunction:
      return tok.text + "(";
    case CssTokenKind::kOpenCurly:
      return "{";
    case CssTokenKind::kOpenSquare:
      return "[";
    case CssTokenKind::kOpenParen:
      return "(";
    case CssTokenKind::kUnquotedUrl:
      return "url(" + tok.text + ")";
    default:
      return "token";
  }
}

// Parses one selector (no comma lists); selectors in a sheet are split on
// commas before calling this.
UssSelectorResult ParseOneSelector(std::string_view text) {
  auto fail = [](std::string message) -> UssSelectorResult {
    UssSelectorResult res;
    res.ok = false;
    res.error = std::move(message);
    return res;
  };

  CssParser parser(text);
  UssSelector selector;
  selector.text = std::string(TrimWhitespace(text));

  bool pending_child = false;
  // Whitespace consumed at the end of the previous part counts as the space
  // before the next one.
  bool trailing_space = false;

  while (true) {
    bool had_space = trailing_space;
    trailing_space = false;
    std::optional<CssToken> first;
    while (true) {
      auto tok = parser.NextIncludingWhitespace();
      if (!tok) break;
      if (tok->kind == CssTokenKind::kWhiteSpace) {
        had_space = true;
      } else if (tok->kind == CssTokenKind::kDelim && tok->text == ">") {
        pending_child = true;
      } else {
        first = std::move(*tok);
        break;
      }
    }
    if (!first) break;

    if (!selector.parts.empty()) {
      if (!had_space && !pending_child) {
        return fail("unexpected character");
      }
      selector.combinators.push_back(pending_child ? kCombinatorChild
                                                   : kCombinatorDescendant);
    }
    pending_child = false;

    UssPart part;
    CssToken token = std::move(*first);
    while (true) {
      switch (token.kind) {
        case CssTokenKind::kIdent:
          part.type_name = std::move(token.text);
          break;
        case CssTokenKind::kHash:
        case CssTokenKind::kIDHash:
          part.name = std::move(token.text);
          break;
        case CssTokenKind::kDelim:
          if (token.text == "*") {
            part.type_name = "*";
          } else if (token.text == ".") {
            auto cls = parser.NextIncludingWhitespace();
            if (!cls || cls->kind != CssTokenKind::kIdent) {
              return fail("expected a class name after '.'");
            }
            part.classes.push_back(std::move(cls->text));
          } else if (token.text == "#") {
            return fail("expected a name after '#'");
          } else {
            return fail("unexpected '" + DescribeToken(token) +
                        "' in selector");
          }
          break;
        case CssTokenKind::kColon: {
          auto pseudo_tok = parser.NextIncludingWhitespace();
          if (!pseudo_tok) return fail("unknown pseudo-class :");
          if (pseudo_tok->kind == CssTokenKind::kColon) {
            return fail("pseudo-elements are not supported");
          }
          if (pseudo_tok->kind == CssTokenKind::kIdent) {
            const std::string pseudo = AsciiLower(pseudo_tok->text);
            if (pseudo == "hover") {
              part.pseudo |= kPseudoHover;
            } else if (pseudo == "active") {
              part.pseudo |= kPseudoActive;
            } else if (pseudo == "inactive") {
              part.not_pseudo |= kPseudoActive;
            } else if (pseudo == "focus") {
              part.pseudo |= kPseudoFocus;
            } else if (pseudo == "checked") {
              part.pseudo |= kPseudoChecked;
            } else if (pseudo == "disabled") {
              part.pseudo |= kPseudoDisabled;
            } else if (pseudo == "enabled") {
              part.not_pseudo |= kPseudoDisabled;
            } else if (pseudo == "root") {
              part.pseudo |= kPseudoRoot;
            } else {
              return fail("unknown pseudo-class :" + pseudo);
            }
          } else {
            return fail("unknown pseudo-class :" + DescribeToken(*pseudo_tok));
          }
          break;
        }
        case CssTokenKind::kOpenSquare:
          return fail("attribute selectors are not supported");
        default:
          return fail("unexpected '" + DescribeToken(token) + "' in selector");
      }

      auto next = parser.NextIncludingWhitespace();
      if (!next) break;
      if (next->kind == CssTokenKind::kWhiteSpace) {
        trailing_space = true;
        break;
      }
      if (next->kind == CssTokenKind::kDelim && next->text == ">") {
        pending_child = true;
        break;
      }
      token = std::move(*next);
    }

    selector.parts.push_back(std::move(part));
    if (selector.parts.size() > kMaxParts) {
      return fail("selector has too many parts");
    }
  }

  if (selector.parts.empty()) {
    return fail("empty selector");
  }
  if (pending_child || selector.combinators.size() + 1 != selector.parts.size()) {
    return fail("selector ends with a combinator");
  }

  UssSelectorResult res;
  res.ok = true;
  res.selector = std::move(selector);
  return res;
}

// ------------------------------------------------------ USS Declarations --

// Strips a trailing `!important` from a declaration's value: USS accepts and
// ignores it, whatever the casing and the spacing after the bang.
void StripImportant(std::string& value) {
  const std::string_view trimmed = TrimTrailingWhitespace(value);
  const size_t bang = trimmed.rfind('!');
  if (bang != std::string_view::npos) {
    if (AsciiEqualsIgnoreCase(TrimWhitespace(trimmed.substr(bang + 1)),
                              "important")) {
      value = std::string(TrimTrailingWhitespace(trimmed.substr(0, bang)));
    }
  }
}

void SkipToSemicolon(CssParser& body) {
  while (true) {
    auto tok = body.NextIncludingWhitespaceAndComments();
    if (!tok || tok->kind == CssTokenKind::kSemicolon) return;
  }
}

// Parses a bare `name: value; name: value` list (used for a rule body and for
// an inline style="" attribute).
void ParseDeclarationList(CssParser& body,
                          std::vector<UssDeclaration>& declarations) {
  while (true) {
    // The property name; stray tokens before it are skipped.
    uint32_t decl_line = 0;
    std::string name;
    bool got_name = false;
    while (!got_name) {
      decl_line = body.Line();
      auto tok = body.NextIncludingWhitespaceAndComments();
      if (!tok) return;
      if (tok->kind == CssTokenKind::kIdent) {
        name = std::move(tok->text);
        got_name = true;
      } else if (tok->kind == CssTokenKind::kWhiteSpace ||
                 tok->kind == CssTokenKind::kComment ||
                 tok->kind == CssTokenKind::kSemicolon) {
        continue;
      } else {
        // Garbage where a property name belongs.
        SkipToSemicolon(body);
      }
    }

    auto colon = body.Next();
    if (!colon) return;
    if (colon->kind != CssTokenKind::kColon) {
      // No colon: not a declaration.
      if (colon->kind != CssTokenKind::kSemicolon) {
        SkipToSemicolon(body);
      }
      continue;
    }

    const size_t value_start = body.Position();
    body.ConsumeUntil(kDelimSemicolon);
    std::string value(TrimWhitespace(body.SliceFrom(value_start)));
    StripImportant(value);
    std::vector<UssToken> tokens = TokenizeValueText(value);
    declarations.push_back(UssDeclaration{
        std::move(name), std::move(value), std::move(tokens), decl_line});
  }
}

std::vector<UssDeclaration> ParseBlockDeclarations(CssParser& parser) {
  std::vector<UssDeclaration> declarations;
  parser.ParseNestedBlock([&](CssParser& body) {
    ParseDeclarationList(body, declarations);
  });
  return declarations;
}

// -------------------------------------------------------- USS Stylesheet --

struct SignificantToken {
  uint32_t line = 1;
  size_t start = 0;
  CssToken token;
};

// The next token that is not whitespace or a comment, with its 1-based line
// and the byte offset it starts at.
std::optional<SignificantToken> NextSignificant(CssParser& parser) {
  while (true) {
    const uint32_t line = parser.Line();
    const size_t start = parser.Position();
    auto tok = parser.NextIncludingWhitespaceAndComments();
    if (!tok) return std::nullopt;
    if (tok->kind == CssTokenKind::kWhiteSpace ||
        tok->kind == CssTokenKind::kComment) {
      continue;
    }
    return SignificantToken{line, start, std::move(*tok)};
  }
}

void ParseAtRule(CssParser& parser, UssSheet& sheet, std::string_view name,
                 uint32_t line) {
  // The import target or at-rule arguments, up to ';' or '{'.
  const size_t value_start = parser.Position();
  parser.ConsumeUntil(kDelimSemicolon | kDelimCurly);
  std::string value(TrimWhitespace(parser.SliceFrom(value_start)));
  if (name == "import") {
    sheet.imports.push_back(UssImport{std::move(value), line});
  } else {
    sheet.errors.push_back(
        UssError{line, "unsupported at-rule @" + std::string(name)});
  }

  // Skip the rest of the at-rule. A '{...}' block (@media and friends) is
  // skipped whole and ends the at-rule; '(' and '[' blocks are its arguments,
  // so parsing continues after them.
  while (true) {
    auto tok = parser.Next();
    if (!tok || tok->kind == CssTokenKind::kSemicolon) break;
    if (tok->kind == CssTokenKind::kOpenCurly) {
      parser.ParseNestedBlock([](CssParser&) {});
      break;
    }
    if (tok->kind == CssTokenKind::kOpenParen ||
        tok->kind == CssTokenKind::kOpenSquare) {
      parser.ParseNestedBlock([](CssParser&) {});
    }
  }
}

void ParseRule(CssParser& parser, UssSheet& sheet, size_t start,
               uint32_t line) {
  // The raw selector text, up to '{'.
  parser.ConsumeUntil(kDelimCurly);
  const std::string selector_text(parser.SliceFrom(start));
  if (!parser.Next()) {
    sheet.errors.push_back(UssError{line, "expected '{'"});
    return;
  }

  std::vector<UssDeclaration> declarations = ParseBlockDeclarations(parser);

  // em and rem units are not supported: record the error and skip the rule.
  auto is_unsupported = [](const UssToken& token) {
    return token.kind == kKindDimension &&
           (token.unit == "em" || token.unit == "rem");
  };
  for (const auto& declaration : declarations) {
    for (const auto& token : declaration.tokens) {
      if (is_unsupported(token)) {
        sheet.errors.push_back(
            UssError{declaration.line,
                     "unsupported unit \"" + token.unit + "\""});
        return;
      }
    }
  }

  UssRule rule;
  rule.line = line;
  rule.declarations = std::move(declarations);

  size_t part_start = 0;
  while (true) {
    const size_t comma = selector_text.find(',', part_start);
    const std::string_view part =
        comma == std::string::npos
            ? std::string_view(selector_text).substr(part_start)
            : std::string_view(selector_text)
                  .substr(part_start, comma - part_start);

    UssSelectorResult parsed = ParseOneSelector(part);
    if (parsed.ok) {
      rule.selectors.push_back(std::move(parsed.selector));
    } else {
      sheet.errors.push_back(
          UssError{line, "bad selector \"" +
                             std::string(TrimWhitespace(part)) +
                             "\": " + parsed.error});
    }

    if (comma == std::string::npos) break;
    part_start = comma + 1;
  }

  if (!rule.selectors.empty()) {
    sheet.rules.push_back(std::move(rule));
  }
}

UssSheet ParseSheetText(std::string_view text) {
  CssParser parser(text);
  UssSheet sheet;
  while (true) {
    // Whitespace and comments do not start a rule; remember where the real
    // token starts so line numbers and selector text stay exact.
    auto sig = NextSignificant(parser);
    if (!sig) return sheet;

    switch (sig->token.kind) {
      case CssTokenKind::kAtKeyword:
        ParseAtRule(parser, sheet, AsciiLower(sig->token.text), sig->line);
        break;
      case CssTokenKind::kOpenCurly:
        sheet.errors.push_back(
            UssError{sig->line, "expected a selector before '{'"});
        parser.ParseNestedBlock([](CssParser&) {});
        break;
      case CssTokenKind::kSemicolon:
        // Stray semicolon.
        break;
      default:
        ParseRule(parser, sheet, sig->start, sig->line);
        break;
    }
  }
}

}  // namespace

UssSheet ParseSheet(std::string_view bytes) {
  bool had_invalid_utf8 = false;
  const std::string text = SanitizeUtf8(bytes, &had_invalid_utf8);
  UssSheet sheet = ParseSheetText(text);
  if (had_invalid_utf8) {
    // Invalid bytes were replaced with the replacement character; tell the
    // user once, before any other error.
    sheet.errors.insert(
        sheet.errors.begin(),
        UssError{1, "file is not valid UTF-8; invalid bytes were replaced"});
  }
  return sheet;
}

std::vector<UssToken> TokenizeValue(std::string_view bytes) {
  const std::string text = SanitizeUtf8(bytes);
  return TokenizeValueText(text);
}

UssSelectorResult ParseSelectorText(std::string_view bytes) {
  const std::string text = SanitizeUtf8(bytes);
  return ParseOneSelector(text);
}

std::vector<UssDeclaration> ParseDeclarations(std::string_view bytes) {
  const std::string text = SanitizeUtf8(bytes);
  CssParser parser(text);
  std::vector<UssDeclaration> declarations;
  ParseDeclarationList(parser, declarations);
  return declarations;
}

}  // namespace Mercury::uss
