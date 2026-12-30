#pragma once

// element.style, where one declaration may say several properties: margin and margin-left,
// background and background-color. They're kept as they were written; what one of them is, and
// what's left when one is set or taken out, is worked out here.

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fbx::xweb {

using InlineStyle = std::vector<std::pair<std::string, std::string>>;

// The four sides of `shorthand` (margin, padding, inset, border-width, -style, -color), top first; none if it has no sides.
[[nodiscard]] inline std::optional<std::array<std::string, 4>> sidesOf(std::string_view shorthand) {
    constexpr std::array<std::string_view, 4> kSides{"top", "right", "bottom", "left"};
    std::array<std::string, 4> out;
    for (size_t i = 0; i < 4; ++i) {
        const std::string side(kSides[i]);
        if (shorthand == "margin" || shorthand == "padding") out[i] = std::string(shorthand) + "-" + side;
        else if (shorthand == "inset") out[i] = side;
        else if (shorthand == "border-width" || shorthand == "border-style" || shorthand == "border-color") out[i] = "border-" + side + std::string(shorthand.substr(6));
        else return std::nullopt;
    }
    return out;
}

// Whether setting `shorthand` sets `name` too.
[[nodiscard]] inline bool styleCovers(std::string_view shorthand, std::string_view name) {
    if (shorthand == name) return false;
    if (const auto sides = sidesOf(shorthand)) return std::ranges::find(*sides, name) != sides->end();
    const auto part = [&](std::initializer_list<std::string_view> names) { return std::ranges::find(names, name) != names.end(); };
    const bool sided = name.ends_with("-width") || name.ends_with("-style") || name.ends_with("-color");
    if (shorthand == "border") return name.starts_with("border-") && (sided || part({"border-top", "border-right", "border-bottom", "border-left"}));
    if (shorthand == "border-top" || shorthand == "border-right" || shorthand == "border-bottom" || shorthand == "border-left")
        return name.size() > shorthand.size() && name.starts_with(shorthand) && sided;
    if (shorthand == "border-radius") return name.starts_with("border-") && name.ends_with("-radius");
    if (shorthand == "font") return name == "line-height" || name.starts_with("font-");
    if (shorthand == "flex") return part({"flex-grow", "flex-shrink", "flex-basis"});
    if (shorthand == "flex-flow") return part({"flex-direction", "flex-wrap"});
    if (shorthand == "overflow") return part({"overflow-x", "overflow-y"});
    if (shorthand == "gap") return part({"row-gap", "column-gap"});
    if (shorthand == "outline") return part({"outline-color", "outline-style", "outline-width"});
    if (shorthand == "text-decoration") return part({"text-decoration-line", "text-decoration-color", "text-decoration-style", "text-decoration-thickness"});
    if (shorthand == "background" || shorthand == "transition" || shorthand == "animation" || shorthand == "list-style")
        return name.size() > shorthand.size() && name.starts_with(shorthand) && name[shorthand.size()] == '-';
    return false;
}

// A value's words; what's in brackets or quotes is one.
[[nodiscard]] inline std::vector<std::string> styleWords(std::string_view v) {
    std::vector<std::string> out;
    std::string word;
    int deep = 0;
    char quote = 0;
    for (const char c : v) {
        if (quote) quote = c == quote ? 0 : quote;
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '(') ++deep;
        else if (c == ')') --deep;
        else if (deep == 0 && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            if (!word.empty()) out.push_back(std::exchange(word, {}));
            continue;
        }
        word += c;
    }
    if (!word.empty()) out.push_back(std::move(word));
    return out;
}

// What `name` is by `shorthand: value`; empty if it isn't known here.
[[nodiscard]] inline std::string stylePart(std::string_view shorthand, const std::string& value, std::string_view name) {
    const std::vector<std::string> w = styleWords(value);
    if (w.empty() || value.find("var(") != std::string::npos) return {};
    if (w.size() == 1 && (w[0] == "inherit" || w[0] == "initial" || w[0] == "unset" || w[0] == "revert")) return w[0];
    if (const auto sides = sidesOf(shorthand)) {
        if (w.size() > 4) return {};
        const auto i = static_cast<size_t>(std::ranges::find(*sides, name) - sides->begin());
        constexpr std::array<std::array<size_t, 4>, 4> kFrom{{{0, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 2, 1}, {0, 1, 2, 3}}};   // (by how many are given)
        return i < 4 ? w[kFrom[w.size() - 1][i]] : std::string{};
    }
    if (shorthand == "overflow" || shorthand == "gap") {
        const bool second = name == "overflow-y" || name == "column-gap";
        return w.size() > 2 ? std::string{} : w[second ? w.size() - 1 : 0];
    }
    if (shorthand.starts_with("border") && shorthand != "border-radius") {
        static constexpr std::array<std::string_view, 10> kStyles{"none", "hidden", "dotted", "dashed", "solid", "double", "groove", "ridge", "inset", "outset"};
        std::string width = "medium", style = "none", color = "currentcolor";
        for (const std::string& x : w) {
            if (std::ranges::find(kStyles, x) != kStyles.end()) style = x;
            else if ((x[0] >= '0' && x[0] <= '9') || x[0] == '.' || x == "thin" || x == "medium" || x == "thick" || x.starts_with("calc(")) width = x;
            else color = x;
        }
        return name.ends_with("-width") ? width : name.ends_with("-style") ? style : name.ends_with("-color") ? color : value;   // (border-top of border: all of it)
    }
    if (shorthand == "background" && name == "background-color" && w.size() == 1 && w[0] != "none" &&
        (w[0].find('(') == std::string::npos || w[0].starts_with("rgb") || w[0].starts_with("hsl")))
        return w[0];
    if (shorthand == "border-radius" && w.size() == 1) return w[0];
    if (shorthand == "font") {
        // [style, small-caps, weight, stretch] size[/line height] families
        std::string style = "normal", weight = "normal", caps = "normal", stretch = "normal", line = "normal";
        size_t i = 0;
        for (; i < w.size(); ++i) {
            const std::string& x = w[i];
            if (x == "normal") continue;
            if (x == "italic" || x == "oblique") style = x;
            else if (x == "bold" || x == "bolder" || x == "lighter" || (x.size() <= 4 && x.find_first_not_of("0123456789") == std::string::npos)) weight = x;
            else if (x == "small-caps") caps = x;
            else if (x.ends_with("condensed") || x.ends_with("expanded")) stretch = x;
            else break;
        }
        if (i >= w.size()) return {};
        std::string size = w[i++];
        if (const size_t slash = size.find('/'); slash != std::string::npos) {
            line = size.substr(slash + 1);
            size.resize(slash);
        } else if (i < w.size() && w[i].starts_with("/")) {
            line = w[i++].substr(1);
        } else {
            line.clear();
        }
        const bool said = !line.empty() || (i > 0 && w[i - 1].find('/') != std::string::npos);
        if (line.empty() && said && i < w.size()) line = w[i++];
        if (line.empty()) line = "normal";
        if (i >= w.size()) return {};   // (no family: a system's font, or nothing at all)
        std::string family;
        for (; i < w.size(); ++i) family += (family.empty() ? "" : " ") + w[i];
        return name == "font-size" ? size : name == "line-height" ? line : name == "font-family" ? family : name == "font-weight" ? weight :
               name == "font-style" ? style : name == "font-stretch" ? stretch : name.starts_with("font-variant") ? caps : "";
    }
    if (shorthand == "flex" && w.size() == 1 && w[0].find_first_not_of("0123456789.") == std::string::npos)
        return name == "flex-grow" ? w[0] : name == "flex-shrink" ? "1" : "0%";
    return {};
}

