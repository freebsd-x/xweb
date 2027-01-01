#pragma once

// Selector matching, the cascade and computed values.

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "xrender/raster.h"
#include "xweb/animation.h"
#include "xweb/css.h"
#include "xweb/dom.h"
#include "xweb/node_map.h"

namespace fbx::xweb {

using raster::Color;   // (straight RGBA bytes: the rasterizer's)

// A length as computed: pixels plus a share of what percentages resolve against
// (so calc(100% - 20px) needs nothing more), or auto.
// min(), max() or clamp() of lengths some of which are percentages: kept whole until the
// base is known (lengthExpr), the first ("preferred") argument standing in elsewhere.
struct Length;
[[nodiscard]] float resolveLengthExpr(uint16_t expr, float base) noexcept;

struct Length {

    bool operator==(const Length&) const = default;
    bool is_auto = false;
    uint16_t expr = 0;   // a min()/max()/clamp() over the base (0: none): px/percent are then its first argument
    float px = 0;
    float percent = 0;
    [[nodiscard]] float resolve(float base) const noexcept { return expr ? resolveLengthExpr(expr, base) : px + percent * base / 100.0f; }
    [[nodiscard]] bool hasPercent() const noexcept { return percent != 0 || expr != 0; }
    static Length autoLength() noexcept { Length l; l.is_auto = true; return l; }
    static Length pixels(float v) noexcept { Length l; l.px = v; return l; }
    static Length percentage(float v) noexcept { Length l; l.percent = v; return l; }
};
// The comparison of `args` (min, max: two; clamp: three) as an expression, 0 if the table is full;
// `add`, a length added to it (calc(var(--b) + clamp(1rem, 3%, 1.5rem)): crystal-lang.org's buttons).
enum class LengthOp : uint8_t { Min = 1, Max, Clamp };
[[nodiscard]] uint16_t lengthExpr(LengthOp op, const Length* args, size_t count, Length add = {}) noexcept;
// `expr` with `add` added to it, 0 if the table is full.
[[nodiscard]] uint16_t lengthExprPlus(uint16_t expr, Length add) noexcept;

// One function of a filter: list (filter: blur(4px) grayscale(1) ...).
struct Filter {
    enum class Kind : uint8_t { Blur, Brightness, Contrast, Grayscale, Invert, Opacity, Saturate, Sepia, HueRotate, DropShadow } kind;
    float amount = 0;   // px for blur, degrees for hue-rotate, otherwise a fraction (1 = 100%);
                        // drop-shadow: its blur radius (px)
    float dx = 0, dy = 0;   // drop-shadow: its offset (px)
    Color color{};          // drop-shadow: its colour
};

// clip-path's basic shapes other than inset(): of the border box, its lengths' percentages
// of its width (x) or height (y). A circle's radius: rx; closest-side and farthest-side are
// auto with px -1 and -2 (a percentage of it is of the box's normalized diagonal).
struct ClipShape {
    enum class Kind : uint8_t { Polygon, Circle, Ellipse } kind = Kind::Polygon;
    bool even_odd = false;
    std::vector<std::pair<Length, Length>> points;
    Length rx, ry;
    Length cx = Length::percentage(50), cy = Length::percentage(50);
};

enum class Display {
    None, Inline, Block, InlineBlock, ListItem, FlowRoot,
    Table, InlineTable, TableCaption, TableRowGroup, TableRow, TableCell, TableColumn,
    Flex, InlineFlex, Grid, InlineGrid,
    Contents,   // no box of its own: its children go where it would have
};
enum class Float { None, Left, Right };
enum class Clear { None, Left, Right, Both };
enum class VerticalAlign { Baseline, Top, Middle, Bottom, Sub, Super, TextTop, TextBottom };
enum class FlexAlign { Auto, Start, End, Center, Stretch, Baseline, SpaceBetween, SpaceAround, SpaceEvenly };
enum class Position { Static, Relative, Absolute, Fixed };
enum class TextAlign { Left, Right, Center };
enum class WhiteSpace { Normal, Pre, NoWrap, PreWrap, PreLine };
enum class TextTransform { None, Uppercase, Lowercase, Capitalize };
enum class ListStyle { None, Disc, Circle, Square, Decimal, LowerAlpha, UpperAlpha, LowerRoman, UpperRoman, DisclosureClosed, DisclosureOpen };
enum Side { Top = 0, Right = 1, Bottom = 2, Left = 3 };

// Grid tracks, as specified: both ends of a track's minmax().
struct GridSize {
    enum Kind { Auto, MinContent, MaxContent, Fixed, Fr } kind = Auto;
    Length length;   // Fixed
    float fr = 0;    // Fr
};

struct GridTrack {
    GridSize min, max;
    bool fit_content = false;
    Length fit_limit;
};

// A template's tracks, with the one repeat(auto-fill | auto-fit) it may hold still folded
// up: how many times it runs depends on the room there turns out to be.
struct GridTrackList {
    std::vector<GridTrack> tracks;
    std::vector<std::vector<std::string>> names;   // of the lines: tracks.size() + 1
    std::vector<GridTrack> repeat;
    std::vector<std::vector<std::string>> repeat_names;   // repeat.size() + 1
    std::vector<std::string> names_after_repeat;
    size_t repeat_at = 0;
    bool auto_fit = false;
    // `subgrid`: the tracks of the grid it's in, those it spans (columns only, so far);
    // where it isn't in one, none.
    bool subgrid = false;
};

struct GridAreaRect { int row_start = 0, row_end = 0, column_start = 0, column_end = 0; };

struct GridAreas {
    std::map<std::string, GridAreaRect> areas;
    int rows = 0, columns = 0;
};

// One end of a placement: `auto`, a line by number and/or name, or a span.
struct GridLine {
    bool operator==(const GridLine&) const = default;
    int line = 0;       // 0 is none; negative counts from the end
    int span = 0;       // nonzero for "span n"
    std::string name;
    [[nodiscard]] bool isAuto() const noexcept { return line == 0 && span == 0 && name.empty(); }
};

enum class BorderStyle : uint8_t { None, Hidden, Solid, Dashed, Dotted, Double, Groove, Ridge, Inset, Outset };

// One box-shadow.
struct BoxShadow {
    float x = 0, y = 0, blur = 0, spread = 0;
    Color color{0, 0, 0, 255};
    bool inset = false;
};

// A CSS gradient as specified: what it comes to depends on the box it fills.
struct GradientStop {
    Color color;
    bool has_position = false;
    Length position;   // along the gradient line; percentages of its length
    bool hint = false; // no colour of its own: where halfway from the one before to the next falls
};

struct Gradient {
    enum class Kind { Linear, Radial, Conic } kind = Kind::Linear;
    bool repeating = false;
    // Linear: an angle (0 is up, clockwise), or toward a side or corner.
    float angle = 180;
    int to_x = 0, to_y = 0;   // -1, 0, 1: "to left top" is (-1, -1); both 0 means the angle
    // Radial and conic: the centre, and radial's size.
    Length center_x = Length::percentage(50), center_y = Length::percentage(50);
    bool circle = false;
    enum class Extent { ClosestSide, ClosestCorner, FarthestSide, FarthestCorner } extent = Extent::FarthestCorner;
    bool explicit_size = false;
    Length radius_x, radius_y;
    float from = 0;   // conic: where it starts, degrees
    std::vector<GradientStop> stops;
};

// One layer's image: a url(), a gradient, or nothing (none).
struct BackgroundImage {
    std::string url;   // absolute if the sheet's address was
    std::shared_ptr<const Gradient> gradient;
    [[nodiscard]] bool none() const noexcept { return url.empty() && !gradient; }
};

enum class BackgroundBox { Border, Padding, Content };

struct BackgroundSize {
    enum class Kind { Explicit, Cover, Contain } kind = Kind::Explicit;
    Length width = Length::autoLength(), height = Length::autoLength();
};

// The background-* (or mask-*) longhands, each a list; layer i takes entry i of each,
// the shorter lists repeating. The first layer is on top.
struct BackgroundLayers {
    std::vector<BackgroundImage> images;
    std::vector<BackgroundSize> sizes{BackgroundSize{}};
    std::vector<std::pair<Length, Length>> positions{{Length{}, Length{}}};
    std::vector<std::pair<bool, bool>> repeats{{true, true}};   // x, y
    std::vector<BackgroundBox> origins{BackgroundBox::Padding};
    std::vector<BackgroundBox> clips{BackgroundBox::Border};
    [[nodiscard]] bool empty() const noexcept {
        for (const BackgroundImage& i : images)
            if (!i.none()) return false;
        return true;
    }
};

// SVG's paint: fill and stroke.
struct SvgPaint {
    bool operator==(const SvgPaint&) const = default;
    enum class Kind { None, Color, CurrentColor, Url } kind = Kind::None;
    Color color;
    std::string url;          // a fragment, "#id"
    Kind fallback = Kind::None;   // url(#x) red: if #x isn't a paint server
    Color fallback_color;
};

// Which SVG properties an element sets itself, rather than inheriting: in a <use>'s copy
// of a symbol, what's inherited comes from the <use>, not the symbol's own parents.
enum SvgSetBits : uint32_t {
    kSetFill = 1, kSetStroke = 2, kSetStrokeWidth = 4, kSetFillOpacity = 8, kSetStrokeOpacity = 16,
    kSetFillRule = 32, kSetLinecap = 64, kSetLinejoin = 128, kSetDash = 256, kSetColor = 512, kSetMiter = 1024,
    kSetDashOffset = 2048, kSetVisibility = 4096, kSetPaintOrder = 8192,
};

// An element's custom properties (--x), in layers: what it set over what it has from
// its parent, shared, rather than all of them copied for each element that sets one
// (theverge.com: 1900 on :root, and each ::before setting one more).
struct CustomProperties {
    std::shared_ptr<const CustomProperties> base;
    // Set here, or (nullopt) made the guaranteed-invalid value here.
    // Hashed, not sorted: a var() looks in each layer, and the names compared down a tree
    // of YouTube's thousand on :root were most of applying its declarations.
    struct NameHash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    };
    std::unordered_map<std::string, std::optional<std::vector<css::Token>>, NameHash, std::equal_to<>> own;
    uint32_t depth = 0;   // layers below this one
    [[nodiscard]] const std::vector<css::Token>* find(std::string_view name) const {
        for (const CustomProperties* p = this; p; p = p->base.get()) {
            const auto it = p->own.find(name);
            if (it != p->own.end()) return it->second ? &*it->second : nullptr;
        }
        return nullptr;
    }
};

