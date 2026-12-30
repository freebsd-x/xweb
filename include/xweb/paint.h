#pragma once

#include <array>
#include <functional>

// Drawing what layout can't hand the compositor as rectangles and text: SVG, CSS
// gradients and masks, rasterized on the CPU into RGBA images by the SDK's rasterizer
// (xrender/raster.h, whose names are used here as our own). Nothing here touches the
// GPU, so it runs in the sandbox and in tests.

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "xrender/raster.h"
#include "xweb/dom.h"
#include "xweb/style.h"

namespace fbx::xweb {

using raster::Raster;
using raster::Point;
using raster::Matrix;
using raster::ColorStop;
using raster::GradientPaint;
using raster::Paint;
using raster::Contours;
using raster::CompositeOp;
using raster::Canvas;
using raster::StrokeStyle;
using raster::coverageOf;
using raster::roundCorners;
using raster::resampled;
using raster::roundedRect;
using raster::ellipse;
using raster::appendEllipseArc;
using raster::strokeOutline;
using raster::transformed;
using raster::appendQuadratic;
using raster::appendCubic;
using raster::appendArcTo;

// What one raster may cost; bigger ones are drawn smaller and stretched.
inline constexpr uint32_t kMaxRasterSide = 4096;
inline constexpr uint64_t kMaxRasterPixels = 4'000'000;

// CSS filter functions applied to an image, in order. `scale`: its pixels per CSS px
// (for blur radii).
void applyFilters(Raster& image, const std::vector<Filter>& filters, float scale);
// One colour through filters' colour functions (blur, of no single colour, left out).
[[nodiscard]] Color filterColor(Color c, const std::vector<Filter>& filters);
// SVG path data, flattened. Each contour says whether it was closed.
[[nodiscard]] std::vector<std::pair<std::vector<Point>, bool>> parsePathData(const std::string& d, float scale);
// A transform attribute's value.
[[nodiscard]] Matrix parseTransform(const std::string& text);

// What layout can't hand over as plain rectangles: a background with uneven corners,
// borders that are rounded, patterned, shaded or split diagonally, and shadows.
struct BoxPaint {
    enum class Part : uint8_t {
        Background, Border, OuterShadow, InsetShadow,
        Checkbox, Radio, SelectArrow,   // form controls, as Chromium draws them; `checked` says which way
        Slider,     // `at` of the way along; `checked`: only its handle (the page draws the rest)
        // `background` then `gradients` (bottom first, each over the whole box), only in the
        // band `border` wide inside its edge: a mask-composite ring.
        Ring,
        // `background` then `gradients`, as Ring, through `masks`' alpha (each over the
        // whole box, the first on top, combined by `mask_composite`): a gradient mask.
        Masked,
    } part = Part::Background;
    std::vector<std::shared_ptr<const Gradient>> gradients;
    std::vector<std::shared_ptr<const Gradient>> masks;
    uint8_t mask_composite = 0;   // add, subtract, intersect, exclude
    bool checked = false;
    bool mixed = false;     // a check box neither on nor off: a dash in it
    bool off = false;     // (a slider that's switched off)
    Color accent{0x00, 0x75, 0xff, 255};   // what a control that's on is drawn in
    float at = 0;
    float w = 0, h = 0;      // the border box
    float ox = 0, oy = 0;    // where its top left is in the area drawn
    float radii[4][2] = {};  // corners clockwise from top left, x and y, already fitted to the box
    float border[4] = {};    // top, right, bottom, left
    Color colors[4];
    BorderStyle styles[4] = {};
    Color background;
    BoxShadow shadow;
};
// Drawn into an area this big (CSS pixels) at this many pixels.
[[nodiscard]] Raster renderBoxPaint(const BoxPaint& box, float area_w, float area_h, uint32_t px_w, uint32_t px_h);
// A picture made bigger with each of its pixels a square (image-rendering: pixelated).
[[nodiscard]] Raster enlargedSquares(const Raster& from, uint32_t w, uint32_t h);
// A rounded rectangle with each corner its own: radii as in BoxPaint.
[[nodiscard]] Contours roundedRect(float x, float y, float w, float h, const float radii[4][2]);
// Corner radii scaled down together until adjacent ones fit along each side.
void fitRadii(float radii[4][2], float w, float h);
// Chromium's shading for inset, outset, groove and ridge.
[[nodiscard]] Color darker(Color c);
[[nodiscard]] Color lighter(Color c);

// A CSS gradient filling a box this size, at this many pixels.
[[nodiscard]] Raster renderGradient(const Gradient& gradient, float box_w, float box_h, uint32_t px_w, uint32_t px_h);

// An SVG's natural size, as its attributes give it: width and height, or the ratio of a
// viewBox, or neither.
struct SvgSize {
    std::optional<float> width, height;
    float ratio = 0;   // width over height, 0 if unknown
};
[[nodiscard]] SvgSize svgNaturalSize(const Node& svg);

// An <svg> element and what's in it, drawn at this size. `styles` is how the cascade left
// its elements (null: attributes only); `color` is what currentColor is, at the top.
// `natural`: drawn as an image, an SVG without a viewBox is stretched from its own size,
// as a bitmap would be.
// What a <use> pointing into another file (href="sprite.svg#icon") draws: the element,
// once that file is here (the embedder fetches and keeps it), else nothing.
using SvgUseResolver = std::function<const Node*(const std::string& href)>;
// What an <image href="..."> draws: its pixels for about `width` by `height` pixels on the
// canvas (an SVG file drawn near that size, its own shape kept; 0 by 0: its own size), or
// null while it isn't here.
using SvgImageResolver = std::function<std::shared_ptr<const Raster>(const std::string& href, uint32_t width, uint32_t height)>;
// What a <text> draws: its glyphs as a coverage mask (`scale` pixels to a px), how far it
// goes and how far its top is above the baseline (in px). The embedder has the fonts.
struct SvgTextRun {
    Raster mask;
    float advance = 0, ascent = 0;
};
using SvgTextResolver = std::function<std::optional<SvgTextRun>(const std::string& text, const std::string& font, float scale)>;
[[nodiscard]] Raster renderSvg(const Node& svg, uint32_t width, uint32_t height, const StyledDocument* styles, Color color,
                               const SvgSize* natural = nullptr, const SvgUseResolver* external = nullptr,
                               const SvgImageResolver* images = nullptr, const SvgTextResolver* texts = nullptr,
                               float pixel_ratio = 1);

// The first <svg> in a parsed SVG file.
[[nodiscard]] const Node* findSvgRoot(const Document& doc);

// An SVG file, parsed and styled once, drawn at whatever sizes it's asked for.
class SvgImage {
public:
    // How a bitmap's bytes become pixels (the embedder's decoder), or null if they don't.
    using Decoder = std::function<std::shared_ptr<const Raster>(const std::string& bytes, const std::string& content_type)>;
    // Null if it holds no <svg>. With a decoder, its <image>s of data: pictures are decoded
    // (a picture in an SVG shown as an image may only be one of its own, not fetched).
    [[nodiscard]] static std::shared_ptr<const SvgImage> parse(std::string_view text, const Decoder& decoder = nullptr);
    [[nodiscard]] const SvgSize& size() const noexcept { return size_; }
    // `texts`: its <text>s' glyphs (none drawn without).
    [[nodiscard]] Raster render(uint32_t width, uint32_t height, const SvgTextResolver* texts = nullptr) const;
    // Its element with this id (for a <use> elsewhere that points into it), or null.
    [[nodiscard]] const Node* elementById(std::string_view id) const;
    // Whether `bytes` look like SVG rather than a bitmap format.
    [[nodiscard]] static bool sniff(std::string_view bytes, std::string_view content_type, std::string_view url);

private:
    std::unique_ptr<Document> doc_;
    std::unique_ptr<StyledDocument> styles_;
    const Node* root_ = nullptr;
    SvgSize size_;
    std::map<std::string, std::shared_ptr<const Raster>> pictures_;   // its data: <image>s, by href
};

}  // namespace fbx::xweb