[[nodiscard]] inline std::string inlineValue(const InlineStyle& decls, std::string_view name) {
    // The last that says it.
    const auto said = [&](std::string_view of) -> std::string {
        for (auto it = decls.rbegin(); it != decls.rend(); ++it) {
            if (it->first == of) return it->second;
            if (styleCovers(it->first, of)) return stylePart(it->first, it->second, of);
        }
        return {};
    };
    const auto sides = sidesOf(name);
    if (!sides) return said(name);
    // (Of its sides, if one's been said by itself: as short as it can be.)
    const auto own = std::ranges::find(decls, name, &InlineStyle::value_type::first);
    if (std::ranges::none_of(decls, [&](const auto& d) { return std::ranges::find(*sides, d.first) != sides->end(); })) return own != decls.end() ? own->second : said(name);
    std::array<std::string, 4> v;
    for (size_t i = 0; i < 4; ++i)
        if (v[i] = said((*sides)[i]); v[i].empty()) return {};
    if (v[3] != v[1]) return v[0] + " " + v[1] + " " + v[2] + " " + v[3];
    if (v[2] != v[0]) return v[0] + " " + v[1] + " " + v[2];
    return v[1] != v[0] ? v[0] + " " + v[1] : v[0];
}

// Takes its priority ("!important") off a value; whether it had one.
inline bool takePriority(std::string& value) {
    constexpr std::string_view kWord = "important";
    size_t end = value.find_last_not_of(" \t\n\r\f");
    if (end == std::string::npos || ++end <= kWord.size()) return false;
    for (size_t i = 0; i < kWord.size(); ++i)
        if ((value[end - kWord.size() + i] | 0x20) != kWord[i]) return false;
    const size_t mark = value.find_last_not_of(" \t\n\r\f", end - kWord.size() - 1);
    if (mark == std::string::npos || value[mark] != '!') return false;
    const size_t last = mark ? value.find_last_not_of(" \t\n\r\f", mark - 1) : std::string::npos;
    value.resize(last == std::string::npos ? 0 : last + 1);
    return true;
}

// Sets it, or takes it out (an empty value).
inline void setInlineValue(InlineStyle& decls, const std::string& name, const std::string& value) {
    std::erase_if(decls, [&](const auto& d) { return styleCovers(name, d.first); });
    // Said by a wider one: taken out of that, its other sides are left.
    if (value.empty()) {
        for (size_t i = 0; i < decls.size(); ++i) {
            const auto sides = styleCovers(decls[i].first, name) ? sidesOf(decls[i].first) : std::nullopt;
            if (!sides) continue;
            InlineStyle rest;
            std::string whole = decls[i].second;
            const bool important = takePriority(whole);
            for (const std::string& side : *sides)
                if (side != name) rest.emplace_back(side, stylePart(decls[i].first, whole, side));
            if (std::ranges::any_of(rest, [](const auto& d) { return d.second.empty(); })) continue;
            if (important)
                for (auto& d : rest) d.second += " !important";
            decls.erase(decls.begin() + static_cast<std::ptrdiff_t>(i));
            decls.insert(decls.begin() + static_cast<std::ptrdiff_t>(i), rest.begin(), rest.end());
            i += rest.size() - 1;
        }
        std::erase_if(decls, [&](const auto& d) { return d.first == name; });
        return;
    }
    const auto it = std::ranges::find(decls, name, &InlineStyle::value_type::first);
    // In its place, unless a wider one after it would have the last word.
    if (it != decls.end()) {
        if (std::none_of(it, decls.end(), [&](const auto& d) { return styleCovers(d.first, name); })) {
            it->second = value;
            return;
        }
        decls.erase(it);
    }
    decls.emplace_back(name, value);
}

}  // namespace fbx::xweb
