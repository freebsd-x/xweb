#pragma once

// Whether a script may put a value in element.style. What a browser can't read it doesn't
// take, and what was there stays: a width worked out as "NaNpx" leaves the last good one.
// Only what's surely wrong is refused; a value we merely don't know is kept as it's written.

#include <string>
#include <string_view>
#include <vector>

#include "xweb/css.h"
#include "xweb/style.h"

namespace fbx::xweb {

[[nodiscard]] inline bool isLengthProperty(std::string_view name) {
    for (const std::string_view one : {"width", "height", "min-width", "min-height", "max-width", "max-height", "top", "right", "bottom", "left", "font-size"})
        if (name == one) return true;
    for (const std::string_view four : {"margin", "padding"})
        if (name == four || (name.size() > four.size() && name.starts_with(four) && name[four.size()] == '-')) return true;
    return false;
}

[[nodiscard]] inline bool isColorProperty(std::string_view name) {
    return name == "color" || name == "background-color" || name == "outline-color" || name == "caret-color" || name == "text-decoration-color" ||
           name == "border-top-color" || name == "border-right-color" || name == "border-bottom-color" || name == "border-left-color";
}

// `quirks`: an old page's, where a length may go without its unit.
[[nodiscard]] inline bool scriptMaySet(const std::string& name, const std::string& value, bool quirks) {
    const std::vector<css::Token> tokens = css::tokenize(value);
    const auto low = [](std::string s) {
        for (char& c : s)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        return s;
    };
    // The end of the declaration, or a priority (setProperty's third argument, never here).
    int deep = 0;
    size_t words = 0;
    const css::Token* only = nullptr;
    bool function = false;
    for (const css::Token& t : tokens) {
        if (t.type == css::TokenType::Function || t.type == css::TokenType::LeftParen) ++deep, function = true;
        else if (t.type == css::TokenType::RightParen) --deep;
        else if (deep == 0 && (t.type == css::TokenType::Semicolon || (t.type == css::TokenType::Delim && t.text == "!"))) return false;
        if (t.type == css::TokenType::Whitespace || t.type == css::TokenType::Eof) continue;
        ++words;
        only = &t;
    }
    if (name.starts_with("--") || words == 0) return true;
    if (isLengthProperty(name) && !function)
        for (const css::Token& t : tokens) {
            if (t.type == css::TokenType::Number && t.number != 0 && !quirks) return false;
            if (t.type != css::TokenType::Ident) continue;
            const std::string word = low(t.text);
            // (Alone, it's one of the words a length can be.)
            if (words == 1 && !word.starts_with("-")) {
                bool known = false;
                for (const std::string_view any : {"auto", "none", "inherit", "initial", "unset", "revert", "revert-layer", "min-content", "max-content", "fit-content", "stretch",
                                                   "contain", "intrinsic", "min-intrinsic", "xx-small", "x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large",
                                                   "smaller", "larger", "math", "normal"})
                    known = known || word == any;
                if (!known) return false;
            }
            for (const std::string_view wrong : {"nan", "undefined", "infinity", "-infinity", "null", "true", "false"})
                if (word.starts_with(wrong)) return false;
        }
    if (isColorProperty(name) && words == 1 && !function) {
        if (only->type == css::TokenType::Ident) {
            const std::string word = low(only->text);
            for (const std::string_view any : {"inherit", "initial", "unset", "revert", "revert-layer", "currentcolor", "transparent", "auto"})
                if (word == any) return true;
            if (word.starts_with("-")) return true;
            // The desktop's own colours.
            for (const std::string_view any : {"canvas", "canvastext", "linktext", "visitedtext", "activetext", "buttonface", "buttontext", "buttonborder", "field",
                                               "fieldtext", "highlight", "highlighttext", "selecteditem", "selecteditemtext", "mark", "marktext", "graytext",
                                               "accentcolor", "accentcolortext", "window", "windowtext", "windowframe", "menu", "menutext", "background"})
                if (word == any) return true;
        }
        Color c{};
        return parseColor(tokens, Color{}, c);
    }
    return true;
}

}  // namespace fbx::xweb
