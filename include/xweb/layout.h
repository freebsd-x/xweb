#pragma once

#include <algorithm>

// Boxes: block and inline layout (CSS 2.1 chapters 9-10) over a styled document,
// with no idea how anything gets drawn. It asks TextMeasurer about text and emits
// paint operations.

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "xweb/dom.h"
#include "xweb/paint.h"
#include "xweb/style.h"

namespace fbx::xweb {

struct FontSpec {
    float size = 16;
    int weight = 400;
    bool italic = false;
    std::string family;
    float letter_spacing = 0;   // after each letter; `width` has it
};

// The text cut where letter-spacing goes: after each letter, with the marks on it. Nothing
// when it can't be put in (letters that join).
[[nodiscard]] std::vector<std::string_view> spacedLetters(std::string_view utf8);

class TextMeasurer {
public:
    virtual ~TextMeasurer() = default;
    [[nodiscard]] virtual float width(std::string_view utf8, const FontSpec& font) = 0;
    [[nodiscard]] virtual float ascent(const FontSpec& font) = 0;
    [[nodiscard]] virtual float descent(const FontSpec& font) = 0;
    // The font's own extra space between lines, part of line-height: normal.
    [[nodiscard]] virtual float lineGap(const FontSpec& font) { (void)font; return 0; }
    // The font's average letter's width and how wide its widest is, which text controls
    // are sized by (size="", cols=""); 0 when they aren't known.
    [[nodiscard]] virtual float averageCharWidth(const FontSpec& font) { (void)font; return 0; }
    [[nodiscard]] virtual float maxCharWidth(const FontSpec& font) { (void)font; return 0; }
};

class ImageSizes {
public:
    virtual ~ImageSizes() = default;
    // The image's natural size, if it could be loaded.
    [[nodiscard]] virtual std::optional<std::pair<float, float>> imageSize(const std::string& src) = 0;
    // For a loaded image with a shape but no size (an SVG with only a viewBox): width over height.
    [[nodiscard]] virtual std::optional<float> imageRatio(const std::string& src) { (void)src; return std::nullopt; }
    // Whether it may still come: then it's an empty box, as browsers show an image loading,
    // not its alt text (that's for one that failed, or a host that loads none).
    [[nodiscard]] virtual bool imageLoading(const std::string& src) { (void)src; return false; }
};

enum class PaintKind {
    Rect, Text, Image, ClipBegin, ClipEnd,
    Gradient,   // `gradient` filling the rectangle
    Svg,        // the inline <svg> `node`, drawn into the rectangle; currentColor is `color`
    Box,        // `box` (uneven corners, fancy borders, a shadow) drawn into the rectangle
    // What's painted until the matching TransformEnd goes through `transform` (page
    // coordinates to page coordinates): rotated, scaled or skewed.
    TransformBegin, TransformEnd,
    // What's painted until the matching PinEnd moves with the page's scrolling by its pin
    // (`pin`: an index into PageLayout::pins): a fixed box's stays on the screen, a sticky
    // one's sticks while its parent allows.
    PinBegin, PinEnd,
    // backdrop-filter: what's been painted so far inside `clip_shape` (the box's rounded
    // border box, from its corner; none: square. x, y, w, h: its place) goes through `filter`, under what comes next.
    Backdrop,
};

// What moves otherwise than the page does as it's scrolled: a fixed or sticky box, or what's in
// a box that scrolls by itself (overflow: auto); how far, pinShifts says.
struct Pin {
    bool fixed = false;
    float inset = 0;       // sticky: its top's distance from the top of the screen (or the box it scrolls in), stuck
    float y = 0;           // sticky: its top where it is when not stuck
    float max_shift = 0;   // sticky: as far as it may go (its parent's bottom)
    int parent = -1;       // the pin it's in, if any
    // What's in a scrolling box: whose, the part of the page it shows through when nothing's
    // scrolled (inside its border), and how large what's in it is (no less than that).
    const Node* scroller = nullptr;
    float x = 0, w = 0, h = 0;   // (and `y`)
    float content_w = 0, content_h = 0;
    bool across = false, down = false;   // which ways it can be scrolled by the user
    bool bar_across = true, bar_down = true;   // whether its bars may be seen
    [[nodiscard]] float maxLeft() const { return std::max(0.0f, content_w - w); }
    [[nodiscard]] float maxTop() const { return std::max(0.0f, content_h - h); }
};

struct Shift {
    float x = 0, y = 0;
    bool operator==(const Shift&) const = default;
};

// Each pin's shift, the page scrolled to `scroll` (and `across`) and each scrolling box to what `scrolled`
// says (left, top; none: its start). Pins come after the ones they're in, whose shift theirs has in it.
inline std::vector<Shift> pinShifts(const std::vector<Pin>& pins, float scroll, const std::function<Shift(const Node*)>& scrolled = {}, float across = 0) {
    std::vector<Shift> out(pins.size());
    const auto in = [&](int parent, size_t i) { return parent >= 0 && static_cast<size_t>(parent) < i ? out[static_cast<size_t>(parent)] : Shift{}; };
    for (size_t i = 0; i < pins.size(); ++i) {
        const Pin& p = pins[i];
        const Shift base = in(p.parent, i);
        if (p.fixed) out[i] = {across, scroll};
        else if (p.scroller) {
            const Shift by = scrolled ? scrolled(p.scroller) : Shift{};
            out[i] = {base.x - std::clamp(by.x, 0.0f, p.maxLeft()), base.y - std::clamp(by.y, 0.0f, p.maxTop())};
        } else {
            // It sticks to the top of the nearest box that scrolls it: the screen's, if none.
            float top = scroll;
            for (int up = p.parent, hops = 0; up >= 0 && static_cast<size_t>(up) < i && hops < 1000; up = pins[static_cast<size_t>(up)].parent, ++hops)
                if (const Pin& q = pins[static_cast<size_t>(up)]; q.scroller) {
                    top = q.y + in(q.parent, static_cast<size_t>(up)).y;
                    break;
                }
            out[i] = {base.x, base.y + std::clamp(top + p.inset - (p.y + base.y), 0.0f, std::max(0.0f, p.max_shift))};
        }
    }
    return out;
}

// An Image op's source when it's a <canvas> (op.node): its pixels are the page script's.
inline constexpr const char* kCanvasSource = "xweb:canvas";
// A <video>'s current frame, as an image source of its own: its size and pixels are
// whoever plays it's (an ImageSizes that knows it); before it has one, its poster's shown.
std::string videoSource(const Node* video);
// The <video> a videoSource names (nullptr if it's not one).
const Node* videoOfSource(std::string_view src);
// An Image op that is an <iframe>'s area: whoever draws the page puts the frame's own
// page there (op.node is the iframe).
inline constexpr const char* kFrameSource = "xweb:frame";

// Why a line of text begins where it does: how it's put together again (copied, searched).
enum class LineJoin : uint8_t {
    None,     // a line of its own
    Space,    // broken at a space, not drawn
    Inside,   // broken between two characters
    Hyphen,   // broken at a soft hyphen: the line before ends in a "-" that isn't in the text
};

struct PaintOp {
    PaintKind kind = PaintKind::Rect;
    float x = 0, y = 0, w = 0, h = 0;
    Color color;
    float radius = 0;      // Rect: rounded corners. Image: its corners' horizontal radius
    float radius_y = 0;    // Image: their vertical radius
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;   // Image: the part of the picture shown (object-fit cover crops)
    std::shared_ptr<const std::vector<Filter>> filter;   // Image: its CSS filter. Backdrop: what it does
    std::string text;      // Text: the run. Image: its source.
    FontSpec font;
    bool unselectable = false;   // Text: user-select: none
    LineJoin join = LineJoin::None;   // Text: how its line, begun by it, goes on from the one before
    bool pixelated = false;      // Image: image-rendering: pixelated: enlarged, its pixels stay squares
    bool tint = false;     // Image: only its alpha, in `color` (a mask over a background colour)
    std::shared_ptr<const Gradient> gradient;   // Gradient. Text: what fills it (background-clip: text)
    float gx = 0, gy = 0, gw = 0, gh = 0;       // Text with a gradient: the box the gradient's laid over
    const Node* node = nullptr;
    std::shared_ptr<const BoxPaint> box;
    Matrix transform;      // TransformBegin
    float blur = 0;        // TransformBegin: the group blurred, this deviation (px; filter: blur())
    // TransformBegin: the group kept only inside these (clip-path: polygon() and the like),
    // in page coordinates before `transform`; filled by the even-odd rule if clip_even_odd.
    std::shared_ptr<const Contours> clip_shape;
    bool clip_even_odd = false;
    std::shared_ptr<const std::vector<Filter>> shadows;   // TransformBegin: drop-shadow()s the group casts
    // TransformBegin: mask-image gradients over its box (x, y, w, h), the group kept by their alpha.
    std::shared_ptr<const std::vector<std::shared_ptr<const Gradient>>> masks;
    float opacity = 1;     // Svg, Box: all of it. (An Image's is its colour's alpha, but a tint's.)
    // PinBegin: which. ClipBegin: the one it moves with (-1: the page; kPinHere: what it's in).
    int pin = kPinHere;
    static constexpr int kPinHere = -2;
    const void* decoration_of = nullptr;   // the box whose own decoration this is (painted again alone, see repaintPage)
    const void* transform_of = nullptr;    // TransformBegin: the box whose transform this is (likewise)
};

struct LinkArea {
    float x = 0, y = 0, w = 0, h = 0;
    std::string href;
    int pin = -1;   // the fixed or sticky box it moves with, if any
};

// An element's border box on the page.
struct ElementBox {
    const Node* node = nullptr;
    float x = 0, y = 0, w = 0, h = 0;
    int pin = -1;   // the fixed or sticky box it moves with, if any (PageLayout::pins)
    // The box laid out, the transforms it's in aside (offsetWidth, getComputedStyle's
    // width: a slide scaled to half is still its width); lw < 0: x, y, w, h.
    float lx = 0, ly = 0, lw = -1, lh = -1;
};

struct PageLayout {
    float width = 0, height = 0;
    float reach = 0;   // how far across what's in it goes, where that's asked for (reachAcross)
    Color canvas{255, 255, 255, 255};
    bool canvas_given = false;   // the root's or the body's background (not white for want of one)
    std::vector<PaintOp> ops;
    std::vector<LinkArea> links;
    std::vector<ElementBox> boxes;
    std::vector<Pin> pins;
    std::string title;
    std::vector<std::string> images_wanted;   // CSS images it would have drawn, not loaded yet
    // Where each of those is drawn (its top left, transforms and all): what's shown is asked for first.
    std::vector<std::pair<float, float>> images_wanted_at;
    struct LazyImage {
        std::string src;
        float y = 0, h = 0;
        float x = 0, w = 0;   // (where across: whether it's on the screen, not just near it)
    };
    std::vector<LazyImage> lazy_images;       // <img loading=lazy>s not loaded yet: wanted when they come near
    // Only where things are (its boxes; see layoutPage's `places_only`): the rest is what's
    // drawn, in repaintPage's.
    bool places_only = false;
    uint64_t state_painted = 0;   // which painting of its LayoutState it is (0: none kept)
    // Given back by repaintPage: its ops are the previous page's, but for these runs of them
    // (first, how many), painted again where they were.
    bool patched = false;
    std::vector<std::pair<size_t, size_t>> patched_ops;
    uint32_t log = 0;   // which whole painting of its LayoutState it is, for the next to take from (0: none)
};

// A StyledDocument::ChMeasure that asks `text`.
[[nodiscard]] float chWidth(TextMeasurer& text, const ComputedStyle& style);

// `images` may be null: an image then takes its size from attributes and style only.
// `forms`: what the page's controls hold now (null: what the page said).
// A page's last layout, for the next to keep what's unchanged of: the boxes of what has the
// same content and styles, and their sizes where they're asked for the same. reset() when
// what isn't in those changes (fonts).
//
// What has changed since the last layout made with a state, if that's known: what's not in it
// is taken to be as it was (its content, its styles, its pictures and controls), and isn't
// looked at to find out. `all`: it isn't known, everything is looked at.
struct LayoutChanges {
    bool all = true;
    std::vector<const Node*> in;       // something in these, or of them (their attributes, text, elements)
    std::vector<const Node*> styled;   // these have other styles
    void clear() { *this = {.all = false, .in = {}, .styled = {}}; }
};
class LayoutState {
public:
    LayoutState();
    ~LayoutState();
    LayoutState(const LayoutState&) = delete;
    LayoutState& operator=(const LayoutState&) = delete;
    void reset();
    // Of the last layout: boxes made and kept, and how many times their contents were
    // laid out, or were as they had been.
    size_t made = 0, kept = 0, laid = 0, skipped = 0;
    // For the next layoutPage only (which leaves it `all`, for one that isn't told).
    LayoutChanges changes;
    struct Impl;
    std::unique_ptr<Impl> impl;
};

// The last layout `state` keeps, painted again with `styles`: for when all that's changed
// since changes only how things are painted (an animation's transform, opacity, background,
// border colour, corners or filter; see Animator::lastTickPaintOnly), not where. Nothing if
// there's no such layout, or a box can't take its element's style now: lay out instead.
// `previous`: the page this state last laid out or painted, its ops as made (none of a
// frame's put in). Given, and all that's changed is some boxes' own decoration (a
// background, a border's colour), only those boxes are painted again, into it: the page is
// taken from there. (Otherwise it's left as it was.)
// `changed`, given with `previous`: the only elements (or their ::before, ::after) whose
// styles have changed since, as an animation's frame knows them. If each is a box with
// nothing in it that only turns, grows, fades or is decorated otherwise, those alone are
// looked at and painted again (not every box of the page); else as without it.
struct StyleChange {
    const Node* node = nullptr;
    int pseudo = 0;   // 0 its own, 1 ::before, 2 ::after
};
[[nodiscard]] std::optional<PageLayout> repaintPage(const Document& doc, const StyledDocument& styles, TextMeasurer& text, ImageSizes* images,
                                                    float viewport_width, float viewport_height, const FormState* forms, LayoutState& state,
                                                    PageLayout* previous = nullptr, bool places_only = false,
                                                    const std::vector<StyleChange>* changed = nullptr);

// `places_only`: for a script that asks where something is, which needn't wait for what's
// drawn to be worked out. (Painted from `state` before it's shown: repaintPage.)
// `previous`: the last page made with `state`, as it was given, if it's not needed any more:
// what's drawn of what's unchanged is taken from it, not worked out again.
[[nodiscard]] PageLayout layoutPage(const Document& doc, const StyledDocument& styles, TextMeasurer& text,
                                    ImageSizes* images, float viewport_width, float viewport_height,
                                    const class FormState* forms = nullptr, LayoutState* state = nullptr, bool places_only = false,
                                    PageLayout* previous = nullptr);

// How far to the right what's on a page goes: past its width, if it's wider than that. Not what a
// box cuts off or scrolls by itself, nor what's fixed.
[[nodiscard]] float reachAcross(const PageLayout& page, const Document& doc, const StyledDocument& styles);

}  // namespace fbx::xweb
