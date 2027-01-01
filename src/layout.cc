#include "xweb/picture.h"
#include "xweb/layout.h"
#include "xweb/node_map.h"
#include "xweb/focus.h"
#include "xweb/forms.h"

#include <ctype.h>   // (before xlocale.h, which otherwise leaves out some of it)
#include <wctype.h>
#include <xlocale.h>
#include <algorithm>
#include <cstring>
#include <unordered_set>
#include <unordered_map>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>

namespace fbx::xweb {

std::string videoSource(const Node* video) {
    char key[48];
    std::snprintf(key, sizeof key, "xweb:video:%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(video)));
    return key;
}

const Node* videoOfSource(std::string_view src) {
    if (!src.starts_with("xweb:video:")) return nullptr;
    const std::string hex(src.substr(11));
    char* end = nullptr;
    const unsigned long long p = std::strtoull(hex.c_str(), &end, 16);
    return end && *end == '\0' && p ? reinterpret_cast<const Node*>(static_cast<uintptr_t>(p)) : nullptr;
}

namespace {

constexpr float kUnbounded = 1e7f;     // "as wide as the content wants"
constexpr float kMaxCoord = 1e8f;      // nothing placed beyond this: keeps floats sane
constexpr float kFitSlack = 0.05f;     // of a pixel: what summing widths can be off by
constexpr int kMaxBoxDepth = 1024;
constexpr int kMaxRelayouts = 20000;   // second passes one page can ask for
constexpr size_t kMaxTableColumns = 1000;

enum class BoxKind { Block, Inline, InlineBlock, Text, Replaced, LineBreak };

struct PaintRect {
    float x, y, w, h;
    float rx = 0, ry = 0;   // an overflow clip's rounded corners (all four alike)
    int pin = -1;           // the pin it moves with
    int scrolls = -1;       // the pin of what's in it, if it scrolls (PageLayout::pins)
    bool operator==(const PaintRect&) const = default;
};
// The clips a box was painted inside, for it to be painted again alone (Box::slid_clips).
struct ClipsAround {
    std::vector<PaintRect> clips;     // all of them, the outermost first
    std::vector<PaintRect> outside;   // those the transform it's in began inside, if it's in one
    size_t cb_depth = 0;              // how many of them its containing block's clip ends with
};

// A run of what a page draws (PageLayout's ops, boxes and links), and how far down it goes.
struct PaintedRun {
    uint32_t ops = 0, ops_n = 0, boxes = 0, boxes_n = 0, links = 0, links_n = 0;
    float bottom = 0;
};

// How a box with much in it was last painted, for the same to be put in the next page
// without going through it: where it went, and all it was painted by. What's positioned in
// it and painted after it, with others of its stacking context, is in PaintLog::pops.
struct PaintedBox {
    uint32_t gen = 0;              // the PaintLog its places are of
    uint32_t list = 0;             // the positioned boxes it, or those in it, took their turn among
    uint32_t tree = 0, count = 0;  // its boxes' tree_index then
    bool popped = false;           // itself one of those (then its run's in the log)
    PaintedRun at;
    float x = 0, y = 0, opacity = 1;
    PaintRect cb;
    float size[6] = {};
    uint64_t clips = 0;            // those around it
    size_t cb_depth = 0;
    int pin = -1;
};

struct Box {
    // What every walk of the tree asks, together at the front: a page has ten thousand
    // boxes, and waiting for them to come from memory is most of painting them.
    BoxKind kind = BoxKind::Block;
    bool flex_item = false;        // or a grid item
    bool synthetic = false;        // a pseudo-element's image: its node is the layout's own, not the page's
    bool deferred_inline = false;   // a positioned inline's text with a z-index, painted in its layer
    bool picture_inside = false;   // the picture inside a positioned or floated replaced element's block:
                                   // its style is the element's, but it's in flow in that block
    bool kept_whole = false;       // kept from the last layout with all that's in it, till it's kept for the next
    uint32_t tree_index = 0;       // where it comes in the box tree, depth first (paint order's tie-break)
    const Node* node = nullptr;
    const ComputedStyle* style = nullptr;
    std::vector<std::unique_ptr<Box>> kids;
    float x = 0, y = 0;            // border box, relative to the parent's content box
    // Used values
    float width = 0, height = 0;   // content box
    float margin[4] = {0, 0, 0, 0};
    float padding[4] = {0, 0, 0, 0};
    float border[4] = {0, 0, 0, 0};
    uint64_t print = 0;   // of what it was made from (see LayoutState)
    uint32_t boxes_in = 0;         // how many boxes it is, with all in it (as last numbered)
    uint32_t prints_in = 0;        // how many of those are elements' own (LayoutState's `boxes`), as last kept
    std::string text;              // Text
    std::string alt;               // Replaced with no image
    std::pair<float, float> laid_out_for{-1, -1};   // absolutely positioned: the containing block it was sized for
    float margin_top_outer = 0, margin_bottom_outer = 0;   // after collapsing with children
    bool collapses_through = false;
    bool collapsed_border = false; // a table with border-collapse: edges are shared
    float measured_width = -1, measured_height = 0;   // a grid item's natural height at that width
    float laid_width = -1, laid_height = -2;          // what it was last laid out at; -1 height is auto
    bool anonymous_table_part = false;
    bool quirky_no_top_margin = false, quirky_no_bottom_margin = false;
    float static_y = 0;            // where an absolutely positioned box would have gone
    // A grid item that's a column subgrid: the tracks it spans in its grid (sizes and line
    // names, its own frame taken off the ends) and that grid's column gap, once known.
    std::shared_ptr<const GridTrackList> subgrid_columns;
    float subgrid_gap = 0;
    float static_x = 0;            // across, for one that was inline-level (else 0)
    float pref_width = -1;         // max-content width, once computed
    float intrinsic_hint = -1;     // the cb_height_hint those were worked out with (a picture of a percentage height)
    float min_content = -1;        // min-content width, once computed
    int list_number = 0;
    const Box* deco_parent = nullptr;   // an inline: the next out
    float inline_extent = 0;       // how far its widest line reaches, closing padding included
    float own_height = -1;          // the definite height layoutContents was given, if any
    // An inline made a block for the block inside it, or an anonymous block: in CSS
    // neither is anyone's containing block, so percentage heights inside it are of its own
    // containing block's (a <picture> around an <img> at height: 100%: airbnb.com's cards).
    bool percent_transparent = false;
    float cb_height_hint = -1;     // its containing block's definite content height, if known: for a
                                   // picture's percentage height (an SVG at height: 100% of a 26px box)
    float last_baseline = -1;      // of the last line box, from the content box's top
    float percent_min_h = 0, percent_max_h = -1;

    // What its contents were laid out for last, if nothing's been done to them since, and
    // what came of it besides its height (which the callers leave alone).
    struct Laid {
        bool valid = false;
        float width = 0, own_height = -1, hint = -1, min_h = 0, max_h = -1;
        float margin[4] = {}, padding[4] = {}, border[4] = {};
        bool bfc = false;
        float out_width = 0, out_height = 0, out_top = 0, out_bottom = 0;
        float out_margin[4] = {}, out_padding[4] = {}, out_border[4] = {};
        bool out_through = false;
    } laid;
    // Its style is its element's own (1), its ::before's (2) or ::after's (3), or another
    // (0: an anonymous box's, made from its parent's): to be painted again with what it is now.
    uint8_t style_kind = 0;
    const Node* style_of = nullptr;   // the element whose (or whose pseudo-element's) it is
    // Where its own decoration (background, borders, shadows, outline) was last painted, and
    // at what opacity; `decorated` if that can be painted again alone (see repaintPage).
    mutable float deco_x = 0, deco_y = 0, deco_opacity = 1;
    mutable bool decorated = false;
    // Where its transform was last begun (at tf_x, tf_y, inside tf_outer if tf_inside, moving
    // with pin tf_pin), and the opacity its contents were painted under: a box with nothing
    // in it that only turns, grows or fades is painted again alone (see repaintPage).
    mutable float tf_x = 0, tf_y = 0, contents_opacity_in = 1;
    mutable Matrix tf_outer;
    mutable bool tf_inside = false;
    mutable int tf_pin = -1;
    // What paint() was last given to paint it with, when it had no transform to begin
    // (`slid`; inside tf_outer if tf_inside, with pin tf_pin): one that only slides
    // (translate) or fades is painted again alone with it, with what's in it, where the
    // page has just those ops (see patchMoved).
    mutable float slid_px = 0, slid_py = 0, slid_opacity = 1, slid_parent_w = -1;
    mutable float slid_cb[4] = {0, 0, 0, 0};   // (its containing block: x, y, w, h)
    mutable bool slid = false;
    mutable bool slid_drew = true;   // (false: it and all in it drew nothing: visibility: hidden)
    // And the clips it was inside, if it's a stacking context (what moves is): what's
    // positioned in it opens them again, painted after the rest.
    mutable std::shared_ptr<const ClipsAround> slid_clips;
    Box* up = nullptr;   // the box it's in, as last kept (LayoutState)
    mutable std::unique_ptr<PaintedBox> painted;

    struct Fragment {
        float x = 0, y = 0, w = 0, h = 0;
        float box_top = 0, box_h = 0;    // the text's own box, for backgrounds and lines
        std::string text;
        const ComputedStyle* style = nullptr;
        Box* atomic = nullptr;
        Color background{0, 0, 0, 0};
        // The link it's in: the element, its href read when painted. (A run is kept from one
        // layout to the next, and an attribute's text isn't: any set on it may move them.)
        const Node* link = nullptr;
        const Box* deco = nullptr;      // the innermost inline it's in
        const Node* source = nullptr;   // the text node it's of (text only)
        float baseline = 0;             // its line's
        uint32_t line = 0;              // which line of the block
        const Node* space = nullptr;    // a space by itself, no word beside it: whose it is
        LineJoin join = LineJoin::None;   // the first of a line: how that goes on from the one before
    };
    std::vector<Fragment> fragments;

    // (Text and line breaks share their element's style: its float or position isn't theirs.)
    [[nodiscard]] bool outOfFlow() const noexcept {
        return style && kind != BoxKind::Text && kind != BoxKind::LineBreak && !picture_inside &&
               (style->position == Position::Absolute || style->position == Position::Fixed);
    }
    [[nodiscard]] bool floating() const noexcept {
        return style && kind != BoxKind::Text && kind != BoxKind::LineBreak && !picture_inside && style->float_side != Float::None;
    }
    [[nodiscard]] bool blockLevel() const noexcept { return kind == BoxKind::Block; }
    [[nodiscard]] bool inFlowBlock() const noexcept { return blockLevel() && !outOfFlow() && !floating(); }
    [[nodiscard]] Display display() const noexcept {
        if (!style) return Display::Block;
        // A replaced element's box holding its picture: display flex, grid or table
        // only places it (inven.co.kr's display:flex icons were empty flex containers).
        if (replaced_outer) {
            switch (style->display) {
                case Display::Flex: case Display::Grid: case Display::Table: return Display::Block;
                case Display::InlineFlex: case Display::InlineGrid: case Display::InlineTable: return Display::InlineBlock;
                default: break;
            }
        }
        return style->display;
    }
    bool replaced_outer = false;
    // An inline holding blocks, laid out as a block: its padding, border and margins take no
    // room. An inline's above and below never do, and its sides are its line pieces', not the
    // blocks' inside it, which Chromium doesn't move in (netbsd.org's menu: `display: initial`
    // lists of block items with padding-bottom: 4.5em, a big gap after each section).
    bool inline_as_block = false;   // a replaced element's box (its picture the one kid inside)
    [[nodiscard]] bool isTable() const noexcept { return display() == Display::Table || display() == Display::InlineTable; }
    [[nodiscard]] bool isFlex() const noexcept { return display() == Display::Flex || display() == Display::InlineFlex; }
    [[nodiscard]] bool isGrid() const noexcept { return display() == Display::Grid || display() == Display::InlineGrid; }
    [[nodiscard]] float frameWidth() const noexcept { return padding[Left] + padding[Right] + border[Left] + border[Right]; }
    [[nodiscard]] float frameHeight() const noexcept { return padding[Top] + padding[Bottom] + border[Top] + border[Bottom]; }
    [[nodiscard]] float outerWidth() const noexcept { return width + frameWidth(); }
    [[nodiscard]] float outerHeight() const noexcept { return height + frameHeight(); }
};

// A block formatting context's floats, in its own coordinates.
struct FloatArea {
    float x = 0, y = 0, w = 0, h = 0;   // margin box
    bool left = true;
};

struct Bfc {
    std::vector<FloatArea> floats;

    // The free span across [y, y + h), inside [left, right].
    void freeSpan(float y, float h, float& left, float& right) const {
        for (const FloatArea& f : floats) {
            if (f.y + f.h <= y || f.y >= y + std::max(h, 0.01f)) continue;
            if (f.left) left = std::max(left, f.x + f.w);
            else right = std::min(right, f.x);
        }
    }
    // The next place below `y` where a float ends, or y if none does.
    [[nodiscard]] float nextBottom(float y) const {
        float best = -1;
        for (const FloatArea& f : floats) {
            const float bottom = f.y + f.h;
            if (bottom > y && (best < 0 || bottom < best)) best = bottom;
        }
        return best < 0 ? y : best;
    }
    [[nodiscard]] float clearance(Clear side) const {
        float y = -kMaxCoord;
        for (const FloatArea& f : floats)
            if (side == Clear::Both || (side == Clear::Left) == f.left) y = std::max(y, f.y + f.h);
        return y;
    }
    [[nodiscard]] float bottom() const {
        float y = 0;
        for (const FloatArea& f : floats) y = std::max(y, f.y + f.h);
        return y;
    }
};

// Where a box's containing block's content box is, within its formatting context.
struct Flow {
    Bfc* bfc = nullptr;
    float ox = 0, oy = 0;
    float percent_of = -1;   // what the next box's percentage width is of, when it's beside floats in less
};

float collapse(float a, float b) {
    if (a >= 0 && b >= 0) return std::max(a, b);
    if (a < 0 && b < 0) return std::min(a, b);
    return a + b;
}

float clampCoord(float v) { return std::clamp(v, -kMaxCoord, kMaxCoord); }

bool isCollapsible(WhiteSpace w) { return w == WhiteSpace::Normal || w == WhiteSpace::NoWrap; }
bool canWrap(WhiteSpace w) { return w == WhiteSpace::Normal || w == WhiteSpace::PreWrap || w == WhiteSpace::PreLine; }
bool keepsNewlines(WhiteSpace w) { return w == WhiteSpace::Pre || w == WhiteSpace::PreWrap || w == WhiteSpace::PreLine; }
bool isSpaceChar(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

}  // namespace

std::vector<std::string_view> spacedLetters(std::string_view t) {
    std::vector<std::string_view> out;
    for (size_t i = 0; i < t.size();) {
        const auto b = static_cast<unsigned char>(t[i]);
        const size_t len = std::min(t.size() - i, size_t{b < 0x80 ? 1u : (b >> 5) == 6 ? 2u : (b >> 4) == 14 ? 3u : (b >> 3) == 30 ? 4u : 1u});
        uint32_t cp = len == 1 ? b : b & (0xFFu >> (len + 1));
        for (size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(t[i + k]) & 0x3F);
        if ((cp >= 0x0590 && cp < 0x0E00) || (cp >= 0x1780 && cp < 0x1800)) return {};
        const bool mark = (cp >= 0x0300 && cp < 0x0370) || cp == 0x200D || (cp >= 0xFE00 && cp < 0xFE10) || (cp >= 0x1F3FB && cp <= 0x1F3FF);
        if (mark && !out.empty()) out.back() = t.substr(static_cast<size_t>(out.back().data() - t.data()), out.back().size() + len);
        else out.push_back(t.substr(i, len));
        i += len;
    }
    return out;
}

namespace {

FontSpec fontOf(const ComputedStyle& s) {
    FontSpec f;
    f.size = s.font_size;
    f.weight = s.font_weight;
    f.italic = s.italic;
    f.family = s.font_family;
    f.letter_spacing = s.letter_spacing;
    return f;
}

uint32_t decodeAt(std::string_view s, size_t i, size_t& len);

// A character in the other case, whatever the user's language is.
uint32_t inCase(uint32_t cp, bool upper) {
    if (cp < 0x80) return upper ? (cp >= 'a' && cp <= 'z' ? cp - 32 : cp) : (cp >= 'A' && cp <= 'Z' ? cp + 32 : cp);
    static const locale_t kAll = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
    if (!kAll) return cp;
    return static_cast<uint32_t>(upper ? towupper_l(static_cast<wint_t>(cp), kAll) : towlower_l(static_cast<wint_t>(cp), kAll));
}

// text-transform. What it makes is as many bytes as it was, so that a place in the text is
// the same place in the page's own (what's selected and found): a letter that isn't stays.
std::string transformed(std::string_view in, TextTransform t, bool& at_word_start) {
    std::string out(in);
    if (t != TextTransform::Uppercase && t != TextTransform::Lowercase && t != TextTransform::Capitalize) return out;
    const auto put = [&](size_t i, size_t len, uint32_t cp) {
        const size_t takes = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (takes != len || i + len > out.size()) return;
        if (len == 1) { out[i] = static_cast<char>(cp); return; }
        static constexpr uint32_t kLead[] = {0, 0, 0xC0, 0xE0, 0xF0};
        for (size_t k = len; k-- > 1; cp >>= 6) out[i + k] = static_cast<char>(0x80 | (cp & 0x3F));
        out[i] = static_cast<char>(kLead[len] | cp);
    };
    for (size_t i = 0, len = 1; i < in.size(); i += len) {
        const uint32_t cp = decodeAt(in, i, len);
        if (t == TextTransform::Capitalize) {
            // The first letter of each word, after any quote or bracket before it. Neither an
            // apostrophe nor a full stop inside a word starts another (don't, e.g.).
            const bool letter = cp >= 0x80 ? !(cp >= 0x2000 && cp <= 0x206F) && !(cp >= 0x3000 && cp <= 0x303F) && cp != 0xA0 && cp != 0xAB && cp != 0xBB && cp != 0xBF && cp != 0xA1
                                           : (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9');
            if (letter) {
                if (at_word_start) put(i, len, inCase(cp, true));
                at_word_start = false;
            } else if (cp != '\'' && cp != 0x2019 && cp != '.' && cp != '_') at_word_start = true;
            continue;
        }
        const uint32_t to = inCase(cp, t == TextTransform::Uppercase);
        if (to != cp) put(i, len, to);
        else if (cp == 0xDF && t == TextTransform::Uppercase && i + 2 <= out.size()) out[i] = out[i + 1] = 'S';   // (ß: two letters, and two bytes)
    }
    return out;
}

// A break is allowed around ideographic text, which has no spaces to break at.
bool breaksAroundCodePoint(uint32_t cp) {
    return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xFF00 && cp <= 0xFFEF) || (cp >= 0x20000 && cp <= 0x2FFFF);
}

uint32_t decodeAt(std::string_view s, size_t i, size_t& len) {
    const auto c = static_cast<unsigned char>(s[i]);
    const auto cont = [&](size_t k) { return i + k < s.size() ? static_cast<uint32_t>(static_cast<unsigned char>(s[i + k]) & 0x3F) : 0u; };
    if (c < 0x80) { len = 1; return c; }
    if (c < 0xE0) { len = 2; return ((c & 0x1Fu) << 6) | cont(1); }
    if (c < 0xF0) { len = 3; return ((c & 0x0Fu) << 12) | (cont(1) << 6) | cont(2); }
    len = 4;
    return ((c & 0x07u) << 18) | (cont(1) << 12) | (cont(2) << 6) | cont(3);
}

std::string romanNumeral(int n) {
    static constexpr std::pair<int, const char*> table[] = {{1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"},
                                                            {50, "l"}, {40, "xl"}, {10, "x"}, {9, "ix"}, {5, "v"}, {4, "iv"}, {1, "i"}};
    if (n <= 0 || n >= 4000) return std::to_string(n);
    std::string out;
    for (const auto& [value, text] : table)
        while (n >= value) {
            out += text;
            n -= value;
        }
    return out;
}

bool isSymbol(ListStyle style) { return style == ListStyle::Disc || style == ListStyle::Circle || style == ListStyle::Square; }
bool isDisclosure(ListStyle style) { return style == ListStyle::DisclosureClosed || style == ListStyle::DisclosureOpen; }

std::string markerText(ListStyle style, int number) {
    switch (style) {
        case ListStyle::None: return {};
        case ListStyle::DisclosureClosed: return "\xE2\x96\xB8";   // ▸
        case ListStyle::DisclosureOpen: return "\xE2\x96\xBE";     // ▾
        case ListStyle::Disc: return "\xE2\x80\xA2";     // •
        case ListStyle::Circle: return "\xE2\x97\xA6";   // ◦
        case ListStyle::Square: return "\xE2\x96\xAA";   // ▪
        case ListStyle::Decimal: return std::to_string(number) + ".";
        case ListStyle::LowerAlpha:
        case ListStyle::UpperAlpha: {
            if (number <= 0) return std::to_string(number) + ".";
            std::string out;
            for (int n = number; n > 0; n = (n - 1) / 26)
                out.insert(out.begin(), static_cast<char>((style == ListStyle::LowerAlpha ? 'a' : 'A') + (n - 1) % 26));
            return out + ".";
        }
        case ListStyle::LowerRoman: return romanNumeral(number) + ".";
        case ListStyle::UpperRoman: {
            std::string r = romanNumeral(number);
            std::transform(r.begin(), r.end(), r.begin(), [](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
            return r + ".";
        }
    }
    return {};
}

// A counter's value as counter() writes it in a list-style-type: like a marker, without its dot.
std::string counterText(const std::string& style, int n) {
    if (style == "none") return {};
    if (style == "decimal-leading-zero") return (n < 0 ? "-" : "") + std::string(std::abs(n) < 10 ? "0" : "") + std::to_string(std::abs(n));
    ListStyle ls = ListStyle::Decimal;
    if (style == "disc") ls = ListStyle::Disc;
    else if (style == "circle") ls = ListStyle::Circle;
    else if (style == "square") ls = ListStyle::Square;
    else if (style == "lower-alpha" || style == "lower-latin") ls = ListStyle::LowerAlpha;
    else if (style == "upper-alpha" || style == "upper-latin") ls = ListStyle::UpperAlpha;
    else if (style == "lower-roman") ls = ListStyle::LowerRoman;
    else if (style == "upper-roman") ls = ListStyle::UpperRoman;
    std::string out = markerText(ls, n);
    if (!out.empty() && out.back() == '.') out.pop_back();
    return out;
}

// What one whole painting of a page put where, for the next ones to take from it.
struct PaintLog {
    // One of the positioned boxes painted in its turn (or a kept box's, together).
    struct Pop {
        uint32_t list = 0;
        int z = 0;
        uint32_t tree = 0;
        bool own = false;          // it can't be taken again (something in it is still to come)
        PaintedRun at;             // (its ops: from after what `joined`)
        uint32_t joined = 0;       // how many of the clips before it, closed, it had left open
        uint32_t trimmed = 0;      // how many of its own at its end the next one did
        uint32_t clips = 0, clips_n = 0, closed = 0, closed_n = 0;   // it was in, and closed last: in `rects`
    };
    // A run of the last page's put in this one.
    struct Taken {
        uint32_t from = 0, to = 0, n = 0;
    };
    // Where things were put in between afterwards (placeBelowContent), and how many up to there.
    using Put = std::vector<std::pair<uint32_t, uint32_t>>;
    uint32_t gen = 0;
    std::vector<Pop> pops;         // by list, z and tree once done
    std::vector<PaintRect> rects;
    std::vector<Taken> ops, boxes, links;   // by `from` once done
    Put ops_put, boxes_put;
    uint32_t ops_before = 0;       // the canvas's own, put before all of it
};

class Layouter {
public:
    Layouter(const StyledDocument& styles, TextMeasurer& text, ImageSizes* images, float vw, float vh, const FormState* forms,
             LayoutState* state = nullptr)
        : styles_(styles), text_(text), images_(images), forms_(forms), vw_(vw), vh_(vh), state_(state) {}

    PageLayout run(const Document& doc, PageLayout* previous = nullptr) {
        previous_ = previous;
        PageLayout page;
        page.width = vw_;
        // A news page has thousands, and a page laid out again has about as many as last
        // time: growing there (moving every op each time) took a tenth of painting.
        thread_local size_t last_ops = 4096;
        page.ops.reserve(last_ops + last_ops / 4);
        page.title = titleOf(doc);
        const Node* root_el = doc.documentElement();
        const ComputedStyle* root_style = root_el ? styles_.styleOf(root_el) : nullptr;
        if (!root_el || !root_style || root_style->display == Display::None) {
            page.height = vh_;
            return page;
        }
        quirks_ = doc.quirks;
        line_quirk_ = doc.quirks || doc.limited_quirks;
        // XWEB_DEBUG_LAYOUT=1: how long each part of a layout took.
        static const bool dbg = std::getenv("XWEB_DEBUG_LAYOUT") != nullptr;
        using Clock = std::chrono::steady_clock;
        const auto t0 = Clock::now();
        startKeeping(root_el);
        auto root = build(root_el, *root_style, 0);
        if (!root) {
            page.height = vh_;
            return page;
        }
        if (root->kind != BoxKind::Block) root->kind = BoxKind::Block;
        root_ = root.get();
        const auto t1 = Clock::now();
        Bfc none;
        layoutBlock(*root, vw_, vh_, Flow{&none, 0, 0}, 0);
        const auto t2 = Clock::now();
        paintAll(doc, page, std::move(root), *root_style);
        last_ops = std::max<size_t>(1024, page.ops.size());
        if (dbg) {
            const auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            if (state_) std::fprintf(stderr, "[layout] boxes %zu made %zu kept; contents %zu laid out %zu not\n", state_->made, state_->kept, state_->laid, state_->skipped);
            std::fprintf(stderr, "[layout] tree %.1f ms, sizes %.1f ms, painting %.1f ms; %zu ops, %zu boxes\n", ms(t0, t1), ms(t1, t2), ms(t2, Clock::now()), page.ops.size(), page.boxes.size());
        }
        return page;
    }

    // The last layout's boxes painted again with the styles now, if they're those it was laid
    // out by in all but how they're painted (the caller knows: see repaintPage).
    std::optional<PageLayout> repaint(const Document& doc, PageLayout* previous = nullptr, const std::vector<StyleChange>* changed = nullptr);
    bool repaintChanged(PageLayout& page, const std::vector<StyleChange>& changed);
    bool patchDecorations(PageLayout& page, const std::vector<const Box*>& boxes);
    bool patchMoved(PageLayout& page, const std::vector<const Box*>& boxes);
    void stampPainted(PageLayout& page);

    // What's drawn isn't worked out, only where things are (PageLayout::places_only).
    Layouter& placesOnly(bool on) {
        places_only_ = on;
        return *this;
    }

    static std::string titleOf(const Document& doc) {
        if (const Node* head = doc.head())
            for (const Node* c : head->children)
                if (c->isHtml("title")) return c->textContent();
        return {};
    }

    // The boxes laid out, painted; then kept for the next layout.
    void paintAll(const Document& doc, PageLayout& page, std::unique_ptr<Box> root, const ComputedStyle& root_style_ref) {
        const ComputedStyle* root_style = &root_style_ref;

        // The canvas takes the root's background, or else the body's.
        page.canvas = {255, 255, 255, 255};
        const Node* body = doc.body();
        const ComputedStyle* body_style = body ? styles_.styleOf(body) : nullptr;
        const Box* skip_bg = nullptr;
        const auto hasBackground = [](const ComputedStyle& st) { return st.background.visible() || (st.background_layers && !st.masked); };
        if (hasBackground(*root_style)) {
            page.canvas = root_style->background;
            skip_bg = root.get();
        } else if (body_style && hasBackground(*body_style)) {
            page.canvas = body_style->background;
            for (const auto& k : root->kids)
                if (k->node == body) skip_bg = k.get();
        }
        page.canvas_given = page.canvas.visible();
        if (!page.canvas.visible()) page.canvas = {255, 255, 255, 255};
        else if (page.canvas.a != 255) {
            // Over the white a browser starts from.
            const float a = page.canvas.a / 255.0f;
            const auto over = [a](uint8_t c) { return static_cast<uint8_t>(std::lround(c * a + 255 * (1 - a))); };
            page.canvas = {over(page.canvas.r), over(page.canvas.g), over(page.canvas.b), 255};
        }
        skip_background_ = skip_bg;
        out_ = &page;
        Rect viewport{0, 0, vw_, vh_};
        root->x = root->margin[Left];
        const float root_y = root->margin_top_outer;
        record(*root, root->x, root_y);
        // (Painted again: the same boxes, numbered already.)
        if (!repainting_) numberBoxes(*root, 0);
        startLog();
        paintContents(*root, root->x, root_y, viewport, 1.0f);
        flushPositioned();
        if (log_) notePut();
        placeBelowContent();
        measureScrolled(page);
        page.places_only = places_only_;
        if (!places_only_) roundClippedCorners(page.ops);
        stampPainted(page);
        page.height = std::max({vh_, max_bottom_, root_y + root->outerHeight() + root->margin_bottom_outer});
        // The canvas's images, under everything: placed for their element, drawn everywhere.
        if (!places_only_ && skip_bg && skip_bg->style->background_layers) {
            std::vector<PaintOp> painted = std::move(page.ops);
            page.ops.clear();
            float bx = root->x, by = root_y;
            if (skip_bg != root.get()) {
                bx += root->border[Left] + root->padding[Left] + skip_bg->x;
                by += root->border[Top] + root->padding[Top] + skip_bg->y;
            }
            paintLayers(*skip_bg, bx, by, *skip_bg->style->background_layers, 1.0f, nullptr, Rect{0, 0, std::max(vw_, page.width), page.height}, true);
            if (log_) log_->ops_before = static_cast<uint32_t>(page.ops.size());
            page.ops.insert(page.ops.end(), std::make_move_iterator(painted.begin()), std::make_move_iterator(painted.end()));
        }
        endLog(page);
        keepFor(std::move(root));
    }

private:
    // Each box's tree_index, from `next` on; the next one after. (Those kept with all in
    // them, and as many boxes before them as there were, have theirs.)
    static uint32_t numberBoxes(Box& b, uint32_t next) {
        if (b.kept_whole && b.boxes_in && b.tree_index == next) return next + b.boxes_in;
        b.tree_index = next;
        uint32_t after = next + 1;
        for (const auto& k : b.kids) after = numberBoxes(*k, after);
        b.boxes_in = after - next;
        return after;
    }

    bool places_only_ = false;
    using Rect = PaintRect;

    // ── Keeping what's unchanged from the last layout ──

    std::deque<ComputedStyle>& anonStyles();
    std::deque<Node>& syntheticNodes();
    bool percent_as_auto_ = false;   // measuring a min-content: an inline-block's percentage width is auto
    bool measuring_least_ = false;   // working out a box's min-content width
    int measuring_cells_ = 0;   // a table's cells' min-content being measured (pictures keep their % max-width out)
    void startKeeping(const Node* root_el);
    void checkPrints(const Node* root_el, NodeMap<uint64_t>& prints);
    void keepFor(std::unique_ptr<Box> root);
    uint32_t noteBoxes(std::unique_ptr<Box>* b, const Node* in, bool all);
    // Each element's print, in `prints`. With `changes`, `prints` holds the last layout's: only
    // those that may differ are made again.
    uint64_t printOf(const Node* el, NodeMap<uint64_t>& prints, const LayoutChanges* changes = nullptr);
    bool overflowIsViewports(const Node* n) const;
    std::unique_ptr<Box> kept(const Node* el, const ComputedStyle& parent);
    uint64_t printFor(const Node* el, const ComputedStyle& parent) {
        const NodeMap<uint64_t>& prints = prints_of_ ? *prints_of_ : no_prints_;
        const auto it = prints.find(el);
        return it == prints.end() ? 0 : (it->second ^ reinterpret_cast<uintptr_t>(&parent)) * 0x9E3779B97F4A7C15ull | 1;
    }

    float lineHeightOf(const ComputedStyle& s) {
        if (s.line_height_factor > 0 || s.line_height > 0) return s.usedLineHeight();
        const FontSpec font = fontOf(s);
        return text_.ascent(font) + text_.descent(font) + text_.lineGap(font);
    }

    // ── The box tree ──────────────────────────────────────────────────────────

    const ComputedStyle* anonymousStyle(const ComputedStyle& parent, Display display = Display::Block) {
        auto& anon = anonStyles();
        anon.emplace_back();
        ComputedStyle& s = anon.back();
        s.anonymous = true;
        s.color = parent.color;
        s.has_text_fill = parent.has_text_fill;
        s.text_fill = parent.text_fill;
        s.font_size = parent.font_size;
        s.font_weight = parent.font_weight;
        s.italic = parent.italic;
        s.font_family = parent.font_family;
        s.line_height = parent.line_height;
        s.line_height_factor = parent.line_height_factor;
        s.text_align = parent.text_align;
        s.justify = parent.justify;
        s.text_indent = parent.text_indent;   // (inherited: kbs.co.kr's text-indent: -1000em labels beside their dots)
        // (The rest of what's inherited that lines are made with, or hit-testing asks.)
        s.text_align_logical = parent.text_align_logical;
        s.rtl = parent.rtl;
        s.block_align = parent.block_align;
        s.parent_block_align = parent.block_align;
        s.balance = parent.balance;
        s.word_break = parent.word_break;
        s.overflow_wrap = parent.overflow_wrap;
        s.break_word = parent.break_word;
        s.letter_spacing = parent.letter_spacing;
        s.word_spacing = parent.word_spacing;
        s.tab_size = parent.tab_size;
        s.tab_px = parent.tab_px;
        s.caption_bottom = parent.caption_bottom;
        s.underline_offset = parent.underline_offset;
        s.font_keyword = parent.font_keyword;
        s.pointer_events_none = parent.pointer_events_none;
        s.cursor = parent.cursor;
        s.text_transform = parent.text_transform;
        s.white_space = parent.white_space;
        s.list_style = parent.list_style;
        s.list_inside = parent.list_inside;
        s.list_image = parent.list_image;
        s.unselectable = parent.unselectable;
        s.last_line = parent.last_line;
        s.hyphens_none = parent.hyphens_none;
        s.pixelated = parent.pixelated;
        s.quotes = parent.quotes;
        s.quoted = parent.quoted;
        s.hides_empty_cells = parent.hides_empty_cells;
        s.accent_set = parent.accent_set;
        s.accent = parent.accent;
        s.hidden = parent.hidden;
        s.underline = parent.underline;
        s.line_through = parent.line_through;
        s.line_color_set = parent.line_color_set;
        s.line_color = parent.line_color;
        s.line_thickness = parent.line_thickness;
        s.border_spacing = parent.border_spacing;
        s.border_collapse = parent.border_collapse;
        s.display = display;
        return &s;
    }

    static bool isReplaced(const Node* n) {
        if (n->ns == Namespace::Svg && n->name == "svg") return true;
        if (n->ns != Namespace::Html) return false;
        const std::string& t = n->name;
        return t == "img" || t == "video" || t == "canvas" || t == "iframe" || t == "embed" || t == "object" ||
               t == "input" || t == "textarea" || t == "select" || t == "progress" || t == "meter";
    }

    // An <input type=file>'s button: its words, 6px and a border at each side.
    float fileButtonWidth(const FontSpec& font) { return std::ceil(text_.width(fileWords().choose, font)) + 14; }

    std::string controlText(const Node* n) {
        if (n->isHtml("input")) {
            if (const std::string* v = n->attr("value"); v && !v->empty()) return *v;
            const ControlKind k = controlKind(n);
            if (k == ControlKind::Submit) return "Submit";
            if (k == ControlKind::Reset) return "Reset";
            if (const std::string* v = n->attr("placeholder")) return *v;
            return {};
        }
        if (n->isHtml("textarea")) return n->textContent();
        if (n->isHtml("select")) {
            // What's showing: the selected option, or else the first.
            const Node* first = nullptr;
            std::vector<const Node*> todo(n->children.rbegin(), n->children.rend());
            while (!todo.empty()) {
                const Node* c = todo.back();
                todo.pop_back();
                if (c->isHtml("option")) {
                    if (!first) first = c;
                    if (c->attr("selected")) return c->textContent();
                }
                todo.insert(todo.end(), c->children.rbegin(), c->children.rend());
            }
            return first ? first->textContent() : std::string{};
        }
        return {};
    }

    static BoxKind kindFor(Display d) {
        switch (d) {
            case Display::Inline: return BoxKind::Inline;
            case Display::InlineBlock:
            case Display::InlineTable:
            case Display::InlineFlex:
            case Display::InlineGrid: return BoxKind::InlineBlock;
            default: return BoxKind::Block;
        }
    }

    // CSS counters, as boxes are made in document order: each name's instances, innermost
    // last; and the names pushed, so an element's children's go when it's done (their scope
    // is them, their later siblings and what's in those).
    // (A reset over a counter already counting nests one in it for the element and what's in
    // it only, as Chrome has it; one that starts a counter reaches the later siblings too:
    // `h1 { counter-reset: h2 }` with h2s beside it.)
    struct CounterScope {
        std::string name;
        const Node* owner = nullptr;
        bool nested = false;
    };
    std::unordered_map<std::string, std::vector<int>> counters_;
    std::vector<CounterScope> counter_scopes_;
    void applyCounters(const ComputedStyle& s, const Node* owner = nullptr) {
        if (s.counter_reset)
            for (const auto& [name, value] : *s.counter_reset) {
                auto& stack = counters_[name];
                counter_scopes_.push_back({name, owner, !stack.empty()});
                stack.push_back(value);
            }
        const auto instance = [&](const std::string& name) -> int& {
            auto& stack = counters_[name];
            if (stack.empty()) {
                stack.push_back(0);
                counter_scopes_.push_back({name, owner, false});
            }
            return stack.back();
        };
        if (s.counter_set)
            for (const auto& [name, value] : *s.counter_set) instance(name) = value;
        if (s.counter_increment)
            for (const auto& [name, value] : *s.counter_increment) instance(name) += value;
    }
    void endCounterScopes(size_t mark, const Node* owner = nullptr) {
        // Those its children made; then its own nested ones.
        while (counter_scopes_.size() > mark || (owner && !counter_scopes_.empty() && counter_scopes_.back().owner == owner && counter_scopes_.back().nested)) {
            auto it = counters_.find(counter_scopes_.back().name);
            if (it != counters_.end() && !it->second.empty()) it->second.pop_back();
            counter_scopes_.pop_back();
        }
    }
    std::string contentText(const ComputedStyle& style) {
        std::string out;
        for (const ContentPart& part : *style.content_parts) {
            if (part.kind == ContentPart::Text) {
                out += part.text;
                continue;
            }
            const auto it = counters_.find(part.name);
            const std::vector<int> none{0};
            const std::vector<int>& stack = it != counters_.end() && !it->second.empty() ? it->second : none;
            if (part.kind == ContentPart::Counter) {
                out += counterText(part.style, stack.back());
            } else {
                for (size_t i = 0; i < stack.size(); ++i) {
                    if (i) out += part.text;
                    out += counterText(part.style, stack[i]);
                }
            }
        }
        return out;
    }

    // An <img> of our own.
    std::unique_ptr<Box> pictureBox(const std::string& src, const ComputedStyle* style) {
        Node& img = syntheticNodes().emplace_back();
        img.type = NodeType::Element;
        img.ns = Namespace::Html;
        img.name = "img";
        img.attrs.push_back({"src", src});
        auto pic = std::make_unique<Box>();
        pic->kind = BoxKind::Replaced;
        pic->node = &img;
        pic->style = style;
        pic->synthetic = true;
        return pic;
    }
    // list-style-image: how big it is, if this has one and it's here (its symbol's shown till then).
    std::optional<std::pair<float, float>> listPicture(const ComputedStyle& style) {
        if (style.display != Display::ListItem || !style.list_image || !images_ || syntheticNodes().size() >= 10000) return std::nullopt;
        const auto size = images_->imageSize(*style.list_image);
        return size && size->first > 0 && size->second > 0 ? size : std::nullopt;
    }

    std::unique_ptr<Box> pseudoBox(const ComputedStyle& style) {
        if (style.counter_reset || style.counter_set || style.counter_increment) applyCounters(style);
        auto box = std::make_unique<Box>();
        box->style = &style;
        box->kind = kindFor(style.display);
        // content: url(icon.svg): a picture, as an <img> of its own would be.
        if (!style.content_image.empty() && syntheticNodes().size() < 10000)
            box->kids.push_back(pictureBox(style.content_image, anonymousStyle(style, Display::Inline)));
        std::string text = style.content_parts ? contentText(style) : style.content;
        if (!text.empty()) {
            auto t = std::make_unique<Box>();
            t->kind = BoxKind::Text;
            t->style = &style;
            t->text = std::move(text);
            box->kids.push_back(std::move(t));
        }
        finishBox(*box);
        return box;
    }

    int item_number_ = 0;   // the number of the list item build() is about to make
    // A list symbol's place in its font, as Blink has it (a third of the ascent across):
    // from its left to the edge its margin begins at, and how wide it is.
    [[nodiscard]] std::pair<int, float> symbolSize(const ComputedStyle& s) const {
        const int offset = static_cast<int>(std::lround(text_.ascent(fontOf(s)))) * 2 / 3;
        return {offset, static_cast<float>((offset + 1) / 2)};
    }
    // An element's content as boxes in `box`, which is its own unless it has none.
    void addChildren(const Node* el, const ComputedStyle& style, Box& box, int depth, int& counter) {
        const size_t counter_mark = counter_scopes_.size();
        // A disclosure marker sits inside, on the line, as text would, before ::before.
        // As Chromium draws it: a triangle two thirds of the font size on a side, on the
        // baseline, in a space 1.0594em wide whatever the font (its ▸ was a small glyph
        // of whichever font had it, and the text right up against it). DejaVu's ▶ and ▼
        // are that triangle; letter-spacing makes up the rest.
        const ComputedStyle* own_marker = style.display == Display::ListItem ? styles_.markerOf(el) : nullptr;
        if (own_marker && own_marker->has_content && isDisclosure(style.list_style)) {
            if (!own_marker->content.empty()) {
                auto t = std::make_unique<Box>();
                t->kind = BoxKind::Text;
                t->style = own_marker;
                t->text = own_marker->content;
                box.kids.push_back(std::move(t));
            }
        } else if (style.display == Display::ListItem && isDisclosure(style.list_style)) {
            auto t = std::make_unique<Box>();
            t->kind = BoxKind::Text;
            auto* marker = const_cast<ComputedStyle*>(anonymousStyle(style, Display::Inline));
            marker->font_family = "DejaVu Sans";
            marker->letter_spacing = 0;
            marker->line_height = 0.01f;   // its font is ours, not the page's: the line is as tall without it
            marker->line_height_factor = 0;
            t->text = style.list_style == ListStyle::DisclosureOpen ? "\xE2\x96\xBC" : "\xE2\x96\xB6";   // ▼ ▶
            marker->letter_spacing = std::max(0.0f, style.font_size * 1.0594f - text_.width(t->text, fontOf(*marker)));
            t->style = marker;
            box.kids.push_back(std::move(t));
        } else if (style.list_inside && !(own_marker && own_marker->has_content) && listPicture(style)) {
            auto* space = const_cast<ComputedStyle*>(anonymousStyle(style, Display::Inline));
            space->margin[Right].px = 7;
            box.kids.push_back(pictureBox(*style.list_image, space));
        } else if (style.display == Display::ListItem && style.list_inside && ((own_marker && own_marker->has_content) || style.list_style != ListStyle::None)) {
            // list-style-position: inside: on its first line, before the text. A symbol is a
            // space here as wide as it is with its margins, and drawn there by paintMarker.
            auto t = std::make_unique<Box>();
            t->kind = BoxKind::Text;
            t->style = own_marker;
            if (own_marker && own_marker->has_content) t->text = own_marker->content;
            else if (isSymbol(style.list_style)) {
                auto* space = const_cast<ComputedStyle*>(anonymousStyle(style, Display::Inline));
                t->text = "\xC2\xA0";
                space->letter_spacing = 0;
                space->letter_spacing = symbolSize(own_marker ? *own_marker : style).second + 7 - text_.width(t->text, fontOf(*space));
                t->style = space;
            } else {
                t->text = markerText(style.list_style, box.list_number) + " ";
                if (!own_marker) t->style = anonymousStyle(style, Display::Inline);
            }
            if (!t->text.empty()) box.kids.push_back(std::move(t));
        }
        if (const ComputedStyle* before = styles_.beforeOf(el)) box.kids.push_back(pseudoBox(*before));
        // The composed tree: a host's shadow tree, a slot's assigned nodes.
        std::vector<const Node*> kids;
        composedChildren(el, kids);
        // A closed <details> shows only its summary.
        if (el->isHtml("details") && !el->attr("open")) {
            const auto summary = std::find_if(kids.begin(), kids.end(), [](const Node* c) { return c->isHtml("summary"); });
            if (summary == kids.end()) kids.clear();
            else kids = {*summary};
        }
        for (const Node* c : kids) {
            if (c->type == NodeType::Text) {
                if (c->data.empty()) continue;
                auto t = std::make_unique<Box>();
                t->kind = BoxKind::Text;
                t->node = c;
                t->style = &style;
                t->text = c->data;
                box.kids.push_back(std::move(t));
            } else if (c->isElement()) {
                const ComputedStyle* cs = styles_.styleOf(c);
                if (!cs) continue;
                if (cs->display == Display::Contents && !isReplaced(c) && !c->isHtml("br") && !c->isHtml("input")) {
                    applyCounters(*cs, c);
                    if (depth < kMaxBoxDepth) addChildren(c, *cs, box, depth + 1, counter);
                    continue;
                }
                // A modal dialog's ::backdrop: the viewport under it (nature.com's cookie choice).
                // And what's on the full screen's.
                if ((c->dialog_modal || (c->full_screen == 1 && c->parent && c->parent->isElement())) && cs->display != Display::None)
                    if (const ComputedStyle* backdrop = styles_.backdropOf(c)) box.kids.push_back(pseudoBox(*backdrop));
                auto kid = kept(c, *box.style);
                item_number_ = 0;
                if (cs->display == Display::ListItem) {
                    if (const std::string* v = c->attr("value"))
                        counter = static_cast<int>(std::strtol(v->c_str(), nullptr, 10));
                    item_number_ = counter;
                    // (Its number inside it, as text: another number, another text.)
                    if (kid && cs->list_inside && kid->list_number != counter && !isSymbol(cs->list_style)) kid.reset();
                }
                if (!kid) kid = build(c, *cs, depth + 1);
                if (kid && state_) kid->print = printFor(c, *box.style);
                if (!kid) continue;
                if (cs->display == Display::ListItem) kid->list_number = counter++;
                box.kids.push_back(std::move(kid));
            }
        }
        if (const ComputedStyle* after = styles_.afterOf(el)) box.kids.push_back(pseudoBox(*after));
        endCounterScopes(counter_mark, el);
    }

    std::unique_ptr<Box> build(const Node* el, const ComputedStyle& style, int depth) {
        if (style.display == Display::None || style.display == Display::TableColumn || depth > kMaxBoxDepth) return nullptr;
        // Contents that reaches here is on something that has to have a box, and there it's nothing.
        if (style.display == Display::Contents && (isReplaced(el) || el->isHtml("br") || el->isHtml("input"))) return nullptr;
        if (style.counter_reset || style.counter_set || style.counter_increment) applyCounters(style, el);
        auto box = std::make_unique<Box>();
        box->node = el;
        box->style = &style;
        box->kind = kindFor(style.display);
        box->list_number = std::exchange(item_number_, 0);
        if (el->isHtml("br")) {
            box->kind = BoxKind::LineBreak;
            return box;
        }
        if (el->isHtml("input")) {
            const std::string* ty = el->attr("type");
            // (Positioned or floated, it's a block holding the picture, as the others are.)
            if (ty && (*ty == "checkbox" || *ty == "radio") && box->kind != BoxKind::Block) {
                box->kind = BoxKind::Replaced;
                return box;
            }
        }
        if (isReplaced(el)) {
            box->replaced_outer = true;
            const bool was_block = box->kind == BoxKind::Block;
            box->kind = was_block ? BoxKind::Block : BoxKind::Replaced;
            if (const std::string* alt = el->attr("alt")) box->alt = *alt;
            if (was_block) {
                auto inner = std::make_unique<Box>();
                inner->node = el;
                inner->style = &style;
                inner->kind = BoxKind::Replaced;
                inner->picture_inside = true;
                inner->alt = box->alt;
                box->kids.push_back(std::move(inner));
            }
            return box;
        }

        // The element's <ol> counter, seen by its list items.
        int counter = 1;
        if (const std::string* start = el->attr("start"))
            counter = static_cast<int>(std::strtol(start->c_str(), nullptr, 10));

        addChildren(el, style, *box, depth, counter);

        finishBox(*box);

        // Quirks mode: the first and last things in a body or cell lose the margins the
        // page didn't set itself.
        if (quirks_ && (el->isHtml("body") || el->isHtml("td") || el->isHtml("th"))) {
            Box* first = nullptr;
            Box* last = nullptr;
            for (auto& k : box->kids) {
                if (!k->inFlowBlock()) continue;
                if (!first) first = k.get();
                last = k.get();
            }
            if (first && first->style->ua_margin_top && first->node) first->quirky_no_top_margin = true;
            if (last && last->style->ua_margin_bottom && last->node && !last->node->isHtml("form")) last->quirky_no_bottom_margin = true;
        }
        return box;
    }

    static bool isBlankText(const Box& k) {
        return k.kind == BoxKind::Text && (!k.style || isCollapsible(k.style->white_space)) &&
               std::all_of(k.text.begin(), k.text.end(), isSpaceChar);
    }

    static bool isTablePart(const Box& k) {
        const Display d = k.display();
        return k.kind != BoxKind::Text &&
               (d == Display::TableRow || d == Display::TableRowGroup || d == Display::TableCell || d == Display::TableCaption);
    }

    // Wraps runs of kids failing `fits` in new boxes of the given display.
    void wrapKids(Box& box, Display display, const std::function<bool(const Box&)>& fits, bool drop_blank, bool drop_white_runs = false) {
        std::vector<std::unique_ptr<Box>> result;
        std::unique_ptr<Box> run;
        const auto finish = [&] {
            if (!run) return;
            if (drop_white_runs && std::all_of(run->kids.begin(), run->kids.end(), [](const auto& k) {
                    return k->kind == BoxKind::Text && std::all_of(k->text.begin(), k->text.end(), isSpaceChar);
                })) {
                run.reset();
                return;
            }
            finishBox(*run);
            result.push_back(std::move(run));
            run.reset();
        };
        for (auto& k : box.kids) {
            if (fits(*k) || k->outOfFlow()) {
                finish();
                result.push_back(std::move(k));
                continue;
            }
            if (drop_blank && !run && isBlankText(*k)) continue;
            if (!run) {
                run = std::make_unique<Box>();
                run->kind = BoxKind::Block;
                run->style = anonymousStyle(*box.style, display);
                run->anonymous_table_part = true;
            }
            run->kids.push_back(std::move(k));
        }
        finish();
        box.kids = std::move(result);
    }

    // Everything a box's children have to be fixed up with, once they're all known.
    void finishBox(Box& box) {
        const Display d = box.display();
        if (d == Display::Table || d == Display::InlineTable) {
            box.collapsed_border = box.style->border_collapse;
            wrapKids(box, Display::TableRowGroup, [](const Box& k) { return k.display() == Display::TableRowGroup || k.display() == Display::TableCaption; }, true);
            return;
        }
        if (d == Display::TableRowGroup) {
            wrapKids(box, Display::TableRow, [](const Box& k) { return k.display() == Display::TableRow; }, true);
            return;
        }
        if (d == Display::TableRow) {
            wrapKids(box, Display::TableCell, [](const Box& k) { return k.display() == Display::TableCell; }, true);
            return;
        }
        if (d == Display::TableCell) box.collapsed_border = box.style->border_collapse;

        // Table parts outside a table get one made for them.
        if (std::any_of(box.kids.begin(), box.kids.end(), [](const auto& k) { return isTablePart(*k); }))
            wrapKids(box, Display::Table, [](const Box& k) { return !isTablePart(k) && !isBlankText(k); }, true);

        if (d == Display::Flex || d == Display::InlineFlex || d == Display::Grid || d == Display::InlineGrid) {
            // Each child is an item, and an item is a block; loose text gets one made. Loose
            // text that's only white space is none, even where white space is kept (the
            // newlines between nodejs.org's code lines, spans in a grid in a <pre>, were
            // each a row, every line twice as tall).
            wrapKids(box, Display::Block, [](const Box& k) { return k.kind != BoxKind::Text && k.kind != BoxKind::LineBreak; }, true,
                     /*drop_white_runs=*/true);
            for (auto& k : box.kids) {
                if (k->outOfFlow()) continue;
                k->flex_item = true;
                // An inline with a block in it, made a block as it was built: an item's a
                // real block, its padding, borders and margins its own (matrix.org's menu
                // labels, each with its arrow's <div>, had none).
                if (k->inline_as_block) {
                    k->inline_as_block = false;
                    k->percent_transparent = false;
                }
                if (k->kind == BoxKind::Replaced) {
                    auto inner = std::make_unique<Box>();
                    inner->node = k->node;
                    inner->style = k->style;
                    inner->kind = BoxKind::Replaced;
                    inner->alt = k->alt;
                    k->kids.push_back(std::move(inner));
                }
                if (k->kind != BoxKind::Block) {
                    k->kind = BoxKind::Block;
                    wrapInlineRuns(*k);
                }
            }
            return;
        }

        // A block inside an inline: treat the inline as a block too. (The real
        // thing splits it in two around the block; rarely worth the difference.)
        if (box.kind == BoxKind::Inline && std::any_of(box.kids.begin(), box.kids.end(), [](const auto& k) { return k->inFlowBlock(); }))
        {
            box.kind = BoxKind::Block;
            box.percent_transparent = true;
            box.inline_as_block = true;
        }

        if (box.kind == BoxKind::Block || box.kind == BoxKind::InlineBlock) wrapInlineRuns(box);
    }

    // Block children and inline content can't share a box: inline runs get an
    // anonymous block. Whitespace between blocks disappears here.
    void wrapInlineRuns(Box& box) {
        if (std::none_of(box.kids.begin(), box.kids.end(), [](const auto& k) { return k->inFlowBlock(); })) return;
        std::vector<std::unique_ptr<Box>> result;
        std::unique_ptr<Box> run;
        const auto finish = [&] {
            if (!run) return;
            const bool blank = std::all_of(run->kids.begin(), run->kids.end(), [](const auto& k) { return isBlankText(*k); });
            if (!blank) result.push_back(std::move(run));
            run.reset();
        };
        // A float that leads into inline content goes in with it, as in Chromium: then the
        // content's widest line is measured beside it (an icon floated before a label).
        const auto leadsIntoInline = [&](size_t i) {
            for (; i < box.kids.size(); ++i) {
                const Box& k = *box.kids[i];
                if (k.inFlowBlock()) return false;
                if (k.floating() || k.outOfFlow() || isBlankText(k)) continue;
                return true;
            }
            return false;
        };
        for (size_t i = 0; i < box.kids.size(); ++i) {
            auto& k = box.kids[i];
            if (k->inFlowBlock() || k->outOfFlow() || (k->floating() && !run && !leadsIntoInline(i + 1))) {
                finish();
                result.push_back(std::move(k));
            } else {
                if (!run) {
                    run = std::make_unique<Box>();
                    run->kind = BoxKind::Block;
                    run->style = anonymousStyle(*box.style);
                    run->percent_transparent = true;
                }
                run->kids.push_back(std::move(k));
            }
        }
        finish();
        box.kids = std::move(result);
    }

    // ── Block layout ──────────────────────────────────────────────────────────

    // While measuring content with "unlimited" room, percentages have nothing to be a
    // percentage of: a width counts as auto, and padding and margins as none.
    [[nodiscard]] static bool widthIsAuto(const ComputedStyle& s, float cb_width) {
        return s.width.is_auto || (s.width.hasPercent() && cb_width >= kUnbounded / 2);
    }

    static void resolveSpacing(Box& b, float cb_width_in) {
        const ComputedStyle& s = *b.style;
        const float cb_width = cb_width_in >= kUnbounded / 2 ? 0 : cb_width_in;
        for (int i = 0; i < 4; ++i) {
            b.padding[i] = std::max(0.0f, clampCoord(s.padding[i].resolve(cb_width)));
            b.border[i] = b.collapsed_border ? s.border_width[i] / 2 : s.border_width[i];
            b.margin[i] = s.margin[i].is_auto ? 0 : clampCoord(s.margin[i].resolve(cb_width));
        }
        if (b.quirky_no_top_margin) b.margin[Top] = 0;
        if (b.quirky_no_bottom_margin) b.margin[Bottom] = 0;
        if (b.inline_as_block)
            for (int i = 0; i < 4; ++i) b.padding[i] = b.border[i] = b.margin[i] = 0;
    }

    float clampWidth(const Box& b, float content, float cb_width) const {
        const ComputedStyle& s = *b.style;
        const float extra = s.border_box ? b.frameWidth() : 0;
        const float base = cb_width >= kUnbounded / 2 ? 0 : cb_width;
        if (!s.max_width.is_auto && (!s.max_width.hasPercent() || base > 0))
            content = std::min(content, std::max(0.0f, s.max_width.resolve(base) - extra));
        content = std::max(content, std::max(0.0f, s.min_width.resolve(base) - extra));
        // min-width: fit-content and the like: at least its content's width (bbc.com's card
        // grids, wider than their max-width leaves; a minimum wins over a maximum).
        if (s.min_width_keyword != ComputedStyle::WidthKeyword::None) {
            auto& self = const_cast<Layouter&>(*this);
            Box& box = const_cast<Box&>(b);
            float least = 0;
            switch (s.min_width_keyword) {
                case ComputedStyle::WidthKeyword::MinContent: least = self.minContentWidth(box); break;
                case ComputedStyle::WidthKeyword::MaxContent: least = self.preferredWidth(box); break;
                default: {
                    const float room = base - b.frameWidth() - b.margin[Left] - b.margin[Right];
                    least = std::min(self.preferredWidth(box), std::max(self.minContentWidth(box), room));
                }
            }
            content = std::max(content, least);
        }
        return content;
    }

    [[nodiscard]] bool establishesBfc(const Box& b) const {
        const Display d = b.display();
        // (A <fieldset> is one too, as browsers make it: dcinside's login box floats inside.)
        return &b == root_ || b.kind == BoxKind::InlineBlock || b.outOfFlow() || b.floating() || b.flex_item ||
               (b.node && b.kind == BoxKind::Block && b.node->isHtml("fieldset")) ||
               b.style->overflow_clip || d == Display::FlowRoot || d == Display::TableCell || d == Display::TableCaption ||
               d == Display::Flex || d == Display::InlineFlex || d == Display::Grid || d == Display::InlineGrid;
    }

    // `flow` is the containing block's content box; `est_top` where this box's border
    // box is expected to start in it.
    void layoutBlock(Box& b, float cb_width, std::optional<float> cb_height, Flow flow, float est_top) {
        const ComputedStyle& s = *b.style;
        resolveSpacing(b, cb_width);
        const float frame = b.frameWidth();
        const float percent_of = std::exchange(flow.percent_of, -1.0f);

        // Width (10.3.3). A table takes what its content wants, not all there is; so does a
        // <button> made a block or a flex box (developer.mozilla.org's search button, centred
        // by its auto margins).
        float content;
        const bool width_auto = s.width.is_auto;
        const bool fits = b.isTable() || s.width_keyword != ComputedStyle::WidthKeyword::None || (b.node && b.node->isHtml("button"));
        if (!width_auto) {
            content = s.width.resolve(percent_of >= 0 ? percent_of : cb_width);
            if (s.border_box) content -= frame;
            content = std::max(0.0f, content);
        } else if (fits) {
            content = shrinkToFit(b, std::max(0.0f, cb_width - frame - b.margin[Left] - b.margin[Right]));
        } else {
            content = std::max(0.0f, cb_width - frame - b.margin[Left] - b.margin[Right]);
        }
        content = clampWidth(b, content, cb_width);
        b.width = clampCoord(content);

        // Auto margins share what's left.
        const float free_space = cb_width - b.width - frame;
        const bool ml_auto = s.margin[Left].is_auto, mr_auto = s.margin[Right].is_auto;
        if (!width_auto || !s.max_width.is_auto || fits) {
            if (ml_auto && mr_auto) {
                b.margin[Left] = b.margin[Right] = std::max(0.0f, free_space / 2);
            } else if (ml_auto) {
                b.margin[Left] = free_space - b.margin[Right];
            } else if (mr_auto) {
                b.margin[Right] = free_space - b.margin[Left];
            } else if (s.parent_block_align != 0 && free_space > b.margin[Left] + b.margin[Right]) {
                // Inside <center> or align=center: the box itself goes to the middle (or right).
                const float spare = free_space - b.margin[Left] - b.margin[Right];
                b.margin[Left] += s.parent_block_align == 1 ? spare / 2 : spare;
                b.margin[Right] += s.parent_block_align == 1 ? spare / 2 : 0;
            }
        }

        std::optional<float> own_height;
        if (!s.height.is_auto && (!s.height.hasPercent() || cb_height)) {
            float h = s.height.resolve(cb_height.value_or(0));
            if (s.border_box) h -= b.frameHeight();
            own_height = std::max(0.0f, h);
        }
        if (!own_height && s.height.is_auto) own_height = ratioHeight(b);

        // Percentages of a height need a definite one above; only here is it known.
        b.percent_min_h = s.min_height.hasPercent() && cb_height ? s.min_height.resolve(*cb_height) : 0;
        b.percent_max_h = s.max_height.hasPercent() && cb_height ? s.max_height.resolve(*cb_height) : -1;

        Flow inner = flow;
        inner.ox += b.margin[Left] + b.border[Left] + b.padding[Left];
        inner.oy += est_top + b.border[Top] + b.padding[Top];
        layoutContents(b, own_height, inner);
    }

    // Its contents laid out, unless they were, for the same, and nothing's been done to them
    // since: in this layout (a flex item measured, then given the size it had) or the last.
    // (What shares floats with what's around it goes by where they are: always laid out.)
    void layoutContents(Box& b, std::optional<float> own_height, Flow flow) {
        const bool isolated = establishesBfc(b);
        const bool alone = isolated || !flow.bfc || flow.bfc->floats.empty();
        Box::Laid& l = b.laid;
        const float own = own_height.value_or(-1.0f);
        if (l.valid && alone && l.width == b.width && l.own_height == own && l.hint == b.cb_height_hint && l.min_h == b.percent_min_h &&
            l.max_h == b.percent_max_h && l.bfc == isolated && std::equal(l.margin, l.margin + 4, b.margin) &&
            std::equal(l.padding, l.padding + 4, b.padding) && std::equal(l.border, l.border + 4, b.border)) {
            b.width = l.out_width;
            b.height = l.out_height;
            b.margin_top_outer = l.out_top;
            b.margin_bottom_outer = l.out_bottom;
            b.collapses_through = l.out_through;
            std::copy(l.out_margin, l.out_margin + 4, b.margin);
            std::copy(l.out_padding, l.out_padding + 4, b.padding);
            std::copy(l.out_border, l.out_border + 4, b.border);
            b.own_height = own;
            if (state_) ++state_->skipped;
            return;
        }
        if (state_) ++state_->laid;
        l.valid = false;
        b.painted.reset();
        l.width = b.width;
        l.own_height = own;
        l.hint = b.cb_height_hint;
        l.min_h = b.percent_min_h;
        l.max_h = b.percent_max_h;
        l.bfc = isolated;
        std::copy(b.margin, b.margin + 4, l.margin);
        std::copy(b.padding, b.padding + 4, l.padding);
        std::copy(b.border, b.border + 4, l.border);
        layoutContentsAfresh(b, own_height, flow);
        l.out_width = b.width;
        l.out_height = b.height;
        l.out_top = b.margin_top_outer;
        l.out_bottom = b.margin_bottom_outer;
        l.out_through = b.collapses_through;
        std::copy(b.margin, b.margin + 4, l.out_margin);
        std::copy(b.padding, b.padding + 4, l.out_padding);
        std::copy(b.border, b.border + 4, l.out_border);
        l.valid = alone && (isolated || !flow.bfc || flow.bfc->floats.empty());
    }

    void layoutContentsAfresh(Box& b, std::optional<float> own_height, Flow flow) {
        const ComputedStyle& s = *b.style;
        // What a percentage height inside it is of.
        std::optional<float> percent_base = own_height;
        if (!percent_base && b.percent_transparent && b.style->height.is_auto && b.cb_height_hint >= 0) percent_base = b.cb_height_hint;
        // Before anything measures them: what a percentage height of theirs is of. An inline
        // box is no one's containing block: what's in it (an <img> in a <picture>) is told too.
        const float hint = percent_base ? *percent_base : -1;
        std::vector<Box*> todo;
        for (auto& k : b.kids) todo.push_back(k.get());
        while (!todo.empty()) {
            Box* k = todo.back();
            todo.pop_back();
            if (k->cb_height_hint != hint) {
                k->cb_height_hint = hint;
                // (A picture of a percentage of it measured by the other. Not all boxes:
                // nested grids ask with one height and the next, and each would measure
                // all in it again at each level.)
                if (k->kind == BoxKind::Replaced && k->style && k->style->height.hasPercent()) k->pref_width = k->min_content = -1;
            }
            if (k->kind == BoxKind::Inline)
                for (auto& g : k->kids) todo.push_back(g.get());
        }
        b.own_height = own_height ? *own_height : -1;
        const bool isolated = establishesBfc(b);
        b.collapses_through = false;
        if (b.isTable()) {
            layoutTable(b, own_height);
            b.margin_top_outer = b.margin[Top];
            b.margin_bottom_outer = b.margin[Bottom];
            return;
        }
        if (b.isFlex()) {
            layoutFlex(b, own_height);
            alignAbsoluteInFlex(b);
            b.margin_top_outer = b.margin[Top];
            b.margin_bottom_outer = b.margin[Bottom];
            return;
        }
        if (b.isGrid()) {
            layoutGrid(b, own_height);
            b.margin_top_outer = b.margin[Top];
            b.margin_bottom_outer = b.margin[Bottom];
            return;
        }

        Bfc own;
        if (isolated) flow = Flow{&own, 0, 0};

        const bool inline_content = std::none_of(b.kids.begin(), b.kids.end(), [](const auto& k) { return k->inFlowBlock(); });
        float content_h = 0;
        float mt = b.margin[Top], mb = b.margin[Bottom];
        const bool top_open = !isolated && b.padding[Top] == 0 && b.border[Top] == 0;
        const bool bottom_open = !isolated && b.padding[Bottom] == 0 && b.border[Bottom] == 0 && !own_height;
        // Margins collapse through a box with nothing in the way and no height.
        const bool can_collapse_through = top_open && !isolated && b.padding[Bottom] == 0 && b.border[Bottom] == 0 &&
                                          (!own_height || *own_height == 0) && s.min_height.px <= 0 && !s.min_height.hasPercent();

        if (inline_content) {
            content_h = layoutInline(b, flow);
            if (s.balance) content_h = balanceLines(b, flow, content_h);
            applyEllipsis(b);
            if (s.clampsLines()) content_h = applyLineClamp(b, content_h);
            if (content_h == 0 && can_collapse_through) {
                b.collapses_through = true;
                mt = collapse(mt, mb);
                mb = mt;
            }
        } else {
            float pos = 0;
            float pending = 0;
            bool first = true;
            bool any_content = false;
            float through_top = mt;
            for (auto& kp : b.kids) {
                Box& k = *kp;
                if (k.outOfFlow()) {
                    k.static_y = pos + (first ? 0 : pending);
                    // An inline-level one would have been in a line of its own, aligned
                    // (apple.com's video: centred by this and translate(-50%)).
                    k.static_x = !k.style->inline_level_origin || b.width >= kUnbounded ? 0
                                 : s.text_align == TextAlign::Center                    ? b.width / 2
                                 : s.text_align == TextAlign::Right                     ? b.width
                                                                                        : 0;
                    layoutOutOfFlow(k, b.width);
                    if (s.rtl && k.style->inline_level_origin) k.static_x -= k.outerWidth() + k.margin[Left] + k.margin[Right];   // (it ends there)
                    continue;
                }
                if (k.floating()) {
                    layoutFloat(k, b.width);
                    placeFloat(k, flow, b.width, pos + (first ? 0 : pending));
                    continue;
                }
                const auto own_margin = [&](const Box& x) { return x.style->margin[Top].is_auto ? 0.0f : x.style->margin[Top].resolve(b.width); };
                const auto topFor = [&](float margin) {
                    if (first && top_open) return 0.0f;
                    // (Still "first" after boxes that collapsed through: their margins are
                    // pending and join this one's.)
                    return pos + collapse(pending, margin);
                };

                // Clearance: down past the floats it has to clear.
                float clear_to = -kMaxCoord;
                if (k.style->clear != Clear::None) clear_to = flow.bfc->clearance(k.style->clear) - flow.oy;

                float cb_w = b.width, shift = 0;
                float est = std::max(topFor(own_margin(k)), clear_to);
                // A box with its own formatting context doesn't go under floats: it fits
                // beside them. Nor does a table (one after a floated picture lay over it).
                if ((establishesBfc(k) || k.isTable()) && !flow.bfc->floats.empty()) {
                    // Where there's room for it (its width, or the least its content takes):
                    // below a float too wide to go beside (CSS 2.1 9.5; weather.go.kr's
                    // full-width floated tabs).
                    resolveSpacing(k, b.width);   // (its padding counts)
                    const float frame = k.frameWidth() + std::max(0.0f, k.style->margin[Left].resolve(b.width)) +
                                        std::max(0.0f, k.style->margin[Right].resolve(b.width));
                    // With an auto width it narrows to what's beside them, its content clipped or
                    // overflowing as Chrome has it (coolenjoy.net's one-line notice titles beside
                    // their dates), so long as there's room at all.
                    const float min_w = k.style->min_width.is_auto ? 0.0f : k.style->min_width.resolve(b.width);
                    float needs = !widthIsAuto(*k.style, b.width) ? k.style->width.resolve(b.width) + (k.style->border_box ? 0 : frame)
                                                                       : std::max(1.0f, frame + min_w);
                    if (k.isTable()) needs = std::max(needs, frame + minContentWidth(k));   // (it's never narrower)
                    // (A first child's margins still to collapse with ours: the floats are
                    // placed with them already.)
                    float at = (first && top_open) ? collapse(through_top, own_margin(k)) : est;
                    float left = flow.ox, right = flow.ox + b.width;
                    flow.bfc->freeSpan(flow.oy + at, 1, left, right);
                    for (int tries = 0; tries < 64 && right - left < needs - 0.01f && right - left < b.width - 0.01f; ++tries) {
                        const float next = flow.bfc->nextBottom(flow.oy + at) - flow.oy;
                        if (next <= at) break;
                        at = est = next;
                        clear_to = std::max(clear_to, est);   // (it's moved: no collapsing above it)
                        left = flow.ox, right = flow.ox + b.width;
                        flow.bfc->freeSpan(flow.oy + at, 1, left, right);
                    }
                    shift = left - flow.ox;
                    cb_w = std::max(0.0f, right - left);
                }
                const size_t floats_before = flow.bfc->floats.size();
                Flow child = flow;
                child.ox += shift;
                if (cb_w < b.width) child.percent_of = b.width;
                layoutBlock(k, cb_w, percent_base, child, est);
                k.x = k.margin[Left] + shift;

                // Clearance that really moves a box ends any margin collapsing across it.
                const bool cleared = clear_to > topFor(k.margin_top_outer);
                if (cleared) k.collapses_through = false;

                float actual;
                if (k.collapses_through) {
                    actual = est;
                } else if (cleared) {
                    actual = clear_to;
                    pending = 0;
                } else {
                    actual = std::max(topFor(k.margin_top_outer), clear_to);
                    // Its margins turned out to collapse differently: anything it floated
                    // went to the wrong height, so do it again knowing.
                    if (actual != est && flow.bfc->floats.size() > floats_before && relayouts_ < kMaxRelayouts) {
                        ++relayouts_;
                        flow.bfc->floats.resize(floats_before);
                        layoutBlock(k, cb_w, percent_base, child, actual);
                    }
                }

                if (k.collapses_through) {
                    if (first && top_open) {
                        through_top = collapse(through_top, k.margin_top_outer);
                        k.y = 0;
                    } else {
                        // Where its top would be with a border: the margins before it and
                        // its own top one (not its bottom one, which collapses on).
                        k.y = pos + collapse(pending, k.margin[Top]);
                        pending = collapse(pending, k.margin_top_outer);
                    }
                    continue;
                }
                any_content = true;
                if (first && top_open && !cleared) {
                    through_top = collapse(through_top, k.margin_top_outer);
                    k.y = 0;
                } else {
                    pos = actual;
                    k.y = pos;
                }
                first = false;
                pos = clampCoord(pos + k.outerHeight());
                pending = k.margin_bottom_outer;
            }
            mt = through_top;
            if (bottom_open && any_content) {
                mb = collapse(mb, pending);
            } else if (!any_content && can_collapse_through) {
                b.collapses_through = true;
                mt = collapse(collapse(mt, pending), mb);
                mb = mt;
            } else {
                pos += pending;
            }
            content_h = pos;
        }

        // A formatting context grows to hold its floats.
        if (isolated) content_h = std::max(content_h, own.bottom());

        float h = own_height.value_or(content_h);
        const float extra = s.border_box ? b.frameHeight() : 0;
        if (!s.max_height.is_auto && !s.max_height.hasPercent()) h = std::min(h, std::max(0.0f, s.max_height.px - extra));
        else if (b.percent_max_h >= 0) h = std::min(h, std::max(0.0f, b.percent_max_h - extra));
        if (!s.min_height.hasPercent()) h = std::max(h, std::max(0.0f, s.min_height.px - extra));
        else h = std::max(h, std::max(0.0f, b.percent_min_h - extra));
        b.height = clampCoord(h);
        // What's in a button taller than it is in the middle (youtube.com's search icon).
        if (b.node && b.node->isHtml("button") && h > content_h) lower(b, (h - content_h) / 2);
        // align-content on a block: its content in the middle or at the end of it (kt.com's
        // banner buttons' labels sat at their tops).
        else if (h > content_h && (s.align_content == FlexAlign::Center || s.align_content == FlexAlign::End))
            lower(b, s.align_content == FlexAlign::Center ? (h - content_h) / 2 : h - content_h);
        b.margin_top_outer = mt;
        b.margin_bottom_outer = mb;
    }

    // What's in it, further down.
    static void lower(Box& b, float by) {
        b.painted.reset();
        for (auto& k : b.kids) {
            if (k->outOfFlow()) k->static_y += by;
            else if (k->kind != BoxKind::Replaced || k->blockLevel()) k->y += by;
        }
        for (Box::Fragment& f : b.fragments) {
            f.y += by;
            f.box_top += by;
            f.baseline += by;
            if (f.atomic && std::none_of(b.kids.begin(), b.kids.end(), [&](const auto& k) { return k.get() == f.atomic && k->kind != BoxKind::Replaced; })) f.atomic->y += by;
        }
        if (b.last_baseline >= 0) b.last_baseline += by;
    }

    // Laid out first against its parent's width; once painting knows the real containing
    // block, again if what it measures by turns out different (layoutForContainingBlock).
    // An absolutely positioned child of a flex container, its offsets auto: where it would
    // be as the only item, by justify-content and align-self (naver.com's search button
    // art, centred in Chrome, was at the start).
    void alignAbsoluteInFlex(Box& c) {
        const ComputedStyle& cs = *c.style;
        const bool row = !cs.flex_column;
        const auto factor = [](FlexAlign a) {
            switch (a) {
                case FlexAlign::Center: case FlexAlign::SpaceAround: case FlexAlign::SpaceEvenly: return 0.5f;
                case FlexAlign::End: return 1.0f;
                default: return 0.0f;
            }
        };
        for (auto& kp : c.kids) {
            Box& k = *kp;
            if (!k.outOfFlow() || k.style->position != Position::Absolute) continue;
            float main_f = factor(cs.justify_content);
            if (cs.flex_reverse) main_f = 1 - main_f;
            const float cross_f = factor(k.style->align_self != FlexAlign::Auto ? k.style->align_self : cs.align_items);
            float free_w = c.width - k.outerWidth() - k.margin[Left] - k.margin[Right];
            float free_h = c.height - k.outerHeight() - k.margin[Top] - k.margin[Bottom];
            // (A percentage is of the containing block: this, if it's positioned, whose
            // height wasn't known when that was measured: theverge.com's tabs.)
            if (cs.position != Position::Static) {
                const ComputedStyle& ks = *k.style;
                const float pw = c.width + c.padding[Left] + c.padding[Right], ph = c.height + c.padding[Top] + c.padding[Bottom];
                if (!ks.width.is_auto && ks.width.hasPercent())
                    free_w = c.width - ks.width.resolve(pw) - (ks.border_box ? 0 : k.frameWidth()) - k.margin[Left] - k.margin[Right];
                if (!ks.height.is_auto && ks.height.hasPercent())
                    free_h = c.height - ks.height.resolve(ph) - (ks.border_box ? 0 : k.frameHeight()) - k.margin[Top] - k.margin[Bottom];
            }
            k.static_x = free_w * (row ? main_f : cross_f);
            k.static_y = free_h * (row ? cross_f : main_f);
        }
    }

    // An <svg> with a shape (a viewBox) but no size of its own: as wide as it's given room for.
    static bool unsizedSvg(const Node* n) {
        return n && n->ns == Namespace::Svg && n->name == "svg" && !n->attr("width") && !n->attr("height");
    }

    // aspect-ratio: an absolutely positioned box's width from its height: one given, a
    // percentage too, or what `top` and `bottom` leave (the player of YouTube's video
    // previews, height: calc(100% + 2px), was 0 wide and its video never seen).
    std::optional<float> ratioWidthIn(const Box& k, std::optional<float> cb_height) const {
        const ComputedStyle& s = *k.style;
        if (s.aspect_ratio <= 0 || !s.width.is_auto || (!cb_height && (s.height.is_auto || s.height.hasPercent()))) return std::nullopt;
        float h;   // (of the box box-sizing names)
        if (!s.height.is_auto) {
            h = s.height.resolve(cb_height.value_or(0));
        } else if (!s.height_fit && !s.offset[Top].is_auto && !s.offset[Bottom].is_auto && (s.offset[Left].is_auto || s.offset[Right].is_auto)) {
            h = *cb_height - s.offset[Top].resolve(*cb_height) - s.offset[Bottom].resolve(*cb_height) - k.margin[Top] - k.margin[Bottom];
            if (!s.border_box) h -= k.frameHeight();
        } else {
            return std::nullopt;
        }
        return std::max(0.0f, h * s.aspect_ratio - (s.border_box ? k.frameWidth() : 0));
    }

    void layoutOutOfFlow(Box& k, float cb_width, std::optional<float> cb_height = std::nullopt) {
        const ComputedStyle& s = *k.style;
        // A fixed box's containing block is the viewport, known from the start: `inset: 0`
        // and nothing inside is the whole viewport (an overlay, a dialog's ::backdrop).
        if (s.position == Position::Fixed) cb_height = vh_;
        const float base = s.position == Position::Fixed ? vw_ : cb_width;
        const float base_h = s.position == Position::Fixed ? vh_ : cb_height.value_or(vh_);
        resolveSpacing(k, base);
        const float frame = k.frameWidth();
        // A positioned picture keeps its own size between its offsets (CSS 2.1 10.3.8,
        // 10.6.5): the far offsets give way, not the picture.
        const bool replaced = k.kids.size() == 1 && k.kids[0]->kind == BoxKind::Replaced && k.kids[0]->node == k.node;
        const std::optional<float> shaped = replaced ? std::nullopt : ratioWidthIn(k, cb_height);
        float width;
        if (!widthIsAuto(s, base)) {
            width = s.width.resolve(base);
            if (s.border_box) width -= frame;
        } else if (shaped) {
            width = *shaped;
        } else if (!replaced && !s.offset[Left].is_auto && !s.offset[Right].is_auto) {
            width = base - s.offset[Left].resolve(base) - s.offset[Right].resolve(base) - frame - k.margin[Left] - k.margin[Right];
            // width: fit-content between offsets (an open <dialog>, a popover): its content's
            // width, no more than the room, and the auto margins take the rest.
            if (s.width_keyword != ComputedStyle::WidthKeyword::None) width = shrinkToFit(k, std::max(0.0f, width));
        } else if (replaced && unsizedSvg(k.node)) {
            // One with a shape but no size (an <svg> with only a viewBox) takes the room its
            // offsets leave, as in flow (nodejs.org's backdrop, `inset: 0; margin: auto`, was 300
            // wide, its default, not the 1004 it may be).
            width = base - (s.offset[Left].is_auto ? 0 : s.offset[Left].resolve(base)) - (s.offset[Right].is_auto ? 0 : s.offset[Right].resolve(base)) -
                    frame - (s.margin[Left].is_auto ? 0 : k.margin[Left]) - (s.margin[Right].is_auto ? 0 : k.margin[Right]);
        } else if (replaced) {
            width = shrinkToFit(k, kUnbounded);   // its natural width, however little room
        } else {
            // Shrink-to-fit in the room its containing block leaves past its offset
            // (10.3.7).
            const float room = base - (s.offset[Left].is_auto ? 0 : s.offset[Left].resolve(base)) - (s.offset[Right].is_auto ? 0 : s.offset[Right].resolve(base)) -
                               frame - (s.margin[Left].is_auto ? 0 : k.margin[Left]) - (s.margin[Right].is_auto ? 0 : k.margin[Right]);
            width = shrinkToFit(k, std::max(0.0f, room));
        }
        k.width = clampWidth(k, std::max(0.0f, width), base);
        std::optional<float> own;
        if (!s.height.is_auto && !s.height.hasPercent()) {
            float h = s.height.px;
            if (s.border_box) h -= k.frameHeight();
            own = std::max(0.0f, h);
        } else if (!s.height.is_auto) {
            float h = s.height.resolve(base_h);
            if (s.border_box) h -= k.frameHeight();
            own = std::max(0.0f, h);
        } else if (cb_height && !replaced && !s.height_fit && !s.offset[Top].is_auto && !s.offset[Bottom].is_auto && (s.aspect_ratio <= 0 || shaped)) {
            // Both edges given: as tall as they leave (one with a shape and a width of its
            // own is as tall as that makes it).
            own = std::max(0.0f, base_h - s.offset[Top].resolve(base_h) - s.offset[Bottom].resolve(base_h) - k.frameHeight() - k.margin[Top] - k.margin[Bottom]);
        } else if (!replaced && s.height.is_auto) {
            own = ratioHeight(k);
        }
        // Its percentage min- and max-heights are of the containing block's height too
        // (gsshop.com's banners: height 0, min-height 100% of a box whose height is its
        // padding, and they were 0 tall).
        k.percent_min_h = s.min_height.hasPercent() && (cb_height || s.position == Position::Fixed) ? s.min_height.resolve(base_h) : 0;
        k.percent_max_h = s.max_height.hasPercent() && (cb_height || s.position == Position::Fixed) ? s.max_height.resolve(base_h) : -1;
        k.laid_out_for = {base, cb_height.value_or(-1)};
        layoutContents(k, own, Flow{});
        // Auto margins between both offsets take what the box leaves (10.3.7, 10.6.4):
        // `left: 0; right: 0; max-width: 600px; margin: 0 auto` centres it; with too
        // little room, the right (bottom) margin gives way.
        const auto share = [](float room, bool a, bool b, float& ma, float& mb) {
            if (a && b) {
                if (room >= 0) ma = mb = room / 2;
                else {
                    ma = 0;
                    mb = room;
                }
            } else if (a) {
                ma = room;
            } else if (b) {
                mb = room;
            }
        };
        if (!s.offset[Left].is_auto && !s.offset[Right].is_auto && (s.margin[Left].is_auto || s.margin[Right].is_auto)) {
            const float room = base - s.offset[Left].resolve(base) - s.offset[Right].resolve(base) - k.outerWidth() -
                               (s.margin[Left].is_auto ? 0 : k.margin[Left]) - (s.margin[Right].is_auto ? 0 : k.margin[Right]);
            share(room, s.margin[Left].is_auto, s.margin[Right].is_auto, k.margin[Left], k.margin[Right]);
        }
        if ((cb_height || s.position == Position::Fixed) && !s.offset[Top].is_auto && !s.offset[Bottom].is_auto &&
            (s.margin[Top].is_auto || s.margin[Bottom].is_auto)) {
            const float room = base_h - s.offset[Top].resolve(base_h) - s.offset[Bottom].resolve(base_h) - k.outerHeight() -
                               (s.margin[Top].is_auto ? 0 : k.margin[Top]) - (s.margin[Bottom].is_auto ? 0 : k.margin[Bottom]);
            share(room, s.margin[Top].is_auto, s.margin[Bottom].is_auto, k.margin[Top], k.margin[Bottom]);
        }
    }

    // Whether an absolutely positioned box's size depends on its containing block in a way
    // its first layout couldn't know, and if so, lays it out again.
    void layoutForContainingBlock(const Box& kc, const Rect& cb) {
        Box& k = const_cast<Box&>(kc);   // laid out, not yet painted: nothing has its old size
        const ComputedStyle& s = *k.style;
        if (s.position != Position::Absolute) return;
        const bool both_v = !s.offset[Top].is_auto && !s.offset[Bottom].is_auto;
        const bool by_height = s.height.hasPercent() || s.min_height.hasPercent() || s.max_height.hasPercent() ||
                               (both_v && (s.height.is_auto || s.margin[Top].is_auto || s.margin[Bottom].is_auto));
        const bool by_width = s.width.hasPercent() || (!s.offset[Left].is_auto && !s.offset[Right].is_auto) ||
                              s.offset[Left].hasPercent() || s.margin[Left].hasPercent() || s.padding[Left].hasPercent();
        const bool width_changed = std::abs(k.laid_out_for.first - cb.w) > 0.01f;
        const bool height_changed = std::abs(k.laid_out_for.second - cb.h) > 0.01f;
        // Shrink-to-fit, and the room it had then held it in (or this one is less): it was
        // first laid out in its parent, not its containing block (edaily.co.kr's date, in a
        // 0px wide wrapper, came out a word a line).
        bool squeezed = false;
        if (width_changed && widthIsAuto(s, cb.w) && (s.offset[Left].is_auto || s.offset[Right].is_auto)) {
            const float left = s.offset[Left].is_auto ? 0 : s.offset[Left].resolve(k.laid_out_for.first);
            const float right = s.offset[Right].is_auto ? 0 : s.offset[Right].resolve(k.laid_out_for.first);
            const float had = k.laid_out_for.first - left - right - k.margin[Left] - k.margin[Right];
            squeezed = k.outerWidth() >= had - 1 || cb.w < k.laid_out_for.first;
        }
        if ((by_height && height_changed) || (by_width && width_changed) || squeezed) layoutOutOfFlow(k, cb.w, cb.h);
    }

    void layoutFloat(Box& k, float cb_width) {
        const ComputedStyle& s = *k.style;
        resolveSpacing(k, cb_width);
        const float frame = k.frameWidth();
        float width;
        if (!widthIsAuto(s, cb_width)) {
            width = s.width.resolve(cb_width);
            if (s.border_box) width -= frame;
        } else {
            width = shrinkToFit(k, std::max(0.0f, cb_width - frame - k.margin[Left] - k.margin[Right]));
        }
        k.width = clampWidth(k, std::max(0.0f, width), cb_width);
        // A percentage height of its containing block's, where that's definite (ppomppu.co.kr's
        // thumbnails, floats of height: 100% in a list 105px tall, were a line tall, their
        // pictures nothing).
        const std::optional<float> cb_height = k.cb_height_hint >= 0 ? std::optional<float>(k.cb_height_hint) : std::nullopt;
        std::optional<float> own;
        if (!s.height.is_auto && (!s.height.hasPercent() || cb_height)) {
            float h = s.height.resolve(cb_height.value_or(0));
            if (s.border_box) h -= k.frameHeight();
            own = std::max(0.0f, h);
        } else if (s.height.is_auto) {
            own = ratioHeight(k);
        }
        k.percent_min_h = s.min_height.hasPercent() && cb_height ? s.min_height.resolve(*cb_height) : 0;
        k.percent_max_h = s.max_height.hasPercent() && cb_height ? s.max_height.resolve(*cb_height) : -1;
        layoutContents(k, own, Flow{});
    }

    // Finds the float its place (9.5.1) and records it. `y` is the earliest it may
    // start, in the containing block.
    void placeFloat(Box& k, Flow flow, float cb_width, float y) {
        Bfc& bfc = *flow.bfc;
        const float outer_w = k.outerWidth() + k.margin[Left] + k.margin[Right];
        const float outer_h = k.outerHeight() + k.margin[Top] + k.margin[Bottom];
        float top = flow.oy + y;
        // Never above a float that came earlier.
        for (const FloatArea& f : bfc.floats) top = std::max(top, f.y);
        if (k.style->clear != Clear::None) top = std::max(top, bfc.clearance(k.style->clear));
        const bool left_side = k.style->float_side == Float::Left;
        float left = flow.ox, right = flow.ox + cb_width;
        for (int guard = 0; guard < 10000; ++guard) {
            left = flow.ox;
            right = flow.ox + cb_width;
            bfc.freeSpan(top, outer_h, left, right);
            if (right - left + kFitSlack >= outer_w) break;
            const float next = bfc.nextBottom(top);
            if (next <= top) break;   // nothing below to wait for: it overflows here
            top = next;
        }
        FloatArea area;
        area.w = outer_w;
        area.h = outer_h;
        area.y = top;
        area.left = left_side;
        area.x = left_side ? left : right - outer_w;
        bfc.floats.push_back(area);
        k.x = area.x - flow.ox + k.margin[Left];
        k.y = area.y - flow.oy + k.margin[Top];
    }

    // ── Intrinsic widths ──────────────────────────────────────────────────────

    // The width the content would take with nowhere to wrap.
    // A picture whose height is a percentage is as wide as that height makes it: its widths
    // worked out with one containing block height don't hold for another (etnews.com's
    // headline picture, measured before the height was known, stayed its natural 690px).
    static void checkIntrinsicHint(Box& b) {
        if ((b.kind != BoxKind::Replaced && !b.replaced_outer) || !b.style) return;   // (or its block, when it's one)
        if (!b.style->height.hasPercent() && !b.style->min_height.hasPercent() && !b.style->max_height.hasPercent()) return;
        if (b.intrinsic_hint != b.cb_height_hint) {
            b.pref_width = b.min_content = -1;
            b.intrinsic_hint = b.cb_height_hint;
        }
    }

    float preferredWidth(Box& b) {
        checkIntrinsicHint(b);
        if (b.pref_width >= 0) return b.pref_width;
        const ComputedStyle& s = *b.style;
        if (!s.width.is_auto && !s.width.hasPercent()) {
            b.pref_width = std::max(0.0f, s.width.px);
            return b.pref_width;
        }
        b.pref_width = std::min(intrinsicWidth(b, true), kUnbounded);
        return b.pref_width;
    }

    // How wide something sized by its content is, with this much room.
    float shrinkToFit(Box& b, float room) {
        // aspect-ratio with a fixed height: its width from that, whatever is in it
        // (news.naver.com's subscribe buttons, an empty inline-block ::before of height
        // 22px and aspect-ratio 2.08, were 0 wide).
        if (b.style->width_keyword == ComputedStyle::WidthKeyword::None)
            if (const auto w = ratioWidth(b)) return *w;
        switch (b.style->width_keyword) {
            case ComputedStyle::WidthKeyword::MaxContent: return preferredWidth(b);
            case ComputedStyle::WidthKeyword::MinContent: return minContentWidth(b);
            default: {
                // min(max(min-content, room), max-content): with less room than it would like,
                // no narrower than its narrowest (weather.go.kr's map markers, absolutely
                // positioned in a box of no width, were 0 wide round their icon and text).
                const float preferred = preferredWidth(b);
                if (preferred <= room) return preferred;
                return std::min(preferred, std::max(room, minContentWidth(b)));
            }
        }
    }

    // The narrowest it can go: its longest word.
    float minContentWidth(Box& b) {
        checkIntrinsicHint(b);
        if (b.min_content >= 0) return b.min_content;
        b.min_content = std::min(intrinsicWidth(b, false), kUnbounded);
        return b.min_content;
    }

    float outerIntrinsic(Box& k, bool max_content) {
        resolveSpacing(k, 0);
        float w = max_content ? preferredWidth(k) : minContentWidth(k);
        const ComputedStyle& s = *k.style;
        if (!s.width.is_auto && !s.width.hasPercent()) {
            w = s.border_box ? std::max(0.0f, s.width.px - k.frameWidth()) : s.width.px;
            // A table is never narrower than its columns' least, whatever width it's given
            // (vim.org's sidebar, a 180px table round a 208px search form, lay over the page).
            if (k.isTable()) w = std::max(w, minContentWidth(k));
        }
        // min-width and max-width bound what it contributes, as they bound it: a link with
        // min-width wider than its content made its floated list item too narrow for it.
        // (Percentages of the unknown width count as none.)
        if (k.kind != BoxKind::Text) w = clampWidth(k, w, kUnbounded);
        // (A picture with a percentage max-width gives way in a min-content, its width
        // whatever it is: see layoutReplaced.)
        if (!max_content && (k.kind == BoxKind::Replaced || k.replaced_outer) && s.max_width.hasPercent() && measuring_cells_ == 0) w = 0;
        return w + k.frameWidth() + k.margin[Left] + k.margin[Right];
    }

    float intrinsicWidth(Box& b, bool max_content) {
        // (Measuring lays out what's in it, at other widths.)
        b.laid.valid = false;
        b.painted.reset();
        b.laid_width = b.measured_width = -1;
        // A size container's is as if there were nothing in it.
        if (b.node && b.kind == BoxKind::Block && b.style && b.style->container_type) return 0;
        if (b.style && b.style->width_keyword == ComputedStyle::WidthKeyword::None)
            if (const auto w = ratioWidth(b)) return *w;   // (aspect-ratio from a fixed height)
        // A picture's is its own size (the width it gives itself, else its natural one; a
        // percentage of no room is none): laid out as an empty inline, it was 0, and a flex
        // item's automatic minimum with it (weather.go.kr's map markers, an <img> of
        // width 24px in a flex span with no room, were 0 wide and showed no icon).
        // (So is the block round one: measured at no width, it made the picture fill that.)
        if (b.kind == BoxKind::Replaced && b.node && b.style) {
            layoutReplaced(b, max_content ? kUnbounded : 0.0f);
            return std::max(0.0f, b.width);
        }
        if (b.replaced_outer && b.kids.size() == 1 && b.kids[0]->kind == BoxKind::Replaced && b.kids[0]->node == b.node && b.style) {
            Box& r = *b.kids[0];
            r.cb_height_hint = b.cb_height_hint;   // (a percentage height's width, through its ratio)
            layoutReplaced(r, max_content ? kUnbounded : 0.0f);
            return std::max(0.0f, r.width);
        }
        if (b.isTable()) {
            const TableGrid grid = tableGrid(b);
            std::vector<float> mins, maxes;
            columnWidths(grid, mins, maxes);
            float total = 0;
            for (const float v : (max_content ? maxes : mins)) total += v;
            if (max_content) {
                // Percent columns want the table wide enough for their share: a 100% one
                // beside others, as wide as it can be.
                std::vector<float> pct(grid.columns, 0);
                for (const TableCell& c : grid.cells)
                    if (c.colspan == 1 && c.box->style->width.hasPercent()) pct[c.col] = std::max(pct[c.col], c.box->style->width.percent);
                float pct_total = 0, other_max = 0;
                for (size_t k = 0; k < grid.columns; ++k) {
                    if (pct[k] > 0) {
                        pct[k] = std::min(pct[k], 100 - pct_total);
                        pct_total += pct[k];
                        if (pct[k] > 0) total = std::max(total, maxes[k] * 100 / pct[k]);
                    } else {
                        other_max += maxes[k];
                    }
                }
                if (pct_total > 0) {
                    if (pct_total >= 100 && other_max > 0) total = std::max(total, 1e6f);
                    else if (pct_total < 100) total = std::max(total, other_max * 100 / (100 - pct_total));
                }
            }
            return total + tableSpacing(b) * static_cast<float>(mins.size() + 1);
        }
        if (b.isFlex()) {
            const bool row = !b.style->flex_column;
            const bool summed = row && (max_content || !b.style->flex_wrap);
            float total = 0;
            int items = 0;
            // A height of its own is what its items' percentage heights are of, already as
            // they're measured: a picture of height 100% is as wide as that makes it (lottecinema
            // .co.kr's age badges, an <svg> of height 100% in a 14px icon, measured 300 wide).
            const ComputedStyle& bs = *b.style;
            if (!bs.height.is_auto && !bs.height.hasPercent()) {
                const float h = std::max(0.0f, bs.border_box ? bs.height.px - b.frameHeight() : bs.height.px);
                for (auto& k : b.kids)
                    if (k->cb_height_hint < 0 && (k->kind == BoxKind::Replaced || k->replaced_outer) && k->style && k->style->height.hasPercent()) {
                        k->cb_height_hint = h;
                        k->pref_width = k->min_content = -1;
                    }
            }
            for (auto& k : b.kids) {
                if (k->outOfFlow()) continue;
                const float w = outerIntrinsic(*k, max_content);
                ++items;
                if (summed) total += w;
                else total = std::max(total, w);
            }
            // Side by side, the gaps between them count too: without them a row sized to
            // its content came out short by them, and its items shrank to fit (a label
            // with text-overflow lost its last letter).
            if (summed && items > 1) total += b.style->columnGap(0) * static_cast<float>(items - 1);
            return total;
        }
        if (b.isGrid()) return gridIntrinsicWidth(b, max_content);
        const bool inline_content = std::none_of(b.kids.begin(), b.kids.end(), [](const auto& k) { return k->inFlowBlock(); });
        float result = 0;
        if (inline_content) {
            const float saved = b.width;
            b.width = max_content ? kUnbounded : 0.0f;
            Bfc scratch;
            // Measured at no width, an inline-block's percentage width is as auto, as for the
            // whole of it: its content's (nextcloud.com's width: 100% buttons came out as
            // just their padding, and the box they're in that narrow).
            const bool outer_percent_as_auto = std::exchange(percent_as_auto_, !max_content), outer_least = std::exchange(measuring_least_, !max_content);
            (void)layoutInline(b, Flow{&scratch, 0, 0});
            measuring_least_ = outer_least;
            percent_as_auto_ = outer_percent_as_auto;
            for (const auto& f : b.fragments)
                if (f.x + f.w < kUnbounded / 2) result = std::max(result, f.x + f.w);
            if (b.inline_extent < kUnbounded / 2) result = std::max(result, b.inline_extent);
            float floats = 0;
            for (const FloatArea& f : scratch.floats) {
                if (max_content) floats += f.w;
                else floats = std::max(floats, f.w);
            }
            result = max_content ? result : std::max(result, floats);
            if (max_content) {
                // The inline content's whole span beside the floats, not its widest piece: a
                // link with its padding and margin beside a floated search bar (python.org's
                // Donate) left the bar too little room, and it went below.
                // (How far the lines reach has the left floats they're beside in it already,
                // and an inline's padding and margins: the right floats go on after.)
                float right_floats = 0;
                for (const FloatArea& f : scratch.floats)
                    if (!f.left) right_floats += f.w;
                float reach = 0;
                for (const auto& f : b.fragments)
                    if (f.x + f.w < kUnbounded / 2) reach = std::max(reach, f.x + f.w);
                if (b.inline_extent < kUnbounded / 2) reach = std::max(reach, b.inline_extent);
                result = std::max({result, reach + right_floats, floats});   // (floats alone: all of them side by side)
            }
            b.width = saved;
        } else {
            // Floats side by side; and a block after them that doesn't clear them has
            // its content beside them too (a float in an anonymous block next to one before
            // it: daum.net's service links, an icon and a label, each floated).
            float floats = 0;
            for (auto& k : b.kids) {
                if (k->outOfFlow()) continue;
                // (The floats before it are as wide as they are: a clearfix after a float,
                // fmkorea.com's headings, made a shrink-to-fit box as narrow as its padding.)
                if (k->style && k->style->clear != Clear::None) {
                    result = std::max(result, floats);
                    floats = 0;
                }
                const float w = outerIntrinsic(*k, max_content);
                if (k->floating() && max_content) floats += w;
                else result = std::max(result, w + (max_content ? floats : 0.0f));
            }
            result = std::max(result, floats);
        }
        return result;
    }

    void layoutInlineBlock(Box& b, float cb_width) {
        const ComputedStyle& s = *b.style;
        resolveSpacing(b, cb_width);
        const float frame = b.frameWidth();
        float width;
        const bool percent_as_auto_was = std::exchange(percent_as_auto_, false);   // (not for what's in it)
        const bool percent_as_auto = percent_as_auto_was && cb_width <= 0 && s.width.hasPercent();
        if (!widthIsAuto(s, cb_width) && !percent_as_auto) {
            width = s.width.resolve(cb_width);
            if (s.border_box) width -= frame;
        } else {
            // Shrink to fit (10.3.9)
            width = shrinkToFit(b, std::max(0.0f, cb_width - frame - b.margin[Left] - b.margin[Right]));
        }
        b.width = clampWidth(b, std::max(0.0f, width), cb_width);
        std::optional<float> own;
        if (!s.height.is_auto && (!s.height.hasPercent() || b.cb_height_hint >= 0)) {
            // (A percentage of its block's height, when that's definite: an inline-flex
            // `height: 100%` in an absolutely placed figure, musinsa.com's banners.)
            float h = s.height.resolve(std::max(0.0f, b.cb_height_hint));
            if (s.border_box) h -= b.frameHeight();
            own = std::max(0.0f, h);
        } else if (s.height.is_auto) {
            own = ratioHeight(b);
        }
        layoutContents(b, own, Flow{});
        percent_as_auto_ = percent_as_auto_was;
    }

    // `fill`: the content width it must be, when a block wrapping it already sized itself
    // from the same style.
    void layoutReplaced(Box& b, float cb_width, const float* fill = nullptr) {
        const ComputedStyle& s = *b.style;
        resolveSpacing(b, cb_width);
        const Node* n = b.node;
        float natural_w = 300, natural_h = 150;
        float shape = 0;   // an SVG's width over height from its viewBox, whatever its size
        bool sized_svg = false;   // an SVG with a width and height that are lengths (not "100%")
        bool have_natural = true;
        if (n->isHtml("img")) {
            have_natural = false;
            const std::optional<std::string> chosen = imgSource(b);
            const std::string* src = chosen ? &*chosen : nullptr;
            if (src && images_) {
                if (const auto size = images_->imageSize(*src)) {
                    natural_w = size->first;
                    natural_h = size->second;
                    have_natural = true;
                } else if (const auto ratio = images_->imageRatio(*src); ratio && *ratio > 0) {
                    // A shape but no size: its shape kept, whatever room it has (positioned,
                    // height: 24px, it was 0 wide: docker.com's logos); as wide as there's room
                    // for, as an inline <svg> is, when that's known.
                    shape = *ratio;
                    if (cb_width < kUnbounded / 2) {
                        natural_w = std::max(0.0f, cb_width - b.frameWidth() - b.margin[Left] - b.margin[Right]);
                        natural_h = natural_w / *ratio;
                        have_natural = true;
                    }
                }
            }
            if (!have_natural) {
                natural_w = natural_h = 0;
                if (!b.alt.empty() && !(src && images_ && images_->imageLoading(*src))) {
                    const FontSpec f = fontOf(s);
                    natural_w = text_.width(b.alt, f);
                    natural_h = lineHeightOf(s);
                }
            }
        } else if (n->isHtml("video")) {
            // Its frames' size; before them, its poster's.
            if (images_) {
                std::optional<std::pair<float, float>> size = images_->imageSize(videoSource(n));
                if (const std::string* poster = n->attr("poster"); !size && poster && !poster->empty()) size = images_->imageSize(*poster);
                if (size) {
                    natural_w = size->first;
                    natural_h = size->second;
                }
            }
        } else if (n->ns == Namespace::Svg && n->name == "svg") {
            const auto size_attr = [n](const char* name) -> std::optional<float> {
                const std::string* v = n->attr(name);
                if (!v) return std::nullopt;
                char* end = nullptr;
                const float got = std::strtof(v->c_str(), &end);
                if (end == v->c_str() || got < 0 || got > kMaxCoord || (*end != '\0' && std::string_view(end) != "px")) return std::nullopt;
                return got;
            };
            const std::optional<float> attr_w = size_attr("width"), attr_h = size_attr("height");
            float ratio = 0;   // width over height, if there's a viewBox to say
            if (const std::string* box = n->attr("viewBox")) {
                std::string text = *box;
                std::replace(text.begin(), text.end(), ',', ' ');
                float vb[4] = {0, 0, 0, 0};
                const char* p = text.c_str();
                bool ok = true;
                for (float& value : vb) {
                    char* end = nullptr;
                    value = std::strtof(p, &end);
                    ok = ok && end != p;
                    p = end;
                }
                if (ok && vb[2] > 0 && vb[3] > 0) ratio = vb[2] / vb[3];
            }
            shape = ratio;
            sized_svg = attr_w && attr_h;
            if (attr_w && attr_h) {
                natural_w = *attr_w;
                natural_h = *attr_h;
            } else if (attr_w) {
                natural_w = *attr_w;
                natural_h = ratio > 0 ? *attr_w / ratio : 150;
            } else if (attr_h) {
                natural_h = *attr_h;
                natural_w = ratio > 0 ? *attr_h * ratio : 300;
            } else if (ratio > 0 && cb_width < kUnbounded / 2) {
                // No size of its own, only a shape: as wide as there's room for.
                natural_w = std::max(0.0f, cb_width - b.frameWidth() - b.margin[Left] - b.margin[Right]);
                natural_h = natural_w / ratio;
            }
        } else if (n->isHtml("input")) {
            const std::string* ty = n->attr("type");
            if (ty && (*ty == "checkbox" || *ty == "radio")) {
                natural_w = natural_h = 13;
                b.last_baseline = 13;   // its bottom edge sits on the baseline
            } else if (controlKind(n) == ControlKind::Range) {
                natural_w = 129;
                natural_h = 16;
                b.last_baseline = 13;   // (its middle about where small letters' is)
            } else if (controlKind(n) == ControlKind::Color) {
                natural_w = 44;
                natural_h = 23;
            } else if (controlKind(n) == ControlKind::File) {
                // As wide as 34 digits, its button among them, as Chromium's; on the line by its words.
                const FontSpec font = fontOf(s);
                natural_w = std::max(std::ceil(34 * text_.width("0", font)), fileButtonWidth(font));
                natural_h = lineHeightOf(s) + 6;
                b.last_baseline = 3 + (lineHeightOf(s) - text_.ascent(font) - text_.descent(font)) / 2 + text_.ascent(font);
            } else {
                // A browser's size="20" default: 20 average characters.
                float chars = 20;
                if (const std::string* size = n->attr("size")) {
                    const float v = std::strtof(size->c_str(), nullptr);
                    if (v > 0 && v < 10000) chars = v;
                }
                const FontSpec font = fontOf(s);
                // That many average letters, and the rest of one as wide as the font's widest
                // (Chromium's; llvm.org's size=11 search box was 17px narrow).
                if (const float avg = text_.averageCharWidth(font); avg > 0)
                    natural_w = std::ceil(avg * chars + std::max(0.0f, text_.maxCharWidth(font) - avg) - 0.01f);
                else
                    natural_w = chars * s.font_size * 0.7425f;
                natural_h = lineHeightOf(s);
                b.last_baseline = text_.ascent(font) + (natural_h - text_.ascent(font) - text_.descent(font)) / 2;
                const std::string shown = controlText(n);
                if (ty && (*ty == "submit" || *ty == "button" || *ty == "reset"))
                    natural_w = text_.width(shown.empty() ? "Submit" : shown, fontOf(s));
            }
        } else if (n->isHtml("textarea")) {
            float columns = 20;
            natural_h = lineHeightOf(s) * 2;
            if (const std::string* rows = n->attr("rows")) {
                const float v = std::strtof(rows->c_str(), nullptr);
                if (v > 0 && v < 10000) natural_h = lineHeightOf(s) * v;
            }
            if (const std::string* cols = n->attr("cols")) {
                const float v = std::strtof(cols->c_str(), nullptr);
                if (v > 0 && v < 10000) columns = v;
            }
            // And its scroll bar's room, there or not (Chromium's).
            const float avg = text_.averageCharWidth(fontOf(s));
            natural_w = avg > 0 ? std::ceil(avg * columns - 0.01f) + 15 : columns * s.font_size * 0.73f;
        } else if (n->isHtml("select")) {
            const FontSpec font = fontOf(s);
            float widest = 0;
            for (const Node* o : optionsOf(n)) widest = std::max(widest, text_.width(optionLabel(o), font));
            // The arrow's room, and a little height: not when the page draws its own (appearance:
            // none, as Chromium has it; rust-lang.org's language menu, 20px too wide, pushed its
            // page down a line).
            natural_w = widest + (s.appearance_none ? 0 : 20);
            natural_h = lineHeightOf(s) + (s.appearance_none ? 0 : 2);
            b.last_baseline = text_.ascent(font) + (natural_h - text_.ascent(font) - text_.descent(font)) / 2;
        } else if (n->isHtml("progress") || n->isHtml("meter")) {
            natural_w = 160;
            natural_h = 16;
        }
        const bool has_w = fill || !widthIsAuto(s, cb_width);
        const bool has_h = !s.height.is_auto && (!s.height.hasPercent() || b.cb_height_hint >= 0);
        float w = natural_w, h = natural_h;
        if (fill) {
            w = *fill;
        } else if (has_w) {
            w = s.width.resolve(cb_width);
            if (s.border_box) w -= b.frameWidth();
        }
        if (has_h) {
            h = s.height.resolve(std::max(0.0f, b.cb_height_hint));
            if (s.border_box) h -= b.frameHeight();
        }
        // Only pictures keep their shape: a text field made wider doesn't get taller.
        // (An <iframe>, <embed> or <object> is 300 by 150 by default but has no shape of its
        // own: given a width, it's still 150 tall. hankyung.com's 970px-wide ad frame came
        // out 485 tall.)
        const bool has_ratio = !(n->isHtml("input") || n->isHtml("textarea") || n->isHtml("select") || n->isHtml("progress") || n->isHtml("meter") ||
                                 n->isHtml("iframe") || n->isHtml("embed") || n->isHtml("object"));
        float ratio = !has_ratio ? 0 : shape > 0 && !sized_svg ? shape
                                      : (natural_w > 0 && natural_h > 0) ? natural_w / natural_h : 0;
        // aspect-ratio: the page's shape instead (under `auto`, only for one with none of
        // its own yet: an image still coming).
        if (s.aspect_ratio > 0 && !(s.aspect_auto && have_natural && ratio > 0)) {
            ratio = s.aspect_ratio;
            if (!has_w && !has_h) h = w / ratio;
        }
        if (has_w && !has_h && ratio > 0) h = w / ratio;
        if (has_h && !has_w && ratio > 0) w = h * ratio;
        const float auto_w = w;
        w = fill ? std::max(0.0f, w) : clampWidth(b, std::max(0.0f, w), cb_width);
        // A percentage max-width of no room at all is none of it: so a picture with max-width:
        // 100% gives way in its box's min-content, as Chrome has it (CSS Sizing's compressible
        // replaced elements; debian.org's logo made its flex column 80px wider than its twin's,
        // and the picture with it). Not in a table cell's, which keeps it whole, as Chrome does.
        if (!fill && cb_width == 0 && s.max_width.hasPercent() && measuring_cells_ == 0) w = 0;
        // max-width: 100% on an image keeps its shape.
        if (w != auto_w && !has_h && ratio > 0) h = w / ratio;
        // min-height and max-height, a percentage when its block's height is known; a picture
        // whose width is auto keeps its shape (10.4's table: numpy.org's logo, max-height:
        // .8em, was as large as it had room for).
        {
            const float extra = s.border_box ? b.frameHeight() : 0;
            const auto known = [&b](const Length& l) { return !l.hasPercent() || b.cb_height_hint >= 0; };
            const float of = std::max(0.0f, b.cb_height_hint);
            float bounded = std::max(0.0f, h);
            if (!s.max_height.is_auto && known(s.max_height)) bounded = std::min(bounded, std::max(0.0f, s.max_height.resolve(of) - extra));
            if (!s.min_height.is_auto && known(s.min_height)) bounded = std::max(bounded, std::max(0.0f, s.min_height.resolve(of) - extra));
            if (bounded != h) {
                h = bounded;
                if (!has_w && ratio > 0 && w > 0) w = clampWidth(b, h * ratio, cb_width);
            }
        }
        b.width = w;
        b.height = std::max(0.0f, h);
    }

    // ── Tables ────────────────────────────────────────────────────────────────

    struct TableCell {
        Box* box;
        size_t row, col, rowspan, colspan;
    };

    struct TableRowInfo {
        Box* box;
        Box* group;
    };

    struct TableGrid {
        std::vector<TableCell> cells;
        std::vector<TableRowInfo> rows;
        size_t columns = 0;
        float spacing = 0;
        bool fixed = false;
    };

    static size_t spanOf(const Box& cell, const char* name, size_t limit) {
        if (!cell.node) return 1;
        const std::string* v = cell.node->attr(name);
        if (!v) return 1;
        const long n = std::strtol(v->c_str(), nullptr, 10);
        return n >= 1 ? std::min(static_cast<size_t>(n), limit) : 1;
    }

    static float tableSpacing(const Box& t) { return t.style->border_collapse ? 0 : t.style->border_spacing; }

    TableGrid tableGrid(Box& t) {
        TableGrid grid;
        grid.fixed = t.style->table_fixed && !t.style->width.is_auto;
        grid.spacing = tableSpacing(t);
        // Header groups go first and footers last, wherever they were written.
        std::vector<Box*> groups;
        const auto groupRank = [](const Box& g) {
            if (!g.node) return 1;
            return g.node->isHtml("thead") ? 0 : g.node->isHtml("tfoot") ? 2 : 1;
        };
        for (int rank = 0; rank < 3; ++rank)
            for (auto& g : t.kids)
                if (g->display() == Display::TableRowGroup && groupRank(*g) == rank) groups.push_back(g.get());
        std::vector<size_t> open_until;   // per column: the row a rowspan runs to
        for (Box* g : groups) {
            const size_t first_row = grid.rows.size();
            size_t group_rows = 0;
            for (auto& r : g->kids)
                if (r->display() == Display::TableRow) ++group_rows;
            for (auto& r : g->kids) {
                if (r->display() != Display::TableRow) continue;
                const size_t row = grid.rows.size();
                grid.rows.push_back({r.get(), g});
                size_t col = 0;
                for (auto& c : r->kids) {
                    if (c->display() != Display::TableCell) continue;
                    while (col < open_until.size() && open_until[col] > row) ++col;
                    const size_t colspan = spanOf(*c, "colspan", kMaxTableColumns);
                    const size_t rowspan = spanOf(*c, "rowspan", first_row + group_rows - row);
                    if (col + colspan > kMaxTableColumns) break;
                    if (open_until.size() < col + colspan) open_until.resize(col + colspan, 0);
                    for (size_t k = col; k < col + colspan; ++k) open_until[k] = row + rowspan;
                    grid.cells.push_back({c.get(), row, col, rowspan, colspan});
                    col += colspan;
                }
            }
            open_until.assign(open_until.size(), 0);   // rowspans end with their group
        }
        grid.columns = open_until.size();
        return grid;
    }

    void columnWidths(const TableGrid& grid, std::vector<float>& mins, std::vector<float>& maxes) {
        mins.assign(grid.columns, 0);
        maxes.assign(grid.columns, 0);
        const auto frameOf = [](Box& c) {
            resolveSpacing(c, 0);
            return c.frameWidth();
        };
        for (int pass = 0; pass < 2; ++pass) {   // single-column cells first, then spans
            for (const TableCell& c : grid.cells) {
                if ((pass == 0) != (c.colspan == 1)) continue;
                Box& box = *c.box;
                const float frame = frameOf(box);
                const ComputedStyle& s = *box.style;
                ++measuring_cells_;
                float min_w = minContentWidth(box) + frame;
                --measuring_cells_;
                float max_w = preferredWidth(box) + frame;
                // A width is what the column would like, not its least: squeezed, it goes
                // down to its content's width (Chrome, standards and quirks alike).
                if (!s.width.is_auto && !s.width.hasPercent()) {
                    const float spec = s.width.px + (s.border_box ? 0 : frame);
                    max_w = std::max(min_w, spec);
                }
                max_w = std::max(max_w, min_w);
                if (c.colspan == 1) {
                    mins[c.col] = std::max(mins[c.col], min_w);
                    maxes[c.col] = std::max(maxes[c.col], max_w);
                } else {
                    // A span also has the spacing between its columns to use.
                    float have_min = grid.spacing * static_cast<float>(c.colspan - 1), have_max = have_min;
                    for (size_t k = c.col; k < c.col + c.colspan; ++k) {
                        have_min += mins[k];
                        have_max += maxes[k];
                    }
                    const float n = static_cast<float>(c.colspan);
                    if (min_w > have_min)
                        for (size_t k = c.col; k < c.col + c.colspan; ++k) mins[k] += (min_w - have_min) / n;
                    if (max_w > have_max)
                        for (size_t k = c.col; k < c.col + c.colspan; ++k) maxes[k] += (max_w - have_max) / n;
                }
            }
        }
        for (size_t k = 0; k < grid.columns; ++k) maxes[k] = std::max(maxes[k], mins[k]);
    }

    // From the top of its content box to its first line's baseline, through the blocks
    // in it, if it has a line.
    static std::optional<float> firstBaseline(const Box& b, int depth = 0) {
        if (!b.fragments.empty()) return b.fragments.front().baseline;
        if (depth > 64 || b.isTable()) return std::nullopt;
        for (const auto& k : b.kids) {
            if (!k->inFlowBlock() || k->collapses_through) continue;
            if (const std::optional<float> in = firstBaseline(*k, depth + 1)) return k->y + k->border[Top] + k->padding[Top] + *in;
        }
        return std::nullopt;
    }

    void layoutTable(Box& t, std::optional<float> own_height) {
        // What's positioned right in it, its row groups or rows takes no part in the grid
        // (and had no size, nor anything in it shown).
        const auto positionedIn = [&](Box& in) {
            for (auto& k : in.kids)
                if (k->outOfFlow()) {
                    k->static_x = k->static_y = 0;
                    layoutOutOfFlow(*k, t.width);
                }
        };
        positionedIn(t);
        for (auto& g : t.kids) {
            if (g->display() != Display::TableRowGroup) continue;
            positionedIn(*g);
            for (auto& row : g->kids)
                if (row->display() == Display::TableRow) positionedIn(*row);
        }
        TableGrid grid = tableGrid(t);
        const float spacing = tableSpacing(t);
        const float gaps = spacing * static_cast<float>(grid.columns + 1);
        std::vector<float> mins, maxes;
        columnWidths(grid, mins, maxes);
        std::vector<float> widths(grid.columns, 0);
        float inner = std::max(0.0f, t.width - gaps);

        // Percent widths are honoured first.
        std::vector<float> percent(grid.columns, 0);
        for (const TableCell& c : grid.cells)
            if (c.colspan == 1 && c.box->style->width.hasPercent())
                percent[c.col] = std::max(percent[c.col], c.box->style->width.percent);

        // At most 100% between them, the first ones first.
        float pct_left = 100;
        for (size_t k = 0; k < grid.columns; ++k) {
            percent[k] = std::min(percent[k], pct_left);
            pct_left -= percent[k];
        }
        float sum_min = 0, sum_max = 0, reserved = 0;
        for (size_t k = 0; k < grid.columns; ++k) {
            if (percent[k] > 0) {
                widths[k] = std::max(mins[k], percent[k] * inner / 100);
                reserved += widths[k];
            } else {
                sum_min += mins[k];
                sum_max += maxes[k];
            }
        }
        // The other columns at their least still fit: percent columns give way, by their
        // percentages (a 100% cell beside a fixed one: the fixed one at its content's width).
        if (!grid.fixed && reserved > 0 && reserved + sum_min > inner) {
            float excess = reserved + sum_min - inner;
            float give_total = 0;
            for (size_t k = 0; k < grid.columns; ++k)
                if (percent[k] > 0) give_total += percent[k];
            for (size_t k = 0; k < grid.columns && give_total > 0; ++k) {
                if (percent[k] <= 0) continue;
                const float cut = std::min(widths[k] - mins[k], excess * percent[k] / give_total);
                widths[k] -= std::max(0.0f, cut);
            }
            reserved = 0;
            for (size_t k = 0; k < grid.columns; ++k)
                if (percent[k] > 0) reserved += widths[k];
        }
        const float rest = std::max(0.0f, inner - reserved);
        if (grid.fixed) {
            // Fixed layout: the first row decides, content doesn't.
            float claimed = 0;
            size_t unclaimed = 0;
            std::vector<bool> set(grid.columns, false);
            for (const TableCell& c : grid.cells) {
                if (c.row != 0) continue;
                const ComputedStyle& s = *c.box->style;
                if (!s.width.is_auto && c.colspan == 1) {
                    resolveSpacing(*c.box, inner);
                    widths[c.col] = s.width.resolve(inner) + (s.border_box ? 0 : c.box->frameWidth());
                    claimed += widths[c.col];
                    set[c.col] = true;
                }
            }
            for (size_t k = 0; k < grid.columns; ++k) unclaimed += set[k] ? 0 : 1;
            for (size_t k = 0; k < grid.columns; ++k)
                if (!set[k]) widths[k] = std::max(0.0f, inner - claimed) / static_cast<float>(unclaimed);
        } else {
            // Columns a cell gives a fixed width: more room goes to the others first.
            std::vector<bool> fixed_col(grid.columns, false);
            for (const TableCell& c : grid.cells)
                if (c.colspan == 1 && !c.box->style->width.is_auto && !c.box->style->width.hasPercent()) fixed_col[c.col] = true;
            float auto_max = 0;
            size_t auto_cols = 0;
            for (size_t k = 0; k < grid.columns; ++k)
                if (percent[k] <= 0 && !fixed_col[k]) {
                    auto_max += maxes[k];
                    ++auto_cols;
                }
            for (size_t k = 0; k < grid.columns; ++k) {
                if (percent[k] > 0) continue;
                if (rest >= sum_max && auto_cols > 0) {
                    // More room than wanted: a table given a width spreads it over its
                    // auto columns.
                    if (fixed_col[k]) {
                        widths[k] = maxes[k];
                    } else {
                        const float share = auto_max > 0 ? maxes[k] / auto_max : 1.0f / static_cast<float>(auto_cols);
                        widths[k] = maxes[k] + share * (rest - sum_max);
                    }
                } else if (rest >= sum_max) {
                    const float share = sum_max > 0 ? maxes[k] / sum_max : 1.0f / static_cast<float>(grid.columns);
                    widths[k] = maxes[k] + share * (rest - sum_max);
                } else if (rest > sum_min) {
                    // Each at its least, then the fixed ones toward their widths, then
                    // what's left to the auto ones (Chrome: a long text beside a 200px
                    // cell gives way to it).
                    float fixed_want = 0, auto_want = 0;
                    for (size_t j = 0; j < grid.columns; ++j) {
                        if (percent[j] > 0) continue;
                        (fixed_col[j] ? fixed_want : auto_want) += maxes[j] - mins[j];
                    }
                    const float spare = rest - sum_min;
                    const float to_fixed = std::min(spare, fixed_want);
                    const float to_auto = std::min(spare - to_fixed, auto_want);
                    if (fixed_col[k]) widths[k] = mins[k] + (fixed_want > 0 ? (maxes[k] - mins[k]) * to_fixed / fixed_want : 0);
                    else widths[k] = mins[k] + (auto_want > 0 ? (maxes[k] - mins[k]) * to_auto / auto_want : 0);
                } else {
                    widths[k] = mins[k];
                }
            }
            // Room still over and no auto column to take it: the columns given a width
            // take it, by their widths, else the percentage ones, by their percentages
            // (Chromium's; inkscape.org's four `width: 1%` cards stayed narrow in a
            // full-width table, and a 600px table's 10% and 20% cells at 60 and 120).
            float taken = 0;
            for (const float w : widths) taken += w;
            const float over = inner - taken;
            if (over > 0.01f && auto_cols == 0) {
                float fixed_sum = 0, pct_sum = 0;
                for (size_t k = 0; k < grid.columns; ++k) {
                    if (fixed_col[k] && percent[k] <= 0) fixed_sum += widths[k];
                    if (percent[k] > 0) pct_sum += percent[k];
                }
                for (size_t k = 0; k < grid.columns; ++k) {
                    if (fixed_sum > 0) {
                        if (fixed_col[k] && percent[k] <= 0) widths[k] += over * widths[k] / fixed_sum;
                    } else if (pct_sum > 0 && percent[k] > 0) {
                        widths[k] += over * percent[k] / pct_sum;
                    }
                }
            }
        }
        float used = gaps;
        for (const float w : widths) used += w;
        t.width = std::max(t.width, used);

        std::vector<float> col_x(grid.columns + 1, spacing);
        for (size_t k = 0; k < grid.columns; ++k) col_x[k + 1] = col_x[k] + widths[k] + spacing;

        // Cells at their column widths, which tells each row its height.
        std::vector<float> row_h(grid.rows.size(), 0);
        for (TableRowInfo& r : grid.rows) {
            const ComputedStyle& s = *r.box->style;
            if (!s.height.is_auto && !s.height.hasPercent())
                row_h[static_cast<size_t>(&r - grid.rows.data())] = s.height.px;
        }
        for (const TableCell& c : grid.cells) {
            Box& box = *c.box;
            resolveSpacing(box, t.width);
            box.width = std::max(0.0f, col_x[c.col + c.colspan] - col_x[c.col] - spacing - box.frameWidth());
            layoutContents(box, std::nullopt, Flow{});
            const ComputedStyle& s = *box.style;
            if (!s.height.is_auto && !s.height.hasPercent()) {
                const float spec = s.height.px - (s.border_box ? box.frameHeight() : 0);
                box.height = std::max(box.height, spec);
            }
        }
        // vertical-align: baseline (the default for <td>s from the sheet, `baseline` itself
        // being the initial value): the first lines of a row's baseline cells line up, those
        // standing higher moved down, the row as tall as that takes (nginx.org's news, each
        // item's text level with its date's, padded down 12px).
        {
            std::vector<float> row_baseline(grid.rows.size(), -1);
            std::vector<float> cell_baseline(grid.cells.size(), -1);
            for (size_t i = 0; i < grid.cells.size(); ++i) {
                const Box& box = *grid.cells[i].box;
                if (box.style->vertical_align != VerticalAlign::Baseline) continue;
                const std::optional<float> first = firstBaseline(box);
                cell_baseline[i] = box.border[Top] + box.padding[Top] + (first ? *first : box.height);
                row_baseline[grid.cells[i].row] = std::max(row_baseline[grid.cells[i].row], cell_baseline[i]);
            }
            for (size_t i = 0; i < grid.cells.size(); ++i) {
                if (cell_baseline[i] < 0) continue;
                const float down = row_baseline[grid.cells[i].row] - cell_baseline[i];
                if (down > 0.01f) grid.cells[i].box->padding[Top] += down;
            }
        }
        for (const TableCell& c : grid.cells)
            if (c.rowspan == 1) row_h[c.row] = std::max(row_h[c.row], c.box->outerHeight());
        for (const TableCell& c : grid.cells) {
            if (c.rowspan == 1) continue;
            float have = spacing * static_cast<float>(c.rowspan - 1);
            for (size_t k = c.row; k < c.row + c.rowspan; ++k) have += row_h[k];
            if (c.box->outerHeight() > have) row_h[c.row + c.rowspan - 1] += c.box->outerHeight() - have;
        }

        // Caption, then rows (and one of caption-side: bottom).
        float y = 0;
        const auto captions = [&](bool bottom, float& y) {
        for (auto& k : t.kids) {
            if (k->display() != Display::TableCaption || k->style->caption_bottom != bottom) continue;
            resolveSpacing(*k, t.width);
            k->width = std::max(0.0f, t.width - k->frameWidth() - k->margin[Left] - k->margin[Right]);
            layoutContents(*k, std::nullopt, Flow{});
            k->x = k->margin[Left];
            k->y = y + k->margin[Top];
            y += k->outerHeight() + k->margin[Top] + k->margin[Bottom];
        }
        };
        captions(false, y);
        float rows_total = spacing;
        for (const float h : row_h) rows_total += h + spacing;
        if (own_height && *own_height > y + rows_total && !row_h.empty()) {
            const float extra = (*own_height - y - rows_total) / static_cast<float>(row_h.size());
            for (float& h : row_h) h += extra;
            rows_total = *own_height - y;
        }

        std::vector<float> row_y(grid.rows.size(), 0);
        float cursor = y + spacing;
        for (size_t i = 0; i < grid.rows.size(); ++i) {
            row_y[i] = cursor;
            cursor += row_h[i] + spacing;
        }

        // Rows sit in their groups, and cells in their rows.
        const float inner_width = t.width - spacing * 2;
        for (size_t i = 0; i < grid.rows.size(); ++i) {
            Box& row = *grid.rows[i].box;
            Box& group = *grid.rows[i].group;
            if (i == 0 || grid.rows[i - 1].group != &group) {
                group.x = spacing;
                group.y = row_y[i];
                group.width = inner_width;
                group.height = 0;
                for (size_t j = i; j < grid.rows.size() && grid.rows[j].group == &group; ++j)
                    group.height = row_y[j] + row_h[j] - row_y[i];
            }
            row.x = 0;
            row.y = row_y[i] - group.y;
            row.width = inner_width;
            row.height = row_h[i];
        }
        // Groups with no rows take no room.
        for (auto& g : t.kids)
            if (g->display() == Display::TableRowGroup && g->kids.empty()) g->height = 0;

        for (const TableCell& c : grid.cells) {
            Box& box = *c.box;
            float span_h = spacing * static_cast<float>(c.rowspan - 1);
            for (size_t k = c.row; k < c.row + c.rowspan; ++k) span_h += row_h[k];
            const float content_h = box.height;
            const float room = std::max(0.0f, span_h - box.frameHeight() - content_h);
            // vertical-align moves the content, not the cell.
            const VerticalAlign va = box.style->vertical_align;
            const float above = va == VerticalAlign::Middle ? room / 2 : va == VerticalAlign::Bottom ? room : 0;
            box.padding[Top] += above;
            box.padding[Bottom] += room - above;
            box.x = col_x[c.col] - spacing;
            box.y = 0;
        }

        t.height = clampCoord(std::max(cursor, y + rows_total));
        if (grid.rows.empty()) t.height = y;
        if (own_height) t.height = std::max(t.height, *own_height);
        captions(true, t.height);
    }

    // ── Flexbox ───────────────────────────────────────────────────────────────

    struct FlexItem {
        Box* box;
        float base = 0;        // flex base size, content box
        float min_main = 0, max_main = kMaxCoord;
        float main = 0;        // resolved, content box
        float frame_main = 0;  // padding, border and margins along the main axis
        float frame_cross = 0;
        bool frozen = false;
        float cross_outer = 0;
    };

    // Lays out a flex item at a given content width, and height if it's fixed.
    void layoutItem(Box& k, float width, std::optional<float> height) {
        k.width = std::max(0.0f, width);
        if (!height && k.style->height.is_auto) height = ratioHeight(k);
        layoutContents(k, height, Flow{});
    }

    // aspect-ratio: an auto width from a fixed height (content box), in the box box-sizing names.
    std::optional<float> ratioWidth(const Box& b) const {
        const ComputedStyle& s = *b.style;
        if (s.aspect_ratio <= 0 || b.kind == BoxKind::Replaced || !s.width.is_auto || s.height.is_auto || s.height.hasPercent()) return std::nullopt;
        if (s.border_box) return std::max(0.0f, s.height.px * s.aspect_ratio - b.frameWidth());
        return std::max(0.0f, s.height.px * s.aspect_ratio);
    }
    // aspect-ratio: an auto height from the width, in the box box-sizing names. (Not a
    // picture's: one with a size of its own keeps it under `auto <ratio>`.)
    std::optional<float> ratioHeight(const Box& b) const {
        const ComputedStyle& s = *b.style;
        if (s.aspect_ratio <= 0 || b.kind == BoxKind::Replaced) return std::nullopt;
        if (s.border_box) return std::max(0.0f, (b.width + b.frameWidth()) / s.aspect_ratio - b.frameHeight());
        return std::max(0.0f, b.width / s.aspect_ratio);
    }

    std::optional<float> specifiedHeight(const Box& k, std::optional<float> cb_height) const {
        const ComputedStyle& s = *k.style;
        if (s.height.is_auto || (s.height.hasPercent() && !cb_height)) return std::nullopt;
        float h = s.height.resolve(cb_height.value_or(0));
        if (s.border_box) h -= k.frameHeight();
        return std::max(0.0f, h);
    }

    // A picture with a shape but no size (an SVG with only a viewBox) and no width or height
    // given: as a flex item, as wide as the row has room for, within its own limits.
    std::optional<float> shapeOnlyWidth(Box& k, float room) {
        Box* r = k.kind == BoxKind::Replaced ? &k : k.replaced_outer && k.kids.size() == 1 && k.kids[0]->kind == BoxKind::Replaced ? k.kids[0].get() : nullptr;
        if (!r || !r->node || !r->node->isHtml("img") || !images_ || !r->style->width.is_auto || !r->style->height.is_auto) return std::nullopt;
        const std::optional<std::string> src = imgSource(*r);
        if (!src || images_->imageSize(*src) || images_->imageRatio(*src).value_or(0) <= 0) return std::nullopt;
        r->cb_height_hint = k.cb_height_hint;
        layoutReplaced(*r, room);
        return r->width;
    }

    void layoutFlex(Box& c, std::optional<float> own_height) {
        const ComputedStyle& s = *c.style;
        const bool row = !s.flex_column;
        const float column_gap = s.columnGap(c.width);
        const float row_gap = s.rowGap(own_height.value_or(0));
        const float gap_main = row ? column_gap : row_gap;
        const float gap_cross = row ? row_gap : column_gap;
        const std::optional<float> main_avail = row ? std::optional<float>(c.width) : own_height;
        const std::optional<float> cross_avail = row ? own_height : std::optional<float>(c.width);

        std::vector<FlexItem> items;
        for (auto& kp : c.kids) {
            if (kp->outOfFlow()) {
                kp->static_y = 0;
                layoutOutOfFlow(*kp, c.width);
                continue;
            }
            FlexItem it;
            it.box = kp.get();
            items.push_back(it);
        }
        std::stable_sort(items.begin(), items.end(), [](const FlexItem& a, const FlexItem& b) { return a.box->style->order < b.box->style->order; });

        for (FlexItem& it : items) {
            Box& k = *it.box;
            const ComputedStyle& ks = *k.style;
            resolveSpacing(k, c.width);
            it.frame_main = row ? k.frameWidth() + k.margin[Left] + k.margin[Right] : k.frameHeight() + k.margin[Top] + k.margin[Bottom];
            it.frame_cross = row ? k.frameHeight() + k.margin[Top] + k.margin[Bottom] : k.frameWidth() + k.margin[Left] + k.margin[Right];
            const float box_extra = ks.border_box ? (row ? k.frameWidth() : k.frameHeight()) : 0;
            const Length& main_size = row ? ks.width : ks.height;
            const Length& min_size = row ? ks.min_width : ks.min_height;
            const Length& max_size = row ? ks.max_width : ks.max_height;
            const float base_for_percent = main_avail.value_or(0);
            bool shape_only = false;

            if (!ks.flex_basis.is_auto && (!ks.flex_basis.hasPercent() || main_avail)) {
                it.base = ks.flex_basis.resolve(base_for_percent) - box_extra;
            } else if (!main_size.is_auto && (!main_size.hasPercent() || main_avail)) {
                it.base = main_size.resolve(base_for_percent) - box_extra;
            } else if (row && ratioWidth(k)) {
                // aspect-ratio and a definite height: the width it makes (theverge.com's
                // thumbnails, whose only content is an absolutely positioned picture).
                it.base = *ratioWidth(k);
            } else if (const auto shaped = row ? shapeOnlyWidth(k, c.width) : std::nullopt) {
                it.base = *shaped;   // (numpy.org's logo, beside its name)
                shape_only = true;
            } else if (row) {
                it.base = preferredWidth(k);
            } else {
                // A column's base size is the height at the width it will get.
                const float width = columnItemWidth(c, it);
                layoutItem(k, width, std::nullopt);
                it.base = k.height;
            }
            it.base = std::max(0.0f, it.base);
            // Automatic minimum: an item doesn't shrink below its content, unless it says how far.
            if (!min_size.is_auto) {
                it.min_main = std::max(0.0f, min_size.resolve(base_for_percent) - box_extra);
            } else if (row && ks.min_width_keyword != ComputedStyle::WidthKeyword::None) {
                // min-width: max-content and the like, as the keyword says (nixos.org's
                // download buttons, flex: 0 on one line, not wrapped to their narrowest).
                switch (ks.min_width_keyword) {
                    case ComputedStyle::WidthKeyword::MinContent: it.min_main = minContentWidth(k); break;
                    case ComputedStyle::WidthKeyword::MaxContent: it.min_main = preferredWidth(k); break;
                    default: {
                        const float room = main_avail ? *main_avail - it.frame_main : kUnbounded;
                        it.min_main = std::min(preferredWidth(k), std::max(minContentWidth(k), room));
                    }
                }
            } else if (shape_only) {
                it.min_main = it.base;
            } else if (row && !ks.overflow_clip) {
                it.min_main = minContentWidth(k);
                if (const auto w = ratioWidth(k)) it.min_main = std::max(it.min_main, *w);   // (its content size suggestion, through the ratio)
                // No more than the size it gives itself, a percentage too when there's a
                // width for it (velog's width:100% wrapper round a grid of % columns).
                if (!main_size.is_auto && (!main_size.hasPercent() || main_avail))
                    it.min_main = std::min(it.min_main, std::max(0.0f, main_size.resolve(base_for_percent) - box_extra));
                // Nor more than its max-width (chosun.com's max-width: 100% columns round a
                // slider's long row were the row's width, and the page three times as wide).
                if (!max_size.is_auto && (!max_size.hasPercent() || main_avail))
                    it.min_main = std::min(it.min_main, std::max(0.0f, max_size.resolve(base_for_percent) - box_extra));
            } else if (!row && !ks.overflow_clip) {
                // Its content height, whatever its basis (flex: 1 on a page's <main> mustn't
                // squash it to nothing); no more than a height it gives itself.
                float content = it.base;   // measured above when the basis came from content
                if (!ks.flex_basis.is_auto || !main_size.is_auto) {
                    layoutItem(k, columnItemWidth(c, it), std::nullopt);
                    content = k.height;
                }
                it.min_main = content;
                if (!main_size.is_auto && !main_size.hasPercent()) it.min_main = std::min(it.min_main, std::max(0.0f, main_size.px - box_extra));
                if (!max_size.is_auto && !max_size.hasPercent()) it.min_main = std::min(it.min_main, std::max(0.0f, max_size.px - box_extra));
            }
            if (!max_size.is_auto) it.max_main = std::max(0.0f, max_size.resolve(base_for_percent) - box_extra);
            if (it.max_main < it.min_main) it.max_main = it.min_main;
        }

        // Lines
        std::vector<std::vector<FlexItem*>> lines;
        // Where lines break: the main size, or a column's max-height where its height isn't
        // definite (donga.com's sections and side column: column wrap, max-height set from
        // what's in them; it was one long column).
        std::optional<float> wrap_at = main_avail;
        if (!wrap_at && !row && s.flex_wrap) {
            const float frame = s.border_box ? c.frameHeight() : 0;
            if (!s.max_height.is_auto && !s.max_height.hasPercent()) wrap_at = std::max(0.0f, s.max_height.px - frame);
            else if (c.percent_max_h >= 0) wrap_at = std::max(0.0f, c.percent_max_h - frame);
        }
        if (s.flex_wrap && wrap_at) {
            std::vector<FlexItem*> line;
            float used = 0;
            for (FlexItem& it : items) {
                const float hyp = std::clamp(it.base, it.min_main, it.max_main) + it.frame_main;
                // A hair over is rounding, not overflow: a wrapping box as wide as its items'
                // max-content (nature.com's header menu) summed them in another order.
                if (!line.empty() && used + gap_main + hyp > *wrap_at + 0.01f) {
                    lines.push_back(std::move(line));
                    line.clear();
                    used = 0;
                }
                used += (line.empty() ? 0 : gap_main) + hyp;
                line.push_back(&it);
            }
            if (!line.empty()) lines.push_back(std::move(line));
        } else if (!items.empty()) {
            std::vector<FlexItem*> line;
            for (FlexItem& it : items) line.push_back(&it);
            lines.push_back(std::move(line));
        }

        // Each line's flexible lengths (9.7).
        for (auto& line : lines) {
            for (FlexItem* it : line) {
                it->frozen = false;
                it->main = std::clamp(it->base, it->min_main, it->max_main);
            }
            if (!main_avail) continue;
            const float gaps = gap_main * static_cast<float>(line.size() - 1);
            float hypothetical = gaps;
            for (FlexItem* it : line) hypothetical += it->main + it->frame_main;
            const bool growing = hypothetical < *main_avail;
            for (FlexItem* it : line) {
                const float factor = growing ? it->box->style->flex_grow : it->box->style->flex_shrink;
                if (factor == 0 || (growing && it->base > it->main) || (!growing && it->base < it->main)) it->frozen = true;
            }
            for (size_t round = 0; round <= line.size(); ++round) {
                float used = gaps, total_factor = 0;
                bool any = false;
                for (FlexItem* it : line) {
                    if (it->frozen) {
                        used += it->main + it->frame_main;
                    } else {
                        any = true;
                        used += it->base + it->frame_main;
                        total_factor += growing ? it->box->style->flex_grow : it->box->style->flex_shrink * it->base;
                    }
                }
                if (!any) break;
                float free_space = *main_avail - used;
                // Factors summing below 1 use only that share of the space.
                if (growing && total_factor < 1) free_space *= total_factor;
                float violation = 0;
                std::vector<std::pair<FlexItem*, float>> changes;
                for (FlexItem* it : line) {
                    if (it->frozen) continue;
                    const float factor = growing ? it->box->style->flex_grow : it->box->style->flex_shrink * it->base;
                    const float share = total_factor > 0 ? free_space * factor / (growing && total_factor < 1 ? std::max(total_factor, 0.0001f) : total_factor) : 0;
                    const float target = it->base + share;
                    const float clamped = std::clamp(target, it->min_main, it->max_main);
                    violation += clamped - target;
                    changes.emplace_back(it, clamped);
                }
                for (auto& [it, value] : changes) {
                    const float target_diff = value - it->main;
                    it->main = value;
                    (void)target_diff;
                }
                if (std::abs(violation) < 0.01f) break;
                // Freeze those that hit a limit in the direction of the total violation.
                for (auto& [it, value] : changes) {
                    if (violation > 0 && value <= it->min_main + 0.001f) it->frozen = true;
                    else if (violation < 0 && value >= it->max_main - 0.001f) it->frozen = true;
                }
            }
        }

        // Cross sizes
        std::vector<float> line_cross(lines.size(), 0);
        for (size_t li = 0; li < lines.size(); ++li) {
            for (FlexItem* it : lines[li]) {
                Box& k = *it->box;
                if (row) {
                    layoutItem(k, it->main, specifiedHeight(k, own_height));
                } else {
                    layoutItem(k, columnItemWidth(c, *it), it->main);
                }
                it->cross_outer = (row ? k.outerHeight() : k.outerWidth()) + (row ? k.margin[Top] + k.margin[Bottom] : k.margin[Left] + k.margin[Right]);
                line_cross[li] = std::max(line_cross[li], it->cross_outer);
            }
        }
        // A single line with no definite height of its own is still held to the
        // container's min-height and max-height (a sidebar capped at 100vh).
        if (row && !cross_avail && lines.size() == 1 && !s.flex_wrap) {
            const float frame = s.border_box ? c.frameHeight() : 0;
            if (!s.max_height.is_auto && !s.max_height.hasPercent()) line_cross[0] = std::min(line_cross[0], std::max(0.0f, s.max_height.px - frame));
            if (!s.min_height.is_auto && !s.min_height.hasPercent()) line_cross[0] = std::max(line_cross[0], std::max(0.0f, s.min_height.px - frame));
        }
        float cross_total = gap_cross * static_cast<float>(lines.empty() ? 0 : lines.size() - 1);
        for (const float v : line_cross) cross_total += v;

        // A definite cross size is shared out among the lines.
        float cross_start = 0, cross_between = gap_cross;
        if (cross_avail && !lines.empty()) {
            const float free_cross = *cross_avail - cross_total;
            const auto n = static_cast<float>(lines.size());
            if (lines.size() == 1 && !s.flex_wrap) {
                line_cross[0] = *cross_avail;
            } else if (free_cross > 0) {
                switch (s.align_content) {
                    case FlexAlign::Stretch:
                    case FlexAlign::Auto:
                        for (float& v : line_cross) v += free_cross / n;
                        break;
                    case FlexAlign::End: cross_start = free_cross; break;
                    case FlexAlign::Center: cross_start = free_cross / 2; break;
                    case FlexAlign::SpaceBetween:
                        if (lines.size() > 1) cross_between += free_cross / (n - 1);
                        break;
                    case FlexAlign::SpaceAround:
                        cross_start = free_cross / n / 2;
                        cross_between += free_cross / n;
                        break;
                    case FlexAlign::SpaceEvenly:
                        cross_start = free_cross / (n + 1);
                        cross_between += free_cross / (n + 1);
                        break;
                    default: break;
                }
            }
        }

        // Positions
        float cross_pos = cross_start;
        float main_extent = 0;
        for (size_t li = 0; li < lines.size(); ++li) {
            auto& line = lines[li];
            float used = gap_main * static_cast<float>(line.size() - 1);
            int auto_margins = 0;
            for (FlexItem* it : line) {
                used += it->main + it->frame_main;
                const ComputedStyle& ks = *it->box->style;
                auto_margins += (row ? ks.margin[Left].is_auto : ks.margin[Top].is_auto) ? 1 : 0;
                auto_margins += (row ? ks.margin[Right].is_auto : ks.margin[Bottom].is_auto) ? 1 : 0;
            }
            main_extent = std::max(main_extent, used);
            const float room = main_avail.value_or(used);
            const float free_main = room - used;
            const float per_auto = (auto_margins > 0 && free_main > 0) ? free_main / static_cast<float>(auto_margins) : 0;
            float pos = 0, between = gap_main;
            if (auto_margins == 0 && free_main > 0) {
                const auto n = static_cast<float>(line.size());
                switch (s.justify_content) {
                    case FlexAlign::End: pos = free_main; break;
                    case FlexAlign::Center: pos = free_main / 2; break;
                    case FlexAlign::SpaceBetween:
                        if (line.size() > 1) between += free_main / (n - 1);
                        break;
                    case FlexAlign::SpaceAround:
                        pos = free_main / n / 2;
                        between += free_main / n;
                        break;
                    case FlexAlign::SpaceEvenly:
                        pos = free_main / (n + 1);
                        between += free_main / (n + 1);
                        break;
                    default: break;
                }
            } else if (auto_margins == 0 && free_main < 0) {
                if (s.justify_content == FlexAlign::End) pos = free_main;
                else if (s.justify_content == FlexAlign::Center) pos = free_main / 2;
            }
            for (FlexItem* it : line) {
                Box& k = *it->box;
                const ComputedStyle& ks = *k.style;
                const FlexAlign align = ks.align_self == FlexAlign::Auto ? s.align_items : ks.align_self;
                const bool cross_auto = row ? ks.height.is_auto : ks.width.is_auto;
                const bool cross_margin_auto = row ? (ks.margin[Top].is_auto || ks.margin[Bottom].is_auto) : (ks.margin[Left].is_auto || ks.margin[Right].is_auto);
                if (align == FlexAlign::Stretch && cross_auto && !cross_margin_auto) {
                    float inner_cross = std::max(0.0f, line_cross[li] - it->frame_cross);
                    // Stretched, but within its own max and min (min winning).
                    const Length& max_cross = row ? ks.max_height : ks.max_width;
                    const Length& min_cross = row ? ks.min_height : ks.min_width;
                    const float own_frame = ks.border_box ? (row ? k.frameHeight() : k.frameWidth()) : 0;
                    if (!max_cross.is_auto && !max_cross.hasPercent()) inner_cross = std::min(inner_cross, std::max(0.0f, max_cross.px - own_frame));
                    if (!min_cross.is_auto && !min_cross.hasPercent()) inner_cross = std::max(inner_cross, std::max(0.0f, min_cross.px - own_frame));
                    if (row) {
                        if (std::abs(k.height - inner_cross) > 0.01f) layoutItem(k, it->main, inner_cross);
                    } else if (std::abs(k.width - inner_cross) > 0.01f) {
                        layoutItem(k, inner_cross, it->main);
                    }
                    // A picture item stretches too, without keeping its shape.
                    if (row && k.kids.size() == 1 && k.kids[0]->kind == BoxKind::Replaced && k.kids[0]->node == k.node &&
                        !k.fragments.empty() && k.fragments[0].atomic == k.kids[0].get()) {
                        k.kids[0]->height = inner_cross;
                        k.fragments[0].h = inner_cross;
                    }
                    it->cross_outer = line_cross[li];
                }
                float cross_free = line_cross[li] - it->cross_outer;
                float cross_at = cross_pos;
                if (cross_margin_auto && cross_free > 0) {
                    const bool first_auto = row ? ks.margin[Top].is_auto : ks.margin[Left].is_auto;
                    const bool second_auto = row ? ks.margin[Bottom].is_auto : ks.margin[Right].is_auto;
                    if (first_auto && second_auto) cross_at += cross_free / 2;
                    else if (first_auto) cross_at += cross_free;
                } else if (align == FlexAlign::End) {
                    cross_at += cross_free;
                } else if (align == FlexAlign::Center) {
                    cross_at += cross_free / 2;
                }
                // Main-start's margin first: in a reversed flow that's the right (or bottom) one
                // (theverge.com's thumbnails had their margin-left on the far side).
                const int start_side = row ? (s.flex_reverse ? Right : Left) : (s.flex_reverse ? Bottom : Top);
                const int end_side = row ? (s.flex_reverse ? Left : Right) : (s.flex_reverse ? Top : Bottom);
                float lead = k.margin[start_side];
                float trail = k.margin[end_side];
                if (ks.margin[start_side].is_auto) lead += per_auto;
                if (ks.margin[end_side].is_auto) trail += per_auto;
                const float main_outer = it->main + (row ? k.frameWidth() : k.frameHeight());
                float main_at = pos + lead;
                if (s.flex_reverse) main_at = room - main_at - main_outer;
                if (row) {
                    k.x = main_at;
                    k.y = cross_at + k.margin[Top];
                } else {
                    k.y = main_at;
                    k.x = cross_at + k.margin[Left];
                }
                pos += lead + main_outer + trail + between;
            }
            cross_pos += line_cross[li] + cross_between;
        }

        float cross_extent = 0;
        for (const float v : line_cross) cross_extent += v;
        cross_extent += gap_cross * static_cast<float>(lines.empty() ? 0 : lines.size() - 1);

        float h;
        if (row) {
            h = own_height.value_or(cross_extent);
        } else {
            h = own_height.value_or(main_extent);
        }
        // max first, so min wins.
        if (!s.max_height.is_auto && !s.max_height.hasPercent()) h = std::min(h, std::max(0.0f, s.max_height.px - (s.border_box ? c.frameHeight() : 0)));
        if (!s.min_height.hasPercent()) h = std::max(h, std::max(0.0f, s.min_height.px - (s.border_box ? c.frameHeight() : 0)));
        c.height = clampCoord(h);
    }

    // The width a column-direction item gets: its own, or as much as there is if it
    // stretches, or else what its content wants.
    float columnItemWidth(const Box& c, const FlexItem& it) {
        Box& k = *it.box;
        const ComputedStyle& ks = *k.style;
        const ComputedStyle& s = *c.style;
        if (!ks.width.is_auto) {
            float w = ks.width.resolve(c.width);
            if (ks.border_box) w -= k.frameWidth();
            return clampWidth(k, std::max(0.0f, w), c.width);
        }
        const FlexAlign align = ks.align_self == FlexAlign::Auto ? s.align_items : ks.align_self;
        const float room = std::max(0.0f, c.width - it.frame_cross);
        if (align == FlexAlign::Stretch && !ks.margin[Left].is_auto && !ks.margin[Right].is_auto && ks.width_keyword == ComputedStyle::WidthKeyword::None) return clampWidth(k, room, c.width);
        return clampWidth(k, shrinkToFit(k, room), c.width);
    }

    // ── Grid ──────────────────────────────────────────────────────────────────

    static constexpr int kMaxGridLine = 10000;         // lines past this are this one
    static constexpr int kMaxGridSpan = 1000;
    static constexpr int kMaxAutoRepeat = 1000;
    static constexpr uint64_t kPlacementBudget = 50000000;   // cells looked at per grid
    static constexpr float kNoLimit = std::numeric_limits<float>::infinity();

    struct GridAxis {
        std::vector<GridTrack> tracks;   // explicit
        std::vector<std::vector<std::string>> names;   // of each line
        std::vector<bool> repeated;      // this explicit track came from auto-fit
        const std::vector<GridTrack>* implicit = nullptr;
        size_t area_lines = 0;
    };

    struct GridPlacedItem {
        Box* box = nullptr;
        int col0 = 0, col1 = 0, row0 = 0, row1 = 0;
        bool col_set = false, row_set = false;
        float row_contribution = 0;
    };

    struct SizedTrack {
        GridTrack def;
        float base = 0, growth = 0;
        bool collapsed = false;
        float offset = 0;
    };

    struct GridPlan {
        std::vector<SizedTrack> cols, rows;
        std::vector<GridPlacedItem> items;
        std::vector<std::vector<std::string>> col_names;   // of each column line, as placed
    };

    // A column subgrid's tracks, if it is one in a grid (else what it says, or none).
    static const GridTrackList* columnList(const Box& c) {
        const GridTrackList* list = c.style->grid_columns.get();
        if (list && list->subgrid) return c.subgrid_columns.get();
        return list;
    }
    // Its column gap: a subgrid's is its grid's, unless it gives its own.
    static float columnGapOf(const Box& c, float width) {
        const float own = c.style->columnGap(width);
        if (c.style->grid_columns && c.style->grid_columns->subgrid && c.subgrid_columns && own == 0) return c.subgrid_gap;
        return own;
    }

    enum class TrackRoom { Definite, MaxContent, MinContent };

    // How wide a track would be for working out how many repeats fit.
    static float repeatSize(const GridTrack& t, float room) {
        const float at_max = t.max.kind == GridSize::Fixed ? t.max.length.resolve(room) : 0;
        const float at_min = t.min.kind == GridSize::Fixed ? t.min.length.resolve(room) : 0;
        if (t.max.kind == GridSize::Fixed && t.min.kind == GridSize::Fixed) return std::max(at_min, at_max);
        return t.max.kind == GridSize::Fixed ? at_max : at_min;
    }

    static GridAxis expandAxis(const GridTrackList* list, const std::vector<GridTrack>* implicit, std::optional<float> room, float gap, int area_tracks) {
        GridAxis axis;
        axis.implicit = implicit;
        if (list) {
            int repeats = 0;
            if (!list->repeat.empty()) {
                repeats = 1;
                if (room) {
                    float fixed = 0, unit = 0;
                    for (const GridTrack& t : list->tracks) fixed += repeatSize(t, *room) + gap;
                    for (const GridTrack& t : list->repeat) unit += repeatSize(t, *room) + gap;
                    if (unit > 0) repeats = std::clamp(static_cast<int>(std::floor((*room + gap - fixed) / unit)), 1, kMaxAutoRepeat);
                }
            }
            for (size_t i = 0; i <= list->tracks.size(); ++i) {
                std::vector<std::string> line = i < list->names.size() ? list->names[i] : std::vector<std::string>{};
                if (!list->repeat.empty() && i == list->repeat_at) {
                    for (int r = 0; r < repeats; ++r) {
                        for (size_t t = 0; t < list->repeat.size(); ++t) {
                            line.insert(line.end(), list->repeat_names[t].begin(), list->repeat_names[t].end());
                            axis.names.push_back(std::move(line));
                            line.clear();
                            axis.tracks.push_back(list->repeat[t]);
                            axis.repeated.push_back(list->auto_fit);
                        }
                        line.insert(line.end(), list->repeat_names.back().begin(), list->repeat_names.back().end());
                    }
                    line.insert(line.end(), list->names_after_repeat.begin(), list->names_after_repeat.end());
                }
                if (i < list->tracks.size()) {
                    axis.names.push_back(std::move(line));
                    axis.tracks.push_back(list->tracks[i]);
                    axis.repeated.push_back(false);
                } else {
                    axis.names.push_back(std::move(line));
                }
            }
        }
        if (axis.names.empty()) axis.names.emplace_back();
        // Named areas can make the explicit grid bigger than the template did.
        while (static_cast<int>(axis.tracks.size()) < area_tracks) {
            axis.tracks.push_back(implicit && !implicit->empty() ? (*implicit)[(axis.tracks.size() - (list ? list->tracks.size() : 0)) % implicit->size()] : GridTrack{});
            axis.repeated.push_back(false);
            axis.names.emplace_back();
        }
        return axis;
    }

    // Where a line is, counted from the explicit grid's first line as 0.
    static std::optional<int> resolveLine(const GridLine& l, const GridAxis& axis, const GridAreas* areas, bool rows, bool start) {
        const int count = static_cast<int>(axis.names.size());
        if (l.span) return std::nullopt;
        if (l.name.empty()) {
            if (l.line == 0) return std::nullopt;
            const int at = l.line > 0 ? l.line - 1 : count + l.line;
            return std::clamp(at, -kMaxGridLine, kMaxGridLine);
        }
        if (l.line == 0 && areas) {
            const auto it = areas->areas.find(l.name);
            if (it != areas->areas.end()) {
                const GridAreaRect& r = it->second;
                return rows ? (start ? r.row_start : r.row_end) : (start ? r.column_start : r.column_end);
            }
        }
        if (areas) {
            // A name-start or name-end line exists for each named area.
            const bool is_start = l.name.ends_with("-start"), is_end = l.name.ends_with("-end");
            if (is_start || is_end) {
                const auto it = areas->areas.find(l.name.substr(0, l.name.size() - (is_start ? 6 : 4)));
                if (it != areas->areas.end()) {
                    const GridAreaRect& r = it->second;
                    return rows ? (is_start ? r.row_start : r.row_end) : (is_start ? r.column_start : r.column_end);
                }
            }
        }
        // The nth line by that name, in either direction.
        const auto named = [&](const std::string& name) -> std::optional<int> {
            const int want = l.line == 0 ? 1 : std::abs(l.line);
            int seen = 0;
            for (int n = 0; n < count; ++n) {
                const int at = l.line < 0 ? count - 1 - n : n;
                if (std::find(axis.names[at].begin(), axis.names[at].end(), name) != axis.names[at].end() && ++seen == want) return at;
            }
            return std::nullopt;
        };
        if (auto found = named(l.name)) return found;
        return named(l.name + (start ? "-start" : "-end"));
    }

    // Both ends of an item on one axis: its lines, or just how many tracks it spans.
    static void placementOf(const GridLine& a, const GridLine& b, const GridAxis& axis, const GridAreas* areas, bool rows, int& from, int& to, bool& set) {
        const std::optional<int> start = resolveLine(a, axis, areas, rows, true);
        const std::optional<int> end = resolveLine(b, axis, areas, rows, false);
        const int span_a = std::min(a.span, kMaxGridSpan), span_b = std::min(b.span, kMaxGridSpan);
        set = true;
        // `span name`: to the nth line by that name past the other end; short of them, on
        // into the implicit lines beyond the explicit grid, each of which has every name
        // (libreoffice.org's headline, `grid-column: 1 / span fr`, crossed both columns).
        const int lines = static_cast<int>(axis.names.size());
        const auto named_span = [&](const GridLine& l, int from_line, int step) {
            int want = std::max(1, std::min(l.span, kMaxGridSpan));
            int at = from_line;
            while (want > 0) {
                at += step;
                if (at < 0 || at >= lines) break;
                const auto& names = axis.names[static_cast<size_t>(at)];
                if (std::find(names.begin(), names.end(), l.name) != names.end()) --want;
            }
            if (want == 0) return at;
            return step > 0 ? std::max(at, lines - 1) + want : std::min(at, 0) - want;
        };
        if (start && end) {
            from = std::min(*start, *end);
            to = std::max(*start, *end);
            if (from == to) to = from + 1;
        } else if (start) {
            from = *start;
            to = b.span && !b.name.empty() ? std::clamp(named_span(b, from, 1), from + 1, kMaxGridLine) : from + std::max(1, span_b);
        } else if (end) {
            to = *end;
            from = a.span && !a.name.empty() ? std::clamp(named_span(a, to, -1), -kMaxGridLine, to - 1) : to - std::max(1, span_a);
        } else {
            set = false;
            from = 0;
            to = std::max(1, span_a ? span_a : span_b);
        }
    }

    // The placement algorithm (8.5). `major` is the axis auto-placement moves along last:
    // rows, unless grid-auto-flow says column.
    static void autoPlace(std::vector<GridPlacedItem>& items, bool flow_column, bool dense, int minor_count) {
        const auto major0 = [&](GridPlacedItem& it) -> int& { return flow_column ? it.col0 : it.row0; };
        const auto major1 = [&](GridPlacedItem& it) -> int& { return flow_column ? it.col1 : it.row1; };
        const auto minor0 = [&](GridPlacedItem& it) -> int& { return flow_column ? it.row0 : it.col0; };
        const auto minor1 = [&](GridPlacedItem& it) -> int& { return flow_column ? it.row1 : it.col1; };
        const auto major_set = [&](const GridPlacedItem& it) { return flow_column ? it.col_set : it.row_set; };
        const auto minor_set = [&](const GridPlacedItem& it) { return flow_column ? it.row_set : it.col_set; };

        std::vector<std::vector<uint8_t>> taken;
        uint64_t budget = kPlacementBudget;
        const auto is_free = [&](int ma0, int ma1, int mi0, int mi1) {
            for (int ma = ma0; ma < ma1 && ma < static_cast<int>(taken.size()); ++ma) {
                const auto& row = taken[static_cast<size_t>(ma)];
                for (int mi = mi0; mi < mi1 && mi < static_cast<int>(row.size()); ++mi) {
                    if (budget == 0) return true;   // past the limit things may overlap
                    --budget;
                    if (row[static_cast<size_t>(mi)]) return false;
                }
            }
            return true;
        };
        const auto occupy = [&](int ma0, int ma1, int mi0, int mi1) {
            const uint64_t cells = static_cast<uint64_t>(ma1 - ma0) * static_cast<uint64_t>(mi1 - mi0);
            if (cells > budget) { budget = 0; return; }
            budget -= cells;
            if (static_cast<int>(taken.size()) < ma1) taken.resize(static_cast<size_t>(ma1));
            for (int ma = ma0; ma < ma1; ++ma) {
                auto& row = taken[static_cast<size_t>(ma)];
                if (static_cast<int>(row.size()) < mi1) row.resize(static_cast<size_t>(mi1), 0);
                for (int mi = mi0; mi < mi1; ++mi) row[static_cast<size_t>(mi)] = 1;
            }
        };

        for (GridPlacedItem& it : items)
            if (it.col_set && it.row_set) occupy(major0(it), major1(it), minor0(it), minor1(it));

        // Fixed on the major axis: they go first, in their own row.
        std::unordered_map<int, int> row_cursor;
        for (GridPlacedItem& it : items) {
            if (!major_set(it) || minor_set(it)) continue;
            const int span = minor1(it) - minor0(it);
            int mi = dense ? 0 : row_cursor[major0(it)];
            while (!is_free(major0(it), major1(it), mi, mi + span) && mi < kMaxGridLine) ++mi;
            minor0(it) = mi;
            minor1(it) = mi + span;
            occupy(major0(it), major1(it), mi, mi + span);
            if (!dense) row_cursor[major0(it)] = mi + span;
        }

        // The rest, with a cursor.
        int cursor_ma = 0, cursor_mi = 0;
        for (GridPlacedItem& it : items) {
            if (major_set(it)) continue;
            const int ma_span = major1(it) - major0(it);
            if (minor_set(it)) {
                if (dense) {
                    cursor_ma = 0;
                } else if (minor0(it) < cursor_mi) {
                    ++cursor_ma;
                }
                cursor_mi = minor0(it);
                while (!is_free(cursor_ma, cursor_ma + ma_span, minor0(it), minor1(it)) && cursor_ma < kMaxGridLine) ++cursor_ma;
            } else {
                const int mi_span = minor1(it) - minor0(it);
                if (dense) { cursor_ma = 0; cursor_mi = 0; }
                while (cursor_ma < kMaxGridLine) {
                    if (cursor_mi + mi_span > std::max(minor_count, mi_span)) {
                        cursor_mi = 0;
                        ++cursor_ma;
                        continue;
                    }
                    if (is_free(cursor_ma, cursor_ma + ma_span, cursor_mi, cursor_mi + mi_span)) break;
                    ++cursor_mi;
                }
                minor0(it) = cursor_mi;
                minor1(it) = cursor_mi + mi_span;
            }
            major0(it) = cursor_ma;
            major1(it) = cursor_ma + ma_span;
            occupy(major0(it), major1(it), minor0(it), minor1(it));
            if (minor_set(it)) continue;
            cursor_mi = minor1(it);
        }
    }

    static std::vector<SizedTrack> gridTracks(const GridAxis& axis, int first, int last) {
        // `first` is negative if lines before the explicit grid are in use.
        std::vector<SizedTrack> out;
        out.reserve(static_cast<size_t>(last - first));
        const int count = static_cast<int>(axis.tracks.size());
        const auto implicit_at = [&](int n) {
            if (!axis.implicit || axis.implicit->empty()) return GridTrack{};
            const int size = static_cast<int>(axis.implicit->size());
            return (*axis.implicit)[static_cast<size_t>(((n % size) + size) % size)];
        };
        for (int i = first; i < last; ++i) {
            SizedTrack t;
            if (i >= 0 && i < count) {
                t.def = axis.tracks[static_cast<size_t>(i)];
            } else {
                t.def = implicit_at(i < 0 ? i : i - count);
            }
            out.push_back(std::move(t));
        }
        return out;
    }

    GridPlan gridPlan(Box& c, std::optional<float> width, std::optional<float> height) {
        const ComputedStyle& s = *c.style;
        const GridAreas* areas = s.grid_areas.get();
        const float column_gap = columnGapOf(c, width.value_or(0));
        const float row_gap = s.rowGap(height.value_or(0));
        const GridAxis cols = expandAxis(columnList(c), s.grid_auto_columns.get(), width, column_gap, areas ? areas->columns : 0);
        const GridAxis rows = expandAxis(s.grid_rows.get(), s.grid_auto_rows.get(), height, row_gap, areas ? areas->rows : 0);

        GridPlan plan;
        for (auto& kp : c.kids) {
            if (kp->outOfFlow()) continue;
            GridPlacedItem it;
            it.box = kp.get();
            plan.items.push_back(it);
        }
        std::stable_sort(plan.items.begin(), plan.items.end(), [](const GridPlacedItem& a, const GridPlacedItem& b) { return a.box->style->order < b.box->style->order; });

        int col_min = 0, row_min = 0;
        for (GridPlacedItem& it : plan.items) {
            const ComputedStyle& ks = *it.box->style;
            placementOf(ks.grid_column_start, ks.grid_column_end, cols, areas, false, it.col0, it.col1, it.col_set);
            placementOf(ks.grid_row_start, ks.grid_row_end, rows, areas, true, it.row0, it.row1, it.row_set);
            if (it.col_set) col_min = std::min(col_min, it.col0);
            if (it.row_set) row_min = std::min(row_min, it.row0);
        }
        // Lines before the explicit grid: move everything so that it starts at 0.
        int col_tracks = static_cast<int>(cols.tracks.size()) - col_min, row_tracks = static_cast<int>(rows.tracks.size()) - row_min;
        for (GridPlacedItem& it : plan.items) {
            if (it.col_set) { it.col0 -= col_min; it.col1 -= col_min; }
            if (it.row_set) { it.row0 -= row_min; it.row1 -= row_min; }
            const int col_extent = it.col_set ? it.col1 : it.col1 - it.col0;
            const int row_extent = it.row_set ? it.row1 : it.row1 - it.row0;
            if (s.grid_flow_column) row_tracks = std::max(row_tracks, row_extent);
            else col_tracks = std::max(col_tracks, col_extent);
        }
        autoPlace(plan.items, s.grid_flow_column, s.grid_dense, s.grid_flow_column ? row_tracks : col_tracks);
        int col_last = col_tracks, row_last = row_tracks;
        for (const GridPlacedItem& it : plan.items) {
            col_last = std::max(col_last, it.col1);
            row_last = std::max(row_last, it.row1);
        }
        col_last = std::min(col_last, kMaxGridLine);
        row_last = std::min(row_last, kMaxGridLine);
        for (GridPlacedItem& it : plan.items) {
            it.col1 = std::min(it.col1, col_last);
            it.col0 = std::min(it.col0, it.col1 - 1);
            it.row1 = std::min(it.row1, row_last);
            it.row0 = std::min(it.row0, it.row1 - 1);
        }
        plan.cols = gridTracks(cols, col_min, col_min + col_last);
        plan.rows = gridTracks(rows, row_min, row_min + row_last);
        for (int line = col_min; line <= col_min + col_last; ++line)
            plan.col_names.push_back(line >= 0 && static_cast<size_t>(line) < cols.names.size() ? cols.names[static_cast<size_t>(line)] : std::vector<std::string>{});

        // auto-fit: repeats with nothing in them aren't there.
        const auto collapse_empty = [&](std::vector<SizedTrack>& tracks, const GridAxis& axis, int shift, auto span_of) {
            for (size_t r = 0; r < axis.repeated.size(); ++r) {
                if (!axis.repeated[r]) continue;
                const int at = static_cast<int>(r) - shift;
                const bool used = std::any_of(plan.items.begin(), plan.items.end(), [&](const GridPlacedItem& it) {
                    const auto [a, b] = span_of(it);
                    return a <= at && at < b;
                });
                if (!used && at >= 0 && at < static_cast<int>(tracks.size())) tracks[static_cast<size_t>(at)].collapsed = true;
            }
        };
        collapse_empty(plan.cols, cols, col_min, [](const GridPlacedItem& it) { return std::pair(it.col0, it.col1); });
        collapse_empty(plan.rows, rows, row_min, [](const GridPlacedItem& it) { return std::pair(it.row0, it.row1); });
        return plan;
    }

    static float sumGaps(const std::vector<SizedTrack>& tracks, float gap, int from, int to) {
        int n = 0;
        for (int i = from; i < to; ++i) n += tracks[static_cast<size_t>(i)].collapsed ? 0 : 1;
        return n > 1 ? gap * static_cast<float>(n - 1) : 0;
    }

    // What an item asks of the tracks it spans, in the axis being sized.
    struct TrackContribution {
        int from = 0, to = 0;
        float automatic = 0;   // its minimum: where a track's own minimum is `auto`
        float min = 0, max = 0;
        // Its minimum instead when it spans more than one track and one of them is flexible
        // (§6.6: no automatic minimum then, only its frame); negative: `automatic` still (a
        // min-width of its own). crystal-lang.org's icons across `minmax(0, min-content) 1fr`
        // made that 1fr as wide as them, and the other 1fr nothing.
        float automatic_across_fr = -1;
    };

    // The track sizing algorithm (11), one axis at a time.
    static void sizeTracks(std::vector<SizedTrack>& t, std::optional<float> avail, float gap, TrackRoom room, std::vector<TrackContribution> items, bool stretch_auto) {
        for (SizedTrack& k : t) {
            if (k.collapsed) continue;
            GridTrack& d = k.def;
            // Percentages of something not yet known count as auto.
            if (!avail) {
                if (d.min.kind == GridSize::Fixed && d.min.length.hasPercent()) d.min = GridSize{};
                if (d.max.kind == GridSize::Fixed && d.max.length.hasPercent()) d.max = GridSize{};
                if (d.fit_content && d.fit_limit.hasPercent()) d.fit_content = false;
            }
            const float base_of = avail.value_or(0);
            k.base = d.min.kind == GridSize::Fixed ? d.min.length.resolve(base_of) : 0;
            k.growth = d.max.kind == GridSize::Fixed ? std::max(k.base, d.max.length.resolve(base_of)) : kNoLimit;
        }

        // Smallest spans first, as the bigger ones then only ask for what's still missing.
        std::stable_sort(items.begin(), items.end(), [](const TrackContribution& a, const TrackContribution& b) { return a.to - a.from < b.to - b.from; });
        for (const TrackContribution& it : items) {
            bool any_fr = false;
            float fixed_max = 0;
            bool all_fixed_max = true;
            for (int i = it.from; i < it.to; ++i) {
                const SizedTrack& k = t[static_cast<size_t>(i)];
                if (k.collapsed) continue;
                any_fr = any_fr || k.def.max.kind == GridSize::Fr;
                if (k.def.max.kind == GridSize::Fixed) fixed_max += k.growth;
                else all_fixed_max = false;
            }
            const float gaps = sumGaps(t, gap, it.from, it.to);
            float automatic = it.automatic;
            if (any_fr && it.automatic_across_fr >= 0) {
                int spanned = 0;
                for (int i = it.from; i < it.to; ++i) spanned += t[static_cast<size_t>(i)].collapsed ? 0 : 1;
                if (spanned > 1) automatic = std::min(automatic, it.automatic_across_fr);
            }
            if (all_fixed_max) automatic = std::min(automatic, fixed_max + gaps);

            // Base sizes.
            float have = gaps;
            float want = 0;
            std::vector<SizedTrack*> targets;
            for (int i = it.from; i < it.to; ++i) {
                SizedTrack& k = t[static_cast<size_t>(i)];
                if (k.collapsed) continue;
                have += k.base;
                if (k.def.min.kind == GridSize::Fixed) continue;
                if (any_fr && k.def.max.kind != GridSize::Fr) continue;
                targets.push_back(&k);
                const float c = k.def.min.kind == GridSize::Auto ? automatic : k.def.min.kind == GridSize::MinContent ? it.min : it.max;
                want = std::max(want, c);
            }
            if (!targets.empty() && want > have) {
                float extra = want - have;
                // Up to their growth limits first.
                for (int round = 0; round < 8 && extra > 0.001f; ++round) {
                    std::vector<SizedTrack*> open;
                    for (SizedTrack* k : targets)
                        if (k->base < k->growth) open.push_back(k);
                    if (open.empty()) break;
                    const float share = extra / static_cast<float>(open.size());
                    for (SizedTrack* k : open) {
                        const float take = std::min(share, k->growth - k->base);
                        k->base += take;
                        extra -= take;
                    }
                }
                if (extra > 0.001f) {
                    const float share = extra / static_cast<float>(targets.size());
                    for (SizedTrack* k : targets) k->base += share;
                }
            }

            // Growth limits.
            if (any_fr) continue;
            float grown = gaps;
            std::vector<SizedTrack*> growing;
            float want_growth = 0;
            for (int i = it.from; i < it.to; ++i) {
                SizedTrack& k = t[static_cast<size_t>(i)];
                if (k.collapsed) continue;
                grown += std::isinf(k.growth) ? k.base : k.growth;
                if (k.def.max.kind == GridSize::Fixed) continue;
                growing.push_back(&k);
                float c = k.def.max.kind == GridSize::MinContent ? it.min : it.max;
                if (k.def.fit_content) c = std::min(c, k.def.fit_limit.resolve(avail.value_or(0)));
                want_growth = std::max(want_growth, c);
            }
            if (growing.empty()) continue;
            const float extra = std::max(0.0f, want_growth - grown);
            const float share = extra / static_cast<float>(growing.size());
            for (SizedTrack* k : growing) k->growth = (std::isinf(k->growth) ? k->base : k->growth) + share;
        }
        for (SizedTrack& k : t) {
            if (k.collapsed) continue;
            if (std::isinf(k.growth)) k.growth = k.base;
            k.growth = std::max(k.growth, k.base);
        }

        const auto track_sum = [&] {
            float total = sumGaps(t, gap, 0, static_cast<int>(t.size()));
            for (const SizedTrack& k : t)
                if (!k.collapsed) total += k.base;
            return total;
        };

        // Maximize: the free space up to each growth limit.
        if (room == TrackRoom::MaxContent) {
            for (SizedTrack& k : t)
                if (!k.collapsed) k.base = k.growth;
        } else if (avail) {
            float free_space = *avail - track_sum();
            for (int round = 0; round < 32 && free_space > 0.001f; ++round) {
                int open = 0;
                for (const SizedTrack& k : t)
                    if (!k.collapsed && k.base + 0.0001f < k.growth) ++open;
                if (open == 0) break;
                const float share = free_space / static_cast<float>(open);
                for (SizedTrack& k : t) {
                    if (k.collapsed || k.base + 0.0001f >= k.growth) continue;
                    const float take = std::min(share, k.growth - k.base);
                    k.base += take;
                    free_space -= take;
                }
            }
        }

        // Flexible tracks.
        bool has_fr = false;
        for (const SizedTrack& k : t) has_fr = has_fr || (!k.collapsed && k.def.max.kind == GridSize::Fr);
        if (has_fr && room != TrackRoom::MinContent) {
            float fr_size = 0;
            if (avail) {
                // Tracks whose base is already more than their share stop being flexible.
                std::vector<bool> inflexible(t.size(), false);
                for (size_t round = 0; round <= t.size(); ++round) {
                    float left = *avail - sumGaps(t, gap, 0, static_cast<int>(t.size()));
                    float factors = 0;
                    for (size_t i = 0; i < t.size(); ++i) {
                        if (t[i].collapsed) continue;
                        if (t[i].def.max.kind == GridSize::Fr && !inflexible[i]) factors += t[i].def.max.fr;
                        else left -= t[i].base;
                    }
                    fr_size = std::max(0.0f, left) / std::max(factors, 1.0f);
                    bool changed = false;
                    for (size_t i = 0; i < t.size(); ++i) {
                        if (t[i].collapsed || t[i].def.max.kind != GridSize::Fr || inflexible[i]) continue;
                        if (t[i].base > fr_size * t[i].def.max.fr) {
                            inflexible[i] = true;
                            changed = true;
                        }
                    }
                    if (!changed) break;
                }
            } else {
                for (const SizedTrack& k : t) {
                    if (k.collapsed || k.def.max.kind != GridSize::Fr) continue;
                    fr_size = std::max(fr_size, k.base / std::max(k.def.max.fr, 1.0f));
                }
                for (const TrackContribution& it : items) {
                    float factors = 0, others = sumGaps(t, gap, it.from, it.to);
                    for (int i = it.from; i < it.to; ++i) {
                        const SizedTrack& k = t[static_cast<size_t>(i)];
                        if (k.collapsed) continue;
                        if (k.def.max.kind == GridSize::Fr) factors += k.def.max.fr;
                        else others += k.base;
                    }
                    if (factors > 0) fr_size = std::max(fr_size, (it.max - others) / std::max(factors, 1.0f));
                }
            }
            for (SizedTrack& k : t) {
                if (k.collapsed || k.def.max.kind != GridSize::Fr) continue;
                k.base = std::max(k.base, fr_size * k.def.max.fr);
            }
        }

        // What's left goes to the auto tracks, unless the page aligns them some other way.
        if (avail && stretch_auto) {
            const float free_space = *avail - track_sum();
            int autos = 0;
            for (const SizedTrack& k : t) autos += !k.collapsed && k.def.max.kind == GridSize::Auto && !k.def.fit_content ? 1 : 0;
            if (free_space > 0 && autos > 0) {
                const float share = free_space / static_cast<float>(autos);
                for (SizedTrack& k : t)
                    if (!k.collapsed && k.def.max.kind == GridSize::Auto && !k.def.fit_content) k.base += share;
            }
        }
        for (SizedTrack& k : t) k.base = clampCoord(k.base);
    }

    std::vector<TrackContribution> columnContributions(GridPlan& plan, int depth = 0) {
        std::vector<TrackContribution> out;
        out.reserve(plan.items.size());
        for (const GridPlacedItem& it : plan.items) {
            Box& k = *it.box;
            const ComputedStyle& ks = *k.style;
            // A column subgrid doesn't ask as a whole: what's in it asks of the columns it
            // spans, its margin, border and padding added at its edges (also asked for on
            // their own, as if by an empty item there).
            if (ks.grid_columns && ks.grid_columns->subgrid && it.col1 > it.col0 && depth < 16) {
                const int span = it.col1 - it.col0;
                auto placeholder = std::make_shared<GridTrackList>();
                placeholder->tracks.resize(static_cast<size_t>(span));
                for (int line = it.col0; line <= it.col1; ++line)
                    placeholder->names.push_back(static_cast<size_t>(line) < plan.col_names.size() ? plan.col_names[static_cast<size_t>(line)] : std::vector<std::string>{});
                k.subgrid_columns = std::move(placeholder);
                resolveSpacing(k, 0);   // (percentages of what's not known yet: none; it's resolved again when laid out)
                const float lead = k.margin[Left] + k.border[Left] + k.padding[Left];
                const float trail = k.margin[Right] + k.border[Right] + k.padding[Right];
                GridPlan inner = gridPlan(k, std::nullopt, std::nullopt);
                for (TrackContribution c : columnContributions(inner, depth + 1)) {
                    c.from = std::clamp(c.from, 0, span - 1);
                    c.to = std::clamp(c.to, c.from + 1, span);
                    const float add = (c.from == 0 ? lead : 0) + (c.to == span ? trail : 0);
                    c.min += add;
                    c.max += add;
                    c.automatic += add;
                    if (c.automatic_across_fr >= 0) c.automatic_across_fr += add;
                    c.from += it.col0;
                    c.to += it.col0;
                    out.push_back(c);
                }
                for (const auto& [edge, size] : {std::pair{it.col0, lead}, std::pair{it.col1 - 1, trail}}) {
                    if (size <= 0) continue;
                    TrackContribution c;
                    c.from = edge;
                    c.to = edge + 1;
                    c.min = c.max = c.automatic = size;
                    out.push_back(c);
                }
                continue;
            }
            TrackContribution c;
            c.from = it.col0;
            c.to = it.col1;
            // Asked for both whether or not they matter: finding them out disturbs the box,
            // so it has to happen before its real layout. See gridItemLayout().
            const float min = outerIntrinsic(k, false);
            const float max = outerIntrinsic(k, true);
            c.min = min;
            c.max = std::max(min, max);
            const float explicit_min = ks.min_width.hasPercent() ? 0 : ks.min_width.px;
            if (explicit_min > 0) {
                const float outer = explicit_min + (ks.border_box ? 0 : k.frameWidth()) + k.margin[Left] + k.margin[Right];
                c.automatic = outer;
                c.min = std::max(c.min, outer);
                c.max = std::max(c.max, outer);
            } else {
                // (A min-width of 0 is one: none of its content's.)
                c.automatic = ks.overflow_clip || !ks.min_width.is_auto ? k.frameWidth() + k.margin[Left] + k.margin[Right] : c.min;
                if (ks.min_width.is_auto) c.automatic_across_fr = k.frameWidth() + k.margin[Left] + k.margin[Right];
            }
            out.push_back(c);
        }
        return out;
    }

    float gridIntrinsicWidth(Box& b, bool max_content) {
        GridPlan plan = gridPlan(b, std::nullopt, std::nullopt);
        sizeTracks(plan.cols, std::nullopt, b.style->columnGap(0), max_content ? TrackRoom::MaxContent : TrackRoom::MinContent, columnContributions(plan), false);
        float total = sumGaps(plan.cols, b.style->columnGap(0), 0, static_cast<int>(plan.cols.size()));
        for (const SizedTrack& t : plan.cols)
            if (!t.collapsed) total += t.base;
        return total;
    }

    // Lays an item out unless the last time was already at this size: nested grids would
    // otherwise double the work at every level.
    void gridItemLayout(Box& k, float width, std::optional<float> height) {
        const float wanted = height.value_or(-1.0f);
        if (k.laid_width == width && k.laid_height == wanted) return;
        layoutItem(k, width, height);
        k.laid_width = width;
        k.laid_height = wanted;
    }

    // Its natural height at a width; only worked out once for each width.
    float gridItemNaturalHeight(Box& k, float width) {
        if (k.measured_width == width) return k.measured_height;
        gridItemLayout(k, width, std::nullopt);
        k.measured_width = width;
        k.measured_height = k.height;
        return k.height;
    }

    float gridItemWidth(Box& k, float area, FlexAlign justify) {
        const ComputedStyle& ks = *k.style;
        const float room = std::max(0.0f, area - k.frameWidth() - k.margin[Left] - k.margin[Right]);
        if (!ks.width.is_auto) {
            float w = ks.width.resolve(area);
            if (ks.border_box) w -= k.frameWidth();
            return clampWidth(k, std::max(0.0f, w), area);
        }
        const bool stretch = (justify == FlexAlign::Auto || justify == FlexAlign::Stretch) && !ks.margin[Left].is_auto && !ks.margin[Right].is_auto;
        const bool keyword = ks.width_keyword != ComputedStyle::WidthKeyword::None;
        return clampWidth(k, stretch && !keyword ? room : shrinkToFit(k, room), area);
    }

    static void alignTracks(std::vector<SizedTrack>& t, float gap, std::optional<float> avail, FlexAlign align) {
        float total = sumGaps(t, gap, 0, static_cast<int>(t.size()));
        int live = 0;
        for (const SizedTrack& k : t) {
            if (k.collapsed) continue;
            total += k.base;
            ++live;
        }
        const float free_space = avail ? *avail - total : 0;
        float pos = 0, between = gap;
        if (live > 0) {
            const auto n = static_cast<float>(live);
            if (free_space > 0) {
                switch (align) {
                    case FlexAlign::End: pos = free_space; break;
                    case FlexAlign::Center: pos = free_space / 2; break;
                    case FlexAlign::SpaceBetween:
                        if (live > 1) between += free_space / (n - 1);
                        break;
                    case FlexAlign::SpaceAround:
                        pos = free_space / n / 2;
                        between += free_space / n;
                        break;
                    case FlexAlign::SpaceEvenly:
                        pos = free_space / (n + 1);
                        between += free_space / (n + 1);
                        break;
                    default: break;
                }
            } else if (free_space < 0) {
                if (align == FlexAlign::End) pos = free_space;
                else if (align == FlexAlign::Center) pos = free_space / 2;
            }
        }
        for (SizedTrack& k : t) {
            k.offset = pos;
            if (k.collapsed) continue;
            pos += k.base + between;
        }
    }

    static float areaSize(const std::vector<SizedTrack>& t, float gap, int from, int to) {
        float total = sumGaps(t, gap, from, to);
        for (int i = from; i < to; ++i)
            if (!t[static_cast<size_t>(i)].collapsed) total += t[static_cast<size_t>(i)].base;
        return total;
    }

    void layoutGrid(Box& c, std::optional<float> own_height) {
        // Its gaps, a percentage of its own width (and height, if it has one) on top.
        const float column_gap = columnGapOf(c, c.width);
        const float row_gap = c.style->rowGap(own_height.value_or(0));
        const ComputedStyle& s = *c.style;
        for (auto& kp : c.kids) {
            if (!kp->outOfFlow()) continue;
            kp->static_y = 0;
            layoutOutOfFlow(*kp, c.width);
        }

        // Repeats that fit a height can go by a definite one or by a max-height.
        std::optional<float> repeat_height = own_height;
        if (!repeat_height && !s.max_height.is_auto && !s.max_height.hasPercent()) repeat_height = s.max_height.px - (s.border_box ? c.frameHeight() : 0);
        GridPlan plan = gridPlan(c, c.width, repeat_height);
        const FlexAlign justify_content = s.justify_content;
        const FlexAlign align_content = s.align_content;

        // Columns come first, as a row's height depends on how wide things in it are.
        sizeTracks(plan.cols, c.width, column_gap, TrackRoom::Definite, columnContributions(plan),
                   justify_content == FlexAlign::Auto || justify_content == FlexAlign::Stretch);

        // Column subgrids in it: the columns they span, as they came out (libreoffice.org
        // centres all it has on the page's twelve columns this way).
        for (GridPlacedItem& it : plan.items) {
            Box& k = *it.box;
            const GridTrackList* own = k.style->grid_columns.get();
            if (!own || !own->subgrid || it.col1 <= it.col0) {
                k.subgrid_columns.reset();
                continue;
            }
            resolveSpacing(k, areaSize(plan.cols, column_gap, it.col0, it.col1));
            auto list = std::make_shared<GridTrackList>();
            for (int i = it.col0; i < it.col1; ++i) {
                float w = plan.cols[static_cast<size_t>(i)].collapsed ? 0 : plan.cols[static_cast<size_t>(i)].base;
                if (i == it.col0) w -= k.margin[Left] + k.border[Left] + k.padding[Left];
                if (i == it.col1 - 1) w -= k.margin[Right] + k.border[Right] + k.padding[Right];
                GridTrack t;
                t.min.kind = t.max.kind = GridSize::Fixed;
                t.min.length = t.max.length = Length::pixels(std::max(0.0f, w));
                list->tracks.push_back(t);
            }
            for (int line = it.col0; line <= it.col1; ++line)
                list->names.push_back(static_cast<size_t>(line) < plan.col_names.size() ? plan.col_names[static_cast<size_t>(line)] : std::vector<std::string>{});
            k.subgrid_columns = std::move(list);
            k.subgrid_gap = column_gap;
        }

        std::vector<TrackContribution> row_asks;
        row_asks.reserve(plan.items.size());
        for (GridPlacedItem& it : plan.items) {
            Box& k = *it.box;
            const ComputedStyle& ks = *k.style;
            const float area_w = areaSize(plan.cols, column_gap, it.col0, it.col1);
            resolveSpacing(k, area_w);
            const FlexAlign justify = ks.justify_self == FlexAlign::Auto ? s.justify_items : ks.justify_self;
            const float w = gridItemWidth(k, area_w, justify);
            float natural;
            if (const auto fixed = !ks.height.hasPercent() ? specifiedHeight(k, std::nullopt) : std::nullopt) natural = *fixed;
            else natural = gridItemNaturalHeight(k, w);
            const float outer = natural + k.frameHeight() + k.margin[Top] + k.margin[Bottom];
            TrackContribution ask;
            ask.from = it.row0;
            ask.to = it.row1;
            ask.min = ask.max = outer;
            ask.automatic = ks.overflow_clip ? k.frameHeight() + k.margin[Top] + k.margin[Bottom] : outer;
            if (ks.min_height.is_auto) ask.automatic_across_fr = k.frameHeight() + k.margin[Top] + k.margin[Bottom];
            row_asks.push_back(ask);
        }

        const bool stretch_rows = align_content == FlexAlign::Auto || align_content == FlexAlign::Stretch;
        const std::vector<SizedTrack> rows_before = plan.rows;
        sizeTracks(plan.rows, own_height, row_gap, own_height ? TrackRoom::Definite : TrackRoom::MaxContent, row_asks, stretch_rows);
        const auto rows_total = [&] { return areaSize(plan.rows, row_gap, 0, static_cast<int>(plan.rows.size())); };
        const float box_extra = s.border_box ? c.frameHeight() : 0;
        const float min_h = s.min_height.hasPercent() ? 0 : std::max(0.0f, s.min_height.px - box_extra);
        const float max_h = s.max_height.is_auto || s.max_height.hasPercent() ? kNoLimit : std::max(0.0f, s.max_height.px - box_extra);
        std::optional<float> rows_room = own_height;
        if (!own_height) {
            // Under a minimum, or over a maximum, it's as if that had been the height.
            const float natural = rows_total();
            if (natural < min_h) rows_room = min_h;
            else if (natural > max_h) rows_room = max_h;
            if (rows_room) {
                plan.rows = rows_before;
                sizeTracks(plan.rows, rows_room, row_gap, TrackRoom::Definite, row_asks, stretch_rows);
            }
        }

        alignTracks(plan.cols, column_gap, c.width, justify_content);
        alignTracks(plan.rows, row_gap, rows_room, align_content);

        for (GridPlacedItem& it : plan.items) {
            Box& k = *it.box;
            const ComputedStyle& ks = *k.style;
            const float area_w = areaSize(plan.cols, column_gap, it.col0, it.col1);
            const float area_h = areaSize(plan.rows, row_gap, it.row0, it.row1);
            const float area_x = plan.cols[static_cast<size_t>(it.col0)].offset;
            const float area_y = plan.rows[static_cast<size_t>(it.row0)].offset;
            const FlexAlign justify = ks.justify_self == FlexAlign::Auto ? s.justify_items : ks.justify_self;
            const FlexAlign align = ks.align_self == FlexAlign::Auto ? s.align_items : ks.align_self;
            const float w = gridItemWidth(k, area_w, justify);
            const bool stretch_h = ks.height.is_auto && (align == FlexAlign::Auto || align == FlexAlign::Stretch) && !ks.margin[Top].is_auto && !ks.margin[Bottom].is_auto;
            std::optional<float> h = specifiedHeight(k, area_h);
            if (stretch_h) h = std::max(0.0f, area_h - k.frameHeight() - k.margin[Top] - k.margin[Bottom]);
            if (h) {
                if (!ks.max_height.is_auto) *h = std::min(*h, std::max(0.0f, ks.max_height.resolve(area_h) - (ks.border_box ? k.frameHeight() : 0)));
                *h = std::max(*h, std::max(0.0f, ks.min_height.resolve(area_h) - (ks.border_box ? k.frameHeight() : 0)));
            }
            gridItemLayout(k, w, h);

            const auto offset_in = [](float free_space, FlexAlign a, bool auto_a, bool auto_b) {
                if (auto_a && auto_b) return std::max(0.0f, free_space) / 2;
                if (auto_a) return std::max(0.0f, free_space);
                if (auto_b) return 0.0f;
                if (a == FlexAlign::End) return free_space;
                if (a == FlexAlign::Center) return free_space / 2;
                return 0.0f;
            };
            const float free_w = area_w - k.outerWidth() - k.margin[Left] - k.margin[Right];
            const float free_h = area_h - k.outerHeight() - k.margin[Top] - k.margin[Bottom];
            k.x = area_x + k.margin[Left] + offset_in(free_w, justify, ks.margin[Left].is_auto, ks.margin[Right].is_auto);
            k.y = area_y + k.margin[Top] + offset_in(free_h, align, ks.margin[Top].is_auto, ks.margin[Bottom].is_auto);
        }

        float h = own_height.value_or(rows_room.value_or(rows_total()));
        if (!own_height) h = std::min(h, max_h);
        h = std::max(h, min_h);
        c.height = clampCoord(h);
    }

    // ── Inline layout ─────────────────────────────────────────────────────────

    struct InlineItem {
        enum Kind { Text, Spacer, Atomic, Break, Positioned, Floated } kind = Text;
        const ComputedStyle* style = nullptr;
        std::string text;
        float width = 0;
        Box* atomic = nullptr;
        Color background{0, 0, 0, 0};
        const Node* link = nullptr;
        const Box* deco = nullptr;
        const Node* source = nullptr;   // a text item's text node
        const ComputedStyle* around = nullptr;   // an atomic's: what it's in (whether a line may end before it)
    };

    struct InlineContext {
        Color background{0, 0, 0, 0};
        const Node* link = nullptr;
        const Box* deco = nullptr;
    };

    void collectInline(Box& box, InlineContext ctx, std::vector<InlineItem>& items, float cb_width) {
        for (auto& kp : box.kids) {
            Box& k = *kp;
            switch (k.kind) {
                case BoxKind::Text: {
                    InlineItem it;
                    it.kind = InlineItem::Text;
                    it.style = k.style;
                    it.text = k.text;
                    it.background = ctx.background;
                    it.link = ctx.link;
                    it.deco = ctx.deco;
                    it.source = k.node;
                    items.push_back(std::move(it));
                    break;
                }
                case BoxKind::LineBreak: {
                    InlineItem it;
                    it.kind = InlineItem::Break;
                    it.style = k.style;
                    it.source = k.node;
                    items.push_back(std::move(it));
                    break;
                }
                case BoxKind::Inline: {
                    InlineContext inner = ctx;
                    if (k.node && k.node->isHtml("a"))
                        if (k.node->attr("href")) inner.link = k.node;
                    resolveSpacing(k, cb_width);
                    // Its background and borders are painted around its fragments, line by line.
                    // (And its place is known by them: a script measures text by a <span>.)
                    k.deco_parent = ctx.deco;
                    inner.deco = &k;
                    const float open = k.margin[Left] + k.padding[Left] + k.border[Left];
                    const float close = k.margin[Right] + k.padding[Right] + k.border[Right];
                    if (open != 0) {
                        InlineItem it;
                        it.kind = InlineItem::Spacer;
                        it.width = open;
                        it.style = k.style;
                        items.push_back(std::move(it));
                    }
                    collectInline(k, inner, items, cb_width);
                    if (close != 0) {
                        InlineItem it;
                        it.kind = InlineItem::Spacer;
                        it.width = close;
                        it.style = k.style;
                        items.push_back(std::move(it));
                    }
                    break;
                }
                case BoxKind::InlineBlock:
                case BoxKind::Replaced: {
                    if (k.outOfFlow()) break;
                    if (k.kind == BoxKind::InlineBlock) layoutInlineBlock(k, cb_width);
                    else layoutReplaced(k, cb_width);
                    InlineItem it;
                    it.kind = InlineItem::Atomic;
                    it.style = k.style;
                    it.around = box.style;
                    it.atomic = &k;
                    it.link = ctx.link;
                    it.deco = ctx.deco;
                    if (k.node && k.node->isHtml("a"))
                        if (k.node->attr("href")) it.link = k.node;
                    items.push_back(std::move(it));
                    break;
                }
                case BoxKind::Block: {
                    if (!k.outOfFlow() && !k.floating()) break;
                    InlineItem it;
                    it.kind = k.floating() ? InlineItem::Floated : InlineItem::Positioned;
                    it.style = k.style;
                    it.atomic = &k;
                    items.push_back(std::move(it));
                    break;
                }
            }
        }
    }

    // text-overflow: ellipsis. A clipping block's line that runs past its content box
    // ends in "…" instead: the fragments that still fit with it stay, the one across
    // the edge keeps the characters that fit, the rest of the line goes. The ellipsis
    // takes the block's own font and colour. (Left to right only.)
    void applyEllipsis(Box& b) {
        const ComputedStyle& s = *b.style;
        if (!s.overflow_clip || !s.text_overflow_ellipsis || b.fragments.empty()) return;
        static const std::string kEllipsis = "\u2026";
        const float ellipsis_w = text_.width(kEllipsis, fontOf(s));
        std::vector<Box::Fragment> out;
        out.reserve(b.fragments.size() + 1);
        size_t i = 0;
        while (i < b.fragments.size()) {
            // One line: the fragments on the same y.
            size_t end = i + 1;
            while (end < b.fragments.size() && std::abs(b.fragments[end].y - b.fragments[i].y) < 0.5f) ++end;
            float right = 0;
            for (size_t k = i; k < end; ++k) right = std::max(right, b.fragments[k].x + b.fragments[k].w);
            if (right <= b.width + 0.5f) {
                out.insert(out.end(), b.fragments.begin() + static_cast<ptrdiff_t>(i), b.fragments.begin() + static_cast<ptrdiff_t>(end));
                i = end;
                continue;
            }
            const float avail = b.width - ellipsis_w;
            const Box::Fragment* last = nullptr;
            float at = 0;
            for (size_t k = i; k < end; ++k) {
                Box::Fragment f = b.fragments[k];
                if (f.x + f.w <= avail) {
                    out.push_back(std::move(f));
                    last = &out.back();
                    at = last->x + last->w;
                    continue;
                }
                if (f.atomic || f.x >= avail) break;
                // Across the edge: as many whole characters as fit.
                const FontSpec font = fontOf(*f.style);
                std::string kept;
                for (size_t c = 0; c < f.text.size();) {
                    size_t n = 1;
                    const auto lead = static_cast<unsigned char>(f.text[c]);
                    if (lead >= 0xF0) n = 4;
                    else if (lead >= 0xE0) n = 3;
                    else if (lead >= 0xC0) n = 2;
                    const std::string next = kept + f.text.substr(c, n);
                    if (f.x + text_.width(next, font) > avail) break;
                    kept = next;
                    c += n;
                }
                while (!kept.empty() && kept.back() == ' ') kept.pop_back();
                if (!kept.empty()) {
                    f.text = kept;
                    f.w = text_.width(kept, font);
                    out.push_back(std::move(f));
                    last = &out.back();
                    at = last->x + last->w;
                }
                break;
            }
            Box::Fragment e = last ? *last : b.fragments[i];
            e.x = last ? at : 0;
            e.w = ellipsis_w;
            e.text = kEllipsis;
            e.style = &s;
            e.atomic = nullptr;
            e.background = Color{0, 0, 0, 0};
            out.push_back(std::move(e));
            i = end;
        }
        b.fragments = std::move(out);
    }

    // -webkit-line-clamp: only its first so many lines, the last ending in "…" (its text
    // cut to make room), and the box as tall as they are. Returns the new height.
    float applyLineClamp(Box& b, float content_h) {
        const ComputedStyle& s = *b.style;
        const uint32_t keep = s.line_clamp;
        uint32_t lines = 0;
        for (const Box::Fragment& f : b.fragments) lines = std::max(lines, f.line + 1);
        if (lines <= keep) return content_h;
        std::vector<Box::Fragment> out;
        // As tall as the lines kept: where the first one dropped would have started, less
        // where the first one did (each the same way down its line). (A fragment's y may be
        // above its line's top: a font taller than the line height, korea.kr's Noto Sans KR
        // at line-height 1.4, whose lists weren't cut at all.)
        std::optional<float> first_y, dropped_y;
        for (const Box::Fragment& f : b.fragments) {
            if (f.line == 0 && !first_y) first_y = f.y;
            if (f.line == keep && !dropped_y) dropped_y = f.y;
            if (f.line < keep) out.push_back(f);
        }
        const float bottom = first_y && dropped_y ? *dropped_y - *first_y : content_h;
        static const std::string kEllipsis = "\u2026";
        const float ellipsis_w = text_.width(kEllipsis, fontOf(s));
        const float avail = b.width - ellipsis_w;
        // The last kept line: what fits before the ellipsis.
        std::vector<Box::Fragment> last_line;
        std::erase_if(out, [&](const Box::Fragment& f) {
            if (f.line + 1 != keep) return false;
            last_line.push_back(f);
            return true;
        });
        out.reserve(out.size() + last_line.size() + 1);   // (last points into it)
        const Box::Fragment* last = nullptr;
        float at = 0;
        for (Box::Fragment f : last_line) {
            if (f.x + f.w <= avail) {
                out.push_back(std::move(f));
                last = &out.back();
                at = last->x + last->w;
                continue;
            }
            if (f.atomic || f.x >= avail) break;
            const FontSpec font = fontOf(*f.style);
            std::string kept;
            for (size_t c = 0; c < f.text.size();) {
                size_t n = 1;
                const auto lead = static_cast<unsigned char>(f.text[c]);
                if (lead >= 0xF0) n = 4;
                else if (lead >= 0xE0) n = 3;
                else if (lead >= 0xC0) n = 2;
                const std::string next = kept + f.text.substr(c, n);
                if (f.x + text_.width(next, font) > avail) break;
                kept = next;
                c += n;
            }
            if (!kept.empty()) {
                f.text = kept;
                f.w = text_.width(kept, font);
                out.push_back(std::move(f));
                last = &out.back();
                at = last->x + last->w;
            }
            break;
        }
        if (!last_line.empty()) {
            Box::Fragment e = last ? *last : last_line.front();
            e.x = last ? at : 0;
            e.w = ellipsis_w;
            e.text = kEllipsis;
            e.style = last ? last->style : &s;
            e.atomic = nullptr;
            e.background = Color{0, 0, 0, 0};
            out.push_back(std::move(e));
        }
        b.fragments = std::move(out);
        return std::min(content_h, bottom);
    }

    // Returns the height of the lines; fills b.fragments.
    // text-wrap: balance: in the narrowest width that takes no more lines (a few of them).
    float balanceLines(Box& b, Flow flow, float height) {
        const size_t lines = b.fragments.empty() ? 0 : b.fragments.back().line + 1;
        if (lines < 2 || lines > 6 || b.width < 1) return height;
        for (const auto& k : b.kids)
            if (k->floating()) return height;
        const float whole = b.width;
        float low = whole / static_cast<float>(lines) * 0.8f, high = whole;
        for (int i = 0; i < 9 && high - low > 1; ++i) {
            b.width = (low + high) / 2;
            const float h = layoutInline(b, flow);
            float right = 0;
            for (const Box::Fragment& f : b.fragments) right = std::max(right, f.x + f.w);
            if (h <= height + 0.01f && right <= b.width + 0.5f) high = b.width;
            else low = b.width;
        }
        b.width = high;
        const float h = layoutInline(b, flow);
        b.width = whole;
        // Aligned in the box's own width.
        const float by = b.style->text_align == TextAlign::Center ? (whole - high) / 2 : b.style->text_align == TextAlign::Right ? whole - high : 0;
        if (by > 0)
            for (Box::Fragment& f : b.fragments) {
                f.x += by;
                if (f.atomic) f.atomic->x += by;
            }
        return h;
    }

    float layoutInline(Box& b, Flow flow) {
        b.fragments.clear();
        b.inline_extent = 0;
        b.last_baseline = -1;
        // An inline-block counts its own <a> for what it contains.
        InlineContext ctx;
        if (b.node && b.node->isHtml("a"))
            if (b.node->attr("href")) ctx.link = b.node;
        if (b.kids.size() == 1 && b.kids[0]->kind == BoxKind::Replaced && b.kind == BoxKind::Block && b.kids[0]->node == b.node) {
            // A display:block replaced element is exactly its one box.
            Box& r = *b.kids[0];
            r.cb_height_hint = b.cb_height_hint;   // the wrapper is the picture: same containing block
            // A width the wrapper resolved (it has the same style) is the picture's too; and a
            // positioned unsized <svg>'s, the room its offsets left (layoutOutOfFlow).
            // A positioned or floated one's shrink-to-fit width is the picture's size, its
            // min- and max-width taken against the right containing block: the picture's too
            // (again against the wrapper, max-width: 44% made docker.com's logos 44% of
            // themselves).
            const bool fills = !widthIsAuto(*b.style, b.width) || (b.outOfFlow() && unsizedSvg(b.node)) ||
                               ((b.outOfFlow() || b.style->float_side != Float::None) && (!b.style->max_width.is_auto || b.style->min_width.hasPercent() || b.style->min_width.px > 0));
            layoutReplaced(r, b.width, fills ? &b.width : nullptr);
            // A positioned one's height came from its own containing block (a picture
            // height:100% in a padding-top ratio box: velog's thumbnails): the picture's too.
            if (b.outOfFlow() && b.own_height >= 0 && !b.style->height.is_auto) r.height = b.own_height;
            // And its min- and max-heights, as the wrapper's own height takes them (gsshop.com's
            // banners: height 0, min-height 100%: the box was the picture's size, the picture 0).
            if (b.outOfFlow()) {
                const ComputedStyle& bs = *b.style;
                const float extra = bs.border_box ? b.frameHeight() : 0;
                if (!bs.max_height.is_auto && !bs.max_height.hasPercent()) r.height = std::min(r.height, std::max(0.0f, bs.max_height.px - extra));
                else if (b.percent_max_h >= 0) r.height = std::min(r.height, std::max(0.0f, b.percent_max_h - extra));
                if (!bs.min_height.hasPercent()) r.height = std::max(r.height, std::max(0.0f, bs.min_height.px - extra));
                else r.height = std::max(r.height, std::max(0.0f, b.percent_min_h - extra));
            }
            r.x = r.y = 0;
            for (int i = 0; i < 4; ++i) r.margin[i] = r.padding[i] = r.border[i] = 0;
            Box::Fragment f;
            f.w = r.width;
            f.h = r.height;
            f.atomic = &r;
            f.style = r.style;
            b.fragments.push_back(f);
            return r.height;
        }
        std::vector<InlineItem> items;
        collectInline(b, ctx, items, b.width);

        LineBuilder lines(*this, b, flow);
        for (InlineItem& it : items) lines.add(it);
        lines.finish();
        return lines.totalHeight();
    }

    class LineBuilder {
    public:
        LineBuilder(Layouter& l, Box& b, Flow flow) : l_(l), b_(b), flow_(flow) {
            first_line_indent_ = b.style->text_indent.resolve(b.width);
            beginLine();
            x_ += first_line_indent_;
        }

        void add(InlineItem& it) {
            switch (it.kind) {
                case InlineItem::Text: addText(it); break;
                case InlineItem::Spacer:
                    pushChunk(Chunk{Chunk::Space, {}, it.width, it.style, {0, 0, 0, 0}, nullptr, nullptr, nullptr});
                    break;
                case InlineItem::Atomic:
                    flushRun();
                    addSpaceIfPending();
                    pushChunk(Chunk{Chunk::Atomic, {}, marginBoxWidth(*it.atomic), it.style, {0, 0, 0, 0}, it.link, it.atomic, it.deco, nullptr, it.around});
                    flushRun();
                    after_space_ = false;
                    line_has_content_ = true;
                    break;
                case InlineItem::Break:
                    flushRun();
                    pending_space_ = false;
                    // A blank line that can be written on: a run without text, for a caret to be at.
                    if (line_.empty() && it.source && it.style && isEditable(it.source)) {
                        Box::Fragment f;
                        f.x = x_;
                        f.style = it.style;
                        f.source = it.source;
                        line_.push_back(std::move(f));
                    }
                    endLine(true);
                    break;
                case InlineItem::Positioned:
                    flushRun();
                    l_.layoutOutOfFlow(*it.atomic, b_.width);
                    if (it.atomic->style->inline_level_origin) {
                        // Inline-level: where it would have been on this line (an icon
                        // after a link's text).
                        it.atomic->static_x = x_ - (b_.style->rtl ? marginBoxWidth(*it.atomic) : 0);
                        it.atomic->static_y = y_;
                        placed_on_line_.push_back(it.atomic);   // (and moved with the line, as it's aligned)
                    } else {
                        // Its static position: where the next block would have started.
                        it.atomic->static_x = 0;
                        it.atomic->static_y = y_ + (line_.empty() ? 0 : l_.lineHeightOf(*b_.style));
                    }
                    break;
                case InlineItem::Floated: addFloat(*it.atomic); break;
            }
        }

        void finish() {
            flushRun();
            pending_space_ = false;
            has_line_space_ = false;
            if (!line_.empty() || line_has_content_) endLine(false);
            movePlaced(alignShift(x_));   // (in a line with nothing else)
            for (Box* k : deferred_floats_) l_.placeFloat(*k, flow_, b_.width, y_);
            deferred_floats_.clear();
        }

        [[nodiscard]] float totalHeight() const { return y_; }

    private:
        struct Chunk {
            enum Kind { Word, Space, Atomic } kind = Word;
            std::string text;
            float width = 0;
            const ComputedStyle* style = nullptr;
            Color background{0, 0, 0, 0};
            const Node* link = nullptr;
            Box* atomic = nullptr;
            const Box* deco = nullptr;
            const Node* source = nullptr;
            const ComputedStyle* around = nullptr;   // an atomic's: what it's in
            const Node* space = nullptr;    // (as a Fragment's)
        };

        // The free span for a line starting at y_, floats taken out.
        // How far text-align moves a line whose content ends at `end`.
        [[nodiscard]] float alignShift(float end, ComputedStyle::LastLine own = ComputedStyle::LastLine::Auto) const {
            if (b_.width >= kUnbounded) return 0;
            TextAlign align = b_.style->text_align;
            const TextAlign start = b_.style->rtl ? TextAlign::Right : TextAlign::Left, stop = b_.style->rtl ? TextAlign::Left : TextAlign::Right;
            switch (own) {   // (text-align-last)
                case ComputedStyle::LastLine::Auto: break;
                case ComputedStyle::LastLine::Start: case ComputedStyle::LastLine::Justify: align = start; break;
                case ComputedStyle::LastLine::End: align = stop; break;
                case ComputedStyle::LastLine::Left: align = TextAlign::Left; break;
                case ComputedStyle::LastLine::Right: align = TextAlign::Right; break;
                case ComputedStyle::LastLine::Center: align = TextAlign::Center; break;
            }
            const float room = std::max(line_right_ - end, 0.0f);
            return align == TextAlign::Center ? room / 2 : align == TextAlign::Right ? room : 0.0f;
        }

        // The absolutely positioned boxes that would have been on this line go with it.
        void movePlaced(float by) {
            for (Box* k : placed_on_line_) k->static_x += by;
            placed_on_line_.clear();
        }

        void beginLine() {
            float left = flow_.ox, right = flow_.ox + b_.width;
            if (flow_.bfc) flow_.bfc->freeSpan(flow_.oy + y_, l_.lineHeightOf(*b_.style), left, right);
            line_left_ = left - flow_.ox;
            line_right_ = right - flow_.ox;
            x_ = line_left_;
        }

        void addFloat(Box& k) {
            flushRun();
            l_.layoutFloat(k, b_.width);
            const float outer = k.outerWidth() + k.margin[Left] + k.margin[Right];
            const bool fits = x_ + (has_line_space_ ? line_space_.width : 0) + outer <= line_right_ + kFitSlack || (line_.empty() && !line_has_content_);
            if (!fits) {
                deferred_floats_.push_back(&k);   // goes below this line
                return;
            }
            l_.placeFloat(k, flow_, b_.width, y_);
            // The line it's on makes room.
            float left = flow_.ox, right = flow_.ox + b_.width;
            if (flow_.bfc) flow_.bfc->freeSpan(flow_.oy + y_, l_.lineHeightOf(*b_.style), left, right);
            const float new_left = left - flow_.ox;
            if (new_left > line_left_) {
                const float moved = new_left - line_left_;
                for (auto& f : line_) f.x += moved;
                x_ += moved;
                line_left_ = new_left;
            }
            line_right_ = right - flow_.ox;
        }

        // From the top of its margin box down to the baseline it sits on: that of its
        // last line, or with none, its bottom margin edge.
        float atomicBaseline(const Box& a, const ComputedStyle* parent = nullptr) const {
            const ComputedStyle& ps = parent ? *parent : *b_.style;
            const float total = a.outerHeight() + a.margin[Top] + a.margin[Bottom];
            if (a.style->vertical_align == VerticalAlign::Middle)
                return total / 2 + ps.font_size * 0.25f;
            // Its bottom (top) edge where the parent's text bottom (top) is: the inline it's in,
            // not the block (weather.go.kr's thermometer, in a 20px span, went by 60px text).
            if (a.style->vertical_align == VerticalAlign::TextBottom) return total - l_.text_.descent(fontOf(ps));
            if (a.style->vertical_align == VerticalAlign::TextTop) return l_.text_.ascent(fontOf(ps));
            if (a.kind == BoxKind::Replaced && a.last_baseline >= 0)
                return a.margin[Top] + a.border[Top] + a.padding[Top] + a.last_baseline;
            if (a.kind != BoxKind::InlineBlock || a.style->overflow_clip) return total;
            const Box* inner = &a;
            float origin = a.margin[Top] + a.border[Top] + a.padding[Top];
            while (inner->last_baseline < 0) {
                // A flex container or an inline-table goes by its first line, a block by its
                // last; a table in a block has no lines of its own to give (CSS 2.1's "last
                // line box in the normal flow", as Chromium has it): the line before it, else
                // the bottom edge (gimp.org's title, rows of a table beside "GIMP", sat 67px low).
                const Box* next = nullptr;
                const auto tabular = [](const Box& b) {
                    return b.isTable() || b.display() == Display::TableRowGroup || b.display() == Display::TableRow;
                };
                const bool from_start = inner->isFlex() || inner->isGrid() || (inner == &a && tabular(*inner)) ||
                                        (inner != &a && tabular(*inner));
                for (const auto& k : inner->kids) {
                    if (!k->inFlowBlock() || k->collapses_through) continue;
                    if (!from_start && tabular(*k)) continue;
                    next = k.get();
                    if (from_start) break;
                }
                if (!next) return total;
                origin += next->y + next->border[Top] + next->padding[Top];
                inner = next;
            }
            return origin + inner->last_baseline;
        }

        static float marginBoxWidth(const Box& a) {
            return a.outerWidth() + a.margin[Left] + a.margin[Right];
        }

        void pushChunk(Chunk c) { run_.push_back(std::move(c)); }

        void addSpaceIfPending() {
            if (!pending_space_) return;
            pending_space_ = false;
            if (line_.empty() && !line_has_content_) return;   // collapsed at line start
            Chunk c;
            c.kind = Chunk::Space;
            c.text = " ";
            c.style = space_style_;
            c.space = space_source_;
            c.background = space_background_;
            c.link = space_link_;
            c.deco = space_deco_;
            c.width = l_.text_.width(" ", fontOf(*space_style_)) + space_style_->word_spacing;
            line_space_ = c;
            has_line_space_ = true;
        }

        // On to a next line of the same text.
        void wrapLine(LineJoin join) {
            has_line_space_ = false;
            endLine(false, false);
            next_join_ = join;
        }

        void flushRun() {
            if (run_.empty()) return;
            float run_w = 0;
            for (const Chunk& c : run_) run_w += c.width;
            const float space_w = has_line_space_ ? line_space_.width : 0;
            // An atomic's own white-space is for what's inside it: whether a line may end
            // before it is what it's in's (nextcloud.com's two nowrap buttons, each as wide
            // as their box, were side by side).
            const bool wrap_allowed = std::all_of(run_.begin(), run_.end(), [](const Chunk& c) {
                const ComputedStyle* st = c.kind == Chunk::Atomic && c.around ? c.around : c.style;
                return !st || canWrap(st->white_space);
            });
            // A box sized to fit exactly must not wrap on a rounding error.
            if (wrap_allowed && (!line_.empty() || line_has_content_) && x_ + space_w + run_w > line_right_ + kFitSlack) {
                wrapLine(has_line_space_ ? LineJoin::Space : LineJoin::Inside);
            }
            // Nothing on the line yet and floats leave too little: go below them.
            if (wrap_allowed && line_.empty() && flow_.bfc) {
                for (int guard = 0; guard < 1000 && x_ + run_w > line_right_ + kFitSlack && line_right_ - line_left_ < b_.width; ++guard) {
                    const float next = flow_.bfc->nextBottom(flow_.oy + y_) - flow_.oy;
                    if (next <= y_) break;
                    y_ = next;
                    beginLine();
                }
            }
            if (has_line_space_) {
                place(line_space_);
                has_line_space_ = false;
            }
            if (wrap_allowed && b_.width < kUnbounded && x_ + run_w > line_right_ + kFitSlack && std::ranges::any_of(run_, [&](const Chunk& c) { return mayBreak(c); })) {
                const std::vector<Chunk> run = std::exchange(run_, {});
                for (const Chunk& c : run) placeBroken(c);
                return;
            }
            for (Chunk& c : run_) place(c);
            run_.clear();
        }

        // Whether a word may be broken anywhere, if it's too long for a line (overflow-wrap).
        [[nodiscard]] bool mayBreak(const Chunk& c) const {
            if (c.kind != Chunk::Word || !c.style) return false;
            using O = ComputedStyle::OverflowWrap;
            return c.style->break_word || c.style->overflow_wrap == O::Anywhere || (c.style->overflow_wrap == O::BreakWord && !l_.measuring_least_);
        }
        // A piece of a run too long for a line: as much of it as fits on each.
        void placeBroken(const Chunk& c) {
            if (!mayBreak(c)) return place(c);
            const FontSpec font = fontOf(*c.style);
            // Where it may be broken: before each character, but not one that belongs to the one before.
            std::vector<size_t> places;
            uint32_t before = 0;
            for (size_t i = 0, len = 1; i < c.text.size(); i += len) {
                const uint32_t cp = decodeAt(c.text, i, len);
                const bool joined = (cp >= 0x300 && cp <= 0x36F) || cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0x1F3FB && cp <= 0x1F3FF) || before == 0x200D;
                if (i > 0 && !joined) places.push_back(i);
                before = cp;
            }
            places.push_back(c.text.size());
            size_t from = 0, next = 0;
            while (from < c.text.size()) {
                const auto width = [&](size_t to) { return l_.text_.width(std::string_view(c.text).substr(from, to - from), font); };
                // The last of the places that fits (the widths only grow).
                size_t lo = next, hi = places.size();
                while (lo < hi) {
                    const size_t mid = (lo + hi) / 2;
                    if (x_ + width(places[mid]) <= line_right_ + kFitSlack) lo = mid + 1;
                    else hi = mid;
                }
                if (lo == next) {
                    if (!line_.empty() || line_has_content_) {
                        wrapLine(LineJoin::Inside);
                        continue;
                    }
                    ++lo;   // (one at least, or it would never end)
                }
                Chunk piece = c;
                piece.text = c.text.substr(from, places[lo - 1] - from);
                piece.width = width(places[lo - 1]);
                place(piece);
                from = places[lo - 1];
                next = lo;
                if (from < c.text.size()) wrapLine(LineJoin::Inside);
            }
        }

        void place(const Chunk& c) {
            Box::Fragment f;
            f.x = x_;
            f.w = c.width;
            f.style = c.style;
            f.background = c.background;
            f.link = c.link;
            f.deco = c.deco;
            f.source = c.source;
            f.space = c.space;
            if (c.kind == Chunk::Atomic) {
                f.atomic = c.atomic;
                f.join = std::exchange(next_join_, LineJoin::None);
                line_has_content_ = true;
                line_.push_back(std::move(f));
            } else if (!c.text.empty()) {
                // Next to text in the same style: extend it, so it's drawn as one run.
                // (Of one text node, a space being no one's: a text range's boxes are its node's.)
                if (!line_.empty() && !line_.back().atomic && line_.back().style == c.style && c.style->word_spacing == 0 &&
                    line_.back().background == c.background && line_.back().link == c.link && line_.back().deco == c.deco &&
                    (!c.source || !line_.back().source || c.source == line_.back().source) &&
                    std::abs(line_.back().x + line_.back().w - x_) < 0.01f) {
                    line_.back().text += c.text;
                    line_.back().w += c.width;
                    if (!line_.back().source) line_.back().source = c.source;
                } else {
                    f.text = c.text;
                    f.join = std::exchange(next_join_, LineJoin::None);
                    line_.push_back(std::move(f));
                }
                line_has_content_ = true;
            }
            x_ = clampCoord(x_ + c.width);
            // An inline's closing padding, border and margin: no fragment, but the line
            // reaches past it.
            if (c.kind == Chunk::Space && c.text.empty()) tail_spacer_ = x_;
            else if (c.kind == Chunk::Atomic || !c.text.empty()) tail_spacer_ = -1;
        }

        void addWord(std::string_view word, const InlineItem& it) {
            if (word.empty()) return;
            addSpaceIfPending();
            Chunk c;
            c.kind = Chunk::Word;
            c.text = std::string(word);
            c.width = l_.text_.width(word, fontOf(*it.style));
            c.style = it.style;
            c.background = it.background;
            c.link = it.link;
            c.source = it.source;
            c.deco = it.deco;
            pushChunk(std::move(c));
            after_space_ = false;
        }

        static constexpr std::string_view kSoftHyphen = "\xC2\xAD", kZeroSpace = "\xE2\x80\x8B";
        static std::string withoutSoftHyphens(std::string_view word) {
            std::string out(word);
            for (size_t at = 0; (at = out.find(kSoftHyphen, at)) != std::string::npos;) out.erase(at, kSoftHyphen.size());
            return out;
        }

        // A word that may have soft hyphens: they aren't drawn, but where the line runs out as
        // much of the word as fits stays on it, up to one of them, with a "-".
        void addHyphenable(std::string_view word, const InlineItem& it) {
            if (word.find(kSoftHyphen) == std::string_view::npos) return addWord(word, it);
            if (it.style->hyphens_none) return addWord(withoutSoftHyphens(word), it);
            std::string rest;             // of the word, without them
            std::vector<size_t> places;   // where in that they were
            for (size_t from = 0;;) {
                const size_t to = word.find(kSoftHyphen, from);
                rest += word.substr(from, to - from);
                if (to == std::string_view::npos) break;
                if (!rest.empty() && (places.empty() || places.back() != rest.size())) places.push_back(rest.size());
                from = to + kSoftHyphen.size();
            }
            if (!places.empty() && places.back() == rest.size()) places.pop_back();
            if (rest.empty()) return;
            addSpaceIfPending();
            const FontSpec font = fontOf(*it.style);
            size_t from = 0, next = 0;    // what's on lines before, and the first place after it
            while (next < places.size()) {
                float before = x_ + (has_line_space_ ? line_space_.width : 0);
                for (const Chunk& c : run_) before += c.width;
                const auto fits = [&](const std::string& text) { return before + l_.text_.width(text, font) <= line_right_ + kFitSlack; };
                if (fits(rest.substr(from))) break;
                size_t upto = places.size();
                while (upto > next && !fits(rest.substr(from, places[upto - 1] - from) + "-")) --upto;
                if (upto == next) {
                    if (!line_.empty() || line_has_content_) {
                        wrapLine(has_line_space_ ? LineJoin::Space : LineJoin::Inside);
                        continue;
                    }
                    ++upto;   // (a line to itself, too narrow all the same)
                }
                addWord(rest.substr(from, places[upto - 1] - from) + "-", it);
                flushRun();
                wrapLine(LineJoin::Hyphen);
                from = places[upto - 1];
                next = upto;
            }
            addWord(std::string_view(rest).substr(from), it);
        }

        // Splits a word at the opportunities inside it: after a hyphen, around CJK.
        void addBreakableWord(std::string_view word, const InlineItem& it, bool wrap) {
            if (word.find(kZeroSpace) != std::string_view::npos) {
                // Zero width spaces: not drawn, and a line may end at each.
                for (size_t from = 0;;) {
                    const size_t to = word.find(kZeroSpace, from);
                    addBreakableWord(word.substr(from, to - from), it, wrap);
                    if (to == std::string_view::npos) return;
                    if (wrap) flushRun();
                    from = to + kZeroSpace.size();
                }
            }
            if (!wrap) {
                addWord(word.find(kSoftHyphen) == std::string_view::npos ? word : std::string_view(withoutSoftHyphens(word)), it);
                return;
            }
            // word-break: keep-all, no breaks between CJK characters (Korean words stay
            // whole: donga.com's menu wrapped a syllable or two a line); break-all, between
            // any two.
            const auto wb = it.style->word_break;
            // Between two characters a break is allowed when either is CJK (or the first a
            // hyphen); never before closing punctuation or what's inseparable ("…": joongang.co.kr's
            // "효과도…물음표" went "효과도" / "…물음표"), nor after opening punctuation (UAX #14).
            const auto noBreakBefore = [](uint32_t c) {
                switch (c) {
                    case 0x2024: case 0x2025: case 0x2026: case 0xFE19:                       // IN
                    case ',': case '.': case ':': case ';': case '!': case '?': case ')': case ']': case '}':
                    case 0x3001: case 0x3002: case 0xFF0C: case 0xFF0E: case 0xFF1A: case 0xFF1B: case 0xFF01: case 0xFF1F:
                    case 0x300D: case 0x300F: case 0x3009: case 0x300B: case 0x3011: case 0xFF09: case 0xFF3D: case 0xFF5D:
                    case 0x2019: case 0x201D: case 0x00BB: case 0x30FC: case 0x3005: case 0x309D: case 0x309E: case 0x30FD: case 0x30FE:
                    case 0x00B7: case 0x30FB: case 0xFF65: case '%': case 0xFF05:
                        return true;
                    default: return false;
                }
            };
            const auto noBreakAfter = [](uint32_t c) {
                switch (c) {
                    case '(': case '[': case '{': case 0x300C: case 0x300E: case 0x3008: case 0x300A: case 0x3010:
                    case 0xFF08: case 0xFF3B: case 0xFF5B: case 0x2018: case 0x201C: case 0x00AB:
                        return true;
                    default: return false;
                }
            };
            const auto cjkChar = [&](uint32_t c) {
                return wb == ComputedStyle::WordBreak::BreakAll || (wb != ComputedStyle::WordBreak::KeepAll && breaksAroundCodePoint(c));
            };
            if (word.empty()) return;
            size_t start = 0;
            size_t i = 0, len = 1;
            uint32_t prev = decodeAt(word, 0, len);
            i = len;
            while (i < word.size()) {
                size_t next_len = 1;
                const uint32_t cp = decodeAt(word, i, next_len);
                const bool hyphen = prev == '-' && i - 1 > start;
                // After an ellipsis, a break, in any script and with keep-all too (UAX #14
                // forbids one only before it: joongang.co.kr's "위협에…암호화폐" went whole
                // onto the next line).
                const bool after_ellipsis = prev == 0x2026 || prev == 0x2025 || prev == 0x22EF;
                if ((cjkChar(prev) || cjkChar(cp) || hyphen || after_ellipsis) && !noBreakBefore(cp) && !noBreakAfter(prev)) {
                    addHyphenable(word.substr(start, i - start), it);
                    flushRun();
                    start = i;
                }
                prev = cp;
                i += next_len;
            }
            if (start < word.size()) addHyphenable(word.substr(start), it);
        }

        void addText(const InlineItem& it) {
            const WhiteSpace ws = it.style->white_space;
            const bool collapsible = isCollapsible(ws) || ws == WhiteSpace::PreLine;
            bool word_start = !prev_was_word_;
            const std::string text = transformed(it.text, it.style->text_transform, word_start);
            const bool wrap = canWrap(ws);
            size_t i = 0;
            std::string word;
            while (i < text.size()) {
                const char c = text[i];
                if (keepsNewlines(ws) && c == '\n') {
                    addBreakableWord(word, it, wrap);
                    word.clear();
                    flushRun();
                    pending_space_ = false;
                    has_line_space_ = false;
                    endLine(true);
                    ++i;
                    continue;
                }
                if (isSpaceChar(c)) {
                    addBreakableWord(word, it, wrap);
                    word.clear();
                    flushRun();
                    if (collapsible) {
                        if (!after_space_ || !pending_space_) {
                            pending_space_ = true;
                            space_style_ = it.style;
                            space_source_ = it.source;
                            space_background_ = it.background;
                            space_link_ = it.link;
                            space_deco_ = it.deco;
                        }
                        after_space_ = true;
                        while (i < text.size() && isSpaceChar(text[i]) && !(keepsNewlines(ws) && text[i] == '\n')) ++i;
                        continue;
                    }
                    // Preserved: each one is its own run, and may hang past the edge.
                    addSpaceIfPending();
                    Chunk sp;
                    sp.kind = Chunk::Word;
                    sp.text = c == '\t' ? std::string("    ") : std::string(" ");
                    sp.width = l_.text_.width(" ", fontOf(*it.style)) + (c == '\t' ? 0 : it.style->word_spacing);
                    if (c == '\t') {
                        // To the next stop, so many spaces or px apart (its own: a <pre>'s
                        // <code> may say), from the block's edge; the one after if that's
                        // hardly any way.
                        const float space = sp.width, stop = it.style->tab_px ? it.style->tab_size : it.style->tab_size * space;
                        const float gone = x_ + (has_line_space_ ? line_space_.width : 0);
                        sp.width = stop > 0 ? stop - std::fmod(std::max(0.0f, gone), stop) : 0;
                        if (stop > 0 && sp.width < space / 2) sp.width += stop;
                    }
                    sp.style = it.style;
                    sp.space = it.source;
                    sp.background = it.background;
                    sp.link = it.link;
                    sp.deco = it.deco;
                    pushChunk(std::move(sp));
                    flushRun();
                    ++i;
                    continue;
                }
                word += c;
                ++i;
            }
            addBreakableWord(word, it, wrap);
            prev_was_word_ = !word.empty();
        }

        // text-align: justify: what's left of a line that wrapped, shared out between its words
        // (each a piece of its own then). False if there's nowhere to put it.
        bool justifyLine(float extra) {
            const auto spaces = [](const Box::Fragment& f) {
                return f.atomic || !f.style || !isCollapsible(f.style->white_space) ? 0 : std::ranges::count(f.text, ' ');
            };
            ptrdiff_t gaps = 0;
            for (const auto& f : line_) gaps += spaces(f);
            if (gaps == 0) return false;
            const float each = extra / static_cast<float>(gaps);
            float moved = 0;
            std::vector<Box::Fragment> out;
            out.reserve(line_.size() + static_cast<size_t>(gaps));
            for (auto& f : line_) {
                f.x += moved;
                if (spaces(f) == 0) {
                    out.push_back(std::move(f));
                    continue;
                }
                const FontSpec font = fontOf(*f.style);
                float at = 0;   // how far into it as it was
                for (size_t from = 0; from < f.text.size();) {
                    const size_t space = f.text.find(' ', from), to = space == std::string::npos ? f.text.size() : space + 1;
                    const float end = to == f.text.size() ? f.w : l_.text_.width(std::string_view(f.text).substr(0, to), font);
                    Box::Fragment piece = f;
                    piece.text = f.text.substr(from, to - from);
                    piece.x = f.x + at;
                    piece.w = end - at + (space == std::string::npos ? 0 : each);   // (an underline goes on under the gap)
                    if (space != std::string::npos) f.x += each, moved += each;
                    if (from > 0) piece.join = LineJoin::None;
                    out.push_back(std::move(piece));
                    at = end;
                    from = to;
                }
            }
            line_ = std::move(out);
            return true;
        }

        // `last`: the block's last, or one before a <br>: text-align-last's.
        void endLine(bool forced, bool last = true) {
            const ComputedStyle& container = *b_.style;
            const FontSpec strut_font = fontOf(container);
            const float strut_a = l_.text_.ascent(strut_font);
            const float strut_d = l_.text_.descent(strut_font);
            // Half the leading goes above, down to a whole pixel, and the rest below
            // (Chromium's: text of two sizes in a line made it half a pixel too tall).
            const float strut_line = l_.lineHeightOf(container);
            float above = strut_a + std::floor((strut_line - (strut_a + strut_d)) / 2), below = strut_line - above;
            if (line_.empty() && !forced) above = below = 0;
            // The line height quirk (quirks and limited quirks): a line of only atomics, no
            // text, has no strut, nor the empty inlines around them: it's as tall as they are
            // (ytn.co.kr's 1px ad <iframe> in a <div> was a line tall).
            bool textless = false;
            const auto hasInlineEdges = [](const ComputedStyle& st) {
                for (int e = 0; e < 4; ++e)
                    if (st.border_width[e] > 0 || st.padding[e].px != 0 || st.padding[e].hasPercent() ||
                        st.margin[e].px != 0 || st.margin[e].hasPercent())
                        return true;
                return false;
            };
            if (l_.line_quirk_ && !line_.empty()) {
                textless = true;
                for (const auto& f : line_)
                    if (!f.atomic && (!f.style || (f.source && f.source->isHtml("br")) || f.text.find_first_not_of(' ') != std::string::npos || hasInlineEdges(*f.style))) {
                        textless = false;
                        break;
                    }
                if (textless) above = below = 0;
            }

            const auto textShift = [&](const ComputedStyle& s) {
                // Measured from the parent's size; "smaller" is what usually got us here.
                if (s.vertical_align == VerticalAlign::Sub) return s.font_size * 1.2f / 5 + 1;
                if (s.vertical_align == VerticalAlign::Super) return -(s.font_size * 1.2f / 3 + 1);
                if (s.vertical_align == VerticalAlign::Middle && &s != &container) {
                    // Its middle at the baseline plus half the x-height (as for an atomic).
                    const FontSpec f = fontOf(s);
                    return (l_.text_.ascent(f) - l_.text_.descent(f)) / 2 - container.font_size * 0.25f;
                }
                return 0.0f;
            };
            // How far the inlines it's in are raised or lowered, all of them: a superscript in
            // a superscript goes up from the raised one (weather.go.kr's ℃ in its temperature).
            const auto parentsShift = [&](const Box::Fragment& f) {
                float total = 0;
                for (const Box* d = f.deco; d && d->style; d = d->deco_parent) total += textShift(*d->style);
                return total;
            };
            const auto textShiftOf = [&](const Box::Fragment& f) {
                if (f.deco) return parentsShift(f);
                // (A block's or cell's own vertical-align isn't its text's: loose text beside
                // a block in a <td>, middle by default, was 2px low and its line 2px taller.)
                return f.style->display == Display::Inline ? textShift(*f.style) : 0.0f;
            };
            const auto parentStyle = [](const Box::Fragment& f) -> const ComputedStyle* { return f.deco ? f.deco->style : nullptr; };
            // An atomic's: its parents', and its own super or sub (middle is in its baseline).
            const auto atomicShift = [&](const Box::Fragment& f) {
                const VerticalAlign va = f.atomic->style->vertical_align;
                return parentsShift(f) + (va == VerticalAlign::Super || va == VerticalAlign::Sub ? textShift(*f.atomic->style) : 0.0f);
            };

            // vertical-align: top and bottom boxes sit at the line's edges: they don't take
            // part in the baseline, and only make the line taller if it's shorter than them.
            const auto edgeAligned = [](const Box& a) {
                return a.style->vertical_align == VerticalAlign::Top || a.style->vertical_align == VerticalAlign::Bottom;
            };
            const auto totalOf = [](const Box& a) { return a.outerHeight() + a.margin[Top] + a.margin[Bottom]; };
            for (const auto& f : line_) {
                if (f.atomic) {
                    if (edgeAligned(*f.atomic)) continue;
                    const float total = totalOf(*f.atomic);
                    const float to_baseline = atomicBaseline(*f.atomic, parentStyle(f));
                    const float pshift = atomicShift(f);
                    above = std::max(above, to_baseline - pshift);
                    below = std::max(below, total - to_baseline + pshift);
                    continue;
                }
                if (textless) continue;
                const FontSpec font = fontOf(*f.style);
                const float a = l_.text_.ascent(font), d = l_.text_.descent(font);
                const float line = l_.lineHeightOf(*f.style);
                const float over = a + std::floor((line - (a + d)) / 2);
                const float shift = textShiftOf(f);
                above = std::max(above, over - shift);
                below = std::max(below, line - over + shift);
            }

            for (const auto& f : line_)
                if (f.atomic && edgeAligned(*f.atomic)) {
                    const float total = totalOf(*f.atomic);
                    if (f.atomic->style->vertical_align == VerticalAlign::Top) below = std::max(below, total - above);
                    else above = std::max(above, total - below);
                }

            // Drop whitespace hanging off the end of the line.
            float line_w = line_.empty() ? line_left_ : line_.back().x + line_.back().w;
            if (!line_.empty() && !line_.back().atomic && line_.back().style && isCollapsible(line_.back().style->white_space)) {
                auto& last = line_.back();
                if (!last.text.empty() && last.text.back() == ' ') {
                    last.text.pop_back();
                    last.w = l_.text_.width(last.text, fontOf(*last.style));
                    line_w = last.x + last.w;
                }
            }

            if (!line_.empty() && tail_spacer_ > line_w) line_w = tail_spacer_;
            tail_spacer_ = -1;
            if (!line_.empty()) b_.inline_extent = std::max(b_.inline_extent, line_w);

            using Last = ComputedStyle::LastLine;
            const Last own = last ? container.last_line : Last::Auto;
            const bool justified = !container.rtl && (own == Last::Justify || (own == Last::Auto && !last && container.justify));
            if (justified && b_.width < kUnbounded && line_right_ - line_w > 0.5f && justifyLine(line_right_ - line_w)) line_w = line_right_;

            const float shift = alignShift(line_w, own);
            movePlaced(shift);

            const float baseline = y_ + above;
            b_.last_baseline = baseline;
            for (auto& f : line_) {
                f.x += shift;
                f.baseline = baseline;
                f.line = line_index_;
                if (f.atomic) {
                    Box* a = f.atomic;
                    a->x = f.x + a->margin[Left];
                    if (a->style->vertical_align == VerticalAlign::Top) a->y = y_ + a->margin[Top];
                    else if (a->style->vertical_align == VerticalAlign::Bottom) a->y = y_ + above + below - totalOf(*a) + a->margin[Top];
                    else a->y = baseline + atomicShift(f) - atomicBaseline(*a, parentStyle(f)) + a->margin[Top];
                    f.y = a->y;
                    f.h = a->outerHeight();
                } else {
                    const FontSpec font = fontOf(*f.style);
                    f.box_top = baseline - l_.text_.ascent(font) + textShiftOf(f);
                    f.box_h = l_.text_.ascent(font) + l_.text_.descent(font);
                    f.y = f.box_top;
                    f.h = f.box_h;
                }
                b_.fragments.push_back(std::move(f));
            }
            line_.clear();
            ++line_index_;
            y_ = clampCoord(y_ + above + below);
            line_has_content_ = false;
            after_space_ = true;
            next_join_ = LineJoin::None;
            for (Box* k : deferred_floats_) l_.placeFloat(*k, flow_, b_.width, y_);
            deferred_floats_.clear();
            beginLine();
        }

        Layouter& l_;
        Box& b_;
        Flow flow_;
        float first_line_indent_ = 0;
        float line_left_ = 0, line_right_ = 0;
        float x_ = 0, y_ = 0;
        std::vector<Box::Fragment> line_;
        std::vector<Chunk> run_;
        std::vector<Box*> deferred_floats_;
        std::vector<Box*> placed_on_line_;   // absolutely positioned, inline-level
        Chunk line_space_;
        bool has_line_space_ = false;
        bool pending_space_ = false;
        bool after_space_ = true;
        bool line_has_content_ = false;
        bool prev_was_word_ = false;
        LineJoin next_join_ = LineJoin::None;   // for the first of the line now begun
        const ComputedStyle* space_style_ = nullptr;
        const Node* space_source_ = nullptr;
        Color space_background_{0, 0, 0, 0};
        const Box* space_deco_ = nullptr;
        float tail_spacer_ = -1;   // where a closing spacer after the line's last fragment ends
        uint32_t line_index_ = 0;
        const Node* space_link_ = nullptr;
    };

    // ── Painting ──────────────────────────────────────────────────────────────

    static Color fadedRaw(Color c, float opacity) {
        c.a = static_cast<uint8_t>(std::lround(static_cast<float>(c.a) * opacity));
        return c;
    }
    // A colour painted: faded, and through the filters of what it's in (all but blur: each
    // a colour function, so the same done to each colour as to the whole; kbs.co.kr's
    // dark mode makes its icons white with filter: brightness(0) invert(1), and no element
    // but a picture had its filter).
    Color faded(Color c, float opacity) const {
        c = fadedRaw(c, opacity);
        for (auto it = color_filters_.rbegin(); it != color_filters_.rend(); ++it) c = filterColor(c, **it);
        return c;
    }
    // A picture's filters: its own, then those of what it's in, innermost first.
    std::shared_ptr<const std::vector<Filter>> pictureFilters(const ComputedStyle& s) const {
        if (color_filters_.empty()) return s.filter;
        auto all = std::make_shared<std::vector<Filter>>();
        // (Its own colour ones are on the stack already, pushed when it was begun.)
        if (s.filter)
            for (const Filter& f : *s.filter)
                if (f.kind == Filter::Kind::Blur) all->push_back(f);
        for (auto it = color_filters_.rbegin(); it != color_filters_.rend(); ++it)
            for (const Filter& f : **it)
                if (f.kind != Filter::Kind::DropShadow) all->push_back(f);   // (the group it's in casts that)
        return all;
    }

    // Every stop the same colour: the gradient is that colour wherever it's drawn.
    static bool solidGradient(const Gradient& g) {
        if (g.stops.empty()) return false;
        const Color c = g.stops.front().color;
        return std::all_of(g.stops.begin(), g.stops.end(), [&](const GradientStop& st) {
            return st.color.r == c.r && st.color.g == c.g && st.color.b == c.b && st.color.a == c.a;
        });
    }

    void addRect(float x, float y, float w, float h, Color c, float radius = 0) {
        if (w <= 0 || h <= 0 || !c.visible()) return;
        PaintOp op;
        op.kind = PaintKind::Rect;
        op.x = x;
        op.y = y;
        op.w = w;
        op.h = h;
        op.color = c;
        op.radius = radius;
        out_->ops.push_back(std::move(op));
    }

    // Background (or mask) layers, bottom first. `tint`: draw the images' alpha in that colour.
    // `canvas`: paint over this area instead of the box's own (the root's background).
    void paintLayers(const Box& b, float x, float y, const BackgroundLayers& layers, float opacity, const Color* tint, Rect canvas,
                     bool use_canvas) {
        const float w = b.outerWidth(), h = b.outerHeight();
        const auto area = [&](BackgroundBox which) {
            Rect r{x, y, w, h};
            if (which == BackgroundBox::Border) return r;
            r.x += b.border[Left];
            r.y += b.border[Top];
            r.w -= b.border[Left] + b.border[Right];
            r.h -= b.border[Top] + b.border[Bottom];
            if (which == BackgroundBox::Content) {
                r.x += b.padding[Left];
                r.y += b.padding[Top];
                r.w -= b.padding[Left] + b.padding[Right];
                r.h -= b.padding[Top] + b.padding[Bottom];
            }
            r.w = std::max(0.0f, r.w);
            r.h = std::max(0.0f, r.h);
            return r;
        };
        constexpr size_t kMaxTiles = 10'000;
        for (size_t i = layers.images.size(); i-- > 0;) {
            const BackgroundImage& image = layers.images[i];
            if (image.none()) continue;
            if (tint && !image.gradient && image.url.empty()) continue;
            const auto pick = [&](const auto& list) { return list[i % list.size()]; };
            if (layers.sizes.empty() || layers.positions.empty() || layers.repeats.empty() || layers.origins.empty() || layers.clips.empty()) return;
            const Rect origin = area(pick(layers.origins));
            const Rect clip = use_canvas ? canvas : area(pick(layers.clips));
            if (clip.w <= 0 || clip.h <= 0) continue;
            // What the image brings: a size, a shape, or (a gradient) neither.
            std::optional<float> iw, ih;
            float ratio = 0;
            if (!image.url.empty()) {
                if (!images_) continue;
                if (const auto size = images_->imageSize(image.url)) {
                    iw = size->first;
                    ih = size->second;
                    if (*ih > 0) ratio = *iw / *ih;
                } else if (const auto rr = images_->imageRatio(image.url)) {
                    ratio = *rr;
                } else {
                    wantImage(image.url, origin.x, origin.y);
                    continue;
                }
            } else if (tint) {
                continue;   // a gradient mask: drawn as if there were none
            }
            const BackgroundSize size = pick(layers.sizes);
            float tw = 0, th = 0;
            if (size.kind != BackgroundSize::Kind::Explicit) {
                if (ratio > 0) {
                    const float k = size.kind == BackgroundSize::Kind::Contain ? std::min(origin.w / ratio, origin.h) : std::max(origin.w / ratio, origin.h);
                    th = k;
                    tw = k * ratio;
                } else {
                    tw = origin.w;
                    th = origin.h;
                }
            } else {
                const bool aw = size.width.is_auto, ah = size.height.is_auto;
                if (!aw) tw = size.width.resolve(origin.w);
                if (!ah) th = size.height.resolve(origin.h);
                if (aw && ah) {
                    if (iw && ih) { tw = *iw; th = *ih; }
                    else if (ratio > 0) {
                        const float k = std::min(origin.w / ratio, origin.h);
                        tw = k * ratio;
                        th = k;
                    } else { tw = origin.w; th = origin.h; }
                } else if (aw) {
                    tw = ratio > 0 ? th * ratio : iw ? *iw : origin.w;
                } else if (ah) {
                    th = ratio > 0 ? tw / ratio : ih ? *ih : origin.h;
                }
            }
            if (!(tw > 0.01f) || !(th > 0.01f) || tw > kMaxCoord || th > kMaxCoord) continue;
            const auto [pos_x, pos_y] = pick(layers.positions);
            const float px = origin.x + pos_x.px + pos_x.percent * (origin.w - tw) / 100.0f;
            const float py = origin.y + pos_y.px + pos_y.percent * (origin.h - th) / 100.0f;
            const auto [rx, ry] = pick(layers.repeats);
            float x0 = px, y0 = py;
            if (rx) x0 = px - std::ceil((px - clip.x) / tw) * tw;
            if (ry) y0 = py - std::ceil((py - clip.y) / th) * th;
            const float x_end = rx ? clip.x + clip.w : px + tw * 0.5f;
            const float y_end = ry ? clip.y + clip.h : py + th * 0.5f;
            // A picture one pixel across, repeated across, is that picture stretched across: one
            // op, not one a tile (kbs.co.kr's 1px bg-black.png was 12000 of its 14000). So for
            // one a pixel high, repeated down.
            if (!image.gradient && images_ && !use_canvas)
                if (const auto natural = images_->imageSize(image.url)) {
                    if (rx && natural->first == 1 && x_end > x0) tw = x_end - x0;
                    if (ry && natural->second == 1 && y_end > y0) th = y_end - y0;
                }
            const double tiles = (rx ? std::ceil((x_end - x0) / tw) : 1.0) * (ry ? std::ceil((y_end - y0) / th) : 1.0);
            if (!(tiles <= static_cast<double>(kMaxTiles))) continue;
            PaintOp begin;
            begin.kind = PaintKind::ClipBegin;
            begin.x = clip.x;
            begin.y = clip.y;
            begin.w = clip.w;
            begin.h = clip.h;
            out_->ops.push_back(begin);
            for (float ty = y0; ty < y_end; ty += th) {
                for (float tx = x0; tx < x_end; tx += tw) {
                    if (tx + tw <= clip.x || ty + th <= clip.y || tx >= clip.x + clip.w || ty >= clip.y + clip.h) {
                        if (!rx) break;
                        continue;
                    }
                    PaintOp op;
                    op.x = tx;
                    op.y = ty;
                    op.w = tw;
                    op.h = th;
                    if (image.gradient && solidGradient(*image.gradient) && tx <= clip.x && ty <= clip.y && tx + tw >= clip.x + clip.w &&
                        ty + th >= clip.y + clip.h && !use_canvas) {
                        // One colour over all it's clipped to — the inner fill of a gradient
                        // border (linear-gradient(#fff, #fff) to the padding box over a gradient
                        // to the border box): that box, its corners rounded inside the border's
                        // (the clip is a rectangle; aladin.co.kr's round search box was square).
                        op.kind = PaintKind::Rect;
                        op.x = clip.x;
                        op.y = clip.y;
                        op.w = clip.w;
                        op.h = clip.h;
                        op.color = faded(image.gradient->stops.front().color, opacity);
                        const ComputedStyle& bs = *b.style;
                        float radii[4][2];
                        for (int c = 0; c < 4; ++c) {
                            radii[c][0] = std::max(0.0f, bs.radius[c][0].resolve(w));
                            radii[c][1] = std::max(0.0f, bs.radius[c][1].resolve(h));
                        }
                        fitRadii(radii, w, h);
                        const bool uniform = std::all_of(std::begin(radii), std::end(radii), [&](const float* r) { return r[0] == radii[0][0] && r[1] == radii[0][1]; });
                        const float inset = std::max(clip.x - x, clip.y - y);
                        if (uniform && radii[0][0] == radii[0][1] && radii[0][0] - inset > 0) op.radius = radii[0][0] - inset;
                    } else if (image.gradient) {
                        op.kind = PaintKind::Gradient;
                        op.gradient = image.gradient;
                        // Filling a box with rounded corners, all alike: drawn rounded (the
                        // clip is a rectangle; naver.com's pill buttons were squares).
                        if (tx == clip.x && ty == clip.y && tw == clip.w && th == clip.h && !use_canvas) {
                            const ComputedStyle& bs = *b.style;
                            float radii[4][2];
                            for (int c = 0; c < 4; ++c) {
                                radii[c][0] = std::max(0.0f, bs.radius[c][0].resolve(w));
                                radii[c][1] = std::max(0.0f, bs.radius[c][1].resolve(h));
                            }
                            fitRadii(radii, w, h);
                            const bool uniform = std::all_of(std::begin(radii), std::end(radii), [&](const float* r) {
                                return r[0] == radii[0][0] && r[1] == radii[0][1];
                            });
                            const float inset_x = clip.x - x, inset_y = clip.y - y;   // a padding or content box's
                            const float rx = radii[0][0] - inset_x, ry = radii[0][1] - inset_y;
                            if (uniform && rx > 0 && ry > 0) {
                                op.radius = rx;
                                op.radius_y = ry;
                            }
                        }
                        if (opacity < 1) {
                            // Its colours faded: what draws it goes by the stops alone.
                            auto copy = std::make_shared<Gradient>(*image.gradient);
                            for (GradientStop& st : copy->stops) st.color = faded(st.color, opacity);
                            op.gradient = std::move(copy);
                        }
                        op.color = fadedRaw(Color{255, 255, 255, 255}, opacity);
                    } else {
                        op.kind = PaintKind::Image;
                        op.text = image.url;
                        if (b.style) op.filter = pictureFilters(*b.style), op.pixelated = b.style->pixelated;
                        op.tint = tint != nullptr;
                        op.color = tint ? *tint : fadedRaw(Color{255, 255, 255, 255}, opacity);
                    }
                    out_->ops.push_back(std::move(op));
                    if (!rx) break;
                }
                if (!ry) break;
            }
            PaintOp end;
            end.kind = PaintKind::ClipEnd;
            out_->ops.push_back(end);
        }
    }

    void addBoxPaint(float x, float y, float w, float h, std::shared_ptr<const BoxPaint> box) {
        if (!(w > 0) || !(h > 0) || w > kMaxCoord || h > kMaxCoord) return;
        PaintOp op;
        op.kind = PaintKind::Box;
        op.x = x;
        op.y = y;
        op.w = w;
        op.h = h;
        op.box = std::move(box);
        out_->ops.push_back(std::move(op));
    }

    void paintShadows(const BoxPaint& base, float x, float y, float opacity, bool inset, const std::vector<BoxShadow>& shadows) {
        // The first is on top: painted last.
        for (size_t i = shadows.size(); i-- > 0;) {
            const BoxShadow& sh = shadows[i];
            if (sh.inset != inset || !sh.color.visible()) continue;
            auto p = std::make_shared<BoxPaint>(base);
            p->part = inset ? BoxPaint::Part::InsetShadow : BoxPaint::Part::OuterShadow;
            p->shadow = sh;
            p->shadow.color = faded(sh.color, opacity);
            if (inset) {
                p->ox = p->oy = 0;
                addBoxPaint(x, y, base.w, base.h, std::move(p));
                continue;
            }
            // Room for the blur, the spread and the offset around the box.
            const float m = std::max(0.0f, sh.spread) + sh.blur * 1.5f + 1;
            const float left = std::max(0.0f, m - sh.x), top = std::max(0.0f, m - sh.y);
            const float right = std::max(0.0f, m + sh.x), bottom = std::max(0.0f, m + sh.y);
            p->ox = left;
            p->oy = top;
            addBoxPaint(x - left, y - top, base.w + left + right, base.h + top + bottom, std::move(p));
        }
    }

    // Whether Chromium would draw this with its own theme instead of its CSS border.
    static bool nativeControl(const Box& b) {
        if (!b.node || !b.style->native_look) return false;
        const ControlKind k = controlKind(b.node);
        return k == ControlKind::Text || k == ControlKind::Password || k == ControlKind::TextArea || k == ControlKind::Select ||
               k == ControlKind::Submit || k == ControlKind::Reset || k == ControlKind::Button;
    }

    // An outline: round the border box (outline-offset further out), taking no room.
    void paintOutline(const Box& b, float x, float y, float opacity) {
        const ComputedStyle& s = *b.style;
        if (!s.outline || s.outline_width <= 0 || s.hidden) return;
        const float o = s.outline_offset, t = s.outline_width;
        const float ox = x - o - t, oy = y - o - t, ow = b.outerWidth() + 2 * (o + t), oh = b.outerHeight() + 2 * (o + t);
        if (ow <= 0 || oh <= 0) return;
        const Color c = faded(s.outline_color_set ? s.outline_color : s.color, opacity);
        // Round where the box's corners are.
        auto p = std::make_shared<BoxPaint>();
        bool rounded = false;
        float inner[4][2];
        for (int i = 0; i < 4; ++i) {
            inner[i][0] = std::max(0.0f, s.radius[i][0].resolve(b.outerWidth()));
            inner[i][1] = std::max(0.0f, s.radius[i][1].resolve(b.outerHeight()));
        }
        fitRadii(inner, b.outerWidth(), b.outerHeight());
        for (int i = 0; i < 4; ++i) {
            const bool round = inner[i][0] > 0 && inner[i][1] > 0;
            rounded = rounded || round;
            for (int k = 0; k < 2; ++k) p->radii[i][k] = round ? std::max(0.0f, inner[i][k] + o + t) : 0;
            p->border[i] = t;
            p->colors[i] = c;
            p->styles[i] = BorderStyle::Solid;
        }
        if (rounded) {
            p->part = BoxPaint::Part::Border;
            p->w = ow;
            p->h = oh;
            fitRadii(p->radii, ow, oh);
            addBoxPaint(ox, oy, ow, oh, std::move(p));
            return;
        }
        addRect(ox, oy, ow, t, c);
        addRect(ox, oy + oh - t, ow, t, c);
        addRect(ox, oy + t, t, oh - 2 * t, c);
        addRect(ox + ow - t, oy + t, t, oh - 2 * t, c);
    }

    void addLink(const Node& a, float x, float y, float w, float h) {
        if (const std::string* href = a.attr("href")) out_->links.push_back({x, y, w, h, *href, currentPin()});
    }

    // A box of the tree's own decoration: its ops marked as its, and where they were painted
    // kept, so a change to its decoration alone can paint just them again. (Not with colour
    // filters from what it's in, nor for the canvas's background or a native control.)
    // A box's background clipped to its text (background-clip: text), while its contents paint.
    struct ClipText {
        std::shared_ptr<const Gradient> gradient;
        Color color;
        float x = 0, y = 0, w = 0, h = 0;
    };
    std::optional<ClipText> clip_text_;
    // Inline boxes' (a <span> with background-clip: text, vuejs.org's "Progressive"), over all
    // their lines together: what their fragments' text is filled with. Found in the fragment's
    // chain of inlines.
    std::unordered_map<const Box*, ClipText> inline_clip_text_;
    static ClipText clipTextOf(const ComputedStyle& s, float x, float y, float w, float h) {
        ClipText ct;
        ct.color = s.background;
        if (s.background_layers)
            for (const BackgroundImage& im : s.background_layers->images)
                if (im.gradient) {
                    ct.gradient = im.gradient;
                    break;
                }
        ct.x = x;
        ct.y = y;
        ct.w = w;
        ct.h = h;
        return ct;
    }

    void paintFrame(const Box& b, float x, float y, float opacity) {
        if (places_only_) return;
        if (&b == skip_background_) ++unsettled_;
        const size_t from = out_->ops.size();
        paintFrameOps(b, x, y, opacity);
        b.deco_x = x;
        b.deco_y = y;
        b.deco_opacity = opacity;
        b.decorated = color_filters_.empty() && &b != skip_background_ && !nativeControl(b);
        for (size_t i = from; i < out_->ops.size(); ++i) out_->ops[i].decoration_of = &b;
    }
    // A cell with nothing in it (what's floated is something; what's positioned isn't).
    static bool emptyCell(const Box& b) {
        return b.fragments.empty() && std::ranges::all_of(b.kids, [](const auto& k) {
            return k->kind == BoxKind::Text ? k->text.find_first_not_of(" \t\r\n\f") == std::string::npos
                                            : k->style && (k->style->position == Position::Absolute || k->style->position == Position::Fixed);
        });
    }
    void paintFrameOps(const Box& b, float x, float y, float opacity) {
        // The picture (or control) inside a block-level replaced element: its block has the
        // frame, outline and shadows; drawn again here they were a second box around the
        // content (twitch.tv's display:flex search field, its border an inset shadow).
        if (b.picture_inside) return;
        if (b.style && b.style->outline) paintOutline(b, x, y, opacity);
        const ComputedStyle& s = *b.style;
        const float w = b.outerWidth(), h = b.outerHeight();
        if (s.hidden) return;
        if (s.hides_empty_cells && !s.border_collapse && s.display == Display::TableCell && emptyCell(b)) return;
        if (nativeControl(b)) {
            // Chromium's light theme: a 1px #767676 outline with corners of 2, darker when
            // it has the keyboard; the fill is the control's own.
            const bool focused = forms().focused == b.node;
            addRect(x, y, w, h, faded(s.background, opacity), 2);
            auto p = std::make_shared<BoxPaint>();
            p->part = BoxPaint::Part::Border;
            p->w = w;
            p->h = h;
            const float bw = focused ? 2 : 1;
            for (int i = 0; i < 4; ++i) {
                p->radii[i][0] = p->radii[i][1] = 2;
                p->border[i] = bw;
                p->colors[i] = faded(focused ? Color{0x10, 0x10, 0x10, 255} : Color{0x76, 0x76, 0x76, 255}, opacity);
                p->styles[i] = BorderStyle::Solid;
            }
            fitRadii(p->radii, w, h);
            addBoxPaint(x, y, w, h, std::move(p));
            return;
        }
        // Corners, as lengths of this box, fitted so neighbours don't overlap.
        BoxPaint base;
        base.w = w;
        base.h = h;
        bool rounded = false;
        for (int i = 0; i < 4; ++i) {
            base.radii[i][0] = std::max(0.0f, s.radius[i][0].resolve(w));
            base.radii[i][1] = std::max(0.0f, s.radius[i][1].resolve(h));
            if (base.radii[i][0] <= 0 || base.radii[i][1] <= 0) base.radii[i][0] = base.radii[i][1] = 0;
            rounded = rounded || base.radii[i][0] > 0;
        }
        fitRadii(base.radii, w, h);
        if (s.backdrop_filter && opacity > 0 && w > 0 && h > 0) {
            PaintOp op;
            op.kind = PaintKind::Backdrop;
            op.x = x;
            op.y = y;
            op.w = w;
            op.h = h;
            op.filter = s.backdrop_filter;
            op.opacity = opacity;
            if (rounded) op.clip_shape = std::make_shared<const Contours>(roundedRect(0, 0, w, h, base.radii));
            out_->ops.push_back(std::move(op));
        }
        // One circular radius all round is what a plain rectangle can do.
        const float r0 = base.radii[0][0];
        bool uniform = true;
        for (int i = 0; i < 4; ++i) uniform = uniform && base.radii[i][0] == r0 && base.radii[i][1] == r0;
        for (int i = 0; i < 4; ++i) {
            base.border[i] = b.border[i];
            base.colors[i] = faded(s.border_color[i], opacity);
            base.styles[i] = s.border_style[i];
        }

        // (background-clip: text: the background's in the text, painted with it.)
        const bool own_background = &b != skip_background_ && !s.background_clip_text;
        if (&b != skip_background_ && s.box_shadow) paintShadows(base, x, y, opacity, false, *s.box_shadow);
        if (own_background && s.mask_ring) {
            // Background colour and gradients shown only in a band inside the edge.
            auto p = std::make_shared<BoxPaint>(base);
            p->part = BoxPaint::Part::Ring;
            p->background = faded(s.background, opacity);
            const bool content = s.mask_ring == 1 + static_cast<int>(BackgroundBox::Content);
            for (int i = 0; i < 4; ++i) p->border[i] = b.border[i] + (content ? b.padding[i] : 0);
            if (s.background_layers)
                for (size_t i = s.background_layers->images.size(); i-- > 0;)
                    if (const auto& g = s.background_layers->images[i].gradient) p->gradients.push_back(g);
            if (p->background.visible() || !p->gradients.empty()) addBoxPaint(x, y, w, h, std::move(p));
            if (s.box_shadow) paintShadows(base, x, y, opacity, true, *s.box_shadow);
        }
        // Gradients for a mask, each over the whole box (a ring around a countdown): the
        // background and its gradients through them. (Not with images among either.)
        bool gradient_mask = false;
        const bool group_masked = groupMask(b);   // (the group it begins is masked instead)
        if (own_background && s.mask_layers && !s.masked && !s.mask_ring && !s.mask_layers->images.empty() && !group_masked) {
            const BackgroundLayers& L = *s.mask_layers;
            gradient_mask = true;
            for (size_t i = 0; i < L.images.size() && gradient_mask; ++i) {
                const BackgroundSize& sz = L.sizes[i % L.sizes.size()];
                gradient_mask = L.images[i].gradient && sz.kind == BackgroundSize::Kind::Explicit && sz.width.is_auto && sz.height.is_auto;
            }
            if (gradient_mask && s.background_layers)
                for (const BackgroundImage& im : s.background_layers->images) gradient_mask = gradient_mask && !!im.gradient;
            if (gradient_mask) {
                auto p = std::make_shared<BoxPaint>(base);
                p->part = BoxPaint::Part::Masked;
                p->background = faded(s.background, opacity);
                if (s.background_layers)
                    for (size_t i = s.background_layers->images.size(); i-- > 0;) p->gradients.push_back(s.background_layers->images[i].gradient);
                for (const BackgroundImage& im : L.images) p->masks.push_back(im.gradient);
                p->mask_composite = s.mask_composite;
                if (p->background.visible() || !p->gradients.empty()) addBoxPaint(x, y, w, h, std::move(p));
            }
        }
        // A mask shows the background colour only where the mask's images are.
        const Color bg = !own_background || s.masked || s.mask_ring || gradient_mask ? Color{0, 0, 0, 0} : faded(s.background, opacity);
        if (bg.visible()) {
            if (uniform) {
                addRect(x, y, w, h, bg, r0);
            } else {
                auto p = std::make_shared<BoxPaint>(base);
                p->part = BoxPaint::Part::Background;
                p->background = bg;
                addBoxPaint(x, y, w, h, std::move(p));
            }
        }
        if (!own_background && &b != skip_background_ && s.box_shadow && !s.mask_ring && !gradient_mask) paintShadows(base, x, y, opacity, true, *s.box_shadow);
        if (own_background && !s.mask_ring && !gradient_mask) {
            if (s.masked) {
                const Color tint = faded(s.background, opacity);
                if (tint.visible()) paintLayers(b, x, y, *s.mask_layers, opacity, &tint, Rect{0, 0, 0, 0}, false);
            } else if (s.background_layers) {
                paintLayers(b, x, y, *s.background_layers, opacity, nullptr, Rect{0, 0, 0, 0}, false);
            }
            if (s.box_shadow) paintShadows(base, x, y, opacity, true, *s.box_shadow);
        }

        const float t = b.border[Top], rt = b.border[Right], bt = b.border[Bottom], l = b.border[Left];
        if (t <= 0 && rt <= 0 && bt <= 0 && l <= 0) return;
        // Square, solid and the same colour where sides meet: rectangles. Anything else is
        // drawn: rounded, patterned, shaded, or two colours meeting on a diagonal.
        bool plain = !rounded || b.collapsed_border;
        for (int i = 0; i < 4 && plain; ++i) {
            const BorderStyle st = s.border_style[i];
            if (b.border[i] > 0 && st != BorderStyle::Solid && st != BorderStyle::None && st != BorderStyle::Hidden && !b.collapsed_border) plain = false;
            const int next = (i + 1) % 4;
            if (b.border[i] > 0 && b.border[next] > 0 && std::max(b.border[i], b.border[next]) >= 2 && !(s.border_color[i] == s.border_color[next]) &&
                !b.collapsed_border)
                plain = false;
        }
        if (!plain) {
            auto p = std::make_shared<BoxPaint>(base);
            p->part = BoxPaint::Part::Border;
            addBoxPaint(x, y, w, h, std::move(p));
            return;
        }
        // A collapsed border is centred on the edge the two cells share.
        const float grow = b.collapsed_border ? 1 : 0;
        if (t > 0) addRect(x - grow * l, y - grow * t, w + grow * (l + rt), t * (1 + grow), faded(s.border_color[Top], opacity));
        if (bt > 0) addRect(x - grow * l, y + h - bt, w + grow * (l + rt), bt * (1 + grow), faded(s.border_color[Bottom], opacity));
        // Sides don't overlap at the corners, or a translucent colour would show twice there.
        const float side_top = grow > 0 ? y - t : y + t, side_h = grow > 0 ? h + t + bt : h - t - bt;
        if (l > 0 && side_h > 0) addRect(x - grow * l, side_top, l * (1 + grow), side_h, faded(s.border_color[Left], opacity));
        if (rt > 0 && side_h > 0) addRect(x + w - rt, side_top, rt * (1 + grow), side_h, faded(s.border_color[Right], opacity));
    }

    void addText(float x, float y, const std::string& text, const ComputedStyle& s, float opacity, const Node* source = nullptr) {
        PaintOp op;
        op.kind = PaintKind::Text;
        op.node = source;   // (its text node: what a Range over it measures)
        op.x = x;
        op.y = y;
        op.text = text;
        op.font = fontOf(s);
        op.unselectable = s.unselectable;
        const Color fill = s.has_text_fill ? s.text_fill : s.color;
        op.color = faded(fill, opacity);
        // background-clip: text (on it or a box it's in), the text not filled over it: the
        // background shows through the letters (nodejs.org's gradient heading was a box).
        if (clip_text_ && fill.a < 128) {
            if (clip_text_->gradient) {
                op.gradient = clip_text_->gradient;
                op.gx = clip_text_->x;
                op.gy = clip_text_->y;
                op.gw = clip_text_->w;
                op.gh = clip_text_->h;
                op.opacity = opacity;
                op.color = Color{0, 0, 0, 0};
            } else if (clip_text_->color.visible()) {
                op.color = faded(clip_text_->color, opacity);
            }
        }
        op.w = text_.width(text, op.font);
        op.h = text_.ascent(op.font) + text_.descent(op.font);
        out_->ops.push_back(std::move(op));
    }

    // A control's placeholder: its ::placeholder's colour (and opacity), or the usual grey.
    Color placeholderColor(const Node* n) const {
        const ComputedStyle* ph = styles_.placeholderOf(n);
        if (!ph) return Color{0x75, 0x75, 0x75, 255};
        return faded(ph->color, std::clamp(ph->opacity, 0.0f, 1.0f));
    }

    // Where a picture goes in its content box (w x h at x, y) by object-fit and
    // object-position, and which part of it shows there.
    void fitPicture(PaintOp& op, const ComputedStyle& s, float x, float y, float w, float h, const std::string& src) {
        op.x = x;
        op.y = y;
        op.w = w;
        op.h = h;
        using F = ComputedStyle::Fit;
        if (s.object_fit == F::Fill || w <= 0 || h <= 0) return;
        float iw = 0, ih = 0;
        if (const auto size = images_->imageSize(src)) { iw = size->first; ih = size->second; }
        else if (const auto ratio = images_->imageRatio(src); ratio && *ratio > 0) { iw = w; ih = w / *ratio; }   // a shape only
        if (iw <= 0 || ih <= 0) return;
        const float contain = std::min(w / iw, h / ih), cover = std::max(w / iw, h / ih);
        float scale = 1;
        switch (s.object_fit) {
            case F::Contain: scale = contain; break;
            case F::Cover: scale = cover; break;
            case F::None: scale = 1; break;
            case F::ScaleDown: scale = std::min(1.0f, contain); break;
            case F::Fill: break;
        }
        const float dw = iw * scale, dh = ih * scale;
        const float dx = x + s.object_x.resolve(w - dw), dy = y + s.object_y.resolve(h - dh);
        // What of it falls inside the box.
        const float x0 = std::max(x, dx), y0 = std::max(y, dy);
        const float x1 = std::min(x + w, dx + dw), y1 = std::min(y + h, dy + dh);
        if (x1 <= x0 || y1 <= y0) { op.w = op.h = 0; return; }
        op.x = x0;
        op.y = y0;
        op.w = x1 - x0;
        op.h = y1 - y0;
        op.u0 = (x0 - dx) / dw;
        op.v0 = (y0 - dy) / dh;
        op.u1 = (x1 - dx) / dw;
        op.v1 = (y1 - dy) / dh;
    }

    // An image not here yet, asked for; and where it's drawn, through the transforms it's in.
    void wantImage(const std::string& src, float x, float y) {
        ++unsettled_;
        if (out_->images_wanted.size() >= 512 || std::find(out_->images_wanted.begin(), out_->images_wanted.end(), src) != out_->images_wanted.end()) return;
        out_->images_wanted.push_back(src);
        if (!transforms_.empty()) {
            const auto p = transforms_.back().apply({x, y});
            x = p.x;
            y = p.y;
        }
        out_->images_wanted_at.resize(out_->images_wanted.size() - 1, {0.0f, 1e9f});
        out_->images_wanted_at.emplace_back(x, y);
    }

    // An <img>'s picture: content: url(...) on it replaces its own source, as browsers
    // do (voidlinux.org's logo is an <img> with no src and its picture in the style).
    [[nodiscard]] std::optional<std::string> imgSource(const Box& b) const {
        if (b.style && !b.style->content_image.empty() && b.node && b.node->isHtml("img") && !b.synthetic) return b.style->content_image;
        return imageSourceOf(b.node, {vw_, vh_});
    }

    void paintReplaced(const Box& b, float x, float y, float opacity) {
        if (places_only_) return;
        const ComputedStyle& s = *b.style;
        // (Its state, or its frame, is asked for as it's painted.)
        if (!b.node->isHtml("img") && !b.node->isHtml("iframe") && !b.node->isHtml("canvas") && b.node->ns != Namespace::Svg) ++unsettled_;
        paintFrame(b, x, y, opacity);
        if (s.hidden) {
            // Not shown, but fetched all the same, as browsers do: a page that hides each
            // picture until its load event (musinsa.com's banners) would wait forever.
            if (b.node->isHtml("img") && images_ && loadsLazily(b.node)) {
                if (const std::optional<std::string> src = imgSource(b); src && !src->empty() && !images_->imageSize(*src) && out_->lazy_images.size() < 10000)
                    ++unsettled_, out_->lazy_images.push_back({*src, y, b.height, x, b.width});
            } else if (b.node->isHtml("img") && images_)
                if (const std::optional<std::string> src = imgSource(b); src && !src->empty() && !images_->imageSize(*src))
                    wantImage(*src, x, y);
            return;
        }
        const float cx = x + b.border[Left] + b.padding[Left];
        const float cy = y + b.border[Top] + b.padding[Top];
        const Node* n = b.node;
        // An <iframe>: its area, for its page to be drawn in.
        if (n->isHtml("iframe")) {
            if (b.width <= 0 || b.height <= 0) return;
            PaintOp op;
            op.kind = PaintKind::Image;
            op.text = kFrameSource;
            op.node = n;
            op.x = cx;
            op.y = cy;
            op.w = b.width;
            op.h = b.height;
            op.color = fadedRaw(Color{255, 255, 255, 255}, opacity);
            out_->ops.push_back(std::move(op));
            return;
        }
        // A <canvas>: what its scripts drew, which whoever draws the page asks them for.
        if (n->isHtml("canvas")) {
            if (b.width <= 0 || b.height <= 0) return;
            PaintOp op;
            op.kind = PaintKind::Image;
            op.text = kCanvasSource;
            op.pixelated = s.pixelated;
            op.node = n;
            op.x = cx;
            op.y = cy;
            op.w = b.width;
            op.h = b.height;
            op.color = fadedRaw(Color{255, 255, 255, 255}, opacity);
            op.filter = pictureFilters(s);
            out_->ops.push_back(std::move(op));
            return;
        }
        // A picture: an <img>'s source, or a <video>'s poster (all of a video we show).
        const bool is_img = n->isHtml("img");
        if (is_img || n->isHtml("video")) {
            std::optional<std::string> chosen = is_img ? imgSource(b) : std::nullopt;
            if (!is_img && images_)
                if (std::string frame = videoSource(n); images_->imageSize(frame)) chosen = std::move(frame);   // its frame, once it has one
            const std::string* src = chosen ? &*chosen : is_img ? nullptr : n->attr("poster");
            if (src && src->empty()) src = nullptr;
            if (src && images_ && (images_->imageSize(*src) || images_->imageRatio(*src))) {
                PaintOp op;
                op.kind = PaintKind::Image;
                op.text = *src;
                op.pixelated = s.pixelated;
                op.node = n;   // (the page's own picture: printed, where a background isn't)
                op.color = fadedRaw(Color{255, 255, 255, 255}, opacity);
                op.filter = pictureFilters(s);
                fitPicture(op, s, cx, cy, b.width, b.height, *src);
                if (op.w <= 0 || op.h <= 0) return;
                // border-radius rounds the picture too: inside its border and padding (when
                // the picture reaches the corners).
                if (op.x <= cx + 0.5f && op.y <= cy + 0.5f && op.x + op.w >= cx + b.width - 0.5f && op.y + op.h >= cy + b.height - 0.5f) {
                    float radii[4][2];
                    const float bw = b.outerWidth(), bh = b.outerHeight();
                    for (int i = 0; i < 4; ++i) {
                        radii[i][0] = std::max(0.0f, s.radius[i][0].resolve(bw));
                        radii[i][1] = std::max(0.0f, s.radius[i][1].resolve(bh));
                    }
                    fitRadii(radii, bw, bh);
                    op.radius = std::max(0.0f, radii[0][0] - b.border[Left] - b.padding[Left]);
                    op.radius_y = std::max(0.0f, radii[0][1] - b.border[Top] - b.padding[Top]);
                    if (op.radius <= 0 || op.radius_y <= 0) op.radius = op.radius_y = 0;
                }
                out_->ops.push_back(std::move(op));
                return;
            }
            if (src && images_ && is_img && loadsLazily(n)) {
                if (out_->lazy_images.size() < 10000) {
                    const Point at = transforms_.empty() ? Point{cx, cy} : transforms_.back().apply({cx, cy});
                    ++unsettled_, out_->lazy_images.push_back({*src, at.y, b.height, at.x, b.width});
                }
                if (!b.alt.empty() && !images_->imageLoading(*src)) addText(cx, cy, b.alt, s, opacity);
                return;
            }
            // Not loaded: maybe one a script just added. Ask for it.
            if (src && images_) wantImage(*src, cx, cy);
            if (is_img && !b.alt.empty() && !(src && images_ && images_->imageLoading(*src))) addText(cx, cy, b.alt, s, opacity);
            return;
        }
        if (n->ns == Namespace::Svg && n->name == "svg") {
            if (b.width <= 0 || b.height <= 0 || opacity <= 0) return;
            PaintOp op;
            op.kind = PaintKind::Svg;
            op.x = cx;
            op.y = cy;
            op.w = b.width;
            op.h = b.height;
            op.node = n;
            op.color = s.color;
            op.opacity = opacity;   // (apple.com's menu arrows, hidden by it, showed)
            out_->ops.push_back(std::move(op));
            return;
        }
        paintControl(b, x, y, cx, cy, opacity);
    }

    // A form control's insides: its text (or what it's waiting for), a caret if it's
    // being typed into, a check, a dot or an arrow.
    // What's selected in a field: Windows' light selection blue, behind the text.
    static constexpr Color kFieldSelection{173, 214, 255, 255};

    void paintControl(const Box& b, float x, float y, float cx, float cy, float opacity) {
        const ComputedStyle& s = *b.style;
        const Node* n = b.node;
        const ControlKind kind = controlKind(n);
        const FormState& st = forms();
        if (kind == ControlKind::Checkbox || kind == ControlKind::Radio) {
            // appearance: none: no box, no tick, no dot; only what CSS draws (fedoraproject.org's
            // menu: radio buttons over each link, there to be clicked, drawn as white circles).
            if (s.appearance_none) return;
            auto p = std::make_shared<BoxPaint>();
            p->part = kind == ControlKind::Checkbox ? BoxPaint::Part::Checkbox : BoxPaint::Part::Radio;
            p->w = b.outerWidth();
            p->h = b.outerHeight();
            p->checked = st.checked(n);
            p->mixed = kind == ControlKind::Checkbox && n->mixed;
            if (s.accent_set) p->accent = s.accent;
            addBoxPaint(x, y, p->w, p->h, std::move(p));
            out_->ops.back().opacity = opacity;   // (its colours are its own)
            return;
        }
        if (kind == ControlKind::Range) {
            // (appearance: none: the page draws the bar, by its background; the handle is ours,
            // or there'd be nothing to hold.)
            auto p = std::make_shared<BoxPaint>();
            p->part = BoxPaint::Part::Slider;
            p->w = b.width;
            p->h = std::max(b.height, 16.0f);
            p->at = sliderAt(n, st.value(n));
            p->checked = s.appearance_none;
            p->off = isDisabled(n);
            if (s.accent_set) p->accent = s.accent;
            if (p->w >= 1) {
                const float w = p->w, h = p->h;
                addBoxPaint(cx, cy + (b.height - h) / 2, w, h, std::move(p));
                out_->ops.back().opacity = opacity;
            }
            return;
        }
        const FontSpec font = fontOf(s);
        const float line_h = lineHeightOf(s);
        const Rect content{cx, cy, b.width, b.height};
        if (kind == ControlKind::Color) {
            // Its colour, with a thin edge round it.
            const std::string v = st.value(n);
            const auto part = [&](int from) { return static_cast<uint8_t>(std::strtoul(v.substr(static_cast<size_t>(from), 2).c_str(), nullptr, 16)); };
            const Color picked = v.size() == 7 ? Color{part(1), part(3), part(5), 255} : Color{0, 0, 0, 255};
            const auto fill = [&](float in, Color c) {
                if (b.width <= 2 * in || b.height <= 2 * in) return;
                PaintOp op;
                op.kind = PaintKind::Rect;
                op.x = cx + in, op.y = cy + in, op.w = b.width - 2 * in, op.h = b.height - 2 * in;
                op.color = faded(c, opacity);
                out_->ops.push_back(op);
            };
            fill(0, Color{0x76, 0x76, 0x76, 255});
            fill(1, picked);
            return;
        }
        const auto clipped = [&](auto&& draw) {
            PaintOp begin;
            begin.kind = PaintKind::ClipBegin;
            begin.x = content.x;
            begin.y = content.y;
            begin.w = content.w;
            begin.h = content.h;
            out_->ops.push_back(begin);
            draw();
            PaintOp end;
            end.kind = PaintKind::ClipEnd;
            out_->ops.push_back(end);
        };
        const auto text = [&](float tx, float ty, const std::string& t, Color c) {
            PaintOp op;
            op.kind = PaintKind::Text;
            op.node = n;   // (the control: its text isn't the page's, to select)
            op.x = tx;
            op.y = ty;
            op.text = t;
            op.font = font;
            op.color = faded(c, opacity);
            op.w = text_.width(t, font);
            op.h = text_.ascent(font) + text_.descent(font);
            out_->ops.push_back(std::move(op));
        };
        const bool focused = st.focused == n;
        if (kind == ControlKind::Text || kind == ControlKind::Password) {
            const std::string value = st.value(n);
            std::string shown = value;
            size_t caret = std::min(st.caret, value.size());
            size_t anchor = std::min(st.anchor, value.size());
            if (kind == ControlKind::Password) {
                // A dot for each character, and the caret (and the selection's end) after as many.
                std::string dots;
                size_t dot_caret = 0, dot_anchor = 0;
                for (size_t i = 0; i < value.size(); ++i)
                    if ((static_cast<unsigned char>(value[i]) & 0xC0) != 0x80) {
                        if (i < caret) dot_caret += 3;
                        if (i < anchor) dot_anchor += 3;
                        dots += "\u2022";
                    }
                shown = dots;
                caret = dot_caret;
                anchor = dot_anchor;
            }
            // The text's own box in the middle (a line-height bigger than the text, melon.com's
            // 38px for 13px, left it at the top), the caret the line's height round it.
            const float glyph_h = text_.ascent(font) + text_.descent(font);
            const float ty = cy + (b.height - glyph_h) / 2;
            const float caret_y = cy + (b.height - line_h) / 2;
            // Scrolled so the caret shows.
            const float caret_x = text_.width(shown.substr(0, caret), font);
            const float scroll = focused ? std::max(0.0f, caret_x - b.width + 1) : 0;
            // text-align: what fits, centred or to the right (inven.co.kr's search box).
            const std::string* ph = n->attr("placeholder");
            const bool placeholder = shown.empty() && ph && !ph->empty();
            const float shown_w = text_.width(placeholder ? *ph : shown, font);
            float align = 0;
            // (The placeholder by its ::placeholder's, which is the field's unless set:
            // inven.co.kr centres only its placeholder.)
            const ComputedStyle* ph_style = placeholder ? styles_.placeholderOf(n) : nullptr;
            const TextAlign text_align = ph_style ? ph_style->text_align : s.text_align;
            if (shown_w < b.width) {
                if (text_align == TextAlign::Center) align = (b.width - shown_w) / 2;
                else if (text_align == TextAlign::Right) align = b.width - shown_w;
            }
            clipped([&] {
                if (focused && anchor != caret && !shown.empty()) {   // what's selected, lit behind it
                    const size_t from = std::min(anchor, caret), to = std::max(anchor, caret);
                    const float x0 = text_.width(shown.substr(0, from), font), x1 = text_.width(shown.substr(0, to), font);
                    addRect(cx + align + x0 - scroll, caret_y, x1 - x0, line_h, kFieldSelection);
                }
                if (shown.empty()) {
                    if (placeholder) text(cx + align, ty, *ph, placeholderColor(n));
                } else {
                    text(cx + align - scroll, ty, shown, s.color);
                }
                if (focused) addRect(cx + (shown.empty() ? (s.text_align == TextAlign::Center ? b.width / 2 : s.text_align == TextAlign::Right ? b.width - 1 : 0) : align + caret_x) - scroll, caret_y, 1, line_h, faded(s.color, opacity));
            });
            return;
        }
        if (kind == ControlKind::TextArea) {
            const std::string value = st.value(n);
            const size_t caret = std::min(st.caret, value.size());
            const size_t sel_from = focused ? std::min({st.anchor, caret, value.size()}) : 0;
            const size_t sel_to = focused ? std::min(std::max(st.anchor, caret), value.size()) : 0;
            clipped([&] {
                if (value.empty()) {
                    if (const std::string* ph = n->attr("placeholder"); ph && !ph->empty()) text(cx, cy, *ph, placeholderColor(n));
                }
                size_t start = 0;
                float ly = cy;
                for (int line = 0; start <= value.size() && line < 10000; ++line) {
                    size_t end = value.find('\n', start);
                    if (end == std::string::npos) end = value.size();
                    const std::string part = value.substr(start, end - start);
                    if (sel_from < sel_to && sel_from <= end && sel_to >= start) {   // the selection's piece of this line
                        const size_t a = std::max(sel_from, start), z = std::min(sel_to, end);
                        const float x0 = text_.width(value.substr(start, a - start), font);
                        // (Its line end selected too: a little past the text, as Edge shows it.)
                        const float x1 = text_.width(value.substr(start, z - start), font) + (sel_to > end ? 4.0f : 0.0f);
                        if (x1 > x0) addRect(cx + x0, ly, x1 - x0, line_h, kFieldSelection);
                    }
                    if (!part.empty()) text(cx, ly, part, s.color);
                    if (focused && caret >= start && caret <= end) addRect(cx + text_.width(value.substr(start, caret - start), font), ly, 1, line_h, faded(s.color, opacity));
                    start = end + 1;
                    ly += line_h;
                    if (end == value.size()) break;
                }
            });
            return;
        }
        if (kind == ControlKind::Select) {
            const std::vector<const Node*> options = optionsOf(n);
            const int i = st.selected(n);
            const std::string label = i >= 0 ? optionLabel(options[static_cast<size_t>(i)]) : std::string{};
            const float arrow = std::min(20.0f, b.width);
            clipped([&] {
                if (!label.empty()) text(cx, cy + (b.height - line_h) / 2, label, s.color);
            });
            if (s.appearance_none) return;
            auto p = std::make_shared<BoxPaint>();
            p->part = BoxPaint::Part::SelectArrow;
            p->w = arrow;
            p->h = b.height;
            p->colors[0] = faded(s.color, opacity);
            addBoxPaint(cx + b.width - arrow, cy, arrow, b.height, std::move(p));
            return;
        }
        if (kind == ControlKind::Submit || kind == ControlKind::Reset || kind == ControlKind::Button) {
            const std::string label = controlText(n);
            if (label.empty()) return;
            const float tw = text_.width(label, font);
            // Centred in what's left after text-indent, as Chromium does: -9999px is how an icon
            // button hides its "Submit" (nate.com's search).
            const float indent = s.text_indent.resolve(b.width);
            clipped([&] { text(cx + indent + std::max(0.0f, (b.width - indent - tw) / 2), cy + (b.height - line_h) / 2, label, s.color); });
            return;
        }
        if (kind == ControlKind::File) {
            const float bw = std::min(fileButtonWidth(font), b.width), bh = std::min(line_h + 6, b.height), by = cy;
            const auto& files = st.files(n);
            const FileWords& words = fileWords();
            std::string said = files.empty() ? words.none : files.size() == 1 ? files[0].name : words.many;
            if (files.size() > 1)
                if (const size_t at = said.find("{0}"); at != std::string::npos) said.replace(at, 3, std::to_string(files.size()));
            const bool off = isDisabled(n);
            clipped([&] {
                auto p = std::make_shared<BoxPaint>();
                p->part = BoxPaint::Part::Border;
                p->w = bw;
                p->h = bh;
                for (int i = 0; i < 4; ++i) {
                    p->border[i] = 1;
                    p->styles[i] = BorderStyle::Solid;
                    p->colors[i] = faded(off ? Color{198, 198, 198, 255} : Color{118, 118, 118, 255}, opacity);
                    p->radii[i][0] = p->radii[i][1] = 3;
                }
                addRect(cx + 1, by + 1, bw - 2, bh - 2, faded(Color{239, 239, 239, 255}, opacity));
                addBoxPaint(cx, by, bw, bh, std::move(p));
                text(cx + 7, by + 3, words.choose, off ? Color{160, 160, 160, 255} : Color{0, 0, 0, 255});
                text(cx + bw + 4, by + 3, said, s.color);
            });
            return;
        }
        const std::string shown = controlText(n);
        if (!shown.empty()) addText(cx, cy, shown.substr(0, shown.find('\n')), s, opacity);
    }

    // Inline boxes' backgrounds and borders: on each line, one box around its fragments,
    // as tall as its font plus its padding and borders; the start and end sides only
    // where the box starts and ends. Outer ones first.
    void paintInlineDecorations(const Box& b, float cx, float cy, const Rect& cb, float opacity, std::vector<const Box*>& clip_text_boxes) {
        const ComputedStyle* lifted_style = b.deferred_inline ? b.style : nullptr;
        struct Span {
            const Box* box;
            uint32_t line;
            int depth;
            float x0, x1, top, bottom;
            bool first = false, last = false;
        };
        std::vector<Span> spans;
        std::unordered_map<const Box*, size_t> last_span;   // each box's latest span
        for (const auto& f : b.fragments) {
            int depth = 0;
            for (const Box* d = f.deco; d; d = d->deco_parent) ++depth;
            for (const Box* d = f.deco; d && spans.size() < 10000; d = d->deco_parent, --depth) {
                const auto seen = last_span.find(d);
                const FontSpec font = fontOf(*d->style);
                // (Its own text's place, where that's it: raised, in a <sup>.)
                const float top = !f.atomic && f.style == d->style ? f.box_top : f.baseline - text_.ascent(font);
                const float bottom = top + text_.ascent(font) + text_.descent(font);
                if (seen != last_span.end() && spans[seen->second].line == f.line) {
                    Span& sp = spans[seen->second];
                    sp.x0 = std::min(sp.x0, f.x);
                    sp.x1 = std::max(sp.x1, f.x + f.w);
                    continue;
                }
                spans.push_back({d, f.line, depth, f.x, f.x + f.w, top, bottom, seen == last_span.end()});
                if (seen == last_span.end()) last_span.emplace(d, spans.size() - 1);
                else seen->second = spans.size() - 1;
            }
        }
        if (spans.empty()) return;
        for (const auto& [box, i] : last_span) spans[i].last = true;
        std::stable_sort(spans.begin(), spans.end(), [](const Span& a, const Span& c) { return a.depth < c.depth; });
        struct Union {
            float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        };
        std::unordered_map<const Box*, Union> unions;   // each box's, all its lines together
        for (const Span& sp : spans) {
            const Box& d = *sp.box;
            Box frame;
            frame.kind = BoxKind::Inline;
            frame.node = d.node;
            frame.style = d.style;
            for (int i = 0; i < 4; ++i) {
                frame.padding[i] = d.padding[i];
                frame.border[i] = d.border[i];
            }
            if (!sp.first) frame.padding[Left] = frame.border[Left] = 0;
            if (!sp.last) frame.padding[Right] = frame.border[Right] = 0;
            frame.width = std::max(0.0f, sp.x1 - sp.x0);
            frame.height = std::max(0.0f, sp.bottom - sp.top);
            const Point moved = decoShift(&d, cb, lifted_style);
            const float fx = cx + moved.x + sp.x0 - frame.padding[Left] - frame.border[Left], fy = cy + moved.y + sp.top - frame.padding[Top] - frame.border[Top];
            if (d.node && d.node->isElement() && !d.synthetic) {
                auto& u = unions[&d];
                if (sp.first) u = {fx, fy, fx + frame.outerWidth(), fy + frame.outerHeight()};
                else u = {std::min(u.x0, fx), std::min(u.y0, fy), std::max(u.x1, fx + frame.outerWidth()), std::max(u.y1, fy + frame.outerHeight())};
                if (sp.last) recordRect(d.node, u.x0, u.y0, u.x1 - u.x0, u.y1 - u.y0);
            }
            const ComputedStyle& ds = *d.style;
            if (ds.background_clip_text && inline_clip_text_.size() < 10000) {
                // (Its padding box: all its lines' so far, the last one's being all of them.)
                const auto& u = unions[&d];
                const bool united = d.node && d.node->isElement() && !d.synthetic;
                const float ux = united ? u.x0 : fx, uy = united ? u.y0 : fy;
                const float uw = united ? u.x1 - u.x0 : frame.outerWidth(), uh = united ? u.y1 - u.y0 : frame.outerHeight();
                if (inline_clip_text_.find(&d) == inline_clip_text_.end()) clip_text_boxes.push_back(&d);
                inline_clip_text_[&d] = clipTextOf(ds, ux + d.border[Left], uy + d.border[Top], std::max(0.0f, uw - d.border[Left] - d.border[Right]),
                                                   std::max(0.0f, uh - d.border[Top] - d.border[Bottom]));
            }
            const bool bordered = std::any_of(std::begin(frame.border), std::end(frame.border), [](float w) { return w > 0; });
            if (bordered || ds.background.visible() || ds.background_layers || ds.box_shadow || ds.outline)
                paintFrameOps(frame, fx, fy, opacity * decoOpacity(&d, lifted_style));   // (a box of the moment's: not marked)
        }
    }

    // How faded what's in an inline is, by it and those it's in.
    // (`except`: a lifted inline's own style, which is the box's it's painted in.)
    static float decoOpacity(const Box* d, const ComputedStyle* except = nullptr) {
        float o = 1;
        for (; d; d = d->deco_parent)
            if (d->style != except) o *= d->style->opacity;
        return o;
    }
    // How far it's moved by being positioned relatively, or being in what is.
    static Point decoShift(const Box* d, const Rect& cb, const ComputedStyle* except) {
        Point p;
        for (; d; d = d->deco_parent) {
            const ComputedStyle& s = *d->style;
            if (s.position != Position::Relative || s.sticky || d->style == except) continue;
            if (!s.offset[Left].is_auto) p.x += s.offset[Left].resolve(cb.w);
            else if (!s.offset[Right].is_auto) p.x -= s.offset[Right].resolve(cb.w);
            if (!s.offset[Top].is_auto) p.y += s.offset[Top].resolve(cb.h);
            else if (!s.offset[Bottom].is_auto) p.y -= s.offset[Bottom].resolve(cb.h);
        }
        return p;
    }

    void paintFragments(const Box& b, float cx, float cy, const Rect& cb, float block_opacity) {
        // (Its inlines' clipped-to-text backgrounds: for its fragments' text, gone after.)
        std::vector<const Box*> clip_text_boxes;
        paintInlineDecorations(b, cx, cy, cb, block_opacity, clip_text_boxes);
        struct ForgetClipText {
            std::unordered_map<const Box*, ClipText>& map;
            const std::vector<const Box*>& boxes;
            ~ForgetClipText() { for (const Box* d : boxes) map.erase(d); }
        } forget_clip_text{inline_clip_text_, clip_text_boxes};
        const ComputedStyle* lifted_style = b.deferred_inline ? b.style : nullptr;
        // A relatively positioned inline with a positive z-index: its text takes its turn
        // among the positioned, not under them with the rest of the line (naver.com's "AI"
        // label went under the z-index:1 pill it sits on).
        const auto lifted = [&](const Box::Fragment& f) {
            return !b.deferred_inline && !f.atomic && f.style && f.style != b.style && f.style->display == Display::Inline &&
                   f.style->position == Position::Relative && f.style->z_index > 0 && transforms_.empty();
        };
        if (std::any_of(b.fragments.begin(), b.fragments.end(), lifted) && deferred_boxes_.size() < 10000) {
            std::vector<std::pair<const ComputedStyle*, Box*>> made;
            for (const auto& f : b.fragments) {
                if (!lifted(f)) continue;
                const auto it = std::find_if(made.begin(), made.end(), [&](const auto& e) { return e.first == f.style; });
                Box* box = it != made.end() ? it->second : nullptr;
                if (!box) {
                    ++unsettled_;   // (the box is this painting's only)
                    box = &deferred_boxes_.emplace_back();
                    box->kind = BoxKind::Block;
                    box->style = f.style;
                    box->synthetic = true;
                    box->deferred_inline = true;
                    box->tree_index = b.tree_index;   // (its turn by its block's place in the tree)
                    made.emplace_back(f.style, box);
                }
                box->fragments.push_back(f);
            }
            for (const auto& [style, box] : made) {
                // (Its own opacity comes with its style, when it's painted as a box.)
                Positioned later{box, cx, cy, cb, block_opacity, order_++, clip_stack_, ctx_ops_, ctx_boxes_};
                later.in_flow = true;
                positioned_.push_back(std::move(later));
            }
        }
        // An inline-block (or -flex, -grid, or a picture) positioned relatively likewise: z-index auto
        // too, as positioned boxes paint after their context's flow, in tree order
        // (news.naver.com's header icons went under an absolute ::before painting the
        // header's colour, which comes earlier in the tree).
        // So is one that's a stacking context of its own (opacity, a transform, a clip-path),
        // as a block is: opensuse.org's clip-path'd screenshot went under its frame's ::before.
        const auto lifted_atomic = [&](const Box::Fragment& f) {
            if (b.deferred_inline || !f.atomic || f.atomic->node == b.node || !f.atomic->style || !transforms_.empty()) return false;
            const ComputedStyle& as = *f.atomic->style;
            if (as.position == Position::Relative) return as.z_index >= 0;
            return as.position == Position::Static && (as.makes_stacking_context || as.opacity < 1 || as.linearlyTransformed());
        };
        for (const auto& f : b.fragments) {
            if (lifted(f)) continue;
            const float opacity = block_opacity * decoOpacity(f.deco, lifted_style);
            const Point moved = decoShift(f.deco, cb, lifted_style);
            if (opacity <= 0 && !f.atomic && !f.link) continue;
            if (lifted_atomic(f)) {
                if (f.link) addLink(*f.link, cx + f.atomic->x, cy + f.atomic->y, f.atomic->outerWidth(), f.atomic->outerHeight());
                Positioned later{f.atomic, cx, cy, cb, opacity, order_++, clip_stack_, ctx_ops_, ctx_boxes_};
                later.in_flow = true;
                later.parent_w = b.width;
                later.parent_bottom = cy + b.height;
                positioned_.push_back(std::move(later));
                continue;
            }
            const float fx = cx + moved.x + f.x;
            if (f.atomic) {
                float ax = cx + moved.x + f.atomic->x, ay = cy + moved.y + f.atomic->y;
                // (A picture in a wrapper of its own was moved and transformed with the
                // wrapper: shifted again, a centred thumbnail landed off its frame.)
                if (f.atomic->node != b.node) shift(*f.atomic, ax, ay);
                const bool transformed = f.atomic->node != b.node && beginTransform(*f.atomic, ax, ay);
                if (f.atomic->node != b.node) {
                    record(*f.atomic, ax, ay);
                } else if (b.node && b.node->isElement()) {
                    // A picture standing in a block of its own: the block holds its padding
                    // and borders, the picture its size.
                    recordRect(b.node, ax - b.padding[Left] - b.border[Left], ay - b.padding[Top] - b.border[Top],
                               f.atomic->outerWidth() + b.frameWidth(), f.atomic->outerHeight() + b.frameHeight());
                }
                if (f.link) addLink(*f.link, ax, ay, f.atomic->outerWidth(), f.atomic->outerHeight());
                if (f.atomic->kind == BoxKind::Replaced) {
                    // (Its own, unless it's the picture in a block of its own, which has it.)
                    paintReplaced(*f.atomic, ax, ay, f.atomic->node != b.node ? opacity * f.atomic->style->opacity : opacity);
                } else {
                    paintContents(*f.atomic, ax, ay, cb, opacity);
                }
                if (transformed) endTransform();
                continue;
            }
            const ComputedStyle& s = *f.style;
            const float fy = cy + moved.y + f.box_top;
            if (f.link) addLink(*f.link, fx, fy, f.w, f.box_h);
            if (s.hidden || places_only_) continue;
            if (f.background.visible()) addRect(fx, fy, f.w, f.box_h, faded(f.background, opacity));
            if (f.text.empty() && f.source && f.source->isHtml("br")) addText(fx, fy, f.text, s, opacity, f.source);
            if (!f.text.empty()) {
                // In an inline whose background is clipped to its text: filled with that.
                const ClipText* inline_clip = nullptr;
                if (!inline_clip_text_.empty())
                    for (const Box* d = f.deco; d && !inline_clip; d = d->deco_parent)
                        if (const auto it = inline_clip_text_.find(d); it != inline_clip_text_.end()) inline_clip = &it->second;
                if (inline_clip) {
                    const std::optional<ClipText> was = clip_text_;
                    clip_text_ = *inline_clip;
                    addText(fx, fy, f.text, s, opacity, f.source ? f.source : f.space);
                    clip_text_ = was;
                } else {
                    addText(fx, fy, f.text, s, opacity, f.source ? f.source : f.space);
                }
                out_->ops.back().join = f.join;
            }
            const float thickness = s.line_thickness >= 0 ? std::max(1.0f, s.line_thickness) : std::max(1.0f, s.font_size / 14.0f);
            const Color line = faded(s.line_color_set ? s.line_color : s.color, opacity);   // (transparent: links till they're pointed at)
            if (s.underline && line.visible()) {
                const float baseline = fy + text_.ascent(fontOf(s));
                addRect(fx, baseline + (s.underline_offset > ComputedStyle::kAutoLine ? s.underline_offset : 1), f.w, thickness, line);
            }
            if (s.line_through && line.visible()) addRect(fx, fy + f.box_h * 0.55f, f.w, thickness, line);
        }
    }

    // Where translate and transform move a box as painted.
    static void shift(const Box& b, float& x, float& y) {
        const ComputedStyle& s = *b.style;
        const float w = b.outerWidth(), h = b.outerHeight();
        x += s.transform_shift[0].resolve(w) + s.translate_shift[0].resolve(w);
        y += s.transform_shift[1].resolve(h) + s.translate_shift[1].resolve(h);
    }

    // A fixed or sticky box's paint, from here to endPin: moved as the page scrolls.
    std::vector<int> pin_stack_;
    // How many transforms deep the stacking context is that paints what's deferred now (its
    // positioned descendants, at its end): a box may be deferred to it only from that depth,
    // or it'd be painted outside a rotation or scale it's inside.
    size_t positioned_owner_depth_ = 0;
    [[nodiscard]] int currentPin() const { return pin_stack_.empty() ? -1 : pin_stack_.back(); }
    void beginPin(Pin pin) {
        pin.parent = pin_stack_.empty() ? -1 : pin_stack_.back();
        ++unsettled_;
        const int index = static_cast<int>(out_->pins.size());
        out_->pins.push_back(pin);
        PaintOp op;
        op.kind = PaintKind::PinBegin;
        op.pin = index;
        out_->ops.push_back(std::move(op));
        pin_stack_.push_back(index);
    }
    void endPin() {
        if (!pin_stack_.empty()) pin_stack_.pop_back();
        PaintOp op;
        op.kind = PaintKind::PinEnd;
        out_->ops.push_back(std::move(op));
    }

    void record(const Box& b, float x, float y) {
        if (b.node && b.node->isElement() && !b.synthetic) recordRect(b.node, x, y, b.outerWidth(), b.outerHeight());
    }

    // As getBoundingClientRect has it: through the transforms it's inside, the box around that.
    void recordRect(const Node* node, float x, float y, float w, float h) {
        if (transforms_.empty()) {
            out_->boxes.push_back({node, x, y, w, h, pin_stack_.empty() ? -1 : pin_stack_.back()});
            return;
        }
        const Matrix& m = transforms_.back();
        float l = INFINITY, t = INFINITY, r = -INFINITY, bt = -INFINITY;
        for (const Point p : {Point{x, y}, Point{x + w, y}, Point{x, y + h}, Point{x + w, y + h}}) {
            const Point q = m.apply(p);
            l = std::min(l, q.x);
            t = std::min(t, q.y);
            r = std::max(r, q.x);
            bt = std::max(bt, q.y);
        }
        out_->boxes.push_back({node, l, t, r - l, bt - t, pin_stack_.empty() ? -1 : pin_stack_.back(), x, y, w, h});
    }

    void paintMarker(const Box& b, float cx, float cy, float opacity) {
        const ComputedStyle& s = *b.style;
        if (s.display != Display::ListItem || s.hidden || places_only_) return;
        if (isDisclosure(s.list_style)) return;   // inside, as text
        // Its ::marker: its own content (a string, with no space after it as the list
        // style's have) and colour and font (jquery.com's grey "●").
        const ComputedStyle* ms = b.node ? styles_.markerOf(b.node) : nullptr;
        const bool own = ms && ms->has_content;
        const auto shown = own ? std::nullopt : listPicture(s);
        if (!own && !shown && s.list_image && images_ && !images_->imageSize(*s.list_image)) wantImage(*s.list_image, cx, cy);
        if (shown && s.list_inside) return;   // (a box of its own)
        const std::string marker = own ? ms->content : markerText(s.list_style, b.list_number);
        if (marker.empty() && !shown) return;
        if (s.list_inside && (own || !isSymbol(s.list_style))) return;   // (as text)
        const ComputedStyle& ts = ms ? *ms : s;
        const FontSpec font = fontOf(s), mfont = fontOf(ts);
        // On the first line of content, or where it would be if there's none.
        float top = cy + (lineHeightOf(s) - (text_.ascent(font) + text_.descent(font))) / 2;
        const Box* first = &b;
        float origin = cy, across = cx;
        while (first && first->fragments.empty()) {
            const Box* next = nullptr;
            for (const auto& k : first->kids) {
                if (k->inFlowBlock()) {
                    next = k.get();
                    origin += k->y + k->border[Top] + k->padding[Top];
                    across += k->x + k->border[Left] + k->padding[Left];
                    break;
                }
            }
            first = next;
        }
        if (first && !first->fragments.empty()) across += first->fragments.front().x;
        if (first && !first->fragments.empty() && !first->fragments.front().atomic) top = origin + first->fragments.front().box_top;
        const float baseline = top + text_.ascent(font);
        // Outside: against the border box's start, not its content's (Chromium's, whatever
        // the item's padding or border).
        const float edge = cx - b.border[Left] - b.padding[Left];
        const ListStyle ls = s.list_style;
        if (shown) {   // on the baseline, 7px off, as Blink has it
            PaintOp op;
            op.kind = PaintKind::Image;
            op.text = *s.list_image;
            op.x = edge - shown->first - 7;
            op.y = baseline - shown->second;
            op.w = shown->first;
            op.h = shown->second;
            op.color = fadedRaw(Color{255, 255, 255, 255}, opacity);
            op.filter = pictureFilters(s);
            out_->ops.push_back(std::move(op));
            return;
        }
        if (!own && (ls == ListStyle::Disc || ls == ListStyle::Circle || ls == ListStyle::Square)) {
            // Drawn, as Blink does (ListMarker::RelativeSymbolMarkerRect and its margins):
            // a shape a third of the ascent across, the glyph • was half its size.
            const int ascent = static_cast<int>(std::lround(text_.ascent(mfont)));
            const auto [offset, d] = symbolSize(ts);
            const float bx = s.list_inside ? across - 1 : edge - static_cast<float>(offset) - 7 + 1;
            const float by = baseline - static_cast<float>(ascent) + static_cast<float>(3 * (ascent - offset) / 2);
            // (In the text's fill colour, as Blink paints it: -webkit-text-fill-color too.)
            const Color c = faded(ts.has_text_fill ? ts.text_fill : ts.color, opacity);
            if (ls == ListStyle::Square) addRect(bx, by, d, d, c);
            else if (ls == ListStyle::Disc) addRect(bx, by, d, d, c, d / 2);
            else {
                auto p = std::make_shared<BoxPaint>();
                p->part = BoxPaint::Part::Border;
                p->w = p->h = d + 1;
                for (int i = 0; i < 4; ++i) {
                    p->border[i] = 1;
                    p->colors[i] = c;
                    p->styles[i] = BorderStyle::Solid;
                    p->radii[i][0] = p->radii[i][1] = (d + 1) / 2;
                }
                addBoxPaint(bx - 0.5f, by - 0.5f, d + 1, d + 1, std::move(p));
            }
            return;
        }
        // Text: ending at that edge, its suffix's space and all.
        const float width = text_.width(own ? marker : marker + " ", mfont);
        addText(edge - width, baseline - text_.ascent(mfont), marker, ts, opacity);
    }

    // clip-path: inset(...) and clip: rect(...): the box and all of it inside that
    // rectangle, or nothing at all if it's empty (the "visually hidden" text of
    // apple.com's menu showed a sliver at each word's end).
    void paintContents(const Box& b, float x, float y, const Rect& cb_in, float opacity_in) {
        const ComputedStyle& s = *b.style;
        b.contents_opacity_in = opacity_in;
        // Its filter's colour functions on all it paints, till it's done.
        struct Filtered {
            std::vector<std::shared_ptr<const std::vector<Filter>>>& stack;
            bool on;
            ~Filtered() { if (on) stack.pop_back(); }
        } filtered{color_filters_, s.filter && !s.filter->empty() && color_filters_.size() < 16};
        if (filtered.on) color_filters_.push_back(s.filter);
        const bool rect_clip = s.clip_kind == 2 && (s.position == Position::Absolute || s.position == Position::Fixed);
        if (s.clip_kind != 1 && !rect_clip) {
            paintContentsInner(b, x, y, cb_in, opacity_in);
            return;
        }
        const float w = b.outerWidth(), h = b.outerHeight();
        Rect r{x, y, w, h};
        if (s.clip_kind == 1) {
            const float t = s.clip_box[Top].resolve(h), rt = s.clip_box[Right].resolve(w), bt = s.clip_box[Bottom].resolve(h), l = s.clip_box[Left].resolve(w);
            r = Rect{x + l, y + t, w - l - rt, h - t - bt};
        } else {
            const auto at = [](const Length& v, float edge, float size) { return v.is_auto ? edge : v.resolve(size); };
            const float t = at(s.clip_box[Top], 0, h), rt = at(s.clip_box[Right], w, w), bt = at(s.clip_box[Bottom], h, h), l = at(s.clip_box[Left], 0, w);
            r = Rect{x + l, y + t, rt - l, bt - t};
        }
        if (r.w <= 0 || r.h <= 0) return;   // nothing of it shows
        PaintOp op;
        op.kind = PaintKind::ClipBegin;
        op.x = r.x;
        op.y = r.y;
        op.w = r.w;
        op.h = r.h;
        out_->ops.push_back(std::move(op));
        clip_stack_.push_back(r);
        paintContentsInner(b, x, y, cb_in, opacity_in);
        if (!clip_stack_.empty()) clip_stack_.pop_back();
        PaintOp end;
        end.kind = PaintKind::ClipEnd;
        out_->ops.push_back(std::move(end));
    }

    void paintContentsInner(const Box& b, float x, float y, const Rect& cb_in, float opacity_in) {
        const ComputedStyle& s = *b.style;
        const float opacity = opacity_in * s.opacity;
        paintFrame(b, x, y, opacity);
        // Its background, clipped to the text: what its text (and its descendants') is filled
        // with. The first gradient layer, over the padding box; or else its colour.
        const std::optional<ClipText> outer_clip_text = clip_text_;
        if (s.background_clip_text)
            clip_text_ = clipTextOf(s, x + b.border[Left], y + b.border[Top], b.width + b.padding[Left] + b.padding[Right], b.height + b.padding[Top] + b.padding[Bottom]);
        struct RestoreClipText {
            std::optional<ClipText>& to;
            const std::optional<ClipText>& was;
            ~RestoreClipText() { to = was; }
        } restore_clip_text{clip_text_, outer_clip_text};
        max_bottom_ = std::max(max_bottom_, y + b.outerHeight());
        // A link that's a box: all of it can be clicked.
        if (b.node && b.node->isHtml("a"))
            addLink(*b.node, x, y, b.outerWidth(), b.outerHeight());
        const float cx = x + b.border[Left] + b.padding[Left];
        const float cy = y + b.border[Top] + b.padding[Top];
        // Positioned descendants measure from this box's padding box, if it's positioned.
        const Rect cb = s.position != Position::Static
                            ? Rect{x + b.border[Left], y + b.border[Top], b.width + b.padding[Left] + b.padding[Right],
                                   b.height + b.padding[Top] + b.padding[Bottom]}
                            : cb_in;
        const size_t outer_cb_clip_depth = cb_clip_depth_;
        const bool clips = s.overflow_clip && !overflowIsViewports(b.node);
        bool scrolls = false;
        const float outer_bottom = max_bottom_;   // (what's cut off doesn't make the page longer)
        if (clips) {
            PaintOp op;
            op.kind = PaintKind::ClipBegin;
            op.x = x + b.border[Left];
            op.y = y + b.border[Top];
            op.w = b.width + b.padding[Left] + b.padding[Right];
            op.h = b.height + b.padding[Top] + b.padding[Bottom];
            // Its corners, inside the border, if all four are rounded alike: what fills it
            // is rounded to them afterwards (roundClippedCorners).
            {
                float radii[4][2];
                const float bw = b.outerWidth(), bh = b.outerHeight();
                for (int i = 0; i < 4; ++i) {
                    radii[i][0] = std::max(0.0f, s.radius[i][0].resolve(bw));
                    radii[i][1] = std::max(0.0f, s.radius[i][1].resolve(bh));
                }
                fitRadii(radii, bw, bh);
                bool alike = true;
                for (int i = 1; i < 4; ++i) alike = alike && std::abs(radii[i][0] - radii[0][0]) < 0.5f && std::abs(radii[i][1] - radii[0][1]) < 0.5f;
                const float rx = radii[0][0] - std::max(b.border[Left], b.border[Right]), ry = radii[0][1] - std::max(b.border[Top], b.border[Bottom]);
                if (alike && rx > 0.5f && ry > 0.5f) {
                    op.radius = rx;
                    op.radius_y = ry;
                }
            }
            op.pin = currentPin();
            clip_stack_.push_back({op.x, op.y, op.w, op.h, op.radius, op.radius_y, op.pin});
            Pin pin;
            // What's in it scrolls. (Not in a transform, nor under its stacking context, which
            // are painted aside: only cut, there.)
            const bool slid = b.node && !forms().slid.empty() && forms().slid.contains(b.node);   // (hidden, but a script scrolls it)
            scrolls = (s.scrolls_x || s.scrolls_y || slid) && b.node && b.node->isElement() && !b.synthetic && transforms_.empty() && !painting_below_;
            pin.scroller = b.node;
            pin.x = op.x, pin.y = op.y, pin.w = op.w, pin.h = op.h;
            pin.across = s.scrolls_x, pin.down = s.scrolls_y;
            // (Nor a box's that isn't to be seen itself: a closed menu's, on ko.wikipedia.org.)
            const bool seen = !s.scrollbar_none && !s.hidden && opacity > 0;
            pin.bar_across = seen && !s.no_bar_x, pin.bar_down = seen && !s.no_bar_y;
            out_->ops.push_back(std::move(op));
            if (scrolls) {
                beginPin(pin);
                clip_stack_.back().scrolls = currentPin();
            }
        }
        // A containing block: its own clip and those outside it are what its absolutely
        // positioned descendants get.
        if (s.position != Position::Static) cb_clip_depth_ = clip_stack_.size();
        // A stacking context: its negative z-index descendants go in here, over its own
        // background and under its content.
        const size_t outer_ctx_ops = ctx_ops_, outer_ctx_boxes = ctx_boxes_;
        const bool stacking = &b == root_ || s.position == Position::Fixed || ((s.position != Position::Static || b.flex_item) && s.z_set) || s.filter ||
                              s.opacity < 1 || s.linearlyTransformed() || s.makes_stacking_context;
        if (stacking && !painting_below_) {
            ctx_ops_ = out_->ops.size();
            ctx_boxes_ = out_->boxes.size();
        }
        // One that isn't positioned (a transform, opacity, a filter, isolation) paints its
        // positioned descendants inside it all the same, at its end: they didn't, and went in
        // at the page's level (11st.co.kr's banner pictures, relative with z-index -1 in a
        // moved carousel list, under the white of the page's sections).
        // (So does a positioned one that's rotated or scaled, inside its transform: they went
        // after it, outside the transform, unscaled, and couldn't take their turn with what's
        // inside it: gsshop.com's banner text, in a scaled z-index:1 slide, under its picture.)
        const bool owns_positioned = stacking && &b != root_ &&
                                     (s.position == Position::Static || (s.linearlyTransformed() && s.position != Position::Fixed));
        std::vector<Positioned> outer_positioned;
        const uint32_t outer_list = list_;
        if (owns_positioned) {
            outer_positioned.swap(positioned_);
            list_ = ++lists_;
        }
        // Where what's deferred here gets painted: at this box's end, inside its transform.
        const size_t outer_owner_depth = positioned_owner_depth_;
        if (owns_positioned) positioned_owner_depth_ = transforms_.size();
        // Floats paint above their context's in-flow blocks: later siblings' backgrounds
        // must not cover them. So they wait for the context's end.
        // (Or its stacking context's, before what's positioned in it: they went over that, and
        // in the turn of one they weren't in.)
        const bool context_root = establishesBfc(b) || owns_positioned;
        std::vector<PendingFloat> outer_floats;
        if (context_root) outer_floats.swap(pending_floats_);

        paintMarker(b, cx, cy, opacity);
        paintFragments(b, cx, cy, cb, opacity);
        for (const auto& kp : b.kids) {
            const Box& k = *kp;
            if (k.outOfFlow()) {
                positioned_.push_back({&k, cx + k.static_x, cy + k.static_y, cb, opacity, order_++, clipsFor(k), ctx_ops_, ctx_boxes_});
                continue;
            }
            if (k.floating()) {
                pending_floats_.push_back({&k, cx, cy, cb, opacity});
                continue;
            }
            if (k.kind == BoxKind::Inline) {
                collectOutOfFlowIn(k, cx, cy, cb, opacity);
                continue;
            }
            if (k.kind != BoxKind::Block) continue;
            // z-index on a relatively positioned block lifts it over (or under) the positioned
            // boxes around it, so it waits its turn with them (Ruliweb's z-index:1 main went
            // under an absolute ad of its z-index:auto neighbour). Not inside a rotation or
            // scale, which the later turn wouldn't be inside.
            // (So does a flex or grid item's, positioned or not: netflix.com's static flex
            // item of z-index 3 holding its whole hero went under its z-index:2 shade.)
            // And with z-index auto too: a positioned box paints after its context's flow, in
            // tree order, all of it (news.naver.com's relative header half, its logo in it,
            // went under an earlier absolute ::before that paints the header's colour).
            // And a stacking context of its own that isn't positioned (a transform, opacity):
            // it paints as positioned with z-index 0 does, in tree order (gsshop.com's banner
            // text, moved over its picture by translate3d(-100%), went under the picture).
            if ((k.style->position == Position::Relative || (k.flex_item && k.style->position == Position::Static && k.style->z_index != 0) ||
                 (k.style->position == Position::Static &&
                  (k.style->makes_stacking_context || k.style->linearlyTransformed() || k.style->opacity < 1 ||
                   k.style->translate_shift[0].px != 0 || k.style->translate_shift[0].percent != 0 || k.style->translate_shift[1].px != 0 || k.style->translate_shift[1].percent != 0))) &&
                transforms_.size() == positioned_owner_depth_) {
                Positioned later{&k, cx, cy, cb, opacity, order_++, clip_stack_, ctx_ops_, ctx_boxes_};
                later.in_flow = true;
                later.parent_w = b.width;
                later.parent_bottom = cy + b.height;
                positioned_.push_back(std::move(later));
                continue;
            }
            paint(k, cx, cy, cb, opacity, b.width);
        }

        if (context_root) {
            while (!pending_floats_.empty()) {
                std::vector<PendingFloat> batch;
                batch.swap(pending_floats_);
                for (const PendingFloat& p : batch) paint(*p.box, p.cx, p.cy, p.cb, p.opacity);
            }
        }
        if (clips) {
            if (scrolls) {
                endPin();
                max_bottom_ = std::max(outer_bottom, std::min(max_bottom_, y + b.outerHeight()));
            }
            PaintOp op;
            op.kind = PaintKind::ClipEnd;
            out_->ops.push_back(std::move(op));
            if (!clip_stack_.empty()) clip_stack_.pop_back();
        }
        cb_clip_depth_ = outer_cb_clip_depth;
        if (owns_positioned) {
            flushPositioned();
            positioned_.swap(outer_positioned);
            list_ = outer_list;
            positioned_owner_depth_ = outer_owner_depth;
        }
        if (context_root) pending_floats_.swap(outer_floats);
        if (stacking) {
            ended_ctx_ops_ = ctx_ops_;
            ended_ctx_boxes_ = ctx_boxes_;
        }
        ctx_ops_ = outer_ctx_ops;
        ctx_boxes_ = outer_ctx_boxes;
    }

    // How large what's in each scrolling box is: as far as the boxes in it reach (not what
    // one of them cuts off), and its lines, with the box's own padding after them.
    void measureScrolled(PageLayout& page) const {
        std::vector<Pin>& pins = page.pins;
        if (std::ranges::none_of(pins, [](const Pin& p) { return p.scroller != nullptr; })) return;
        // (A sticky box is in what the box it's in is in.)
        const auto scrollerOf = [&](int pin) {
            for (int hops = 0; pin >= 0 && static_cast<size_t>(pin) < pins.size() && hops < 1000; pin = pins[static_cast<size_t>(pin)].parent, ++hops) {
                if (pins[static_cast<size_t>(pin)].scroller) return pin;
                if (pins[static_cast<size_t>(pin)].fixed) return -1;
            }
            return -1;
        };
        std::vector<Point> to(pins.size());   // as far as each's reaches
        for (size_t i = 0; i < pins.size(); ++i) to[i] = {pins[i].x, pins[i].y};
        std::unordered_multimap<const Node*, const ElementBox*> at;
        for (const ElementBox& b : page.boxes)
            if (scrollerOf(b.pin) >= 0) at.emplace(b.node, &b);
        for (size_t i = 0; i < pins.size(); ++i) {
            Pin& p = pins[i];
            if (!p.scroller) continue;
            const ComputedStyle* own = styles_.styleOf(p.scroller);
            const float after_x = own ? own->padding[Right].resolve(p.w) : 0, after_y = own ? own->padding[Bottom].resolve(p.w) : 0;
            std::vector<const Node*> todo(p.scroller->children.begin(), p.scroller->children.end());
            while (!todo.empty()) {
                const Node* n = todo.back();
                todo.pop_back();
                const auto [first, last] = at.equal_range(n);
                for (auto it = first; it != last; ++it) {
                    const ElementBox& b = *it->second;
                    if (scrollerOf(b.pin) != static_cast<int>(i) || (b.w <= 0 && b.h <= 0)) continue;
                    to[i].x = std::max(to[i].x, b.x + b.w + after_x);
                    to[i].y = std::max(to[i].y, b.y + b.h + after_y);
                }
                const ComputedStyle* s = n->isElement() ? styles_.styleOf(n) : nullptr;
                if (!s || !s->overflow_clip) todo.insert(todo.end(), n->children.begin(), n->children.end());
            }
        }
        // Its lines: those no box in it cuts.
        std::vector<int> in;       // the pins
        std::vector<int> cuts{0};  // the clips opened in each of those
        for (const PaintOp& op : page.ops) {
            if (op.kind == PaintKind::PinBegin) in.push_back(op.pin), cuts.push_back(0);
            else if (op.kind == PaintKind::PinEnd) {
                if (!in.empty()) in.pop_back(), cuts.pop_back();
            } else if (op.kind == PaintKind::ClipBegin) ++cuts.back();
            else if (op.kind == PaintKind::ClipEnd) --cuts.back();
            else if (op.kind == PaintKind::Text && !in.empty() && cuts.back() <= 0) {
                const int i = scrollerOf(in.back());
                if (i < 0) continue;
                const Pin& p = pins[static_cast<size_t>(i)];
                const ComputedStyle* own = styles_.styleOf(p.scroller);
                to[static_cast<size_t>(i)].x = std::max(to[static_cast<size_t>(i)].x, op.x + op.w + (own ? own->padding[Right].resolve(p.w) : 0));
                to[static_cast<size_t>(i)].y = std::max(to[static_cast<size_t>(i)].y, op.y + op.h + (own ? own->padding[Bottom].resolve(p.w) : 0));
            }
        }
        for (size_t i = 0; i < pins.size(); ++i)
            if (Pin& p = pins[i]; p.scroller) {
                // (A hair over is rounding.)
                p.content_w = to[i].x - p.x > p.w + 0.5f ? to[i].x - p.x : p.w;
                p.content_h = to[i].y - p.y > p.h + 0.5f ? to[i].y - p.y : p.h;
            }
    }

    // overflow: hidden with rounded corners: the clips we hand over are rectangles, so a
    // picture or background filling such a box (a card's photo) is cut to the box and
    // given its corners itself. What only partly fills it keeps square corners.
    static void roundClippedCorners(std::vector<PaintOp>& ops) {
        std::vector<const PaintOp*> clips;
        int transformed = 0;
        for (PaintOp& op : ops) {
            switch (op.kind) {
                case PaintKind::ClipBegin: clips.push_back(&op); continue;
                case PaintKind::ClipEnd: if (!clips.empty()) clips.pop_back(); continue;
                case PaintKind::TransformBegin: ++transformed; continue;
                case PaintKind::TransformEnd: if (transformed > 0) --transformed; continue;
                case PaintKind::Rect:
                case PaintKind::Image: break;
                default: continue;
            }
            if (transformed || clips.empty()) continue;
            const PaintOp* c = nullptr;
            for (auto it = clips.rbegin(); it != clips.rend() && !c; ++it)
                if ((*it)->radius > 0) c = *it;
            if (!c || op.w <= 0 || op.h <= 0) continue;
            constexpr float e = 0.5f;
            if (!(op.x <= c->x + e && op.y <= c->y + e && op.x + op.w >= c->x + c->w - e && op.y + op.h >= c->y + c->h - e)) continue;
            if (op.kind == PaintKind::Image) {
                if (op.text == kFrameSource || op.text == kCanvasSource) continue;
                // Cut to the box: the same part of the picture shows.
                const float du = (op.u1 - op.u0) / op.w, dv = (op.v1 - op.v0) / op.h;
                const float l = std::max(op.x, c->x), t = std::max(op.y, c->y), r = std::min(op.x + op.w, c->x + c->w), b = std::min(op.y + op.h, c->y + c->h);
                op.u1 = op.u0 + (r - op.x) * du;
                op.v1 = op.v0 + (b - op.y) * dv;
                op.u0 += (l - op.x) * du;
                op.v0 += (t - op.y) * dv;
                op.x = l, op.y = t, op.w = r - l, op.h = b - t;
                op.radius = std::max(op.radius, c->radius);
                op.radius_y = std::max(op.radius_y, c->radius_y);
            } else {
                op.x = std::max(op.x, c->x);
                op.y = std::max(op.y, c->y);
                op.w = std::min(op.w, c->w);
                op.h = std::min(op.h, c->h);
                op.radius = std::max(op.radius, std::min(c->radius, c->radius_y));
            }
        }
    }

    // Absolute and floated boxes inside inline elements still need painting.
    void collectOutOfFlowIn(const Box& b, float cx, float cy, const Rect& cb, float opacity) {
        for (const auto& kp : b.kids) {
            if (kp->outOfFlow()) positioned_.push_back({kp.get(), cx + kp->static_x, cy + kp->static_y, cb, opacity, order_++, clipsFor(*kp), ctx_ops_, ctx_boxes_});
            else if (kp->floating()) pending_floats_.push_back({kp.get(), cx, cy, cb, opacity});
            else if (kp->kind == BoxKind::Inline) collectOutOfFlowIn(*kp, cx, cy, cb, opacity * kp->style->opacity);
        }
    }

    // Where a box in flow is painted: its place in its parent's content box at (parent_x,
    // parent_y), moved as it's positioned and shifted.
    static std::pair<float, float> placeOf(const Box& b, float parent_x, float parent_y, const Rect& cb, float parent_w) {
        const ComputedStyle& s = *b.style;
        float x = parent_x + b.x, y = parent_y + b.y;
        if (s.position == Position::Relative && !s.sticky) {
            const float across = parent_w >= 0 ? parent_w : cb.w;
            if (!s.offset[Left].is_auto) x += s.offset[Left].resolve(across);
            else if (!s.offset[Right].is_auto) x -= s.offset[Right].resolve(across);
            if (!s.offset[Top].is_auto) y += s.offset[Top].resolve(cb.h);
            else if (!s.offset[Bottom].is_auto) y -= s.offset[Bottom].resolve(cb.h);
        }
        shift(b, x, y);
        return {x, y};
    }

    // ── Painted as it was ──
    //
    // A page laid out again has nearly all of its boxes kept, and each was gone through and
    // painted just as the last time. A kept box with much in it, around which nothing's
    // different either, has what it drew moved over from the last page instead: what it
    // drew in its place, and what's positioned in it in their turn, those of one z-index
    // together (among all of its stacking context's they follow each other, in tree order).

    static constexpr uint32_t kMuch = 12;   // boxes
    static bool muchIn(const Box& b) {
        return b.boxes_in >= kMuch && (b.kind == BoxKind::Block || b.kind == BoxKind::InlineBlock) && !(b.node && (b.node->isHtml("body") || b.node->isHtml("html")));
    }
    // Nothing around what's being painted that shows in it but what PaintedBox has.
    [[nodiscard]] bool plainly() const {
        return !painting_below_ && transforms_.empty() && color_filters_.empty() && !clip_text_ && inline_clip_text_.empty();
    }
    static uint64_t printClips(const std::vector<Rect>& clips) {
        uint64_t h = clips.size();
        for (const Rect& c : clips)
            for (const float f : {c.x, c.y, c.w, c.h, c.rx, c.ry}) {
                uint32_t bits = 0;
                std::memcpy(&bits, &f, 4);
                h = (h ^ bits) * 0x9E3779B97F4A7C15ull;
                h ^= h >> 29;
            }
        for (const Rect& c : clips)
            if (c.pin != -1 || c.scrolls != -1) h = (h ^ (static_cast<uint64_t>(c.pin + 1) << 32 | static_cast<uint32_t>(c.scrolls + 1))) * 0x9E3779B97F4A7C15ull;
        return h;
    }
    static void sizesOf(const Box& b, float (&to)[6]) {
        to[0] = b.outerWidth();
        to[1] = b.outerHeight();
        to[2] = b.border[Left] + b.padding[Left];
        to[3] = b.border[Top] + b.padding[Top];
        to[4] = b.width;
        to[5] = b.height;
    }
    struct Positioned;
    struct ClipsOpened {
        size_t ops, kept, below, positioned, outside = 0;
    };
    struct RunBegun {
        uint32_t ops, boxes, links;
        float bottom;
        size_t settled;
    };
    RunBegun beginRun() {
        const RunBegun b{static_cast<uint32_t>(out_->ops.size()), static_cast<uint32_t>(out_->boxes.size()), static_cast<uint32_t>(out_->links.size()), max_bottom_, unsettled_};
        max_bottom_ = -kMaxCoord;
        return b;
    }
    PaintedRun endRun(const RunBegun& b) {
        const PaintedRun r{b.ops, static_cast<uint32_t>(out_->ops.size()) - b.ops, b.boxes, static_cast<uint32_t>(out_->boxes.size()) - b.boxes,
                           b.links, static_cast<uint32_t>(out_->links.size()) - b.links, max_bottom_};
        max_bottom_ = std::max(max_bottom_, b.bottom);
        return r;
    }
    struct PopBegun {
        RunBegun run;
        bool plain;
    };
    PopBegun beginPop() { return {beginRun(), plainly()}; }
    void endPop(const Box& k, const PopBegun& begun, const ClipsOpened& opened, float x, float y, const Rect& cb, float opacity, const std::vector<Rect>& clips);
    void notePainted(const Box& b, float x, float y, const Rect& cb, float opacity, const std::vector<Rect>& clips, size_t cb_depth, bool popped);
    // The clips last closed, so many of them left open after all.
    void leaveOpen(size_t n) {
        out_->ops.resize(out_->ops.size() - n);
        // (What's painted aside, to go in below, isn't in the log.)
        if (!n || !log_ || painting_below_) return;
        if (last_pop_ < log_->pops.size()) log_->pops[last_pop_].trimmed += static_cast<uint32_t>(n);
        // (Some may be of a run taken from the last page: it hasn't those here.)
        for (auto& taken = log_->ops; !taken.empty() && taken.back().to + taken.back().n > out_->ops.size();) {
            if (taken.back().to < out_->ops.size()) taken.back().n = static_cast<uint32_t>(out_->ops.size()) - taken.back().to;
            else taken.pop_back();
        }
    }
    // What's to be put again: its run in the last page, and how it's joined to what's before.
    struct Again {
        const Box* box = nullptr;
        int z = 0;
        PaintedRun at;
        const PaintLog* log = nullptr;
        size_t first = 0, last = 0;   // of its pops
    };
    std::vector<Again> again_;
    bool paintedAsWas(const Box& b, float x, float y, const Rect& cb, float opacity, const std::vector<Rect>& clips, size_t cb_depth, bool popped,
                      std::vector<Positioned>* outer, uint32_t list, const std::function<bool(const Positioned&, const Positioned&)>& later);
    void putRun(const PaintedRun& from);
    void putAgain(const Again& a);
    bool findRun(uint32_t gen, PaintedRun& run) const;
    void startLog();
    void notePut();
    void endLog(PageLayout& page);
    PageLayout* previous_ = nullptr;      // the last page, if its owner gives it back
    std::unique_ptr<PaintLog> log_;       // of this painting, if it's whole and kept
    bool taking_ = false;                 // from the last page
    size_t unsettled_ = 0;                // things painted that may be otherwise with nothing in them changed
    uint32_t list_ = 0, lists_ = 0;       // the positioned boxes being gathered: which; how many there were
    size_t last_pop_ = ~size_t{0};        // the pop that closed closed_
    const Box* popping_ = nullptr;        // the one in flow being painted in its turn

    // `parent_w`: the content width of the block it's in, which a relative box's left and
    // right percentages are of (w3.org's full-width sections, left: 50% in a padded <main>,
    // came out a padding's width to the right); cb's when not known.
    void paint(const Box& b, float parent_x, float parent_y, const Rect& cb, float opacity, float parent_w = -1) {
        const ComputedStyle& s = *b.style;
        const auto [x, y] = placeOf(b, parent_x, parent_y, cb, parent_w);
        // (One painted in its turn among the positioned: flushPositioned has seen to it.)
        const bool much = muchIn(b) && &b != popping_;
        if (much) {
            if (paintedAsWas(b, x, y, cb, opacity, clip_stack_, cb_clip_depth_, false, nullptr, list_, {})) return;
            closed_at_ = ~size_t{0};   // (it begins, and ends, with nothing left open for others)
        }
        const RunBegun begun = beginRun();
        const size_t floats = pending_floats_.size();
        const bool transformed = beginTransform(b, x, y);
        record(b, x, y);
        // A picture (an <img> positioned relatively, lifted to take its z-index's turn:
        // yes24.com's top banner went under its z-index:1 ::before, which it's z-index:5 over).
        if (b.kind == BoxKind::Replaced) paintReplaced(b, x, y, opacity * s.opacity);
        else paintContents(b, x, y, cb, opacity);
        if (transformed) endTransform();
        const PaintedRun run = endRun(begun);
        if (much) {
            closed_at_ = ~size_t{0};
            if (log_ && begun.settled == unsettled_ && pending_floats_.size() == floats && plainly()) {
                notePainted(b, x, y, cb, opacity, clip_stack_, cb_clip_depth_, false);
                b.painted->at = run;
            } else if (log_ || !taking_) {
                b.painted.reset();
            }
        }
        b.slid = !transformed;
        b.slid_drew = run.ops_n > 0;
        if (!transformed) {
            b.slid_px = parent_x;
            b.slid_py = parent_y;
            b.slid_cb[0] = cb.x;
            b.slid_cb[1] = cb.y;
            b.slid_cb[2] = cb.w;
            b.slid_cb[3] = cb.h;
            b.slid_opacity = opacity;
            b.slid_parent_w = parent_w;
            if (s.makes_stacking_context || s.opacity < 1 || s.filter)
                b.slid_clips = std::make_shared<const ClipsAround>(
                    ClipsAround{clip_stack_, transform_clips_.empty() ? std::vector<Rect>{} : transform_clips_.back(), cb_clip_depth_});
            else
                b.slid_clips.reset();
            b.tf_inside = !transforms_.empty();
            if (b.tf_inside) b.tf_outer = transforms_.back();
            b.tf_pin = pin_stack_.empty() ? -1 : pin_stack_.back();
        }
    }

    // A clip-path's basic shape, of the border box at (x, y), as polygons in page coordinates
    // (an empty one, if it has no area: then nothing of the box shows).
    static std::shared_ptr<const Contours> clipShapeContours(const ClipShape& c, float x, float y, float w, float h) {
        auto out = std::make_shared<Contours>();
        if (c.kind == ClipShape::Kind::Polygon) {
            std::vector<Point> pts;
            pts.reserve(c.points.size());
            for (const auto& [px, py] : c.points) pts.push_back({x + px.resolve(w), y + py.resolve(h)});
            out->push_back(std::move(pts));
            return out;
        }
        const float cx = c.cx.resolve(w), cy = c.cy.resolve(h);
        // A radius keyword: the nearest or farthest side from the centre, that way.
        const auto side = [](const Length& r, float centre, float size, float of) {
            if (!r.is_auto) return r.resolve(of);
            const float a = std::abs(centre), b = std::abs(size - centre);
            return r.px == -2 ? std::max(a, b) : std::min(a, b);
        };
        float rx, ry;
        if (c.kind == ClipShape::Kind::Circle) {
            if (c.rx.is_auto) {
                const float a = side(c.rx, cx, w, w), b = side(c.rx, cy, h, h);
                rx = ry = c.rx.px == -2 ? std::max(a, b) : std::min(a, b);
            } else {
                rx = ry = c.rx.resolve(std::sqrt((w * w + h * h) / 2));   // (% of the normalized diagonal)
            }
        } else {
            rx = side(c.rx, cx, w, w);
            ry = side(c.ry, cy, h, h);
        }
        if (rx > 0 && ry > 0) *out = ellipse(x + cx, y + cy, rx, ry, 1);
        return out;
    }

    // rotate, scale, then transform's own rotations, scales and skews, about the origin.
    // mask-image of gradients alone (each over the whole border box) on a box with
    // something in it: the box and all in it a group, through those gradients' alpha
    // (wireshark.org's screenshot, faded in from its left). Its own background then isn't
    // masked again on its own.
    static bool groupMask(const Box& b) { return groupMask(b, *b.style); }
    static bool groupMask(const Box& b, const ComputedStyle& s) {
        if (!s.mask_layers || s.masked || s.mask_ring || s.mask_layers->images.empty() || b.kids.empty() || b.kind == BoxKind::Replaced) return false;
        if (s.mask_layers->images.size() > 1 && s.mask_composite != 0) return false;
        const BackgroundLayers& L = *s.mask_layers;
        for (size_t i = 0; i < L.images.size(); ++i) {
            const BackgroundSize& sz = L.sizes[i % L.sizes.size()];
            if (!L.images[i].gradient || sz.kind != BackgroundSize::Kind::Explicit || !sz.width.is_auto || !sz.height.is_auto) return false;
        }
        return true;
    }

    bool beginTransform(const Box& b, float x, float y) {
        const ComputedStyle& s = *b.style;
        // filter: blur() on anything but a picture (which blurs itself): the element is a
        // group, drawn and then blurred. (Several blurs: one of their combined deviation.)
        float blur = 0;
        std::shared_ptr<std::vector<Filter>> shadows;   // drop-shadow(): cast by the group, in order
        if (s.filter && b.kind != BoxKind::Replaced)
            for (const Filter& f : *s.filter) {
                if (f.kind == Filter::Kind::Blur && f.amount > 0) blur = std::sqrt(blur * blur + f.amount * f.amount);
                if (f.kind == Filter::Kind::DropShadow && f.color.a > 0) {
                    if (!shadows) shadows = std::make_shared<std::vector<Filter>>();
                    shadows->push_back(f);
                }
            }
        const float w = b.outerWidth(), h = b.outerHeight();
        std::shared_ptr<const Contours> shape = s.clip_shape ? clipShapeContours(*s.clip_shape, x, y, w, h) : nullptr;
        std::shared_ptr<std::vector<std::shared_ptr<const Gradient>>> masks;
        if (groupMask(b)) {
            masks = std::make_shared<std::vector<std::shared_ptr<const Gradient>>>();
            for (const BackgroundImage& im : s.mask_layers->images) masks->push_back(im.gradient);
        }
        if (!s.linearlyTransformed() && blur == 0 && !shape && !shadows && !masks) return false;
        const float ox = x + s.transform_origin[0].resolve(w), oy = y + s.transform_origin[1].resolve(h);
        const double r = s.rotate_deg * M_PI / 180.0;
        const Matrix rotate{static_cast<float>(std::cos(r)), static_cast<float>(std::sin(r)), static_cast<float>(-std::sin(r)), static_cast<float>(std::cos(r)), 0, 0};
        const Matrix scale = Matrix::scaling(s.scale_prop[0], s.scale_prop[1]);
        const Matrix own{s.transform_linear[0], s.transform_linear[1], s.transform_linear[2], s.transform_linear[3], 0, 0};
        const Matrix m = Matrix::translate(ox, oy).after(rotate.after(scale.after(own))).after(Matrix::translate(-ox, -oy));
        PaintOp op;
        op.kind = PaintKind::TransformBegin;
        op.x = x;
        op.y = y;
        op.w = w;
        op.h = h;
        op.transform = m;
        op.transform_of = &b;
        b.tf_x = x;
        b.tf_y = y;
        b.tf_inside = !transforms_.empty();
        if (b.tf_inside) b.tf_outer = transforms_.back();
        b.tf_pin = pin_stack_.empty() ? -1 : pin_stack_.back();
        op.blur = blur;
        op.shadows = std::move(shadows);
        op.masks = std::move(masks);
        if (shape) {
            op.clip_shape = std::move(shape);
            op.clip_even_odd = s.clip_shape->even_odd;
        }
        out_->ops.push_back(std::move(op));
        transforms_.push_back(transforms_.empty() ? m : transforms_.back().after(m));
        transform_clips_.push_back(clip_stack_);
        return true;
    }

    void endTransform() {
        if (!transforms_.empty()) transforms_.pop_back();
        if (!transform_clips_.empty()) transform_clips_.pop_back();
        PaintOp op;
        op.kind = PaintKind::TransformEnd;
        out_->ops.push_back(std::move(op));
    }

    // The clips around a positioned box, opened. Those just closed after the last one are
    // left open if they're its too, and what had nothing in it isn't there: of 11st.co.kr's
    // 41000 operations, 40000 were the same few clips closed and opened.
    // Inside a transform, those it began inside are open already, outside it: opened again
    // inside, they'd be turned and scaled with it (toss.im's hero, scaled to 0.64 inside a
    // round-cornered box, was cut to 0.64 of the box).
    [[nodiscard]] size_t clipsOutsideTransform(const std::vector<Rect>& clips) const {
        if (transform_clips_.empty()) return 0;
        const std::vector<Rect>& outer = transform_clips_.back();
        size_t n = 0;
        while (n < clips.size() && n < outer.size() && clips[n] == outer[n]) ++n;
        return n;
    }
    void openClip(const Rect& c) {
        PaintOp& op = out_->ops.emplace_back();
        op.kind = PaintKind::ClipBegin;
        op.x = c.x;
        op.y = c.y;
        op.w = c.w;
        op.h = c.h;
        op.radius = c.rx;
        op.radius_y = c.ry;
        op.pin = c.pin;
    }
    ClipsOpened openClips(const std::vector<Rect>& all) {
        const size_t outside = clipsOutsideTransform(all);
        const std::span<const Rect> clips = std::span(all).subspan(outside);
        auto& ops = out_->ops;
        // In a box that scrolls: opened and closed for this one alone, with what moves it.
        if (std::ranges::any_of(clips, [](const Rect& c) { return c.scrolls >= 0; })) {
            ++unsettled_;
            closed_at_ = ~size_t{0};
            outer_bottoms_.push_back(max_bottom_);
            for (const Rect& c : clips) {
                openClip(c);
                if (c.scrolls < 0) continue;
                PaintOp& op = ops.emplace_back();
                op.kind = PaintKind::PinBegin;
                op.pin = c.scrolls;
                pin_stack_.push_back(c.scrolls);
            }
            return {ops.size(), 0, below_content_.size(), positioned_.size(), outside};
        }
        size_t same = 0;
        if (closed_at_ == ops.size())
            while (same < clips.size() && same < closed_.size() && clips[same] == closed_[same]) ++same;
        leaveOpen(same);
        closed_at_ = ~size_t{0};   // (the number may come round again)
        for (size_t i = same; i < clips.size(); ++i) openClip(clips[i]);
        return {ops.size(), clips.size() - same, below_content_.size(), positioned_.size(), outside};
    }
    void closeClips(const std::vector<Rect>& all, const ClipsOpened& opened) {
        const std::span<const Rect> clips = std::span(all).subspan(std::min(opened.outside, all.size()));
        auto& ops = out_->ops;
        if (std::ranges::any_of(clips, [](const Rect& c) { return c.scrolls >= 0; })) {
            const float outer_bottom = outer_bottoms_.back();
            outer_bottoms_.pop_back();
            for (auto c = clips.rbegin(); c != clips.rend(); ++c) {
                if (c->scrolls >= 0) {
                    endPin();
                    max_bottom_ = std::max(outer_bottom, std::min(max_bottom_, c->y + c->h));
                }
                ops.emplace_back().kind = PaintKind::ClipEnd;
            }
            closed_.clear();
            closed_at_ = ~size_t{0};
            return;
        }
        size_t open = clips.size();
        // (Not where something's to go in between later.)
        if (ops.size() == opened.ops && below_content_.size() == opened.below && positioned_.size() <= opened.positioned) {
            ops.resize(ops.size() - opened.kept);
            open -= opened.kept;
        }
        for (size_t i = 0; i < open; ++i) ops.emplace_back().kind = PaintKind::ClipEnd;
        closed_.assign(clips.begin(), clips.begin() + static_cast<std::ptrdiff_t>(open));
        closed_at_ = ops.size();
    }

    void flushPositioned() {
        // Painted over everything in flow, lowest z-index first, then in tree order. Each may
        // add more (its own positioned descendants), and those take their turn among the rest
        // by the same rule: an absolute ad inside a z-index:auto wrapper goes under a later
        // z-index:1 sibling of the wrapper, not over it (Ruliweb's page was covered).
        const auto later = [](const Positioned& a, const Positioned& b) {
            if (a.z != b.z) return a.z > b.z;
            return a.tree != b.tree ? a.tree > b.tree : a.order > b.order;
        };
        std::make_heap(positioned_.begin(), positioned_.end(), later);
        size_t safety = 0;
        while (!positioned_.empty() && safety++ < 100000) {
            std::pop_heap(positioned_.begin(), positioned_.end(), later);
            Positioned p = std::move(positioned_.back());
            positioned_.pop_back();
            if (p.again >= 0) {
                putAgain(again_[static_cast<size_t>(p.again)]);
                continue;
            }
            // One that's a stacking context of its own paints its positioned descendants
            // inside it, whatever their z-index: all of it at its own level (netflix.com's
            // z-index:1 hero, with a z-index:3 box in it, went over the z-index:2 header).
            // One with z-index auto lets them take their turn among the rest (below).
            const ComputedStyle& ps = *p.box->style;
            const bool own_context = ps.z_set || ps.filter || ps.opacity < 1 || ps.linearlyTransformed() || ps.makes_stacking_context ||
                                     ps.position == Position::Fixed;
            std::vector<Positioned> outer;
            const uint32_t outer_list = list_;
            if (own_context) {
                outer.swap(positioned_);
                list_ = ++lists_;
            }
            // Its own positioned descendants, in its stacking context: what they put under its
            // content (z-index -1) goes in where its content starts, not where the context
            // outside it does (11st.co.kr's banner pictures, in a moved relative list, went
            // under the white of the sections around it).
            size_t own_ops = ctx_ops_, own_boxes = ctx_boxes_;
            const auto ended = [&] {
                own_ops = ended_ctx_ops_;
                own_boxes = ended_ctx_boxes_;
            };
            const auto flushOwn = [&] {
                if (!own_context) return;
                const size_t saved_ops = ctx_ops_, saved_boxes = ctx_boxes_;
                ctx_ops_ = own_ops;
                ctx_boxes_ = own_boxes;
                flushPositioned();
                ctx_ops_ = saved_ops;
                ctx_boxes_ = saved_boxes;
                positioned_.swap(outer);   // the rest, a heap still
                list_ = outer_list;
            };
            const size_t before = positioned_.size();
            {
                const Box& k = *p.box;
                const ComputedStyle& s = *k.style;
                // Below its stacking context's content: painted aside, put in its place after.
                const bool below = s.z_index < 0;
                std::vector<PaintOp> main_ops;
                std::vector<ElementBox> main_boxes;
                const size_t saved_ctx_ops = ctx_ops_, saved_ctx_boxes = ctx_boxes_;
                if (below) {
                    main_ops.swap(out_->ops);
                    closed_at_ = ~size_t{0};
                    main_boxes.swap(out_->boxes);
                    ++painting_below_;
                    ctx_ops_ = p.ctx_ops;
                    ctx_boxes_ = p.ctx_boxes;
                }
                if (p.in_flow) {
                    const auto [x, y] = placeOf(k, p.static_x, p.static_y, p.cb, p.parent_w);
                    if (!below && paintedAsWas(k, x, y, p.cb, p.opacity, p.clips, p.clips.size(), true, own_context ? &outer : nullptr, outer_list, later)) continue;
                    const PopBegun begun = beginPop();
                    const ClipsOpened opened = openClips(p.clips);
                    clip_stack_.swap(p.clips);   // (till it's painted: what's put on is taken off again)
                    const size_t saved_depth = cb_clip_depth_;
                    cb_clip_depth_ = clip_stack_.size();
                    // Sticky, at the top (not inside a transform, which it'd stick to instead).
                    const bool pinned = s.sticky && !below && !s.offset[Top].is_auto && transforms_.empty();
                    if (pinned) {
                        Pin pin;
                        pin.inset = s.offset[Top].resolve(vh_);
                        pin.y = p.static_y + k.y;
                        pin.max_shift = p.parent_bottom - (pin.y + k.outerHeight() + k.margin[Bottom]);
                        beginPin(pin);
                    }
                    const Box* const outer_popping = std::exchange(popping_, &k);
                    paint(k, p.static_x, p.static_y, p.cb, p.opacity, p.parent_w);
                    popping_ = outer_popping;
                    ended();
                    // Its floats, whose context has been painted already: now, over it.
                    while (!pending_floats_.empty()) {
                        std::vector<PendingFloat> batch;
                        batch.swap(pending_floats_);
                        for (const PendingFloat& f : batch) paint(*f.box, f.cx, f.cy, f.cb, f.opacity);
                    }
                    flushOwn();
                    if (pinned) endPin();
                    clip_stack_.swap(p.clips);
                    cb_clip_depth_ = saved_depth;
                    closeClips(p.clips, opened);
                    endPop(k, begun, opened, x, y, p.cb, p.opacity, p.clips);
                    if (below) {
                        ++unsettled_;
                        below_content_.push_back({p.ctx_ops, p.ctx_boxes, below_content_.size(), std::move(out_->ops), std::move(out_->boxes)});
                        out_->ops = std::move(main_ops);
                    closed_at_ = ~size_t{0};
                        out_->boxes = std::move(main_boxes);
                        --painting_below_;
                        ctx_ops_ = saved_ctx_ops;
                        ctx_boxes_ = saved_ctx_boxes;
                    }
                    if (!own_context)
                        for (size_t i = before; i < positioned_.size(); ++i) std::push_heap(positioned_.begin(), positioned_.begin() + static_cast<ptrdiff_t>(i) + 1, later);
                    continue;
                }
                const Rect cb = s.position == Position::Fixed ? Rect{0, 0, vw_, vh_} : p.cb;
                layoutForContainingBlock(k, cb);
                float x = p.static_x + k.margin[Left], y = p.static_y + k.margin[Top];
                if (!s.offset[Left].is_auto) x = cb.x + s.offset[Left].resolve(cb.w) + k.margin[Left];
                else if (!s.offset[Right].is_auto) x = cb.x + cb.w - s.offset[Right].resolve(cb.w) - k.outerWidth() - k.margin[Right];
                if (!s.offset[Top].is_auto) y = cb.y + s.offset[Top].resolve(cb.h) + k.margin[Top];
                else if (!s.offset[Bottom].is_auto) y = cb.y + cb.h - s.offset[Bottom].resolve(cb.h) - k.outerHeight() - k.margin[Bottom];
                shift(k, x, y);
                if (!below && paintedAsWas(k, x, y, cb, p.opacity, p.clips, p.clips.size(), true, own_context ? &outer : nullptr, outer_list, later)) continue;
                const PopBegun begun = beginPop();
                // Inside the clips it was inside, as far as its containing block, and its own
                // transform inside those: the clips aren't turned with it (a rotated ::after
                // in an overflow: hidden banner, yes24.com's, showed below the banner).
                const ClipsOpened opened = openClips(p.clips);
                clip_stack_.swap(p.clips);   // (till it's painted: what's put on is taken off again)
                const size_t saved_depth = cb_clip_depth_;
                cb_clip_depth_ = clip_stack_.size();
                // Fixed: where it is on the screen however the page is scrolled.
                const bool pinned = s.position == Position::Fixed && !below && transforms_.empty();
                if (pinned) {
                    Pin pin;
                    pin.fixed = true;
                    beginPin(pin);
                }
                const bool transformed = beginTransform(k, x, y);
                record(k, x, y);
                paintContents(k, x, y, cb, p.opacity);
                if (transformed) endTransform();
                ended();
                flushOwn();
                if (pinned) endPin();
                clip_stack_.swap(p.clips);
                cb_clip_depth_ = saved_depth;
                closeClips(p.clips, opened);
                endPop(k, begun, opened, x, y, cb, p.opacity, p.clips);
                if (below) {
                    ++unsettled_;
                    below_content_.push_back({p.ctx_ops, p.ctx_boxes, below_content_.size(), std::move(out_->ops), std::move(out_->boxes)});
                    out_->ops = std::move(main_ops);
                    closed_at_ = ~size_t{0};
                    out_->boxes = std::move(main_boxes);
                    --painting_below_;
                    ctx_ops_ = saved_ctx_ops;
                    ctx_boxes_ = saved_ctx_boxes;
                }
            }
            if (!own_context)
                for (size_t i = before; i < positioned_.size(); ++i) std::push_heap(positioned_.begin(), positioned_.begin() + static_cast<ptrdiff_t>(i) + 1, later);
        }
    }

    // Negative z-index paint, into its places: last place first, so earlier places keep
    // their index; at one place, in the order painted (lower z first).
    // (In one pass: inserting each into the list moved everything after it, every time,
    // and a page with hundreds of them, 11st.co.kr's, spent seconds on it.)
    void placeBelowContent() {
        if (below_content_.empty()) return;
        std::vector<BelowContent*> order;
        for (BelowContent& b : below_content_) order.push_back(&b);
        const auto merge = [&](auto& list, auto place, auto items, bool move) {
            std::stable_sort(order.begin(), order.end(), [&](const BelowContent* a, const BelowContent* b) {
                return place(a) != place(b) ? place(a) < place(b) : a->order < b->order;
            });
            std::remove_reference_t<decltype(list)> merged;
            size_t extra = 0;
            for (BelowContent* b : order) extra += items(b).size();
            merged.reserve(list.size() + extra);
            size_t from = 0;
            for (BelowContent* b : order) {
                const size_t at = std::min(place(b), list.size());
                for (; from < at; ++from) merged.push_back(std::move(list[from]));
                auto& add = items(b);
                if (move) merged.insert(merged.end(), std::make_move_iterator(add.begin()), std::make_move_iterator(add.end()));
                else merged.insert(merged.end(), add.begin(), add.end());
            }
            for (; from < list.size(); ++from) merged.push_back(std::move(list[from]));
            list = std::move(merged);
        };
        merge(out_->ops, [](const BelowContent* b) { return b->at_ops; }, [](BelowContent* b) -> auto& { return b->ops; }, true);
        merge(out_->boxes, [](const BelowContent* b) { return b->at_boxes; }, [](BelowContent* b) -> auto& { return b->boxes; }, false);
        below_content_.clear();
    }

    std::deque<Box> deferred_boxes_;   // (see paintFragments)
    struct Positioned {
        const Box* box;
        float static_x, static_y;
        Rect cb;
        float opacity;
        size_t order;
        std::vector<Rect> clips;   // overflow clips between it and its containing block
        size_t ctx_ops = 0, ctx_boxes = 0;   // where its stacking context's content starts
        // A relatively positioned block with a z-index, put off to take its turn among the
        // positioned: painted as in flow from (static_x, static_y), its parent's content box.
        bool in_flow = false;
        float parent_w = -1;   // (in flow: the width its relative offsets' percentages are of)
        float parent_bottom = 0;   // (in flow: its parent's content box's bottom, as far as a sticky box sticks)
        // (Its place in the order, at hand: sorting asked each one's style and box.)
        int z = box->style->z_index;
        uint32_t tree = box->tree_index;
        int again = -1;   // painted as it was last time, with those in the box of its z-index: which of again_
    };
    // A negative z-index box's paint, to go in under its stacking context's content.
    struct BelowContent {
        size_t at_ops, at_boxes, order;
        std::vector<PaintOp> ops;
        std::vector<ElementBox> boxes;
    };

    struct PendingFloat {
        const Box* box;
        float cx, cy;
        Rect cb;
        float opacity;
    };

    const StyledDocument& styles_;
    TextMeasurer& text_;
    ImageSizes* images_;
    const FormState* forms_ = nullptr;
    FormState no_forms_;   // what's shown when nobody keeps form state: what the page said
    [[nodiscard]] const FormState& forms() const { return forms_ ? *forms_ : no_forms_; }
    float vw_, vh_;
    std::deque<ComputedStyle> anon_styles_;
    LayoutState* state_ = nullptr;
    NodeMap<uint64_t>* prints_of_ = nullptr;   // the state's
    static inline const NodeMap<uint64_t> no_prints_;
    std::deque<Node> synthetic_nodes_;   // pseudo-elements' pictures, for this layout only
    PageLayout* out_ = nullptr;
    const Box* skip_background_ = nullptr;
    bool repainting_ = false;   // painting the last layout's boxes again (repaint): kept as they are
    const Box* root_ = nullptr;
    float max_bottom_ = 0;
    std::vector<Positioned> positioned_;
    std::vector<BelowContent> below_content_;
    size_t ctx_ops_ = 0, ctx_boxes_ = 0;   // the nearest stacking context's content start
    size_t ended_ctx_ops_ = 0, ended_ctx_boxes_ = 0;   // the last one painted's, as it ended
    int painting_below_ = 0;               // inside a negative z-index box's paint
    std::vector<Rect> closed_;       // the clips closed last, when that many operations were made
    size_t closed_at_ = ~size_t{0};
    std::vector<Rect> clip_stack_;   // overflow clips around what's being painted
    std::vector<float> outer_bottoms_;   // max_bottom_ as openClips opened what scrolls
    std::vector<std::shared_ptr<const std::vector<Filter>>> color_filters_;   // the filters of what's being painted in
    std::vector<Matrix> transforms_; // the transforms around what's being painted, composed
    std::vector<std::vector<Rect>> transform_clips_;   // the clips in force where each began
    // How many of them (from the outside) are the containing block's own clip and its
    // ancestors': those are what clip a box absolutely positioned in it.
    size_t cb_clip_depth_ = 0;

    // An absolutely positioned box is clipped by its containing block's overflow and that
    // block's ancestors', not by the boxes between it and its containing block (CSS 2.1
    // 11.1.1); a fixed one by none. (This was the other way round: YouTube's whole page,
    // absolute in a body of no height with overflow:hidden, was clipped away.)
    std::vector<Rect> clipsFor(const Box& k) const {
        if (k.style->position == Position::Fixed) return {};
        return {clip_stack_.begin(), clip_stack_.begin() + static_cast<std::ptrdiff_t>(std::min(cb_clip_depth_, clip_stack_.size()))};
    }
    std::vector<PendingFloat> pending_floats_;
    size_t order_ = 0;
    int relayouts_ = 0;
    bool quirks_ = false;
    bool line_quirk_ = false;   // quirks or limited quirks: a line without text has no strut
};

}  // namespace

float chWidth(TextMeasurer& text, const ComputedStyle& style) { return text.width("0", fontOf(style)); }

struct LayoutState::Impl {
    float vw = 0, vh = 0;
    bool quirks = false;
    bool line_quirk = false;
    const Document* doc = nullptr;
    std::unique_ptr<Box> root;
    // Each element's box, where it's held; taken from there when it's kept.
    NodeMap<std::unique_ptr<Box>*> boxes;
    bool unknown_styles = false;   // a box whose style isn't known to be any element's (repaint can't)
    std::deque<ComputedStyle> anon_styles;
    std::deque<Node> synthetic_nodes;
    std::vector<std::shared_ptr<const void>> alive;   // what the boxes' styles are in
    uint64_t painted = 0;   // paintings of `root` (a page's PageLayout::state_painted)
    // The last whole paintings' logs, the latest last (Box::painted is of one of them); and
    // the page of the latest, when its owner has given it back.
    std::deque<PaintLog> logs;
    PageLayout last_page;
    NodeMap<uint64_t> prints;   // printOf's, of the last layout
    uint32_t last_gen = 0;
};

LayoutState::LayoutState() : impl(std::make_unique<Impl>()) {}
LayoutState::~LayoutState() = default;
void LayoutState::reset() { impl = std::make_unique<Impl>(); }

namespace {

std::deque<ComputedStyle>& Layouter::anonStyles() { return state_ ? state_->impl->anon_styles : anon_styles_; }
std::deque<Node>& Layouter::syntheticNodes() { return state_ ? state_->impl->synthetic_nodes : synthetic_nodes_; }

// All that what's in an element lays out by, besides where it is: itself, its styles, its
// text, and what's known of its pictures.
// Whether an element's overflow is the viewport's, not its own: the root's, or the body's
// when the root's is visible.
bool Layouter::overflowIsViewports(const Node* n) const {
    if (!n || !n->isElement() || !n->parent) return false;
    if (n->parent->type == NodeType::Document) return true;
    if (!n->isHtml("body")) return false;
    const Node* root = n->parent;
    if (!root->parent || root->parent->type != NodeType::Document || !root->isHtml("html")) return false;
    for (const Node* k : root->children)
        if (k->isHtml("body")) {
            if (k != n) return false;   // (the first <body> only)
            break;
        }
    const ComputedStyle* rs = styles_.styleOf(root);
    return rs && !rs->overflow_clip;
}

// The HTML elements laid out by more than their style: by attributes, or a picture.
static bool madeByAttributes(std::string_view n) {
    static constexpr std::string_view kThem[] = {"li", "ol", "ul", "td", "th", "table", "tr", "col", "colgroup", "details", "a", "option", "optgroup",
                                                 "button", "label", "br", "hr", "img", "video", "canvas", "iframe", "embed", "object", "input",
                                                 "textarea", "select", "progress", "meter", "svg", "source", "picture"};
    if (n == "div" || n == "span" || n == "p") return false;   // (most of a page)
    return std::find(std::begin(kThem), std::end(kThem), n) != std::end(kThem);
}

uint64_t Layouter::printOf(const Node* el, NodeMap<uint64_t>& prints, const LayoutChanges* changes) {
    // Those something has changed in (walked with all that's in them), and all that have one
    // of those, or one styled otherwise, in them. What's in none of them is as it was.
    std::unordered_set<const Node*> changed, path;
    if (changes) {
        changed.insert(changes->in.begin(), changes->in.end());
        for (const auto* list : {&changes->in, &changes->styled})
            for (const Node* n : *list)
                for (const Node* p = n; p; p = p->parent)
                    if (!path.insert(p).second) break;
    }
    const auto mix = [](uint64_t h, uint64_t v) {
        h = (h ^ v) * 0x9E3779B97F4A7C15ull;
        return h ^ h >> 29;
    };
    struct Walk {
        const Node* el;
        uint64_t h;
        size_t first, next, end;   // its children, in `kids`
        bool whole;   // all in it counts, shown or not (a <select>'s options, an <svg>)
        bool afresh;  // nothing in it is taken to be as it was
    };
    const auto own = [&](const Node* n, const ComputedStyle* st, bool whole) {
        uint64_t h = mix(0x1F83, reinterpret_cast<uintptr_t>(n));
        h = mix(h, reinterpret_cast<uintptr_t>(n->attrs.data()) + n->attrs.size());
        h = mix(h, reinterpret_cast<uintptr_t>(st));
        const ComputedStyle *before = styles_.beforeOf(n), *after = styles_.afterOf(n);
        h = mix(h, reinterpret_cast<uintptr_t>(before));
        h = mix(h, reinterpret_cast<uintptr_t>(after));
        h = mix(h, reinterpret_cast<uintptr_t>(n->shadow_root));
        const auto picture = [&](const std::string& src) {
            if (!images_) return;
            const auto size = images_->imageSize(src);
            const auto ratio = images_->imageRatio(src);
            uint32_t bits[3] = {};
            if (size) {
                std::memcpy(&bits[0], &size->first, 4);
                std::memcpy(&bits[1], &size->second, 4);
            }
            if (ratio) std::memcpy(&bits[2], &*ratio, 4);
            h = mix(mix(h, static_cast<uint64_t>(bits[0]) << 32 | bits[1]), static_cast<uint64_t>(bits[2]) << 3 | static_cast<uint64_t>(size.has_value()) << 2 | static_cast<uint64_t>(ratio.has_value()) << 1 | static_cast<uint64_t>(images_->imageLoading(src)));
        };
        for (const ComputedStyle* p : {before, after})
            if (p && !p->content_image.empty()) picture(p->content_image);
        if (st && st->list_image && st->display == Display::ListItem) picture(*st->list_image);
        if (whole || n->ns != Namespace::Html || madeByAttributes(n->name)) {
            for (const Attribute& a : n->attrs) {
                h = mix(h, std::hash<std::string>{}(a.name));
                h = mix(h, std::hash<std::string>{}(a.value));
            }
            if (n->isHtml("img")) {
                // (content: url(...) on it is its picture instead: voidlinux.org's logo.)
                // (Given a width and a height in px, it's that size whatever its picture: its
                // coming lays out nothing again, as it's painted from what's here then.
                // daum.net's fixed-size thumbnails, coming one by one, had the page laid out each.)
                const auto fixed = [](const Length& l) { return !l.is_auto && !l.hasPercent(); };
                if (st && !st->content_image.empty()) picture(st->content_image);
                else if (st && fixed(st->width) && fixed(st->height)) {}
                else if (const auto src = imageSourceOf(n, {vw_, vh_})) picture(*src);
            } else if (n->ns == Namespace::Html) {
                for (const char* name : {"src", "poster", "data"})
                    if (const std::string* v = n->attr(name)) picture(*v);
                // (Its first frame: nothing else of it changes with that, a camera's above all.)
                if (n->isHtml("video") && st && st->display != Display::None) picture(videoSource(n));
            }
            if (forms_ && (n->isHtml("input") || n->isHtml("textarea") || n->isHtml("select"))) h = mix(h, forms_->focused == n);
        }
        return h;
    };
    // (Every element of the page is asked this at each layout: its children go on one list,
    // not one of its own each.)
    std::vector<Walk> stack;
    std::vector<const Node*> kids, composed;
    std::vector<const Node*> hidden;
    const auto enter = [&](const Node* n, bool whole, bool afresh) {
        afresh = afresh || changed.contains(n);
        whole = whole || (n->ns == Namespace::Svg) || n->isHtml("select") || n->isHtml("textarea") || n->isHtml("object");
        const ComputedStyle* st = styles_.styleOf(n);
        const size_t first = kids.size();
        // (What isn't shown has no boxes, whatever's in it.)
        if (whole || (st && st->display != Display::None)) {
            if (n->shadow_root || n->isHtml("slot")) {
                composedChildren(n, composed);
                kids.insert(kids.end(), composed.begin(), composed.end());
            } else {
                kids.insert(kids.end(), n->children.begin(), n->children.end());
            }
        } else if (changes) {
            // (What's in it isn't looked at from now on: were it shown again, what was known
            // of it from before would be old.)
            hidden.assign(n->children.begin(), n->children.end());
            while (!hidden.empty()) {
                const Node* e = hidden.back();
                hidden.pop_back();
                prints.erase(e);
                hidden.insert(hidden.end(), e->children.begin(), e->children.end());
            }
        }
        stack.push_back({n, own(n, st, whole), first, first, kids.size(), whole, afresh});
    };
    enter(el, false, !changes);
    uint64_t result = 0;
    while (!stack.empty()) {
        Walk& w = stack.back();
        if (w.next < w.end) {
            const Node* c = kids[w.next++];
            if (c->type == NodeType::Text) w.h = mix(mix(w.h, reinterpret_cast<uintptr_t>(c)), std::hash<std::string>{}(c->data));
            else if (c->isElement()) {
                if (!w.afresh && !path.contains(c))
                    if (const auto it = prints.find(c); it != prints.end()) {
                        w.h = mix(w.h, it->second);
                        continue;
                    }
                enter(c, w.whole, w.afresh);
            }
            continue;
        }
        result = mix(w.h, w.end - w.first);
        prints[w.el] = result;
        kids.resize(w.first);
        stack.pop_back();
        if (!stack.empty()) stack.back().h = mix(stack.back().h, result);
    }
    return result;
}

// Whether a box laid out with its style now (laysOutAs) only turns, grows, slides or fades
// otherwise: patchMoved paints it again alone. Turned or scaled before and after (inside
// its transform, where it was: not slid as well); or neither, painted by paint(), and as
// much a stacking context as it was (or what's painted where would differ).
static bool movesAlone(const Box& b, const ComputedStyle& now) {
    const ComputedStyle& was = *b.style;
    if (!b.decorated || b.kind == BoxKind::Replaced || now.display == Display::ListItem) return false;
    bool same_shift = true;
    for (int i = 0; i < 2; ++i) same_shift = same_shift && was.transform_shift[i] == now.transform_shift[i] && was.translate_shift[i] == now.translate_shift[i];
    if (was.linearlyTransformed() && now.linearlyTransformed()) return same_shift && movesOnlyOtherwise(was, now);
    if (was.linearlyTransformed() || now.linearlyTransformed() || !b.slid) return false;
    if (was.makes_stacking_context != now.makes_stacking_context || (was.opacity < 1) != (now.opacity < 1)) return false;
    if (same_shift) return movesOnlyOtherwise(was, now);
    ComputedStyle t = now;
    for (int i = 0; i < 2; ++i) {
        t.transform_shift[i] = was.transform_shift[i];
        t.translate_shift[i] = was.translate_shift[i];
    }
    t.transform_list = was.transform_list;   // (as written: what's painted is the shift)
    return movesOnlyOtherwise(was, t);
}

std::optional<PageLayout> Layouter::repaint(const Document& doc, PageLayout* previous, const std::vector<StyleChange>* only_changed) {
    static const bool dbg = std::getenv("XWEB_DEBUG_LAYOUT") != nullptr;
    const auto no = [](const char* why) -> std::optional<PageLayout> {
        if (dbg) std::fprintf(stderr, "[layout] not painted again: %s\n", why);
        return std::nullopt;
    };
    if (!state_) return no("no state");
    LayoutState::Impl& st = *state_->impl;
    const Node* root_el = doc.documentElement();
    const ComputedStyle* root_style = root_el ? styles_.styleOf(root_el) : nullptr;
    if (!st.root || !root_style || root_style->display == Display::None || st.root->node != root_el || st.vw != vw_ || st.vh != vh_ ||
        st.quirks != doc.quirks || st.line_quirk != (doc.quirks || doc.limited_quirks))
        return no("root or viewport");
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    if (previous) {
        previous->patched = true;   // (unless what's put in it moves the rest)
        previous->patched_ops.clear();
    }
    // Only these elements' styles changed (an animation's frame): their boxes alone looked at.
    if (only_changed && previous && previous->state_painted != 0 && previous->state_painted == st.painted && repaintChanged(*previous, *only_changed)) {
        if (dbg) std::fprintf(stderr, "[layout] %zu changed painted again alone: %.2f ms\n", only_changed->size(),
                              std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        return std::move(*previous);
    }
    // Each box takes its element's style now (a box of another's, made from a style
    // that's changed, can't: laid out again).
    std::unordered_map<const ComputedStyle*, const ComputedStyle*> now;
    std::unordered_set<const ComputedStyle*> standing;   // the document's styles that are still its
    standing.reserve(st.boxes.size() * 2 + 64);
    std::unordered_set<const Node*> restyled;
    // Those whose own decoration alone is painted otherwise (all of them, or `patchable` is
    // false): just they are painted again, into the previous page.
    std::vector<const Box*> redecorated;
    // Those that only turn, grow or fade otherwise: they alone are painted again, inside
    // their transform, with what's in them if that paints as it did (patchMoved; a spinner,
    // a pulsing dot, a sliding line of text: the whole page was, for each of their frames).
    std::vector<const Box*> moved;
    bool patchable = previous && previous->state_painted != 0 && previous->state_painted == st.painted;
    std::vector<Box*> others;
    std::vector<Box*> todo{st.root.get()};
    std::unordered_set<const Box*> changed;   // those with another style now
    while (!todo.empty()) {
        Box* b = todo.back();
        todo.pop_back();
        for (const auto& k : b->kids) todo.push_back(k.get());
        if (b->style_kind == 4) return no("a style not known");   // (a style whose it is isn't known)
        if (!b->style_kind || !b->style_of) {
            others.push_back(b);
            continue;
        }
        const Node* el = b->style_of;
        const ComputedStyle* s = b->style_kind == 1 ? styles_.styleOf(el) : b->style_kind == 2 ? styles_.beforeOf(el) : styles_.afterOf(el);
        if (!s) return no("an element without style");
        if (s == b->style) {
            standing.insert(s);
            continue;
        }
        // (Laid out as it was: only how it's painted may differ. Its old style is alive,
        // held by the state, till the next layout.)
        if (!laysOutAs(*b->style, *s)) return no(el->name.c_str());
        if (patchable && !paintsAs(*b->style, *s)) {
            // (A mask over all that's in it isn't its decoration's.)
            if (b->decorated && !groupMask(*b, *b->style) && !groupMask(*b, *s) && decoratesOnlyOtherwise(*b->style, *s)) redecorated.push_back(b);
            else if (movesAlone(*b, *s))
                moved.push_back(b);
            else {
                patchable = false;
                if (dbg) std::fprintf(stderr, "[layout] not just decoration: <%s class=%.40s>%s\n", el->name.c_str(), el->attr("class") ? el->attr("class")->c_str() : "",
                                      b->decorated ? "" : " (not marked)");
            }
        }
        now.emplace(b->style, s);
        restyled.insert(el);
        changed.insert(b);
        b->style = s;
    }
    // (Another's style, made from one that's changed: an anonymous box's, from its parent's.)
    for (const Box* b : others)
        if (b->style && now.count(b->style)) return no("an anonymous box");
    // Text runs: to their element's style now. One with a style that's neither that nor one
    // that stands (nor layout's own) would be left with the last document's: laid out instead.
    std::unordered_set<const ComputedStyle*> moved_to;
    for (const auto& [was, is] : now) moved_to.insert(is);
    std::vector<std::pair<Box::Fragment*, const ComputedStyle*>> moves;
    todo.push_back(st.root.get());
    while (!todo.empty()) {
        Box* b = todo.back();
        todo.pop_back();
        for (const auto& k : b->kids) todo.push_back(k.get());
        for (Box::Fragment& f : b->fragments) {
            if (!f.style || f.style->anonymous || standing.count(f.style) || moved_to.count(f.style)) continue;
            const auto it = now.find(f.style);
            if (it == now.end()) return no("a text run");
            moves.emplace_back(&f, it->second);
        }
    }
    for (auto& [f, style] : moves) f->style = style;
    // (What they're in, painted otherwise with them.)
    for (const Box* c : changed)
        for (const Box* b = c; b; b = b->up) b->painted.reset();
    // What the boxes were made from isn't what they have now, and their old styles are about
    // to go: one made later in the place of an old one would be taken for it, and the box
    // kept with a style gone since. So those, what they're in and what's right in them are
    // made afresh when the page is next laid out.
    if (!changed.empty()) {
        constexpr uint64_t kStalePrint = 2;   // (printFor's are odd, or 0)
        struct Seen {
            Box* b;
            size_t parent;
            bool stale;
        };
        std::vector<Seen> order{{st.root.get(), 0, changed.count(st.root.get()) > 0}};
        for (size_t i = 0; i < order.size(); ++i) {
            Box* const b = order[i].b;
            const bool pass = changed.count(b) || (order[i].stale && !b->print);
            if (order[i].stale && b->print) b->print = kStalePrint;
            for (const auto& k : b->kids) order.push_back({k.get(), i, pass || changed.count(k.get())});
        }
        for (size_t i = order.size(); i-- > 1;)
            if (order[i].stale) {
                Seen& in = order[order[i].parent];
                in.stale = true;
                if (in.b->print) in.b->print = kStalePrint;
            }
    }
    if (dbg && previous && !patchable && previous->state_painted != st.painted)
        std::fprintf(stderr, "[layout] not just decoration: the last page isn't this state's (%llu, %llu)\n",
                     static_cast<unsigned long long>(previous->state_painted), static_cast<unsigned long long>(st.painted));
    if (patchable && patchMoved(*previous, moved) && patchDecorations(*previous, redecorated)) {
        // (The boxes have the new styles now: those are what to keep alive, as keepFor does.)
        st.alive = styles_.keepAlive();
        previous->state_painted = ++st.painted;
        if (!previous->patched) previous->log = 0;   // (its ops not where they were)
        if (dbg) std::fprintf(stderr, "[layout] decoration painted again (%zu boxes, %zu moved): %.1f ms\n", redecorated.size(), moved.size(),
                              std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        return std::move(*previous);
    }
    PageLayout page;
    page.width = vw_;
    page.title = titleOf(doc);
    thread_local size_t last_ops = 4096;
    page.ops.reserve(last_ops + last_ops / 4);
    quirks_ = doc.quirks;
    line_quirk_ = doc.quirks || doc.limited_quirks;
    std::unique_ptr<Box> root = std::move(st.root);
    root_ = root.get();
    repainting_ = true;
    previous_ = previous;
    paintAll(doc, page, std::move(root), *root_style);
    repainting_ = false;
    last_ops = std::max<size_t>(1024, page.ops.size());
    if (dbg) std::fprintf(stderr, "[layout] painted again (%zu restyled): %.1f ms; %zu ops, %zu boxes\n", restyled.size(),
                          std::chrono::duration<double, std::milli>(Clock::now() - t0).count(), page.ops.size(), page.boxes.size());
    return page;
}

void Layouter::stampPainted(PageLayout& page) {
    if (!state_) return;
    const uint64_t n = ++state_->impl->painted;
    page.state_painted = places_only_ ? 0 : n;
}

// Each box's own decoration painted again where it was, its ops put in place of its old
// ones in `page`. False, and `page` as it was, if one can't be: its old ops aren't together
// in one run, it had none (nowhere to put new ones), or it now wants an image.
bool Layouter::patchDecorations(PageLayout& page, const std::vector<const Box*>& boxes) {
    struct Run {
        size_t from = 0, to = 0;   // [from, to)
        std::vector<PaintOp> ops;
    };
    std::vector<Run> runs;
    runs.reserve(boxes.size());
    for (const Box* b : boxes) {
        Run r;
        bool found = false;
        for (size_t i = 0; i < page.ops.size(); ++i) {
            if (page.ops[i].decoration_of != b) continue;
            if (found && i != r.to) return false;   // (not together)
            if (!found) r.from = i;
            found = true;
            r.to = i + 1;
        }
        if (!found) return false;
        PageLayout fresh;
        out_ = &fresh;
        skip_background_ = nullptr;
        paintFrame(*b, b->deco_x, b->deco_y, b->deco_opacity);
        out_ = nullptr;
        if (!fresh.images_wanted.empty() || !fresh.pins.empty() || !b->decorated) return false;
        r.ops = std::move(fresh.ops);
        runs.push_back(std::move(r));
    }
    // Last first: the earlier runs' places stay where they were.
    std::sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) { return a.from > b.from; });
    for (size_t i = 1; i < runs.size(); ++i)
        if (runs[i].to > runs[i - 1].from) return false;   // (overlapping: can't be)
    for (Run& r : runs) {
        const size_t n = std::min(r.to - r.from, r.ops.size());
        if (r.ops.size() == r.to - r.from) page.patched_ops.emplace_back(r.from, n);
        else page.patched = false;   // (the rest have moved along)
        std::move(r.ops.begin(), r.ops.begin() + static_cast<ptrdiff_t>(n), page.ops.begin() + static_cast<ptrdiff_t>(r.from));
        if (r.ops.size() > n)
            page.ops.insert(page.ops.begin() + static_cast<ptrdiff_t>(r.to), std::make_move_iterator(r.ops.begin() + static_cast<ptrdiff_t>(n)),
                            std::make_move_iterator(r.ops.end()));
        else if (r.to - r.from > n)
            page.ops.erase(page.ops.begin() + static_cast<ptrdiff_t>(r.from + n), page.ops.begin() + static_cast<ptrdiff_t>(r.to));
    }
    roundClippedCorners(page.ops);   // (as each painting does; again on the rest changes nothing)
    return true;
}

// Each box (with nothing in it but its decoration) painted again inside its transform, the
// ops from its TransformBegin to the matching TransformEnd put in place of its old ones; its
// place on the page (getBoundingClientRect's) too. False, with `page` as it was, if one
// can't be: its transform wasn't begun just once, or what it paints wants an image.
bool Layouter::patchMoved(PageLayout& page, const std::vector<const Box*>& boxes) {
    if (boxes.empty()) return true;
    static const bool dbg = std::getenv("XWEB_DEBUG_LAYOUT") != nullptr;
    const auto no = [](const char* why) {
        if (dbg) std::fprintf(stderr, "[layout] moved boxes painted with the page (%s)\n", why);
        return false;
    };
    static const bool off = std::getenv("XWEB_NO_MOVED") != nullptr;   // (all painted again, as before)
    if (off) return no("XWEB_NO_MOVED");
    struct Run {
        size_t from = 0, to = 0;   // [from, to]: TransformBegin to its TransformEnd
        std::vector<PaintOp> ops;
        const Box* box = nullptr;
        std::vector<ElementBox> places;   // it and what's in it
        size_t places_at = 0;   // (slid: where they are in the page, in order)
        bool slid = false;
        bool nothing = false;   // (no ops: from and to mean nothing)
    };
    std::vector<Run> runs;
    for (const Box* b : boxes) {
        Run r;
        r.box = b;
        // Turned or scaled: from its TransformBegin to its end. Only slid or faded: the ops
        // paint() last painted it with (they're checked below to be what it paints now).
        const bool slid = r.slid = !b->style->linearlyTransformed();
        if (slid) {
            if (!b->slid) return no("not painted by itself");
        } else {
            size_t found = 0;
            for (size_t i = 0; i < page.ops.size(); ++i)
                if (page.ops[i].kind == PaintKind::TransformBegin && page.ops[i].transform_of == b) {
                    ++found;
                    r.from = i;
                }
            if (found != 1) return no("its transform not found once");
            int depth = 0;
            r.to = r.from;
            for (size_t i = r.from; i < page.ops.size(); ++i) {
                if (page.ops[i].kind == PaintKind::TransformBegin) ++depth;
                else if (page.ops[i].kind == PaintKind::TransformEnd && --depth == 0) {
                    r.to = i;
                    break;
                }
            }
            if (depth != 0) return no("its transform not ended");
        }
        PageLayout fresh;
        out_ = &fresh;
        skip_background_ = nullptr;
        closed_at_ = ~size_t{0};
        transforms_.clear();
        transform_clips_.clear();
        clip_stack_.clear();
        pin_stack_.clear();
        if (b->tf_inside) transforms_.push_back(b->tf_outer);
        if (b->tf_pin >= 0) pin_stack_.push_back(b->tf_pin);
        bool transformed = false;
        const size_t positioned = positioned_.size(), below = below_content_.size(), floats = pending_floats_.size();
        const size_t outer_cb_clip_depth = cb_clip_depth_;
        if (slid) {
            if (const std::shared_ptr<const ClipsAround> around = b->slid_clips) {
                clip_stack_ = around->clips;
                cb_clip_depth_ = around->cb_depth;
                if (b->tf_inside) transform_clips_.push_back(around->outside);
            }
            const bool drew = b->slid_drew;
            paint(*b, b->slid_px, b->slid_py, Rect{b->slid_cb[0], b->slid_cb[1], b->slid_cb[2], b->slid_cb[3]}, b->slid_opacity, b->slid_parent_w);
            transformed = b->slid;   // (painted with no transform still)
            b->slid = true;
            b->slid_drew = drew;     // (what the page has, till this is in it: then the same)
            r.nothing = !drew && fresh.ops.empty();
        } else {
            const float x = b->tf_x, y = b->tf_y;
            transformed = beginTransform(*b, x, y);
            record(*b, x, y);
            if (transformed) {
                paintContents(*b, x, y, Rect{0, 0, vw_, vh_}, b->contents_opacity_in);
                endTransform();
            }
        }
        out_ = nullptr;
        closed_at_ = ~size_t{0};
        transforms_.clear();
        transform_clips_.clear();
        clip_stack_.clear();
        cb_clip_depth_ = outer_cb_clip_depth;
        pin_stack_.clear();
        // Something in it painted elsewhere (positioned, below its content, a float put off):
        // the page, which has that where it was.
        const bool left_over = positioned_.size() != positioned || below_content_.size() != below || pending_floats_.size() != floats;
        if (positioned_.size() > positioned) positioned_.erase(positioned_.begin() + static_cast<std::ptrdiff_t>(positioned), positioned_.end());
        below_content_.resize(std::min(below_content_.size(), below));
        pending_floats_.resize(std::min(pending_floats_.size(), floats));
        if (left_over) return no("something in it painted elsewhere");
        if (!transformed || !fresh.images_wanted.empty() || !b->decorated) return no("not painted alone");
        // Only slid or faded: where the page has just these ops, and these places (the one
        // place: what it's painted with is its own, the elements and their text).
        if (slid) {
            // (Its own decoration, not another's just like it; and as much of it: a first
            // shadow went in for the border of a button beside it.)
            const auto own = [&](const std::vector<PaintOp>& ops) { return std::count_if(ops.begin(), ops.end(), [&](const PaintOp& o) { return o.decoration_of == b; }); };
            if (own(fresh.ops) != own(page.ops)) return no("its decoration is otherwise");
            const auto sameOps = [&](size_t at) {
                for (size_t i = 0; i < fresh.ops.size(); ++i) {
                    const PaintOp &a = fresh.ops[i], &was = page.ops[at + i];
                    if (a.kind != was.kind || a.node != was.node || a.transform_of != was.transform_of || a.decoration_of != was.decoration_of || a.text != was.text) return false;
                }
                return true;
            };
            const auto sameBoxes = [&](size_t at) {
                for (size_t i = 0; i < fresh.boxes.size(); ++i)
                    if (fresh.boxes[i].node != page.boxes[at + i].node) return false;
                return true;
            };
            const auto onePlace = [](size_t count, size_t total, const auto& same) -> std::optional<size_t> {
                std::optional<size_t> found;
                if (count == 0 || count > total) return found;
                for (size_t at = 0; at + count <= total; ++at)
                    if (same(at)) {
                        if (found) return std::nullopt;
                        found = at;
                    }
                return found;
            };
            // (Nothing drawn, before or now: only where it is has changed. 11st.co.kr's hidden
            // countdowns had all the page painted again for each frame of their rolling digits.)
            if (!r.nothing) {
                const std::optional<size_t> ops_at = onePlace(fresh.ops.size(), page.ops.size(), sameOps);
                if (!ops_at) return no("its ops not found once");
                r.from = *ops_at;
                r.to = *ops_at + fresh.ops.size() - 1;
            }
            if (!fresh.pins.empty()) return no("something in it moves as it's scrolled");
            if (!fresh.boxes.empty()) {
                const std::optional<size_t> boxes_at = onePlace(fresh.boxes.size(), page.boxes.size(), sameBoxes);
                if (!boxes_at) return no("its places not found once");
                r.places_at = *boxes_at;
            }
        }
        // What's in it, painted again with it (daum.net's rolling trend list slides and fades
        // each line in, text and all: the whole page was painted again for each of its
        // frames): only if that's the same ops as before, where and how faint aside. Anything
        // else (a positioned box in it painted elsewhere, a picture come) paints the page.
        const bool holds = !r.nothing && (slid || !b->kids.empty() || !b->fragments.empty());
        if (!holds && !r.nothing && fresh.boxes.size() > 1) return no("more than it painted");
        if (holds && fresh.ops.size() != r.to - r.from + 1) return no("what it paints now is otherwise");
        for (size_t i = 0; holds && i < fresh.ops.size(); ++i) {
            const PaintOp &a = fresh.ops[i], &was = page.ops[r.from + i];
            if (a.kind != was.kind || a.text != was.text || a.node != was.node || a.transform_of != was.transform_of) return no("what it paints now is otherwise");
        }
        r.places = std::move(fresh.boxes);
        r.ops = std::move(fresh.ops);
        runs.push_back(std::move(r));
    }
    // (Those with no ops last, out of the way.)
    std::sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) { return a.nothing != b.nothing ? b.nothing : a.from > b.from; });
    for (size_t i = 1; i < runs.size() && !runs[i].nothing; ++i)
        if (runs[i].to >= runs[i - 1].from) return no("one inside another");   // (one inside another: can't be)
    // Their places: each the one recorded for that box, as it was laid out.
    std::vector<std::pair<size_t, ElementBox>> places;
    for (const Run& r : runs) {
        if (r.slid) {
            for (size_t i = 0; i < r.places.size(); ++i) places.emplace_back(r.places_at + i, r.places[i]);
            continue;
        }
        for (const ElementBox& place : r.places) {
            size_t at = page.boxes.size(), n = 0;
            for (size_t i = 0; i < page.boxes.size(); ++i) {
                const ElementBox& e = page.boxes[i];
                if (e.node == place.node && e.lw >= 0 && e.lx == place.lx && e.ly == place.ly && e.lw == place.lw && e.lh == place.lh) {
                    at = i;
                    ++n;
                }
            }
            if (n != 1) return no("its place not found once");
            places.emplace_back(at, place);
        }
    }
    bool any_slid = false;
    for (Run& r : runs) {
        if (r.nothing) continue;
        any_slid = any_slid || r.slid;
        if (r.ops.size() == r.to - r.from + 1) {
            std::move(r.ops.begin(), r.ops.end(), page.ops.begin() + static_cast<ptrdiff_t>(r.from));
            page.patched_ops.emplace_back(r.from, r.ops.size());
            continue;
        }
        page.patched = false;   // (the rest have moved along)
        page.ops.erase(page.ops.begin() + static_cast<ptrdiff_t>(r.from), page.ops.begin() + static_cast<ptrdiff_t>(r.to + 1));
        page.ops.insert(page.ops.begin() + static_cast<ptrdiff_t>(r.from), std::make_move_iterator(r.ops.begin()), std::make_move_iterator(r.ops.end()));
    }
    if (any_slid) roundClippedCorners(page.ops);   // (as each painting does; again on the rest changes nothing)
    for (auto& [at, place] : places) page.boxes[at] = place;
    return true;
}

// What repaint does, for just the boxes of `changed` (all else as it was): each must be
// one patchMoved paints again alone. False, and nothing changed, if one isn't (or a box
// isn't found): the whole page is looked at then.
bool Layouter::repaintChanged(PageLayout& page, const std::vector<StyleChange>& changed) {
    static const bool off = std::getenv("XWEB_NO_CHANGED_ONLY") != nullptr;
    if (off || changed.empty() || changed.size() > 64) return false;
    LayoutState::Impl& st = *state_->impl;
    if (st.unknown_styles) return false;
    struct Was {
        Box* box;
        const ComputedStyle *style, *now;
    };
    std::vector<Was> moved;
    for (const StyleChange& c : changed) {
        if (!c.node || c.pseudo < 0 || c.pseudo > 2) return false;
        const auto it = st.boxes.find(c.node);
        if (it == st.boxes.end()) {
            // (No box: nothing of it painted, unless it's display: contents or the like.)
            const ComputedStyle* s = styles_.styleOf(c.node);
            if (!s || s->display == Display::None) continue;
            return false;
        }
        Box* own = it->second->get();
        if (!own || own->style_of != c.node) return false;
        // Its box, or its ::before's or ::after's (inside its own, near the top).
        const int kind = c.pseudo + 1;
        Box* b = nullptr;
        std::vector<std::pair<Box*, int>> todo{{own, 0}};
        while (!todo.empty() && !b) {
            auto [x, depth] = todo.back();
            todo.pop_back();
            if (x->style_of == c.node && x->style_kind == kind) b = x;
            else if (depth < 3)
                for (const auto& k : x->kids) todo.push_back({k.get(), depth + 1});
        }
        if (!b) {
            if (c.pseudo == 0) return false;
            const ComputedStyle* s = c.pseudo == 1 ? styles_.beforeOf(c.node) : styles_.afterOf(c.node);
            if (!s || s->display == Display::None) continue;   // (not made: none still)
            return false;
        }
        const ComputedStyle* s = kind == 1 ? styles_.styleOf(c.node) : kind == 2 ? styles_.beforeOf(c.node) : styles_.afterOf(c.node);
        if (!s) return false;
        if (s == b->style) continue;
        if (!(laysOutAs(*b->style, *s) && movesAlone(*b, *s))) return false;
        if (std::any_of(moved.begin(), moved.end(), [&](const Was& w) { return w.box == b; })) continue;
        moved.push_back({b, b->style, s});
    }
    if (moved.empty()) {
        page.state_painted = ++st.painted;
        return true;
    }
    std::vector<const Box*> boxes;
    for (const Was& w : moved) {
        w.box->style = w.now;
        boxes.push_back(w.box);
    }
    if (!patchMoved(page, boxes)) {
        for (const Was& w : moved) w.box->style = w.style;
        return false;
    }
    // (As repaint does: what they're in made afresh when the page is next laid out.)
    constexpr uint64_t kStalePrint = 2;
    for (const Was& w : moved)
        for (Box* b = w.box; b; b = b->up) {
            b->painted.reset();
            if (b->print) b->print = kStalePrint;
        }
    st.alive = styles_.keepAlive();
    page.state_painted = ++st.painted;
    if (!page.patched) page.log = 0;
    return true;
}

void Layouter::startLog() {
    // XWEB_NO_KEPT_PAINT=1: every box painted, every time.
    static const bool off = std::getenv("XWEB_NO_KEPT_PAINT") != nullptr;
    if (!state_ || off) return;
    LayoutState::Impl& st = *state_->impl;
    if (previous_ && previous_->log && previous_->log == st.last_gen && !previous_->places_only) {
        st.last_page = std::move(*previous_);
        previous_->log = 0;
    }
    previous_ = nullptr;
    taking_ = st.last_gen && st.last_page.log == st.last_gen;
    if (places_only_) return;
    log_ = std::make_unique<PaintLog>();
    log_->gen = ++st.last_gen;
}

void Layouter::notePut() {
    const auto put = [&](PaintLog::Put& to, auto at, auto n) {
        for (const BelowContent& b : below_content_) to.emplace_back(static_cast<uint32_t>(at(b)), static_cast<uint32_t>(n(b)));
        std::sort(to.begin(), to.end());
        for (size_t i = 1; i < to.size(); ++i) to[i].second += to[i - 1].second;
    };
    put(log_->ops_put, [](const BelowContent& b) { return b.at_ops; }, [](const BelowContent& b) { return b.ops.size(); });
    put(log_->boxes_put, [](const BelowContent& b) { return b.at_boxes; }, [](const BelowContent& b) { return b.boxes.size(); });
}

void Layouter::endLog(PageLayout& page) {
    taking_ = false;
    if (!log_) return;
    LayoutState::Impl& st = *state_->impl;
    std::stable_sort(log_->pops.begin(), log_->pops.end(), [](const PaintLog::Pop& a, const PaintLog::Pop& b) { return std::tie(a.list, a.z, a.tree) < std::tie(b.list, b.z, b.tree); });
    for (auto* t : {&log_->ops, &log_->boxes, &log_->links})
        std::sort(t->begin(), t->end(), [](const PaintLog::Taken& a, const PaintLog::Taken& b) { return a.from < b.from; });
    page.log = log_->gen;
    st.last_page = {};
    st.logs.push_back(std::move(*log_));
    log_.reset();
    // (What was painted longer ago than these is painted afresh once.)
    constexpr size_t kLogs = 24;
    if (st.logs.size() > kLogs) st.logs.pop_front();
}

// Where a run of the page painted `gen`th is in the last one, if all of it has been taken
// over from each to the next since.
bool Layouter::findRun(uint32_t gen, PaintedRun& run) const {
    const std::deque<PaintLog>& logs = state_->impl->logs;
    if (logs.empty() || gen < logs.front().gen || gen > logs.back().gen) return false;
    const size_t at = gen - logs.front().gen;
    const auto follow = [&](uint32_t& from, uint32_t n, auto taken, auto put, bool ops) {
        if (!n) return true;
        // (As painted, to as it was in the page when done.)
        const auto placed = [&](const PaintLog& log, uint32_t p) {
            uint32_t by = ops ? log.ops_before : 0;
            if (const PaintLog::Put* in = put(log)) {
                const auto it = std::upper_bound(in->begin(), in->end(), p, [](uint32_t v, const auto& e) { return v < e.first; });
                if (it != in->begin()) by += std::prev(it)->second;
            }
            return p + by;
        };
        uint32_t p = placed(logs[at], from);
        for (size_t i = at + 1; i < logs.size(); ++i) {
            const std::vector<PaintLog::Taken>& in = taken(logs[i]);
            const auto it = std::upper_bound(in.begin(), in.end(), p, [](uint32_t v, const PaintLog::Taken& t) { return v < t.from; });
            if (it == in.begin()) return false;
            const PaintLog::Taken& t = *std::prev(it);
            if (p + n > t.from + t.n) return false;
            p = placed(logs[i], t.to + (p - t.from));
        }
        from = p;
        return true;
    };
    const PageLayout& last = state_->impl->last_page;
    return follow(run.ops, run.ops_n, [](const PaintLog& l) -> auto& { return l.ops; }, [](const PaintLog& l) { return &l.ops_put; }, true) &&
           follow(run.boxes, run.boxes_n, [](const PaintLog& l) -> auto& { return l.boxes; }, [](const PaintLog& l) { return &l.boxes_put; }, false) &&
           follow(run.links, run.links_n, [](const PaintLog& l) -> auto& { return l.links; }, [](const PaintLog&) -> const PaintLog::Put* { return nullptr; }, false) &&
           run.ops + run.ops_n <= last.ops.size() && run.boxes + run.boxes_n <= last.boxes.size() && run.links + run.links_n <= last.links.size();
}

void Layouter::notePainted(const Box& b, float x, float y, const Rect& cb, float opacity, const std::vector<Rect>& clips, size_t cb_depth, bool popped) {
    if (!b.painted) b.painted = std::make_unique<PaintedBox>();
    PaintedBox& p = *b.painted;
    p.gen = log_->gen;
    p.list = list_;
    p.tree = b.tree_index;
    p.count = b.boxes_in;
    p.popped = popped;
    p.at = {};
    p.x = x;
    p.y = y;
    p.opacity = opacity;
    p.cb = cb;
    sizesOf(b, p.size);
    p.clips = printClips(clips);
    p.cb_depth = cb_depth;
    p.pin = currentPin();
}

void Layouter::endPop(const Box& k, const PopBegun& begun, const ClipsOpened& opened, float x, float y, const Rect& cb, float opacity, const std::vector<Rect>& clips) {
    const PaintedRun run = endRun(begun.run);
    if (!log_) return;
    PaintLog::Pop pop;
    pop.list = list_;
    pop.z = k.style->z_index;
    pop.tree = k.tree_index;
    pop.own = painting_below_ || !begun.plain || begun.run.settled != unsettled_;
    if (painting_below_) {   // (goes in elsewhere: what it's in can't be taken without it)
        k.painted.reset();
        log_->pops.push_back(pop);
        return;
    }
    pop.at = run;
    pop.at.ops = static_cast<uint32_t>(opened.ops - opened.kept);
    pop.at.ops_n = static_cast<uint32_t>(out_->ops.size()) - pop.at.ops;
    pop.joined = static_cast<uint32_t>(clips.size() - std::min(opened.outside, clips.size()) - opened.kept);
    pop.clips = static_cast<uint32_t>(log_->rects.size());
    pop.clips_n = static_cast<uint32_t>(clips.size());
    log_->rects.insert(log_->rects.end(), clips.begin(), clips.end());
    pop.closed = static_cast<uint32_t>(log_->rects.size());
    pop.closed_n = static_cast<uint32_t>(closed_.size());
    log_->rects.insert(log_->rects.end(), closed_.begin(), closed_.end());
    last_pop_ = log_->pops.size();
    log_->pops.push_back(pop);
    if (!muchIn(k)) return;
    if (pop.own) k.painted.reset();
    else notePainted(k, x, y, cb, opacity, clips, clips.size(), true);
}

// Whether a box would be painted just as it was, and all that is still in the last page:
// then that's put in this one, and what's positioned in it (or beside it, if it's one of
// them itself) given its turn. `outer`: the list it's of, swapped out for its own.
bool Layouter::paintedAsWas(const Box& b, float x, float y, const Rect& cb, float opacity, const std::vector<Rect>& clips, size_t cb_depth, bool popped,
                            std::vector<Positioned>* outer, uint32_t list, const std::function<bool(const Positioned&, const Positioned&)>& later) {
    if (!taking_ || !b.painted || !b.laid.valid || !plainly()) return false;
    if (popped && std::ranges::any_of(clips, [](const Rect& c) { return c.scrolls >= 0; })) return false;
    const PaintedBox& p = *b.painted;
    if (p.popped != popped || p.x != x || p.y != y || p.opacity != opacity || p.count != b.boxes_in || p.cb_depth != cb_depth || p.pin != currentPin() || !(p.cb == cb)) return false;
    float size[6];
    sizesOf(b, size);
    if (!std::equal(size, size + 6, p.size) || p.clips != printClips(clips)) return false;
    const std::deque<PaintLog>& logs = state_->impl->logs;
    if (logs.empty() || p.gen < logs.front().gen || p.gen > logs.back().gen) return false;
    const PaintLog& log = logs[p.gen - logs.front().gen];
    PaintedRun here = p.at;
    if (!popped && !findRun(p.gen, here)) return false;
    // Those painted in their turn, by z-index.
    const size_t made = again_.size();
    const auto no = [&] {
        again_.resize(made);
        return false;
    };
    const auto& pops = log.pops;
    const auto before = [](const PaintLog::Pop& a, const std::tuple<uint32_t, int, uint32_t>& k) { return std::tie(a.list, a.z, a.tree) < k; };
    auto it = std::lower_bound(pops.begin(), pops.end(), std::tuple{p.list, std::numeric_limits<int>::min(), 0u}, before);
    while (it != pops.end() && it->list == p.list) {
        const int z = it->z;
        const auto first = std::lower_bound(it, pops.end(), std::tuple{p.list, z, p.tree}, before);
        const auto end = std::lower_bound(first, pops.end(), std::tuple{p.list, z, p.tree + p.count}, before);
        if (first != end) {
            Again a{&b, z, first->at, &log, static_cast<size_t>(first - pops.begin()), static_cast<size_t>(end - pops.begin()) - 1};
            for (auto e = first; e != end; ++e) {
                if (e->own) return no();
                a.at.bottom = std::max(a.at.bottom, e->at.bottom);
            }
            const PaintLog::Pop& last = *std::prev(end);
            a.at.ops_n = last.at.ops + last.at.ops_n - last.trimmed - first->at.ops;
            a.at.boxes_n = last.at.boxes + last.at.boxes_n - first->at.boxes;
            a.at.links_n = last.at.links + last.at.links_n - first->at.links;
            if (!findRun(p.gen, a.at)) return no();
            again_.push_back(a);
        }
        if (z == std::numeric_limits<int>::max()) break;
        it = std::lower_bound(end, pops.end(), std::tuple{p.list, z + 1, 0u}, before);
    }
    if (popped && (again_.size() == made || log.pops[again_[made].first].tree != p.tree || again_[made].z != b.style->z_index)) return no();
    if (outer) positioned_.swap(*outer);
    list_ = list;
    size_t next = made;
    if (popped) putAgain(again_[next++]);
    else putRun(here);
    for (; next < again_.size(); ++next) {
        Positioned later_on{&b, 0, 0, Rect{}, 1, order_++, {}};
        later_on.z = again_[next].z;
        later_on.again = static_cast<int>(next);
        positioned_.push_back(std::move(later_on));
        if (popped) std::push_heap(positioned_.begin(), positioned_.end(), later);
    }
    return true;
}

// A run of the last page, at the end of this one so far.
void Layouter::putRun(const PaintedRun& from) {
    PageLayout& last = state_->impl->last_page;
    const auto at = [](size_t n) { return static_cast<std::ptrdiff_t>(n); };
    const auto taken = [&](std::vector<PaintLog::Taken>& in, uint32_t f, size_t to, uint32_t n) {
        if (n) in.push_back({f, static_cast<uint32_t>(to), n});
    };
    if (log_) {
        taken(log_->ops, from.ops, out_->ops.size(), from.ops_n);
        taken(log_->boxes, from.boxes, out_->boxes.size(), from.boxes_n);
        taken(log_->links, from.links, out_->links.size(), from.links_n);
        // (Each is put once: they needn't be copied.)
        out_->ops.insert(out_->ops.end(), std::make_move_iterator(last.ops.begin() + at(from.ops)), std::make_move_iterator(last.ops.begin() + at(from.ops + from.ops_n)));
        out_->links.insert(out_->links.end(), std::make_move_iterator(last.links.begin() + at(from.links)), std::make_move_iterator(last.links.begin() + at(from.links + from.links_n)));
    } else {
        out_->links.insert(out_->links.end(), last.links.begin() + at(from.links), last.links.begin() + at(from.links + from.links_n));
    }
    out_->boxes.insert(out_->boxes.end(), last.boxes.begin() + at(from.boxes), last.boxes.begin() + at(from.boxes + from.boxes_n));
    max_bottom_ = std::max(max_bottom_, from.bottom);
    closed_at_ = ~size_t{0};
}

// What was painted in its turn last time, in its turn: joined to the clips just closed as
// openClips would, and leaving its own closed for the next as closeClips does.
void Layouter::putAgain(const Again& a) {
    if (!log_) return putRun(a.at);
    const PaintLog::Pop first = a.log->pops[a.first], last = a.log->pops[a.last];
    const auto rects = [&](uint32_t at, uint32_t n) { return std::span(a.log->rects).subspan(at, n); };
    const std::span<const Rect> clips = rects(first.clips, first.clips_n), closed = rects(last.closed, last.closed_n);
    const size_t waiting = closed_at_ == out_->ops.size() ? closed_.size() : 0;
    uint32_t same = 0;
    while (same < first.joined && same < waiting && clips[same] == closed_[same]) ++same;
    // (Those it had begun itself, if they're the ones closed now, left open as well.)
    PaintedRun run = a.at;
    const std::vector<PaintOp>& from = state_->impl->last_page.ops;
    while (same >= first.joined && same < clips.size() && same < waiting && clips[same] == closed_[same] && run.ops_n > 1 &&
           from[run.ops].kind == PaintKind::ClipBegin) {
        ++same, ++run.ops, --run.ops_n;
    }
    leaveOpen(same);
    PaintLog::Pop pop;
    pop.list = list_;
    pop.z = a.z;
    pop.tree = a.box->tree_index;
    pop.joined = same;
    pop.at.ops = static_cast<uint32_t>(out_->ops.size());
    pop.at.boxes = static_cast<uint32_t>(out_->boxes.size());
    pop.at.boxes_n = a.at.boxes_n;
    pop.at.links = static_cast<uint32_t>(out_->links.size());
    pop.at.links_n = a.at.links_n;
    pop.at.bottom = a.at.bottom;
    for (uint32_t i = same; i < first.joined; ++i) {
        PaintOp& op = out_->ops.emplace_back();
        op.kind = PaintKind::ClipBegin;
        op.x = clips[i].x;
        op.y = clips[i].y;
        op.w = clips[i].w;
        op.h = clips[i].h;
        op.radius = clips[i].rx;
        op.radius_y = clips[i].ry;
    }
    putRun(run);
    for (uint32_t i = 0; i < last.trimmed; ++i) out_->ops.emplace_back().kind = PaintKind::ClipEnd;
    pop.at.ops_n = static_cast<uint32_t>(out_->ops.size()) - pop.at.ops;
    closed_.assign(closed.begin(), closed.end());
    closed_at_ = out_->ops.size();
    pop.clips = static_cast<uint32_t>(log_->rects.size());
    pop.clips_n = first.clips_n;
    log_->rects.insert(log_->rects.end(), clips.begin(), clips.end());
    pop.closed = static_cast<uint32_t>(log_->rects.size());
    pop.closed_n = last.closed_n;
    log_->rects.insert(log_->rects.end(), closed.begin(), closed.end());
    last_pop_ = log_->pops.size();
    log_->pops.push_back(pop);
}

void Layouter::startKeeping(const Node* root_el) {
    if (!state_) return;
    LayoutState::Impl& st = *state_->impl;
    state_->made = state_->kept = state_->laid = state_->skipped = 0;
    // Another page or viewport; or too much made for boxes since gone: all afresh.
    if (st.vw != vw_ || st.vh != vh_ || st.quirks != quirks_ || st.line_quirk != line_quirk_ || st.anon_styles.size() > 20'000 + 4 * st.boxes.size() || st.synthetic_nodes.size() > 5'000)
        state_->reset();
    state_->impl->vw = vw_;
    state_->impl->vh = vh_;
    state_->impl->quirks = quirks_;
    state_->impl->line_quirk = line_quirk_;
    // (XWEB_NO_KEPT_PRINTS=1: every element looked at, each time.)
    static const bool off = std::getenv("XWEB_NO_KEPT_PRINTS") != nullptr;
    static const bool check = std::getenv("XWEB_CHECK_LAYOUT") != nullptr;
    NodeMap<uint64_t>& prints = state_->impl->prints;
    prints_of_ = &prints;
    const LayoutChanges changes = std::exchange(state_->changes, {});
    // (Slots show what's elsewhere in the tree.)
    if (off || changes.all || prints.empty() || styles_.hasShadowTrees()) {
        const size_t had = prints.size();
        prints.clear();
        prints.reserve(std::max(had, state_->impl->boxes.size() + 1024));
        (void)printOf(root_el, prints);
        return;
    }
    (void)printOf(root_el, prints, &changes);
    if (check) checkPrints(root_el, prints);
}

// XWEB_CHECK_LAYOUT=1: the prints made of what changed, compared with all made afresh.
void Layouter::checkPrints(const Node* root_el, NodeMap<uint64_t>& prints) {
    static size_t checks = 0, wrong = 0;
    NodeMap<uint64_t> all;
    (void)printOf(root_el, all);
    size_t differ = 0;
    for (const auto& [n, print] : all) {
        const auto it = prints.find(n);
        if (it != prints.end() && it->second == print) continue;
        const std::string* cls = n->attr("class");
        if (differ++ < 5)
            std::fprintf(stderr, "[keep] print of <%s class=%.60s> %s\n", n->name.c_str(), cls ? cls->c_str() : "", it == prints.end() ? "missing" : "differs");
    }
    wrong += differ != 0;
    if (++checks % 20 == 0 || differ) std::fprintf(stderr, "[keep] prints checked %zu times, wrong %zu times (now %zu of %zu)\n", checks, wrong, differ, all.size());
    if (differ) prints = std::move(all);
}

std::unique_ptr<Box> Layouter::kept(const Node* el, const ComputedStyle& parent) {
    // (Counters are counted as the boxes are made: a box kept would skip its own.)
    if (!state_ || styles_.usesCounters()) return nullptr;
    LayoutState::Impl& st = *state_->impl;
    const auto it = st.boxes.find(el);
    if (it != st.boxes.end() && *it->second && (*it->second)->print == printFor(el, parent)) {
        std::unique_ptr<Box> b = std::move(*it->second);
        st.boxes.erase(el);   // (held elsewhere now: said again by keepFor)
        b->kept_whole = true;
        // What its parent makes of it, it makes again.
        b->quirky_no_top_margin = b->quirky_no_bottom_margin = false;
        b->laid_width = b->measured_width = -1;
        // (Where it is, its parent says: not all of them all of it.)
        b->x = b->y = b->static_x = b->static_y = 0;
        ++state_->kept;
        return b;
    }
    ++state_->made;
    return nullptr;
}

void Layouter::keepFor(std::unique_ptr<Box> root) {
    if (!state_) return;
    LayoutState::Impl& st = *state_->impl;
    // Painted again: the same boxes, each with its element's style of the same kind (repaint
    // checked), so what's kept of them stands; only the styles they now have to keep alive.
    if (repainting_) {
        st.root = std::move(root);
        st.alive = styles_.keepAlive();
        return;
    }
    // What's kept whole is as it was in here too, but for where its own box is held: only
    // the rest is gone through, and those of the last layout's not kept are taken out. (A
    // page laid out again for one line of text did all of its ten thousand boxes.)
    bool all = st.unknown_styles || !st.root;
    if (!all) {
        std::vector<std::unique_ptr<Box>*> gone{&st.root};
        while (!gone.empty()) {
            std::unique_ptr<Box>* const b = gone.back();
            gone.pop_back();
            if (!*b) continue;   // (kept)
            if ((*b)->print && (*b)->node)
                if (const auto it = st.boxes.find((*b)->node); it != st.boxes.end() && it->second == b) st.boxes.erase((*b)->node);
            for (auto& k : (*b)->kids) gone.push_back(&k);
        }
    }
    st.unknown_styles = false;
    st.root = std::move(root);   // (the last one's go, those not kept)
    st.root->up = nullptr;
    if (!all && noteBoxes(&st.root, nullptr, false) == st.boxes.size()) {
        st.alive = styles_.keepAlive();
        return;
    }
    // (Or all afresh: the first time, or if they don't add up.)
    st.boxes.clear();
    noteBoxes(&st.root, nullptr, true);
    st.alive = styles_.keepAlive();
}

// What's kept of a box just laid out and those in it, for the next layout: where each
// element's own is held, the box it's in, and whose style each has. How many elements' own
// there are. Those kept whole have all that already, unless `all` are to be gone through.
// `in`: the element it's in.
uint32_t Layouter::noteBoxes(std::unique_ptr<Box>* b, const Node* in, bool all) {
    LayoutState::Impl& st = *state_->impl;
    Box& k = **b;
    const bool whole = k.kept_whole;
    k.kept_whole = false;
    // (An element's own box is the outermost of those that are its.)
    const bool own = k.print && k.node;
    if (own) st.boxes.emplace(k.node, b);
    if (whole && !all && k.prints_in) return k.prints_in;
    // (A pseudo-element's box, and text's, have no element of their own.)
    if (k.node && k.node->isElement() && !k.synthetic) in = k.node;
    k.style_kind = 0;
    k.style_of = nullptr;
    if (in && k.style && !k.synthetic && !k.style->anonymous) {
        if (k.style == styles_.styleOf(in)) k.style_kind = 1;
        else if (k.style == styles_.beforeOf(in)) k.style_kind = 2;
        else if (k.style == styles_.afterOf(in)) k.style_kind = 3;
        if (k.style_kind) k.style_of = in;
    }
    // A document's style that isn't that element's: whose it is, further out (text in a
    // display: contents element, whose box is its parent's); none found, it can't be painted
    // again (its style would be the last document's, gone with it).
    if (!k.style_kind && k.style && !k.style->anonymous && !k.synthetic) {
        int up = 0;
        for (const Node* p = k.node ? k.node : in; p && up < 8 && !k.style_kind; p = p->parent, ++up) {
            if (!p->isElement()) continue;
            if (k.style == styles_.styleOf(p)) k.style_kind = 1;
            else if (k.style == styles_.beforeOf(p)) k.style_kind = 2;
            else if (k.style == styles_.afterOf(p)) k.style_kind = 3;
            if (k.style_kind) k.style_of = p;
        }
        if (!k.style_kind) k.style_kind = 4;
    }
    if (k.style_kind == 4) st.unknown_styles = true;
    uint32_t n = own;
    for (auto& kid : k.kids) {
        kid->up = &k;
        n += noteBoxes(&kid, in, all);
    }
    return k.prints_in = n;
}

// What a page draws, less the clips that come to nothing: with nothing in them, or closed
// and the same opened again (one taken from the last page may have others than a fresh one).
std::vector<const PaintOp*> drawnOps(const PageLayout& page) {
    std::vector<const PaintOp*> out, closed;
    std::vector<std::pair<const PaintOp*, std::vector<const PaintOp*>>> open;   // and `closed` then
    if (page.places_only) return out;
    for (const PaintOp& op : page.ops) {
        if (op.kind == PaintKind::ClipBegin) {
            const PaintOp* c = closed.empty() ? nullptr : closed.back();
            if (c && c->x == op.x && c->y == op.y && c->w == op.w && c->h == op.h && c->radius == op.radius && c->radius_y == op.radius_y) {
                closed.pop_back();
                out.pop_back();
                open.push_back({&op, {}});
            } else {
                open.push_back({&op, std::exchange(closed, {})});
                out.push_back(&op);
            }
        } else if (op.kind == PaintKind::ClipEnd && !open.empty()) {
            if (!out.empty() && out.back()->kind == PaintKind::ClipBegin) {
                out.pop_back();
                closed = std::move(open.back().second);
            } else {
                out.push_back(&op);
                closed.push_back(open.back().first);
            }
            open.pop_back();
        } else {
            closed.clear();
            out.push_back(&op);
        }
    }
    return out;
}

// XWEB_CHECK_LAYOUT=1: each layout that kept anything compared with one that didn't.
void checkLayout(const PageLayout& a, const PageLayout& b, const char* how) {
    const std::vector<const PaintOp*> ours = drawnOps(a), theirs = drawnOps(b);
    static size_t checks = 0, told = 0;
    size_t differ = 0;
    const auto off = [](float p, float q) { return std::fabs(p - q) > 0.02f; };
    if (a.boxes.size() != b.boxes.size() || ours.size() != theirs.size()) {
        ++differ;
        if (told++ < 30) std::fprintf(stderr, "[keep] %zu boxes and %zu ops, afresh %zu and %zu\n", a.boxes.size(), ours.size(), b.boxes.size(), theirs.size());
    }
    for (size_t i = 0; i < std::min(a.boxes.size(), b.boxes.size()); ++i) {
        const ElementBox &p = a.boxes[i], &q = b.boxes[i];
        if (p.node == q.node && !off(p.x, q.x) && !off(p.y, q.y) && !off(p.w, q.w) && !off(p.h, q.h)) continue;
        ++differ;
        if (told++ < 30)
            std::fprintf(stderr, "[keep] <%s class=\"%s\"> %.1f,%.1f %.1fx%.1f, afresh <%s> %.1f,%.1f %.1fx%.1f\n", p.node ? p.node->name.c_str() : "?",
                         p.node && p.node->attr("class") ? p.node->attr("class")->substr(0, 50).c_str() : "", p.x, p.y, p.w, p.h, q.node ? q.node->name.c_str() : "?", q.x, q.y, q.w, q.h);
    }
    for (size_t i = 0; i < std::min(ours.size(), theirs.size()); ++i) {
        const PaintOp &p = *ours[i], &q = *theirs[i];
        if (p.kind == q.kind && !off(p.x, q.x) && !off(p.y, q.y) && !off(p.w, q.w) && !off(p.h, q.h) && p.text == q.text && p.color == q.color) continue;
        ++differ;
        if (told++ < 30)
            std::fprintf(stderr, "[keep] op %zu kind %d %.1f,%.1f %.1fx%.1f '%s', afresh kind %d %.1f,%.1f %.1fx%.1f '%s'\n", i, static_cast<int>(p.kind), p.x, p.y, p.w, p.h,
                         p.text.substr(0, 30).c_str(), static_cast<int>(q.kind), q.x, q.y, q.w, q.h, q.text.substr(0, 30).c_str());
    }
    if (++checks % 20 == 0 || differ) std::fprintf(stderr, "[keep] check %zu: %zu of %zu differ (%s)\n", checks, differ, b.boxes.size() + theirs.size(), how);
}

}  // namespace

PageLayout layoutPage(const Document& doc, const StyledDocument& styles, TextMeasurer& text, ImageSizes* images,
                      float viewport_width, float viewport_height, const FormState* forms, LayoutState* state, bool places_only, PageLayout* previous) {
    // XWEB_NO_LAYOUT_STATE=1: each layout afresh.
    static const bool off = std::getenv("XWEB_NO_LAYOUT_STATE") != nullptr;
    static const bool check = std::getenv("XWEB_CHECK_LAYOUT") != nullptr;
    if (off) state = nullptr;
    PageLayout page = Layouter(styles, text, images, viewport_width, viewport_height, forms, state).placesOnly(places_only && state).run(doc, previous);
    if (check && state) checkLayout(page, Layouter(styles, text, images, viewport_width, viewport_height, forms).placesOnly(places_only).run(doc), "laid out");
    return page;
}

std::optional<PageLayout> repaintPage(const Document& doc, const StyledDocument& styles, TextMeasurer& text, ImageSizes* images,
                                      float viewport_width, float viewport_height, const FormState* forms, LayoutState& state,
                                      PageLayout* previous, bool places_only, const std::vector<StyleChange>* changed) {
    // XWEB_NO_REPAINT=1: laid out again for every change. XWEB_NO_PATCH=1: all painted again.
    static const bool no_patch = std::getenv("XWEB_NO_PATCH") != nullptr;
    if (no_patch) previous = nullptr;
    static const bool off = std::getenv("XWEB_NO_REPAINT") != nullptr || std::getenv("XWEB_NO_LAYOUT_STATE") != nullptr;
    static const bool check = std::getenv("XWEB_CHECK_LAYOUT") != nullptr;
    if (off) return std::nullopt;
    auto page = Layouter(styles, text, images, viewport_width, viewport_height, forms, &state).placesOnly(places_only).repaint(doc, previous, changed);
    if (check && page) checkLayout(*page, Layouter(styles, text, images, viewport_width, viewport_height, forms).placesOnly(page->places_only).run(doc), page->patched ? "painted in place" : "painted again");
    return page;
}

float reachAcross(const PageLayout& page, const Document& doc, const StyledDocument& styles) {
    float to = page.width;
    // (A sticky box is on the page as anything is.)
    const auto apart = [&](int pin) {
        for (int hops = 0; pin >= 0 && static_cast<size_t>(pin) < page.pins.size() && hops < 1000; pin = page.pins[static_cast<size_t>(pin)].parent, ++hops)
            if (page.pins[static_cast<size_t>(pin)].scroller || page.pins[static_cast<size_t>(pin)].fixed) return true;
        return false;
    };
    // The boxes that go past it, but for those in one that cuts them (the root's own cutting, or
    // the body's in its place, is the window's).
    const Node* const root = doc.documentElement();
    const ComputedStyle* const rs = root ? styles.styleOf(root) : nullptr;
    const auto cut = [&](const Node* n) {
        for (n = n->parent ? n->parent : n->shadow_host; n; n = n->parent ? n->parent : n->shadow_host) {
            if (!n->isElement() || n == root) continue;
            if (n->isHtml("body") && n->parent == root && rs && !rs->overflow_clip) continue;
            if (const ComputedStyle* s = styles.styleOf(n); s && s->overflow_clip) return true;
        }
        return false;
    };
    for (const ElementBox& b : page.boxes)
        if (b.x + b.w > to && b.w > 0 && b.h > 0 && !apart(b.pin) && !cut(b.node)) to = b.x + b.w;
    // Lines longer than the box they're in.
    int cuts = 0, aside = 0, turned = 0;
    std::vector<char> pins;
    for (const PaintOp& op : page.ops) {
        switch (op.kind) {
            case PaintKind::PinBegin: pins.push_back(apart(op.pin)), aside += pins.back(); break;
            case PaintKind::PinEnd: if (!pins.empty()) aside -= pins.back(), pins.pop_back(); break;
            case PaintKind::ClipBegin: ++cuts; break;
            case PaintKind::ClipEnd: --cuts; break;
            case PaintKind::TransformBegin: ++turned; break;
            case PaintKind::TransformEnd: --turned; break;
            case PaintKind::Text: if (cuts <= 0 && aside <= 0 && turned <= 0) to = std::max(to, op.x + op.w); break;
            default: break;
        }
    }
    return to;
}

}  // namespace fbx::xweb