// One function of a transform list, as it can be gone between with another like it.
struct TransformFn {
    enum class Kind : uint8_t { Translate, Rotate, Scale, Skew, Matrix } kind = Kind::Translate;
    Length x, y;                   // Translate, Matrix
    float v[4] = {0, 0, 0, 0};     // Rotate, Skew: degrees. Scale: factors. Matrix: a b c d
    static TransformFn identity(Kind kind) noexcept {
        TransformFn f;
        f.kind = kind;
        if (kind == Kind::Scale) f.v[0] = f.v[1] = 1;
        if (kind == Kind::Matrix) f.v[0] = f.v[3] = 1;
        return f;
    }
};
void evaluateTransform(const std::vector<TransformFn>& list, Length shift[2], float linear[4]);

// A piece of `content` that counters make: text, counter(name, style), counters(name, text, style).
struct ContentPart {
    enum Kind : uint8_t { Text, Counter, Counters } kind = Text;
    std::string text;    // Text: itself; Counters: what goes between
    std::string name;    // the counter
    std::string style;   // its list-style-type (decimal unless said)
};
using CounterList = std::vector<std::pair<std::string, int>>;

struct ComputedStyle;
// Whether `now` would be laid out as `laid` is, differing only in how it's painted (opacity,
// transforms, backgrounds, borders' colours, corners, shadows, filters, outlines, z-index) or in
// what's already had its effect (custom properties, transitions and animations as written).
[[nodiscard]] bool laysOutAs(const ComputedStyle& laid, const ComputedStyle& now);
// Of styles that lay out alike: whether `now` paints exactly as `laid` (custom properties,
// transitions and animations as written aside), and whether all it changes is the box's own
// decoration (its background, mask, borders' colours, shadows and outline), nothing in it.
[[nodiscard]] bool paintsAs(const ComputedStyle& laid, const ComputedStyle& now);
[[nodiscard]] bool decoratesOnlyOtherwise(const ComputedStyle& laid, const ComputedStyle& now);
// Or that, and how it's turned, scaled or faded (transform, rotate, scale, opacity).
[[nodiscard]] bool movesOnlyOtherwise(const ComputedStyle& laid, const ComputedStyle& now);
class StyledDocument;
// Whether each element in `roots` (and in them), styled `now`, is shown as in `before`:
// displayed, positioned and floated alike, with the same pseudo-elements (so nothing there
// gains or loses a box). False past 5000 elements.
[[nodiscard]] bool showsAsBefore(const std::vector<const Node*>& roots, const StyledDocument& before, const StyledDocument& now);

