#pragma once

// Our CSS parser: the CSS Syntax 3 tokenizer and rule parsing, plus selectors,
// written by hand. As in the spec, what can't be parsed is dropped, not an error.

#include <cstdint>
#include <memory>
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fbx::xweb {
class Node;
}

namespace fbx::xweb::css {

enum class TokenType {
    Ident, Function, AtKeyword, Hash, String, BadString, Url, BadUrl, Delim, Number, Percentage, Dimension,
    Whitespace, Cdo, Cdc, Colon, Semicolon, Comma, LeftBracket, RightBracket, LeftParen, RightParen, LeftBrace,
    RightBrace, Eof,
};

struct Token {
    TokenType type = TokenType::Eof;
    std::string text;      // name, string value, unit; a Delim's one code point
    double number = 0;     // Number, Percentage, Dimension
    bool is_integer = false;
    bool is_id = false;    // Hash that would make a valid #id
    uint32_t begin = 0, end = 0;   // where it is in the source
};

[[nodiscard]] std::vector<Token> tokenize(std::string_view css);
// Whether `lang` ("ko-KR") is one that :lang() names ("ja,ko"): it, or a kind of it.
[[nodiscard]] inline bool langIs(std::string_view lang, std::string_view named) {
    const auto same = [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == (b >= 'A' && b <= 'Z' ? b + 32 : b); };
    while (!named.empty()) {
        const std::string_view one = named.substr(0, named.find(','));
        named.remove_prefix(std::min(one.size() + 1, named.size()));
        if (one.empty() || lang.size() < one.size() || (lang.size() > one.size() && lang[one.size()] != '-')) continue;
        bool all = true;
        for (size_t i = 0; i < one.size() && all; ++i) all = same(lang[i], one[i]);
        if (all) return true;
    }
    return false;
}

struct Declaration {
    std::string name;            // lower case, except custom properties
    uint16_t id = 0;             // the name's number (propertyId), 0: none (a custom property)
    std::vector<Token> value;    // without the !important
    bool important = false;
};

[[nodiscard]] std::vector<Declaration> parseDeclarations(std::string_view css);

// A number for a (lower-case, not custom) property name, the same for the same name in
// every sheet, for tables by property rather than by name. 0 for a custom property, and
// past the first few thousand names (a page making them up).
[[nodiscard]] uint16_t propertyId(std::string_view name);

// ── Selectors ─────────────────────────────────────────────────────────────────

struct ComplexSelector;

enum class SimpleKind { Type, Universal, Id, Class, Attribute, PseudoClass, PseudoElement };
enum class AttrOp { Exists, Equals, Includes, DashMatch, Prefix, Suffix, Substring };

struct SimpleSelector {
    SimpleKind kind = SimpleKind::Universal;
    std::string name;            // lower case for Type, Attribute and pseudo names
    AttrOp op = AttrOp::Exists;
    std::string value;
    bool case_insensitive = false;
    int a = 0, b = 0;            // :nth-*(an+b)
    std::vector<ComplexSelector> args;   // :not() :is() :where()
    mutable uint32_t name_hash = 0;      // the matcher's, of a class name (0: not worked out yet)
};

// The first compound of each of :has()'s selectors: matches only the element :has() is
// being asked about, so the rest is relative to it.
inline constexpr const char* kHasAnchor = "-xweb-has-anchor";

enum class Combinator { Descendant, Child, NextSibling, SubsequentSibling };

struct CompoundSelector {
    std::vector<SimpleSelector> simple;
    Combinator combinator = Combinator::Descendant;   // how this joins to the one before it
};

struct Specificity {
    uint32_t ids = 0, classes = 0, types = 0;
    [[nodiscard]] uint64_t key() const noexcept {
        return (static_cast<uint64_t>(ids) << 40) | (static_cast<uint64_t>(classes) << 20) | types;
    }
};

struct ComplexSelector {
    std::vector<CompoundSelector> parts;   // leftmost first
    Specificity specificity;
};

// False if any part of the list is invalid: the whole rule is then dropped.
[[nodiscard]] bool parseSelectorList(const std::vector<Token>& tokens, std::vector<ComplexSelector>& out);

// ── Stylesheets ───────────────────────────────────────────────────────────────

struct Rule {
    std::vector<ComplexSelector> selectors;
    std::vector<Declaration> declarations;
    // Enclosing @media queries, all of which must match.
    std::vector<std::vector<Token>> media;
    // Enclosing @containers, all of which must match of the element's containers.
    struct Container {
        std::string name;               // empty: the nearest of any
        std::vector<Token> condition;   // as a @media query, the container being the viewport
    };
    std::vector<Container> containers;
    // The @layer it's in: 1 + its index in the sheet's layer_names; 0: in none.
    uint16_t layer = 0;
};

struct FontFaceRule {
    std::vector<Declaration> declarations;
    std::string unicode_range;   // as written: it doesn't survive being tokenized
    std::vector<std::vector<Token>> media;
};

struct KeyframesRule {
    struct Frame {
        std::vector<float> offsets;   // 0 to 1
        std::vector<Declaration> declarations;
    };
    std::string name;
    std::vector<Frame> frames;
    std::vector<std::vector<Token>> media;
};

// @property --name.
struct PropertyRule {
    std::string name;
    bool inherits = true;
    std::optional<std::vector<Token>> initial;
};

struct Stylesheet {
    std::vector<Rule> rules;
    std::vector<PropertyRule> properties;
    std::vector<KeyframesRule> keyframes;
    std::vector<FontFaceRule> font_faces;
    std::vector<std::string> imports;   // @import URLs, in order
    std::vector<std::vector<Token>> import_media;   // each one's media query list (empty: always)
    // Its cascade layers' full names ("a.b"; an anonymous one's starts with \x01), in the
    // order they're first named (a block, or a statement `@layer a, b;`).
    std::vector<std::string> layer_names;
};

[[nodiscard]] Stylesheet parseStylesheet(std::string_view css);

// The content boxes' sizes of what's a container (container-type), as last laid out.
using ContainerSizes = std::unordered_map<const Node*, std::pair<float, float>>;

struct MediaContext {
    float width = 0, height = 0;
    const ContainerSizes* containers = nullptr;
    // Which web fonts have come (one more at each arrival): styles measured from a font
    // (ch) are worked out again when it's changed, the rest kept.
    uint32_t fonts = 0;
    bool print = false;   // laid out to be printed: @media print, not screen
};

// One @media prelude, or a <link media=...>'s value once tokenized.
[[nodiscard]] bool mediaMatches(const std::vector<Token>& query, const MediaContext& context);
// What @supports and CSS.supports() answer for a condition ("(display: grid)").
[[nodiscard]] bool supportsCondition(std::string_view condition);

}  // namespace fbx::xweb::css
