// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * uss.h
 *
 * Pure C++20 CSS Syntax Level 3 / USS tokenizer and parser.
 *
 * Walks the CSS token stream and returns flat structs: token lists (DFS
 * preorder with nesting depth) and rules made of selector parts plus raw
 * declaration names, values, and tokens. Everything CSS-specific stays here;
 * mercury/ui/uss_parser.cc builds StyleRule/ComplexSelector types, filters
 * declarations against the style property whitelist, and converts values to
 * engine types.
 */
#ifndef MERCURY_USS_USS_H
#define MERCURY_USS_USS_H

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Mercury::uss {

// Token kinds, in StyleToken::Type order (mercury/ui/style_sheet.h):
// 0 ident, 1 number, 2 dimension, 3 percentage, 4 hash, 5 string,
// 6 function, 7 comma.
inline constexpr uint8_t kKindIdent = 0;
inline constexpr uint8_t kKindNumber = 1;
inline constexpr uint8_t kKindDimension = 2;
inline constexpr uint8_t kKindPercentage = 3;
inline constexpr uint8_t kKindHash = 4;
inline constexpr uint8_t kKindString = 5;
inline constexpr uint8_t kKindFunction = 6;
inline constexpr uint8_t kKindComma = 7;

// Selector combinators: 0 descendant, 1 child.
inline constexpr uint8_t kCombinatorDescendant = 0;
inline constexpr uint8_t kCombinatorChild = 1;

struct UssToken {
  uint8_t kind = 0;
  std::string text;
  float number = 0.0f;
  std::string unit;
  uint8_t depth = 0;
};

struct UssPart {
  std::string type_name;
  std::string name;
  std::vector<std::string> classes;
  uint32_t pseudo = 0;
  uint32_t not_pseudo = 0;
};

struct UssSelector {
  std::string text;
  std::vector<UssPart> parts;
  std::vector<uint8_t> combinators;
};

struct UssDeclaration {
  std::string name;
  std::string value;
  std::vector<UssToken> tokens;
  uint32_t line = 0;
};

struct UssRule {
  uint32_t line = 0;
  std::vector<UssSelector> selectors;
  std::vector<UssDeclaration> declarations;
};

struct UssImport {
  std::string text;
  uint32_t line = 0;
};

struct UssError {
  uint32_t line = 0;
  std::string message;
};

struct UssSheet {
  std::vector<UssImport> imports;
  std::vector<UssRule> rules;
  std::vector<UssError> errors;
};

struct UssSelectorResult {
  bool ok = false;
  UssSelector selector;
  std::string error;
};

UssSheet ParseSheet(std::string_view bytes);
std::vector<UssToken> TokenizeValue(std::string_view bytes);
UssSelectorResult ParseSelectorText(std::string_view bytes);
std::vector<UssDeclaration> ParseDeclarations(std::string_view bytes);

}  // namespace Mercury::uss

#endif  // MERCURY_USS_USS_H