// The ways of putting a layer over what's behind it (CSS Compositing's blend modes).
using raster::BlendMode;
[[nodiscard]] std::optional<BlendMode> blendModeNamed(std::string_view name);

// The pointer's shapes, numbered as the desktop does (xkit's CursorShape); none: not shown.
inline constexpr const char* kCursorNames[] = {
    "auto", "default", "context-menu", "help", "pointer", "progress", "wait", "cell",
    "crosshair", "text", "vertical-text", "alias", "copy", "move", "no-drop", "not-allowed",
    "grab", "grabbing", "e-resize", "n-resize", "ne-resize", "nw-resize", "s-resize", "se-resize",
    "sw-resize", "w-resize", "ew-resize", "ns-resize", "nesw-resize", "nwse-resize", "col-resize", "row-resize",
    "all-scroll", "zoom-in", "zoom-out", "none",
};

struct ComputedStyle {
    static constexpr float kAutoLine = -1e9f;   // (underline_offset, line_thickness: as the font has it)
    Display display = Display::Inline;
    Position position = Position::Static;
    // position: sticky, taken as relative that doesn't move: it holds what's positioned in
    // it (toss.im's headline, absolute at the bottom of a sticky full-screen box, was 7000 px
    // down the page), but it doesn't stick as it scrolls yet.
    bool sticky = false;
    bool hidden = false;   // visibility: hidden
    bool border_box = false;
    float opacity = 1;
    // (The next few with those above, at the front: painting asks them of every box.)
    Float float_side = Float::None;
    int z_index = 0;
    bool z_set = false;   // not auto: a stacking context, even of 0
    // A transform (even one only moving it, or none at all: translate3d(0, 0, 0)), a
    // will-change of one, or isolation: isolate: it's a stacking context, so its negative
    // z-index descendants paint over its ancestors' backgrounds (11st.co.kr's banner
    // images, z-index -1 in a moved carousel list, went under the page's white).
    bool makes_stacking_context = false;
    bool overflow_clip = false;        // overflow other than visible
    // overflow: auto or scroll, each way: what's in it past its box can be scrolled to.
    bool scrolls_x = false, scrolls_y = false;
    // It scrolls, but its bars aren't to be seen: scrollbar-width: none, or the old way, by
    // ::-webkit-scrollbar { display: none } (or no width, for the one down; no height, across).
    bool scrollbar_none = false, no_bar_x = false, no_bar_y = false;
    bool hides_x = false, hides_y = false;   // hidden or clip, that way (the other may be as it was)
    // scroll-snap-type, across and down: where scrolling it ends is at one of what's in it that
    // says so (scroll-snap-align), always or only if that's near. The room kept around the
    // box's inside and around each of those for it, in px: scroll-padding, scroll-margin.
    enum class Snap : uint8_t { None, Near, Always };
    enum class SnapTo : uint8_t { None, Start, Center, End };
    Snap snap_type[2] = {Snap::None, Snap::None};
    SnapTo snap_align[2] = {SnapTo::None, SnapTo::None};
    float scroll_padding[4] = {0, 0, 0, 0}, scroll_margin[4] = {0, 0, 0, 0};
    bool scroll_smooth = false;        // scroll-behavior: smooth (what a script scrolls slides there)
    // background-clip: text: the background shows only through the text (in its box and
    // its descendants'), not behind it.
    bool background_clip_text = false;
    // How far transform's translate functions, and the translate property, move it as
    // painted; percentages are of its own border box.
    Length transform_shift[2];
    Length translate_shift[2];
    // The rest of transform (rotate, scale, skew, matrix) as a 2x2 matrix a b c d, as SVG
    // orders them; and the rotate and scale properties. About transform-origin.
    float transform_linear[4] = {1, 0, 0, 1};
    std::shared_ptr<const std::vector<Filter>> filter;          // in order; null for none
    // mix-blend-mode: how it's put over what's behind it. (Drawn so in SVG, where the
    // freebsd.org beastie's highlights are white-to-black gradients screened over its red,
    // and came out black; a page's boxes don't blend yet, but it makes a stacking context.)
    BlendMode blend = BlendMode::Normal;
    // A picture's fit in its box: fill, contain, cover, none, scale-down; and where.
    enum class Fit : uint8_t { Fill, Contain, Cover, None, ScaleDown } object_fit = Fit::Fill;
    Length object_x = Length::percentage(50), object_y = Length::percentage(50);

