#pragma once

// The four normalization forms (Unicode Standard Annex 15), and what a letter is without its
// accents (for sorting). Internal to the engine.

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fbx::xweb::js::norm {

namespace detail {
struct Made {
    char32_t c;
    uint16_t at;
    uint8_t  n, compat;
};
struct Pair {
    char32_t a, b, c;
};
struct Marks {
    char32_t first, last;
    uint8_t  place;
};
#include "normalize_tables.inc"

constexpr char32_t kS = 0xAC00, kL = 0x1100, kV = 0x1161, kT = 0x11A7;
constexpr char32_t kLCount = 19, kVCount = 21, kTCount = 28, kNCount = kVCount * kTCount, kSCount = kLCount * kNCount;

inline char32_t next(std::u16string_view s, size_t& i) {
    const char16_t c = s[i++];
    if (c >= 0xD800 && c < 0xDC00 && i < s.size() && s[i] >= 0xDC00 && s[i] < 0xE000)
        return 0x10000 + ((static_cast<char32_t>(c) - 0xD800) << 10) + (static_cast<char32_t>(s[i++]) - 0xDC00);
    return c;
}
inline void add(std::u16string& out, char32_t c) {
    if (c < 0x10000) {
        out += static_cast<char16_t>(c);
        return;
    }
    out += static_cast<char16_t>(0xD800 + ((c - 0x10000) >> 10));
    out += static_cast<char16_t>(0xDC00 + ((c - 0x10000) & 0x3FF));
}
inline uint8_t placeOf(char32_t c) {
    if (c < 0x300) return 0;
    const auto it = std::ranges::upper_bound(kMarks, c, {}, &Marks::first);
    return it != std::begin(kMarks) && c <= std::prev(it)->last ? std::prev(it)->place : 0;
}
// What it's made of, all the way down; empty: itself.
inline std::u16string_view partsOf(char32_t c, bool compat) {
    if (c < 0xA0) return {};
    auto it = std::ranges::lower_bound(kMade, c, {}, &Made::c);
    if (it == std::end(kMade) || it->c != c) return {};
    if (compat && std::next(it) != std::end(kMade) && std::next(it)->c == c) ++it;
    if (it->compat && !compat) return {};
    return {kPool + it->at, it->n};
}
inline char32_t together(char32_t a, char32_t b) {
    if (a >= kL && a < kL + kLCount && b >= kV && b < kV + kVCount) return kS + ((a - kL) * kVCount + (b - kV)) * kTCount;
    if (a >= kS && a < kS + kSCount && (a - kS) % kTCount == 0 && b > kT && b < kT + kTCount) return a + (b - kT);
    const auto it = std::ranges::lower_bound(kPairs, std::pair(a, b), {}, [](const Pair& p) { return std::pair(p.a, p.b); });
    return it != std::end(kPairs) && it->a == a && it->b == b ? it->c : 0;
}
}  // namespace detail

inline std::u16string normalize(std::u16string_view s, bool compose, bool compat) {
    using namespace detail;
    // Nothing below U+00A0 changes; nor below U+0300 when putting together what's in one piece.
    const char16_t from = compose && !compat ? 0x300 : 0xA0;
    if (std::ranges::all_of(s, [from](char16_t c) { return c < from; })) return std::u16string(s);
    std::vector<std::pair<char32_t, uint8_t>> d;
    d.reserve(s.size() + s.size() / 2);
    const auto put = [&d](char32_t c) {
        const uint8_t place = placeOf(c);
        size_t at = d.size();
        if (place)
            while (at > 0 && d[at - 1].second > place) --at;   // (marks in order of where they go)
        d.insert(d.begin() + static_cast<ptrdiff_t>(at), {c, place});
    };
    for (size_t i = 0; i < s.size();) {
        const char32_t c = next(s, i);
        if (c >= kS && c < kS + kSCount) {
            put(kL + (c - kS) / kNCount);
            put(kV + ((c - kS) % kNCount) / kTCount);
            if ((c - kS) % kTCount) put(kT + (c - kS) % kTCount);
        } else if (const std::u16string_view parts = partsOf(c, compat); !parts.empty()) {
            for (size_t k = 0; k < parts.size();) put(next(parts, k));
        } else {
            put(c);
        }
    }
    std::u16string out;
    out.reserve(d.size());
    if (!compose) {
        for (const auto& [c, place] : d) add(out, c);
        return out;
    }
    size_t kept = 0, starter = SIZE_MAX;
    for (const auto e : d) {
        if (starter != SIZE_MAX) {
            const uint8_t before = kept - 1 == starter ? 0 : d[kept - 1].second;   // (the last one still between)
            if (kept - 1 == starter || (before != 0 && before < e.second))
                if (const char32_t one = together(d[starter].first, e.first)) {
                    d[starter].first = one;
                    continue;
                }
        }
        if (e.second == 0) starter = kept;
        d[kept++] = e;
    }
    for (size_t i = 0; i < kept; ++i) add(out, d[i].first);
    return out;
}

// A letter in one piece without its accents, and the first of those (0: it has none).
inline std::pair<char16_t, char16_t> plain(char16_t c) {
    if (c < 0xC0 || (c >= 0x2E80 && c < 0xFB00)) return {c, 0};
    const std::u16string_view parts = detail::partsOf(c, false);
    if (parts.size() < 2 || !detail::placeOf(parts[1])) return {c, 0};
    return {parts[0], parts[1]};
}
inline bool isMark(char16_t c) { return c >= 0x300 && c < 0x370; }

}  // namespace fbx::xweb::js::norm
