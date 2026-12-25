#pragma once

#include <array>
#include <functional>

// Drawing what layout can't hand the compositor as rectangles and text: SVG, CSS
// gradients and masks, rasterized here on the CPU into RGBA images. Written by hand,
// like the parsers; nothing here touches the GPU, so it runs in the sandbox and in tests.

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "xweb/dom.h"
#include "xweb/style.h"

namespace fbx::xweb {

// Straight (not premultiplied) RGBA, rows top to bottom.
struct Raster {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
    bool tainted = false;   // another site's, not let read by the page's scripts
    [[nodiscard]] bool empty() const noexcept { return width == 0 || height == 0; }
};

// What one raster may cost; bigger ones are drawn smaller and stretched.
inline constexpr uint32_t kMaxRasterSide = 4096;
inline constexpr uint64_t kMaxRasterPixels = 4'000'000;

struct Point {
    float x = 0, y = 0;
};

// x' = a x + c y + e, y' = b x + d y + f, as SVG writes it.
struct Matrix {
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    [[nodiscard]] Point apply(Point p) const noexcept { return {a * p.x + c * p.y + e, b * p.x + d * p.y + f}; }
    // This after `first`.
    [[nodiscard]] Matrix after(const Matrix& first) const noexcept;
    [[nodiscard]] std::optional<Matrix> inverse() const noexcept;
    // How much it scales lengths, about.
    [[nodiscard]] float scale() const noexcept;
    static Matrix translate(float x, float y) noexcept { return {1, 0, 0, 1, x, y}; }
    static Matrix scaling(float x, float y) noexcept { return {x, 0, 0, y, 0, 0}; }
};

struct ColorStop {
    float offset = 0;   // 0 to 1, in order
    Color color;
};

// A gradient in its own coordinates, and how they map onto the canvas.
struct GradientPaint {
    enum class Kind { Linear, Radial, Conic } kind = Kind::Linear;
    enum class Spread { Pad, Repeat, Reflect } spread = Spread::Pad;
    float x1 = 0, y1 = 0, x2 = 1, y2 = 0;   // linear: from and to
    float cx = 0, cy = 0, r = 1, fx = 0, fy = 0;   // radial: end circle, and the focus
    float start_angle = 0;   // conic, radians clockwise from up, about (cx, cy)
    std::vector<ColorStop> stops;
    float period_start = 0, period_end = 1;   // what Repeat and Reflect repeat
    Matrix to_canvas;
    // The colour at a point in gradient coordinates.
    [[nodiscard]] Color at(Point p) const noexcept;
};

struct Paint {
    Color color;
    std::shared_ptr<const GradientPaint> gradient;   // instead of the colour
    float opacity = 1;
};

using Contours = std::vector<std::vector<Point>>;

// A 2D canvas's globalCompositeOperation, of the Porter-Duff kind (how much of what's drawn
// and of what's there is kept, by each other's alpha).
enum class CompositeOp : uint8_t {
    SourceOver, SourceIn, SourceOut, SourceAtop, DestinationOver, DestinationIn, DestinationOut, DestinationAtop, Xor, Copy
};

// An RGBA canvas that paths and images are composited onto, source over, with a clip.
class Canvas {
public:
    Canvas(uint32_t width, uint32_t height);
    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t height() const noexcept { return height_; }

    // Polygons in canvas pixels, filled antialiased by the non-zero or even-odd rule.
    void fill(const Contours& contours, bool even_odd, const Paint& paint);
    void fillRect(float x, float y, float w, float h, Color color, float radius = 0);
    // Stretched over the rectangle, bilinear; `tint` (if any) replaces its colour, keeping alpha.
    void drawRaster(const Raster& image, float x, float y, float w, float h, float opacity = 1, const Color* tint = nullptr);
    // Through a matrix from the image's pixels (0..width, 0..height) to the canvas: rotated,
    // scaled or skewed. Bilinear, with antialiased edges.
    void drawRaster(const Raster& image, const Matrix& to_canvas, float opacity = 1, const Color* tint = nullptr);
    // Another canvas the same size on top of this, faded, and through a coverage mask (if any).
    // Blended with what's here by `blend` (normal: source over).
    void composite(const Canvas& layer, float opacity, const Canvas* mask = nullptr, BlendMode blend = BlendMode::Normal);
    // Another canvas the same size combined with this by a Porter-Duff operator, over all of
    // it (source-in clears what the layer doesn't cover), through a coverage mask (if any).
    void composite(const Canvas& layer, CompositeOp op, const Canvas* mask = nullptr);
    // Coverage of these polygons, as a canvas whose alpha is it: for clip paths.
    static Canvas coverage(uint32_t width, uint32_t height, const Contours& contours, bool even_odd);
    // A mask from coverage values, one per pixel.
    static Canvas fromAlpha(uint32_t width, uint32_t height, const std::vector<float>& alpha);
    // The rectangle (x0, y0, x1, y1) all its alpha is in, and whether it's all of it there.
    struct Covered {
        std::array<int, 4> box{0, 0, 0, 0};
        bool whole = true;
    };
    [[nodiscard]] Covered covered() const;
    // Pixels set outright (no blending), for a 2D canvas's clearRect and image data;
    // the parts outside the canvas are left out.
    void clearRect(int x, int y, int w, int h);
    [[nodiscard]] Raster readRect(int x, int y, int w, int h) const;
    void writeRect(const Raster& image, int dx, int dy);