    // Inherited
    Color color{0, 0, 0, 255};
    float font_size = 16;
    float font_keyword = 1;            // share of "medium" if the size came from a keyword, else 0
    int font_weight = 400;
    bool italic = false;
    std::string font_family = "sans-serif"; // as listed, comma separated
    float line_height = 0;             // px; 0 with a zero factor means "normal"
    float line_height_factor = 0;      // a unitless line-height inherits as the number
    TextAlign text_align = TextAlign::Left;
    bool justify = false;        // text-align: justify: its full lines reach both edges
    uint8_t text_align_logical = 1;   // text-align: 1 start (the initial), 2 end, 0 one of its own: worked out by `rtl`
    bool rtl = false;                 // direction: rtl (dir="rtl")
    bool dark_scheme = false;         // color-scheme: dark (and not light): light-dark()'s second
    // text-align: -webkit-center / -webkit-right (as <center> and align= give it): block
    // children are aligned too. 0 none, 1 centre, 2 right. Inherited; `parent_block_align`
    // is the parent's, which is what places this box.
    uint8_t block_align = 0, parent_block_align = 0;
    TextTransform text_transform = TextTransform::None;
    // word-break: where lines may break inside words. KeepAll: not between CJK
    // characters (Korean sites' body { word-break: keep-all }); BreakAll: anywhere.
    enum class WordBreak : uint8_t { Normal, BreakAll, KeepAll } word_break = WordBreak::Normal;
    // overflow-wrap: whether a word too long for a line of its own may be broken anywhere.
    // Anywhere: also as the narrowest its box can be is worked out. (word-break: break-word is that.)
    enum class OverflowWrap : uint8_t { Normal, BreakWord, Anywhere } overflow_wrap = OverflowWrap::Normal;
    bool break_word = false;     // word-break: break-word
    WhiteSpace white_space = WhiteSpace::Normal;
    ListStyle list_style = ListStyle::Disc;
    bool list_inside = false;    // list-style-position
    std::shared_ptr<const std::string> list_image;   // list-style-image: its picture, instead of the symbol once it's here
    bool unselectable = false;   // user-select: none (it, and what's in it that doesn't say otherwise)
    // text-align-last: a block's last line, and one before a <br>. Auto: as text-align has it.
    enum class LastLine : uint8_t { Auto, Start, End, Left, Right, Center, Justify } last_line = LastLine::Auto;
    bool pixelated = false;      // image-rendering: pixelated or crisp-edges
    // quotes: pairs of them, outermost first; null: the usual ones. `quoted`: how many <q>s it's in.
    std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> quotes;
    uint8_t quoted = 0;
    bool hyphens_none = false;   // hyphens: none: no line ends at a soft hyphen
    bool hides_empty_cells = false;   // empty-cells: hide
    bool accent_set = false;     // accent-color: what a control that's on is drawn in
    Color accent{0x00, 0x75, 0xff, 255};
    Length text_indent;
    float letter_spacing = 0;
    float word_spacing = 0;      // px more for each space
    float tab_size = 8;          // of spaces (inherited), or px if tab_px
    bool tab_px = false;
    bool caption_bottom = false;   // caption-side (inherited)
    float underline_offset = kAutoLine;   // text-underline-offset (inherited), px below the baseline
    bool balance = false;   // text-wrap: balance
    uint8_t container_type = 0;   // 1 of its inline size, 2 of both
    std::shared_ptr<const std::vector<std::string>> container_names;
    std::shared_ptr<const CustomProperties> custom;
    float border_spacing = 0;
    bool border_collapse = false;
    // SVG, inherited
    SvgPaint fill{SvgPaint::Kind::Color, Color{0, 0, 0, 255}};
    SvgPaint stroke;
    float stroke_width = 1, stroke_miterlimit = 4, stroke_dashoffset = 0;
    float fill_opacity = 1, stroke_opacity = 1;
    bool fill_evenodd = false;
    uint8_t stroke_linecap = 0;    // butt, round, square
    uint8_t stroke_linejoin = 0;   // miter, round, bevel
    bool stroke_first = false;     // paint-order: the line under the fill
    std::shared_ptr<const std::vector<float>> stroke_dasharray;
    // -webkit-text-fill-color, when it isn't currentcolor: what text is filled with.
    bool has_text_fill = false;
    Color text_fill{0, 0, 0, 0};

    // SVG, not inherited: vector-effect, a line as wide on the screen whatever it's scaled by
    bool non_scaling_stroke = false;

    // Not inherited, though underlines reach descendants' text
    Color background{0, 0, 0, 0};
    std::shared_ptr<const BackgroundLayers> background_layers;   // null: no images
    std::shared_ptr<const BackgroundLayers> mask_layers;
    bool masked = false;   // shaped by a mask we can't draw
    uint8_t mask_composite = 0;   // add, subtract, intersect, exclude
    // Two opaque mask layers, one clipped to the border box and one to this box, that
    // exclude each other: only the band between shows (a gradient ring drawn on a ::before).
    // 0: no such mask; else 1 + BackgroundBox (Padding or Content).
    uint8_t mask_ring = 0;
    // SVG, not inherited
    uint32_t svg_set = 0;   // SvgSetBits
    Color stop_color{0, 0, 0, 255};
    float stop_opacity = 1;
    std::string clip_path;   // "#id"
    // A rectangle the box is clipped to: clip-path: inset(t r b l) (insets from each edge
    // of its border box), or clip: rect(t, r, b, l) on an absolutely positioned box (its
    // edges' places from the box's top left; auto: the box's own edge).
    uint8_t clip_kind = 0;   // 0 none, 1 inset, 2 rect
    Length clip_box[4];
    std::shared_ptr<const ClipShape> clip_shape;   // clip-path: polygon(), circle(), ellipse()
    Length margin[4], padding[4], offset[4] = {Length::autoLength(), Length::autoLength(), Length::autoLength(), Length::autoLength()};
    float border_width[4] = {0, 0, 0, 0};
    Color border_color[4];
    // outline: drawn outside the border box (outline-offset further out), not taking room.
    bool outline = false;          // a style other than none
    float outline_width = 3;       // medium
    float outline_offset = 0;
    bool outline_color_set = false;
    Color outline_color;           // (currentColor unless set)
    enum class WidthKeyword { None, MinContent, MaxContent, FitContent } width_keyword = WidthKeyword::None;   // width is auto then
    Length width = Length::autoLength(), height = Length::autoLength();
    bool height_fit = false;   // height: fit-content, min- or max-content: auto, but not stretched between offsets
    // auto (the initial value) resolves to 0, but a flex item's is its content.
    Length min_width = Length::autoLength(), min_height = Length::autoLength();
    WidthKeyword min_width_keyword = WidthKeyword::None;   // min-width: fit-content and so on (min_width is auto then)
    Length max_width = Length::autoLength(), max_height = Length::autoLength();
    std::shared_ptr<const std::vector<TransformFn>> transform_list;   // as written; null: none
    // What moves it: its transitions, its animations with their keyframes (null: none).
    std::shared_ptr<const TransitionList> transitions;
    std::shared_ptr<const AnimationList> animations;
    std::shared_ptr<const struct MotionDecls> motion;   // those properties as set, while it's being worked out
    float rotate_deg = 0;
    float scale_prop[2] = {1, 1};
    Length transform_origin[2] = {Length::percentage(50), Length::percentage(50)};
    [[nodiscard]] bool linearlyTransformed() const noexcept {
        return transform_linear[0] != 1 || transform_linear[1] != 0 || transform_linear[2] != 0 || transform_linear[3] != 1 ||
               rotate_deg != 0 || scale_prop[0] != 1 || scale_prop[1] != 1;
    }
    bool ua_margin_top = true, ua_margin_bottom = true;   // not set by the page
    bool appearance_none = false;   // appearance: none: a <select> without its arrow (netflix.com's language menu draws its own)
    bool native_look = true;   // a form control the page hasn't given a border, background or appearance: drawn as Chromium's
    Clear clear = Clear::None;
    bool text_overflow_ellipsis = false;
    uint8_t cursor = 0;                 // cursor (inherited): kCursorNames' index; 0: by what's under the pointer
    bool pointer_events_none = false;   // pointer-events: none (inherited): clicks go through it
    // -webkit-line-clamp: so many lines, the last ending in an ellipsis; only in a
    // display: -webkit-box (or -inline-box) with -webkit-box-orient: vertical, as Chrome.
    uint16_t line_clamp = 0;
    bool webkit_box = false;
    bool box_orient_vertical = false;
    [[nodiscard]] bool clampsLines() const noexcept { return line_clamp > 0 && webkit_box && box_orient_vertical; }
    // Absolutely positioned, and inline-level before that made it a block: its static
    // position is where it would have been on its line, not the start of the next one.
    bool inline_level_origin = false;   // text-overflow: ellipsis (with overflow_clip, on a line too long)
    Length radius[4][2];   // corners top-left, top-right, bottom-right, bottom-left; horizontal and vertical
    BorderStyle border_style[4] = {BorderStyle::None, BorderStyle::None, BorderStyle::None, BorderStyle::None};
    std::shared_ptr<const std::vector<BoxShadow>> box_shadow;   // first on top
    std::shared_ptr<const std::vector<Filter>> backdrop_filter; // of what's behind the box, the same way
    VerticalAlign vertical_align = VerticalAlign::Baseline;
    bool table_fixed = false;
    // Flexbox
    bool flex_column = false, flex_reverse = false, flex_wrap = false;
    FlexAlign justify_content = FlexAlign::Auto, align_items = FlexAlign::Stretch;
    FlexAlign align_self = FlexAlign::Auto, align_content = FlexAlign::Stretch;
    float flex_grow = 0, flex_shrink = 1;
    // aspect-ratio: width over height, 0 for none; `auto <ratio>`: a picture's own first.
    float aspect_ratio = 0;
    bool aspect_auto = false;
    Length flex_basis = Length::autoLength();
    int order = 0;
    float row_gap = 0, column_gap = 0;
    float row_gap_pct = 0, column_gap_pct = 0;   // percentages of the container's content box (on top)
    uint16_t row_gap_expr = 0, column_gap_expr = 0;   // a min()/max()/clamp() over them (0: none), as Length::expr
    // A gap against the container's content box (0 when it has no size yet: the
    // percentage is then of 0, though clamp(1rem, 3%, 1.5rem) still gives 1rem).
    [[nodiscard]] float columnGap(float base) const noexcept { return gapOf(column_gap, column_gap_pct, column_gap_expr, base); }
    [[nodiscard]] float rowGap(float base) const noexcept { return gapOf(row_gap, row_gap_pct, row_gap_expr, base); }
    [[nodiscard]] static float gapOf(float px, float pct, uint16_t expr, float base) noexcept {
        const float v = expr ? resolveLengthExpr(expr, base) : px + pct * base / 100.0f;
        return v > 0 ? v : 0.0f;
    }
    // Grid
    std::shared_ptr<const GridTrackList> grid_columns, grid_rows;
    std::shared_ptr<const std::vector<GridTrack>> grid_auto_columns, grid_auto_rows;
    std::shared_ptr<const GridAreas> grid_areas;
    bool grid_flow_column = false, grid_dense = false;
    GridLine grid_row_start, grid_row_end, grid_column_start, grid_column_end;
    FlexAlign justify_items = FlexAlign::Auto, justify_self = FlexAlign::Auto;
    // ::before and ::after
    bool has_content = false;
    // content with counter() or counters() in it: worked out where it's laid out, in order.
    std::shared_ptr<const std::vector<ContentPart>> content_parts;
    std::shared_ptr<const CounterList> counter_reset, counter_set, counter_increment;
    std::string content;
    std::string content_image;   // content: url(...): the image a ::before or ::after shows
    bool underline = false, line_through = false;   // includes those of ancestors
    // Those lines' own colour (else the text's) and how thick they are: an ancestor's, for its.
    bool line_color_set = false;
    Color line_color;
    float line_thickness = kAutoLine;
    bool anonymous = false;   // made by layout for a box of its own, not the document's
    // Which rules it was made from (styling's, for the keys of what's in it): not a part of
    // the style, so not told apart by ==.
    struct RulesPrint {
        uint64_t value = 0;
        uint64_t children = 0;   // of those, the declarations its children can see (StyleResolver::seenByChildren)
        bool operator==(const RulesPrint&) const { return true; }
    } rules_print;