    // For SVG filters, each over the whole canvas: blurred about as a Gaussian of these
    // deviations, in pixels (three box blurs each way, as the spec allows); moved by whole
    // pixels; only its alpha kept (SourceAlpha); filled with one colour; and kept only where
    // `by` covers (operator in), or only where it doesn't (out).
    void gaussianBlur(float sx, float sy);
    void offset(int dx, int dy);
    void alphaOnly();
    void flood(Color color, float opacity);
    // Each colour (not premultiplied; `linear`: in linear light) through a 4x5 matrix, row by row.
    void colorMatrix(const std::array<float, 20>& m, bool linear);
    void keepWhere(const Canvas& by, bool inside);

    void setClip(float x, float y, float w, float h);
    void resetClip();
    [[nodiscard]] Raster toRaster() const;
    // Premultiplied RGBA, 0..1, row by row.
    [[nodiscard]] const std::vector<float>& pixels() const noexcept { return px_; }

private:
    void blendSpan(uint32_t y, uint32_t x0, uint32_t x1, const float* cover, const Paint& paint);
    uint32_t width_, height_;
    std::vector<float> px_;
    int clip_x0_, clip_y0_, clip_x1_, clip_y1_;
};

// Rounded corners cut out of an image's alpha (radii in its pixels), antialiased.
void roundCorners(Raster& image, float rx, float ry);
// CSS filter functions applied to an image, in order. `scale`: its pixels per CSS px
// (for blur radii).
void applyFilters(Raster& image, const std::vector<Filter>& filters, float scale);
// One colour through filters' colour functions (blur, of no single colour, left out).
[[nodiscard]] Color filterColor(Color c, const std::vector<Filter>& filters);
// The image redrawn at this many pixels (bilinear).
[[nodiscard]] Raster resampled(const Raster& image, uint32_t width, uint32_t height);

// Shapes, as polygons.
[[nodiscard]] Contours roundedRect(float x, float y, float w, float h, float rx, float ry);
[[nodiscard]] Contours ellipse(float cx, float cy, float rx, float ry, float scale);
// A polyline's stroke, as polygons to fill non-zero. `closed` joins its end to its start.
struct StrokeStyle {
    float width = 1;
    uint8_t cap = 0;    // butt, round, square
    uint8_t join = 0;   // miter, round, bevel
    float miter_limit = 4;
};
[[nodiscard]] Contours strokeOutline(const std::vector<Point>& line, bool closed, const StrokeStyle& style, float scale);
// SVG path data, flattened. Each contour says whether it was closed.
[[nodiscard]] std::vector<std::pair<std::vector<Point>, bool>> parsePathData(const std::string& d, float scale);
// A transform attribute's value.
[[nodiscard]] Matrix parseTransform(const std::string& text);
// Every point through the matrix.
[[nodiscard]] Contours transformed(const Contours& contours, const Matrix& m);

// What layout can't hand over as plain rectangles: a background with uneven corners,
// borders that are rounded, patterned, shaded or split diagonally, and shadows.
struct BoxPaint {
    enum class Part : uint8_t {
        Background, Border, OuterShadow, InsetShadow,
        Checkbox, Radio, SelectArrow,   // form controls, as Chromium draws them; `checked` says which way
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
                               const SvgImageResolver* images = nullptr, const SvgTextResolver* texts = nullptr);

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