    [[nodiscard]] float usedLineHeight() const noexcept {
        if (line_height_factor > 0) return line_height_factor * font_size;
        return line_height > 0 ? line_height : font_size * 1.2f;
    }
    // Member by member (what's shared, by which it is).
    bool operator==(const ComputedStyle&) const = default;
};

// An @font-face, in the terms choosing a font needs.
struct WebFontFace {
    std::string family;           // lower case
    int weight_min = 400, weight_max = 400;
    bool italic = false;
    std::vector<std::string> sources;   // in order of preference, of formats we can read
    std::vector<std::pair<uint32_t, uint32_t>> ranges;   // empty is everything
    bool operator==(const WebFontFace&) const = default;
};

// Limits what one page can make us do. Past them things stop matching or nesting.
inline constexpr size_t kMaxStyledDepth = 1024;

class StyledDocument {
public:
    // A stylesheet's text for a <link rel=stylesheet> or @import, or empty.
    using SheetLoader = std::function<std::string(const std::string& href)>;

    // The width of "0" in a style's font: what the ch unit means. Style knows nothing of
    // fonts, so someone has to say; without an answer it's taken as half an em.
    using ChMeasure = std::function<float(const ComputedStyle&)>;

    // `forms`: what the page's controls hold now, for :checked (null: what the page said).
    // `previous`: the same document styled before, with the same sheets and fonts: an
    // element whose selectors can see nothing different (itself, its siblings, its
    // ancestors) keeps the style it had there instead of being matched again.
    StyledDocument(const Document& doc, css::MediaContext media, const SheetLoader& loader = {}, const ChMeasure& measure_ch = {},
                   const class FormState* forms = nullptr, const StyledDocument* previous = nullptr);
    // `previous` with only these elements' style attributes changed since, and nothing else
    // of the page: they and what's in them styled, the rest as it was. Null when that can't
    // be done (then all of it must be).
    // `attributes`: elements whose other attributes (or the text right in them) changed.
    [[nodiscard]] static std::unique_ptr<StyledDocument> withStyleAttributes(const std::vector<const Node*>& changed, const std::vector<const Node*>& attributes,
                                                                             const Document& doc, css::MediaContext media,
                                                                             const SheetLoader& loader, const ChMeasure& measure_ch, const class FormState* forms,
                                                                             const StyledDocument& previous);
    // As withStyleAttributes, with style sheets' elements put in or taken out too: the
    // elements their rules could be about styled again as well. Null if that can't be told.
    [[nodiscard]] static std::unique_ptr<StyledDocument> withSheets(const std::vector<const Node*>& changed, const std::vector<const Node*>& attributes,
                                                                    const Document& doc, css::MediaContext media,
                                                                    const SheetLoader& loader, const ChMeasure& measure_ch, const class FormState* forms,
                                                                    const StyledDocument& previous);
    // Only `target` and its ancestors styled, as a whole document's styling would (with
    // `previous` as that does): for one element's style, in a fraction of the time. It has
    // none if it isn't shown. `same_rules`: nothing but style attributes has changed since,
    // of `changed_style_attributes` if given: the ancestors above the first of those are as
    // they were in `previous`, and taken from it unmatched. `same_sheets`: no style sheet has
    // changed since, whatever else has: the rules are `previous`'s.
    [[nodiscard]] static std::unique_ptr<StyledDocument> chainOf(const Node* target, const Document& doc, css::MediaContext media,
                                                                 const SheetLoader& loader, const ChMeasure& measure_ch,
                                                                 const class FormState* forms, const StyledDocument* previous, bool same_rules = false,
                                                                 const std::vector<const Node*>* changed_style_attributes = nullptr,
                                                                 bool same_sheets = false);

    // Nullptr for anything that has no box-generating style (or is too deep).
    [[nodiscard]] const ComputedStyle* styleOf(const Node* element) const;
    // The element's ::before or ::after, if it has one with content.
    [[nodiscard]] const ComputedStyle* beforeOf(const Node* element) const;
    [[nodiscard]] const ComputedStyle* afterOf(const Node* element) const;
    // An <input> or <textarea>'s ::placeholder, if a rule styles it.
    [[nodiscard]] const ComputedStyle* placeholderOf(const Node* element) const;
    // A list item's ::marker, if a rule styles it.
    [[nodiscard]] const ComputedStyle* markerOf(const Node* element) const;
    // A modal <dialog>'s ::backdrop.
    [[nodiscard]] const ComputedStyle* backdropOf(const Node* element) const;
    [[nodiscard]] bool usesCounters() const { return uses_counters_; }
    // A rule with :has(): an element's style can depend on what's under it.
    [[nodiscard]] bool usesHas() const { return uses_has_; }
    // Whether a :has() could match otherwise for a change in `n` (its attributes, what's in
    // it): an anchor of one is among its ancestors or their earlier siblings, or one has
    // nothing to tell its anchors by.
    [[nodiscard]] bool hasAnchorAbove(const Node* n) const;
    // The elements that have (or may take up) something moving, and their styles as the
    // cascade has them; and an Animator's values laid over those.
    struct Moving {
        const Node* node = nullptr;
        int pseudo = 0;   // 1 ::before, 2 ::after
        const ComputedStyle* style = nullptr;
    };
    [[nodiscard]] std::vector<Moving> movingElements() const;
    [[nodiscard]] const ComputedStyle* plainStyle(const Node* element, int pseudo) const;
    void clearOverlay();
    void lay(const Node* element, int pseudo, std::shared_ptr<const ComputedStyle> style) { overlay_[pseudo][element] = std::move(style); }
    [[nodiscard]] const css::MediaContext& media() const noexcept { return media_; }
    // The page's @font-face rules, those applying. Sources are as absolute as the sheet's
    // address was: those in a <style> are still relative to the page.
    [[nodiscard]] const std::vector<WebFontFace>& fontFaces() const noexcept { return font_faces_; }

    // Every element's style is the one it had in those it was made from, and the same
    // elements are styled: none of them (nor their attributes) has changed.
    [[nodiscard]] bool allKept() const noexcept { return all_kept_; }
    // Made by withStyleAttributes: the elements whose styles aren't the ones they had. (Those
    // in what's now not shown have none, and aren't said.) Null if that isn't known.
    [[nodiscard]] const std::vector<const Node*>* styledAnew() const noexcept { return anew_known_ ? &anew_ : nullptr; }
    // Holds what the styles are in, so that none of their places is another's meanwhile.
    [[nodiscard]] std::vector<std::shared_ptr<const void>> keepAlive() const {
        std::vector<std::shared_ptr<const void>> out(kept_.begin(), kept_.end());
        out.push_back(storage_);
        for (const auto& o : overlay_)
            for (const auto& [node, style] : o) out.push_back(style);
        return out;
    }
    [[nodiscard]] bool hasShadowTrees() const noexcept { return has_hosts_; }
    // Whether a selector asks for style attributes.
    [[nodiscard]] bool asksStyleAttributes() const noexcept { return asks_style_; }
    // What's a container, for its size to be asked (MediaContext::containers).
    [[nodiscard]] const std::vector<const Node*>& containers() const noexcept { return containers_; }
    // Whether any style was worked out from a font's measure (ch).
    [[nodiscard]] bool asksFonts() const noexcept { return asks_fonts_; }
    // Whether some rule goes by what's hovered, pressed or focused.
    [[nodiscard]] bool statesMatter() const noexcept { return states_matter_; }

private:
    StyledDocument(css::MediaContext media, const ChMeasure& measure_ch, const class FormState* forms)
        : media_(media), measure_ch_(measure_ch), forms_(forms) {}
    css::MediaContext media_;
    ChMeasure measure_ch_;
    const class FormState* forms_ = nullptr;
    NodeMap<const ComputedStyle*> styles_;
    NodeMap<const ComputedStyle*> before_, after_, placeholder_, backdrop_, marker_;
    std::shared_ptr<std::deque<ComputedStyle>> storage_ = std::make_shared<std::deque<ComputedStyle>>();
    // Earlier documents' storage that styles here were kept from.
    std::vector<std::shared_ptr<const std::deque<ComputedStyle>>> kept_;
    // What each element's style was worked out from (see StyleResolver::elementKey), and
    // what the rules were: styles are only kept between documents with the same rules.
    std::unordered_map<const Node*, uint64_t> keys_;
    std::unordered_map<const Node*, std::shared_ptr<const ComputedStyle>> overlay_[3];
    bool all_kept_ = false;
    bool anew_known_ = false;
    std::vector<const Node*> anew_;
    bool states_matter_ = false;
    bool has_hosts_ = false;   // shadow trees
    bool asks_style_ = true;
    void checkReuse(const Document& doc, const SheetLoader& loader) const;
    bool asks_fonts_ = false;
    std::unordered_set<const Node*> font_users_;   // those whose style a font's measure went into
    std::vector<const Node*> containers_;
    // A :has() anchor's rules that matched (a print of them): what its children's keys
    // are made from, instead of everything under it.
    std::unordered_map<const Node*, uint64_t> has_prints_;
    uint64_t index_id_ = 0;   // its rules' lineage (StyleResolver::Cached)
    std::shared_ptr<const void> index_kept_;
    std::shared_ptr<const void> gathered_;   // the rules and where they came from (StyleResolver::Gathered)
    std::shared_ptr<void> under_;   // what's in each element, for the next restyle in part (StyleResolver::under)
    size_t under_whole_ = 0;        // how many of them a page's whole came to, when last made afresh
    bool reusable_ = false;
    bool uses_has_ = true;   // (till known not to)
    bool uses_counters_ = false;   // a counter-reset, -set, -increment or counter() somewhere
    std::vector<WebFontFace> font_faces_;
    friend class StyleResolver;
};

// A custom property's value as text, its var()s filled in; nothing if it hasn't one.
[[nodiscard]] std::string customPropertyText(const ComputedStyle& style, const std::string& name);
[[nodiscard]] bool parseColor(const std::vector<css::Token>& value, const Color& current, Color& out);

}  // namespace fbx::xweb
