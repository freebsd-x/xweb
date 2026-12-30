// The CPU rasterizer, CSS gradients, SVG, and how style and layout hand them over.
// Against a real browser, see scripts/xweb-pixels.py.

#include <array>
#include <gtest/gtest.h>

#include <cmath>
#include <random>
#include <string>

#include "xweb/html_parser.h"
#include "xweb/layout.h"
#include "xweb/paint.h"
#include "xweb/raster_cache.h"
#include "xweb/style.h"

using namespace fbx::xweb;

namespace {

struct Px {
    int r, g, b, a;
    bool operator==(const Px&) const = default;
};

Px at(const Raster& r, uint32_t x, uint32_t y) {
    const uint8_t* p = r.rgba.data() + (static_cast<size_t>(y) * r.width + x) * 4;
    return {p[0], p[1], p[2], p[3]};
}

class FixedText : public TextMeasurer {
public:
    float width(std::string_view s, const FontSpec& f) override { return static_cast<float>(s.size()) * f.size / 2; }
    float ascent(const FontSpec& f) override { return f.size * 0.75f; }
    float descent(const FontSpec& f) override { return f.size * 0.25f; }
};

class Sizes : public ImageSizes {
public:
    std::optional<std::pair<float, float>> imageSize(const std::string& src) override {
        if (src == "a.png") return std::make_pair(10.0f, 20.0f);
        return std::nullopt;
    }
    std::optional<float> imageRatio(const std::string& src) override {
        if (src == "shape.svg") return 2.0f;
        return std::nullopt;
    }
};

const ComputedStyle* styleById(const Document& doc, const StyledDocument& styles, const std::string& id) {
    std::vector<const Node*> todo{doc.root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (const std::string* v = n->isElement() ? n->attr("id") : nullptr; v && *v == id) return styles.styleOf(n);
        todo.insert(todo.end(), n->children.begin(), n->children.end());
    }
    return nullptr;
}

Raster svgOf(const std::string& markup, uint32_t w, uint32_t h) {
    auto img = SvgImage::parse(markup);
    if (!img) return {};
    return img->render(w, h);
}

// ── Drawings kept ──

Raster sized(uint32_t w, uint32_t h) { return Raster{w, h, std::vector<uint8_t>(size_t{4} * w * h)}; }

// An animation's frames, each drawn for one paint, go once they've not been used for a
// while; what's on the screen stays, however long ago it was painted.
TEST(RasterCache, FramesOfAnAnimationGo) {
    RasterCache cache(32'000'000);
    RasterCache::Clock::time_point now{};
    for (uint32_t i = 0; i < 20; ++i) {
        cache.beginPaint(now);
        if (!cache.find("still")) cache.add("still", sized(10, 10), 1);
        cache.add("frame " + std::to_string(i), sized(100, 100), 2 + i);
        now += std::chrono::milliseconds(40);
    }
    EXPECT_EQ(cache.size(), 21u);
    const auto next = cache.sweep(now);
    ASSERT_TRUE(next);
    EXPECT_GT(*next, std::chrono::seconds(4));
    EXPECT_EQ(cache.size(), 21u);
    now += std::chrono::seconds(6);
    EXPECT_FALSE(cache.sweep(now));   // (nothing more to wait for)
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_EQ(cache.pixels(), 10'100u);
    now += std::chrono::hours(1);
    EXPECT_FALSE(cache.sweep(now));
    cache.beginPaint(now);
    ASSERT_TRUE(cache.find("frame 19"));
    EXPECT_EQ(cache.find("frame 19")->id, 21u);
    EXPECT_TRUE(cache.find("still"));
}

// One that has gone off the screen after several paints is kept, to scroll back to; so are
// a spinner's frames, which come round again.
TEST(RasterCache, WhatIsUsedAgainStays) {
    RasterCache cache(32'000'000);
    RasterCache::Clock::time_point now{};
    for (uint32_t i = 0; i < 400; ++i) {
        cache.beginPaint(now);
        if (i < 5 && !cache.find("scrolled off")) cache.add("scrolled off", sized(50, 50), 1000);
        const std::string turn = "turn " + std::to_string(i % 60);
        if (!cache.find(turn)) cache.add(turn, sized(32, 32), 1 + i);
        EXPECT_EQ(cache.find(turn)->id, 1 + i % 60);
        (void)cache.sweep(now);
        now += std::chrono::milliseconds(50);
    }
    (void)cache.sweep(now + std::chrono::minutes(1));
    EXPECT_EQ(cache.size(), 61u);
}

// Many big ones used once don't wait for it; never the paint's own, nor the last one's.
TEST(RasterCache, BigOnesGoSooner) {
    RasterCache cache(32'000'000);
    const RasterCache::Clock::time_point now{};
    for (uint32_t i = 0; i < 30; ++i) {
        cache.beginPaint(now);
        cache.add("a" + std::to_string(i), sized(1000, 500), 2 * i + 1);
        cache.add("b" + std::to_string(i), sized(1000, 500), 2 * i + 2);
        EXPECT_LE(cache.pixels(), RasterCache::kMaxPassingPixels + 2'000'000);
        EXPECT_TRUE(cache.find("a" + std::to_string(i)));
    }
    cache.beginPaint(now);
    EXPECT_TRUE(cache.find("a29"));
    EXPECT_TRUE(cache.find("b29"));
    EXPECT_FALSE(cache.find("a0"));
}

// What a paint has been given is good till the next, however much it adds past both limits.
TEST(RasterCache, ThisPaintsStayPut) {
    RasterCache cache(1'000'000);
    RasterCache::Clock::time_point now{};
    cache.beginPaint(now);
    cache.add("before", sized(100, 100), 1);
    cache.beginPaint(now += std::chrono::seconds(20));
    const RasterCache::Entry* before = cache.find("before");
    const RasterCache::Entry* first = &cache.add("first", sized(1000, 500), 2);
    const uint8_t *pixels = first->raster.rgba.data(), *earlier = before->raster.rgba.data();
    for (uint32_t i = 0; i < 40; ++i) cache.add("more " + std::to_string(i), sized(1000, 500), 3 + i);
    EXPECT_GT(cache.pixels(), 2 * RasterCache::kMaxPassingPixels);
    EXPECT_EQ(cache.find("first"), first);
    EXPECT_EQ(cache.find("before"), before);
    EXPECT_EQ(first->raster.rgba.data(), pixels);
    EXPECT_EQ(before->raster.rgba.data(), earlier);
    EXPECT_EQ(first->id, 2u);
    // All of it on the screen: nothing goes, and nothing asks to be woken for.
    EXPECT_FALSE(cache.sweep(now + std::chrono::seconds(6)));
    EXPECT_EQ(cache.size(), 42u);
    EXPECT_FALSE(cache.sweep(now + std::chrono::seconds(60)));
}

// The budget for all: the longest unused first, though a paint that uses more keeps them all.
TEST(RasterCache, StaysInItsBudget) {
    RasterCache cache(1'000'000);
    RasterCache::Clock::time_point now{};
    for (int paint = 0; paint < 2; ++paint) {
        cache.beginPaint(now);
        for (uint32_t i = 0; i < 4; ++i)
            if (!cache.find(std::to_string(i))) cache.add(std::to_string(i), sized(1000, 500), 1 + i);
        EXPECT_EQ(cache.size(), 4u);
    }
    cache.beginPaint(now);
    EXPECT_TRUE(cache.find("0"));
    cache.add("new", sized(1000, 500), 9);
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_TRUE(cache.find("0"));
    cache.clear();
    EXPECT_EQ(cache.pixels(), 0u);
}

}  // namespace

TEST(Raster, FillsASquareExactly) {
    Canvas c(10, 10);
    Paint p;
    p.color = {255, 0, 0, 255};
    c.fill({{{2, 2}, {8, 2}, {8, 8}, {2, 8}}}, false, p);
    const Raster r = c.toRaster();
    EXPECT_EQ(at(r, 5, 5).a, 255);
    EXPECT_EQ(at(r, 2, 2).r, 255);
    EXPECT_EQ(at(r, 1, 5).a, 0);
    EXPECT_EQ(at(r, 8, 5).a, 0);
}

TEST(Raster, HalfCoveredPixelsAreHalf) {
    Canvas c(4, 4);
    Paint p;
    p.color = {0, 0, 0, 255};
    c.fill({{{0, 0}, {1.5f, 0}, {1.5f, 4}, {0, 4}}}, false, p);
    const Raster r = c.toRaster();
    EXPECT_NEAR(at(r, 1, 1).a, 128, 3);
    EXPECT_EQ(at(r, 0, 1).a, 255);
}

TEST(Raster, EvenOddLeavesTheHole) {
    Canvas c(20, 20);
    Paint p;
    p.color = {0, 0, 255, 255};
    const Contours two = {{{0, 0}, {20, 0}, {20, 20}, {0, 20}}, {{5, 5}, {15, 5}, {15, 15}, {5, 15}}};
    c.fill(two, true, p);
    EXPECT_EQ(at(c.toRaster(), 10, 10).a, 0);
    Canvas d(20, 20);
    d.fill(two, false, p);
    EXPECT_EQ(at(d.toRaster(), 10, 10).a, 255);   // same direction: non-zero fills it
}

TEST(Raster, CircleAreaComesOutRight) {
    Canvas c(40, 40);
    Paint p;
    p.color = {0, 0, 0, 255};
    c.fill(ellipse(20, 20, 3, 3, 1), false, p);
    double area = 0;
    const auto& px = c.pixels();
    for (size_t i = 3; i < px.size(); i += 4) area += px[i];
    EXPECT_NEAR(area, 3.14159 * 9, 0.4);
}

TEST(Raster, PathDataCommands) {
    // Relative, implicit repeats, compact numbers, arcs and closes.
    const auto paths = parsePathData("m10 10h10v10h-10z M0 0l5.5.5-1-1 a5 5 0 0 1 10 0", 1);
    ASSERT_EQ(paths.size(), 2u);
    EXPECT_TRUE(paths[0].second);
    EXPECT_EQ(paths[0].first.size(), 4u);
    EXPECT_FLOAT_EQ(paths[0].first[2].x, 20);
    EXPECT_FLOAT_EQ(paths[0].first[2].y, 20);
    EXPECT_FLOAT_EQ(paths[1].first[1].x, 5.5f);
    EXPECT_FLOAT_EQ(paths[1].first[1].y, 0.5f);
    EXPECT_NEAR(paths[1].first.back().x, 14.5f, 1e-3);
    // Garbage ends the path where it starts, keeping what came before.
    const auto partial = parsePathData("M0 0 L10 10 L oops 20", 1);
    ASSERT_EQ(partial.size(), 1u);
    EXPECT_EQ(partial[0].first.size(), 2u);
}

TEST(Raster, Transforms) {
    const Matrix m = parseTransform("translate(10 20) scale(2)");
    const Point p = m.apply({1, 1});
    EXPECT_FLOAT_EQ(p.x, 12);
    EXPECT_FLOAT_EQ(p.y, 22);
    const Point q = parseTransform("rotate(90 5 5)").apply({10, 5});
    EXPECT_NEAR(q.x, 5, 1e-4);
    EXPECT_NEAR(q.y, 10, 1e-4);
    // An error anywhere means no transform at all.
    EXPECT_FLOAT_EQ(parseTransform("scale(2) bogus(1)").a, 1);
}

TEST(Raster, StrokeOutlineCoversTheLine) {
    Canvas c(20, 20);
    Paint p;
    p.color = {0, 0, 0, 255};
    StrokeStyle s;
    s.width = 4;
    c.fill(strokeOutline({{2, 10}, {18, 10}}, false, s, 1), false, p);
    const Raster r = c.toRaster();
    EXPECT_EQ(at(r, 10, 9).a, 255);
    EXPECT_EQ(at(r, 10, 11).a, 255);
    EXPECT_EQ(at(r, 10, 13).a, 0);
    EXPECT_EQ(at(r, 1, 10).a, 0);   // butt caps stop at the ends
}

TEST(Gradient, LinearEndsAndMiddle) {
    Gradient g;
    g.angle = 90;   // to the right
    g.stops = {{{255, 0, 0, 255}}, {{0, 0, 255, 255}}};
    const Raster r = renderGradient(g, 100, 10, 100, 10);
    EXPECT_GT(at(r, 0, 5).r, 250);
    EXPECT_GT(at(r, 99, 5).b, 250);
    EXPECT_NEAR(at(r, 50, 5).r, 125, 4);
    EXPECT_NEAR(at(r, 50, 5).b, 128, 4);
}

TEST(Gradient, HardStopsAndRepeating) {
    Gradient g;   // to bottom, red to 50% then blue
    GradientStop a{{255, 0, 0, 255}, true, Length::percentage(50)};
    GradientStop b{{0, 0, 255, 255}, true, Length::percentage(50)};
    g.stops = {a, b};
    const Raster r = renderGradient(g, 10, 100, 10, 100);
    EXPECT_EQ(at(r, 5, 40).r, 255);
    EXPECT_EQ(at(r, 5, 60).b, 255);

    Gradient rep;
    rep.repeating = true;
    rep.angle = 90;
    rep.stops = {{{0, 0, 0, 255}, true, Length::pixels(0)}, {{0, 0, 0, 255}, true, Length::pixels(10)},
                 {{255, 255, 255, 255}, true, Length::pixels(10)}, {{255, 255, 255, 255}, true, Length::pixels(20)}};
    const Raster s = renderGradient(rep, 100, 4, 100, 4);
    EXPECT_EQ(at(s, 5, 1).r, 0);
    EXPECT_EQ(at(s, 15, 1).r, 255);
    EXPECT_EQ(at(s, 45, 1).r, 0);
    EXPECT_EQ(at(s, 55, 1).r, 255);
}

TEST(Gradient, HintsSayWhereHalfwayFalls) {
    const auto at = [](const std::string& css, uint32_t x) {
        const auto doc = parseHtml("<div id=a style='background:" + css + "'></div>");
        const StyledDocument styles(*doc, {800, 600});
        const ComputedStyle& a = *styleById(*doc, styles, "a");
        if (!a.background_layers || a.background_layers->images.empty() || !a.background_layers->images[0].gradient) return -1;
        return static_cast<int>(renderGradient(*a.background_layers->images[0].gradient, 100, 1, 100, 1).rgba[x * 4]);
    };
    EXPECT_NEAR(128, at("linear-gradient(to right, black, 20%, white)", 20), 4);
    EXPECT_NEAR(64, at("linear-gradient(to right, black, 80%, white)", 64), 8);
    EXPECT_NEAR(128, at("linear-gradient(to right, black, 50%, white)", 50), 3);
    EXPECT_NEAR(255, at("linear-gradient(to right, black, 0%, white)", 5), 1);
    EXPECT_NEAR(0, at("linear-gradient(to right, black, 100%, white)", 95), 1);
    EXPECT_EQ(-1, at("linear-gradient(to right, 20%, black, white)", 0));
    EXPECT_EQ(-1, at("linear-gradient(to right, black, 20%, 30%, white)", 0));
}

TEST(Gradient, TransparentFadesInPremultiplied) {
    // Red to transparent mustn't go through grey.
    Gradient g;
    g.angle = 90;
    g.stops = {{{255, 0, 0, 255}}, {{0, 0, 0, 0}}};
    const Raster r = renderGradient(g, 100, 2, 100, 2);
    const Px mid = at(r, 50, 0);
    EXPECT_GT(mid.r, 250);
    EXPECT_NEAR(mid.a, 128, 4);
}

TEST(Gradient, RadialCentreAndEdge) {
    Gradient g;
    g.kind = Gradient::Kind::Radial;
    g.circle = true;
    g.extent = Gradient::Extent::ClosestSide;
    g.stops = {{{255, 255, 255, 255}}, {{0, 0, 0, 255}}};
    const Raster r = renderGradient(g, 100, 100, 100, 100);
    EXPECT_GT(at(r, 50, 50).r, 245);
    EXPECT_LT(at(r, 50, 1).r, 10);
    EXPECT_LT(at(r, 1, 1).r, 10);   // past the end: the last colour
}

TEST(Style, BackgroundShorthandLayers) {
    const auto doc = parseHtml("<style>#a{background:url(x.png) no-repeat right 10px top / 50% auto, linear-gradient(red, blue) content-box, #123}"
                               "#b{background-image:url(y.png),none;background-repeat:repeat-x;background-position:center}</style>"
                               "<div id=a></div><div id=b></div>");
    const StyledDocument styles(*doc, {800, 600});
    const ComputedStyle* a = styleById(*doc, styles, "a");
    ASSERT_TRUE(a && a->background_layers);
    const BackgroundLayers& la = *a->background_layers;
    ASSERT_EQ(la.images.size(), 3u);   // the colour is a layer of its own, with no image
    EXPECT_TRUE(la.images[2].none());
    EXPECT_EQ(la.images[0].url, "x.png");
    ASSERT_TRUE(la.images[1].gradient);
    EXPECT_EQ(la.images[1].gradient->stops.size(), 2u);
    EXPECT_FALSE(la.repeats[0].first);
    EXPECT_FLOAT_EQ(la.positions[0].first.percent, 100);
    EXPECT_FLOAT_EQ(la.positions[0].first.px, -10);
    EXPECT_FLOAT_EQ(la.sizes[0].width.percent, 50);
    EXPECT_TRUE(la.sizes[0].height.is_auto);
    EXPECT_EQ(la.origins[1], BackgroundBox::Content);
    EXPECT_EQ(a->background, (Color{0x11, 0x22, 0x33, 255}));

    const ComputedStyle* b = styleById(*doc, styles, "b");
    ASSERT_TRUE(b && b->background_layers);
    EXPECT_EQ(b->background_layers->images.size(), 2u);
    EXPECT_TRUE(b->background_layers->repeats[0].first);
    EXPECT_FALSE(b->background_layers->repeats[0].second);
    EXPECT_FLOAT_EQ(b->background_layers->positions[0].second.percent, 50);
}

TEST(Style, GradientSyntax) {
    const auto doc = parseHtml("<style>#a{background:linear-gradient(to top left,red,blue)}"
                               "#b{background:radial-gradient(circle closest-side at 20% 30px,red,blue 40%,green)}"
                               "#c{background:conic-gradient(from 45deg,red,blue)}"
                               "#d{background:-webkit-linear-gradient(top,red,blue)}"
                               "#e{background:linear-gradient(red 10% 20%,blue)}</style>"
                               "<div id=a></div><div id=b></div><div id=c></div><div id=d></div><div id=e></div>");
    const StyledDocument styles(*doc, {800, 600});
    const auto g = [&](const char* id) { return styleById(*doc, styles, id)->background_layers->images[0].gradient; };
    EXPECT_EQ(g("a")->to_x, -1);
    EXPECT_EQ(g("a")->to_y, -1);
    EXPECT_TRUE(g("b")->circle);
    EXPECT_EQ(g("b")->extent, Gradient::Extent::ClosestSide);
    EXPECT_FLOAT_EQ(g("b")->center_x.percent, 20);
    EXPECT_FLOAT_EQ(g("b")->center_y.px, 30);
    EXPECT_EQ(g("c")->kind, Gradient::Kind::Conic);
    EXPECT_FLOAT_EQ(g("c")->from, 45);
    EXPECT_EQ(g("d")->to_y, 1);   // the prefixed form says where it starts: from the top
    EXPECT_EQ(g("e")->stops.size(), 3u);   // a stop with two positions is two
}

TEST(Style, SheetUrlsAreRelativeToTheSheet) {
    const auto doc = parseHtml("<link rel=stylesheet href='https://a.example/css/site.css'><div id=a></div>");
    const StyledDocument styles(*doc, {800, 600}, [](const std::string&) { return std::string("#a{background:url(../img/bg.png)}"); });
    const ComputedStyle* a = styleById(*doc, styles, "a");
    ASSERT_TRUE(a && a->background_layers);
    EXPECT_EQ(a->background_layers->images[0].url, "https://a.example/img/bg.png");
}

TEST(Style, SvgPresentationAttributesAndCss) {
    const auto doc = parseHtml("<style>.c{fill:currentColor} #p2{stroke:red}</style>"
                               "<svg id=s class=c style='color:#00f'><path id=p1 fill='#0f0' d='M0 0'/><path id=p2 stroke-width=3 d='M0 0'/></svg>");
    const StyledDocument styles(*doc, {800, 600});
    const ComputedStyle* s = styleById(*doc, styles, "s");
    const ComputedStyle* p1 = styleById(*doc, styles, "p1");
    const ComputedStyle* p2 = styleById(*doc, styles, "p2");
    ASSERT_TRUE(s && p1 && p2);
    EXPECT_EQ(s->fill.kind, SvgPaint::Kind::CurrentColor);
    EXPECT_TRUE(s->svg_set & kSetFill);
    EXPECT_EQ(p1->fill.kind, SvgPaint::Kind::Color);
    EXPECT_EQ(p1->fill.color, (Color{0, 255, 0, 255}));
    EXPECT_EQ(p2->fill.kind, SvgPaint::Kind::CurrentColor);   // inherited
    EXPECT_FALSE(p2->svg_set & kSetFill);
    EXPECT_EQ(p2->stroke.kind, SvgPaint::Kind::Color);
    EXPECT_FLOAT_EQ(p2->stroke_width, 3);
}

TEST(Svg, ShapesViewBoxAndCurrentColor) {
    const Raster r = svgOf("<svg viewBox='0 0 10 10'><rect x='0' y='0' width='5' height='10' fill='red'/>"
                           "<circle cx='7.5' cy='5' r='2' fill='currentColor'/></svg>", 20, 20);
    ASSERT_EQ(r.width, 20u);
    EXPECT_EQ(at(r, 4, 10).r, 255);
    EXPECT_EQ(at(r, 10, 10).a, 0);
    EXPECT_EQ(at(r, 15, 10).a, 255);   // the circle, in black: no colour was given
    EXPECT_EQ(at(r, 15, 10).r, 0);
}

// A filter works on what's drawn and as far as it reaches; one that makes something
// everywhere still does, and one kept by what's drawn (a flood `in` it) only there.
TEST(Paint, SvgFiltersReach) {
    const auto with = [](const char* filter) {
        return svgOf(std::string("<svg xmlns='http://www.w3.org/2000/svg' width='200' height='100'><defs><filter id='f'>") + filter +
                         "</filter></defs><rect x='20' y='20' width='10' height='10' fill='#00f' filter='url(#f)'/><rect x='150' y='50' width='10' height='10' fill='#0f0'/></svg>",
                     200, 100);
    };
    Raster r = with("<feDropShadow dx='30' dy='40' stdDeviation='0' flood-color='#f00'/>");
    EXPECT_EQ(at(r, 25, 25), (Px{0, 0, 255, 255}));
    EXPECT_EQ(at(r, 55, 65), (Px{255, 0, 0, 255}));   // (far from what's drawn)
    EXPECT_EQ(at(r, 45, 65).a, 0);
    EXPECT_EQ(at(r, 155, 55), (Px{0, 255, 0, 255}));
    r = with("<feGaussianBlur stdDeviation='4'/>");
    EXPECT_GT(at(r, 25, 12).a, 0);
    EXPECT_GT(at(r, 17, 25).a, 0);
    EXPECT_EQ(at(r, 60, 25).a, 0);
    r = with("<feFlood flood-color='#f00' result='x'/><feMerge><feMergeNode in='x'/><feMergeNode in='SourceGraphic'/></feMerge>");
    EXPECT_EQ(at(r, 190, 5), (Px{255, 0, 0, 255}));
    EXPECT_EQ(at(r, 25, 25), (Px{0, 0, 255, 255}));
    r = with("<feFlood flood-color='#f00'/><feComposite in2='SourceAlpha' operator='in'/><feOffset dx='5'/>");
    EXPECT_EQ(at(r, 32, 25), (Px{255, 0, 0, 255}));
    EXPECT_EQ(at(r, 190, 5).a, 0);
    r = with("<feColorMatrix values='1 0 0 0 0  0 1 0 0 0  0 0 1 0 0  0 0 0 1 .5'/>");
    EXPECT_NEAR(at(r, 190, 5).a, 128, 1);
    r = with("<feOffset dx='-60'/><feOffset dx='60'/>");   // (off the edge and back: gone)
    EXPECT_EQ(at(r, 25, 25).a, 0);
}

// An image's own opacity on its <svg> fades all of it (htmx.org's topo.svg at .022).
TEST(Svg, OpacityOnTheImagesOwnSvg) {
    const Raster faded = svgOf("<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10' opacity='.5'>"
                               "<rect width='10' height='10' fill='#fff'/><rect width='5' height='10' fill='#fff'/></svg>", 10, 10);
    ASSERT_FALSE(faded.empty());
    EXPECT_NEAR(at(faded, 2, 5).a, 128, 2);   // (the two rects faded together, not each on its own)
    EXPECT_NEAR(at(faded, 7, 5).a, 128, 2);
    const Raster gone = svgOf("<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4' opacity='0'><rect width='4' height='4'/></svg>", 4, 4);
    ASSERT_FALSE(gone.empty());
    EXPECT_EQ(at(gone, 2, 2).a, 0);
}

TEST(Svg, UseInheritsFromTheUse) {
    // The symbol's path has no fill of its own: it takes the <use>'s, not its parent's.
    const Raster r = svgOf("<svg width='10' height='10'><defs fill='red'><symbol id='s' viewBox='0 0 1 1'><rect width='1' height='1'/></symbol></defs>"
                           "<use href='#s' fill='#00f' width='10' height='10'/></svg>", 10, 10);
    EXPECT_EQ(at(r, 5, 5).b, 255);
    EXPECT_EQ(at(r, 5, 5).r, 0);
}

TEST(Svg, UseOfAnotherFileThroughTheResolver) {
    // namu.wiki's icons: <svg viewBox><use href="fa.svg#icon"/></svg>, the file fetched
    // by the embedder. Nothing until it's here; then its element, in the <use>'s colour.
    const auto sprite = SvgImage::parse("<svg xmlns='http://www.w3.org/2000/svg' id='icon' viewBox='0 0 10 10'><rect width='10' height='10' fill='currentColor'/></svg>");
    ASSERT_TRUE(sprite);
    const auto doc = parseHtml("<svg viewBox='0 0 10 10' width='10' height='10'><use href='/fa.svg#icon'/></svg>");
    const Node& svg = *doc->body()->children[0];
    std::string asked;
    const SvgUseResolver none = [&](const std::string& href) -> const Node* { asked = href; return nullptr; };
    EXPECT_EQ(at(renderSvg(svg, 10, 10, nullptr, {0, 128, 0, 255}, nullptr, &none), 5, 5).a, 0);
    EXPECT_EQ(asked, "/fa.svg#icon");
    const SvgUseResolver here = [&](const std::string& href) -> const Node* {
        return href == "/fa.svg#icon" ? sprite->elementById("icon") : nullptr;
    };
    const Raster r = renderSvg(svg, 10, 10, nullptr, {0, 128, 0, 255}, nullptr, &here);
    EXPECT_EQ(at(r, 5, 5).a, 255);
    EXPECT_EQ(at(r, 5, 5).g, 128);
}

TEST(Svg, ImageThroughTheResolver) {
    // yes24.com's logo: <svg><image xlink:href="logo.svg" width height/></svg>. Nothing
    // until the embedder has it; then its pixels in the box, its shape kept (meet: a 2:1
    // picture in a 20 by 20 box is 20 by 10, in the middle).
    const auto doc = parseHtml("<svg viewBox='0 0 20 20' width='20' height='20'><image xlink:href='/a.png' x='0' y='0' width='20' height='20'/></svg>");
    const Node& svg = *doc->body()->children[0];
    std::string asked;
    const SvgImageResolver none = [&](const std::string& href, uint32_t, uint32_t) -> std::shared_ptr<const Raster> {
        asked = href;
        return nullptr;
    };
    EXPECT_EQ(at(renderSvg(svg, 20, 20, nullptr, {}, nullptr, nullptr, &none), 10, 10).a, 0);
    EXPECT_EQ(asked, "/a.png");
    auto red = std::make_shared<Raster>();
    red->width = 4;
    red->height = 2;
    for (int i = 0; i < 8; ++i) red->rgba.insert(red->rgba.end(), {200, 0, 0, 255});
    const SvgImageResolver here = [&](const std::string& href, uint32_t, uint32_t) -> std::shared_ptr<const Raster> {
        return href == "/a.png" ? red : nullptr;
    };
    const Raster r = renderSvg(svg, 20, 20, nullptr, {}, nullptr, nullptr, &here);
    EXPECT_EQ(at(r, 10, 10).r, 200);
    EXPECT_EQ(at(r, 10, 10).a, 255);
    EXPECT_EQ(at(r, 10, 2).a, 0);    // above it: the box's top quarter is empty
    EXPECT_EQ(at(r, 10, 17).a, 0);   // and below
    // preserveAspectRatio none: stretched over the whole box.
    const auto doc2 = parseHtml("<svg viewBox='0 0 20 20' width='20' height='20'><image href='/a.png' width='20' height='20' preserveAspectRatio='none'/></svg>");
    EXPECT_EQ(at(renderSvg(*doc2->body()->children[0], 20, 20, nullptr, {}, nullptr, nullptr, &here), 10, 2).r, 200);
}

TEST(Svg, TextThroughTheResolver) {
    // kyobobook.co.kr's tabs: <text x y dy=".5em" text-anchor="end" fill>. The embedder's
    // glyphs (here a 10 by 10 block, 10 wide, 8 above the baseline), in the fill, placed
    // by the anchor; the font as the attributes say where no rule does.
    const auto doc = parseHtml("<svg viewBox='0 0 40 20' width='40' height='20'><text x='30' y='10' dy='.5em' font-size='20' "
                               "font-weight='bold' text-anchor='end' fill='#ff0000'>Hi</text></svg>");
    const Node& svg = *doc->body()->children[0];
    std::string asked_text, asked_font;
    const SvgTextResolver block = [&](const std::string& text, const std::string& font, float scale) -> std::optional<SvgTextRun> {
        asked_text = text;
        asked_font = font;
        SvgTextRun r;
        r.mask.width = r.mask.height = static_cast<uint32_t>(10 * scale);
        r.mask.rgba.assign(static_cast<size_t>(r.mask.width) * r.mask.height * 4, 255);
        r.advance = 10;
        r.ascent = 8;
        return r;
    };
    const Raster r = renderSvg(svg, 40, 20, nullptr, {}, nullptr, nullptr, nullptr, &block);
    EXPECT_EQ(asked_text, "Hi");
    EXPECT_EQ(asked_font, "700 20px sans-serif");
    // Baseline at 10 + 0.5em = 20; the block from 12 to 22 down, from 20 (30 - 10) to 30 across.
    EXPECT_EQ(at(r, 25, 15).r, 255);
    EXPECT_EQ(at(r, 25, 15).g, 0);
    EXPECT_EQ(at(r, 15, 15).a, 0);   // left of it: the anchor moved it to end at 30
    EXPECT_EQ(at(r, 35, 15).a, 0);
}

// Text on a <textPath>: each character where it falls along the path, turned with it
// (MDN's mandala, text round circles, wasn't drawn). Here a path straight down: the
// characters go down it, the first at the top.
TEST(Svg, TextAlongAPath) {
    const auto doc = parseHtml("<svg viewBox='0 0 40 100' width='40' height='100'><defs><path id='p' d='M20,0 L20,100'/></defs>"
                               "<text fill='#ff0000' font-size='10'><textPath href='#p'>ab<tspan fill='#00ff00'>c</tspan></textPath></text></svg>");
    const Node& svg = *doc->body()->children[0];
    std::string asked;
    const SvgTextResolver block = [&](const std::string& text, const std::string&, float scale) -> std::optional<SvgTextRun> {
        asked += text;
        SvgTextRun r;
        r.mask.width = r.mask.height = static_cast<uint32_t>(10 * scale);
        r.mask.rgba.assign(static_cast<size_t>(r.mask.width) * r.mask.height * 4, 255);
        r.advance = 10;
        r.ascent = 8;
        return r;
    };
    const Raster r = renderSvg(svg, 40, 100, nullptr, {}, nullptr, nullptr, nullptr, &block);
    EXPECT_EQ(asked, "abc");   // a character at a time
    // Turned a quarter clockwise, tops to the right: each 10 down the path, from 2 left of
    // it (below its baseline) to 8 right (above).
    EXPECT_EQ(at(r, 24, 5).r, 255);    // a
    EXPECT_EQ(at(r, 24, 15).r, 255);   // b
    EXPECT_EQ(at(r, 24, 25).g, 255);   // c, in the tspan's green
    EXPECT_EQ(at(r, 24, 25).r, 0);
    EXPECT_EQ(at(r, 24, 45).a, 0);     // past the text
    EXPECT_EQ(at(r, 12, 15).a, 0);     // beside it
}

TEST(Svg, StyleSheetInsideTheFile) {
    const Raster r = svgOf("<svg width='10' height='10'><style>.x{fill:#0f0}</style><rect class='x' width='10' height='10' fill='red'/></svg>", 10, 10);
    EXPECT_EQ(at(r, 5, 5).g, 255);
    EXPECT_EQ(at(r, 5, 5).r, 0);
}

TEST(Svg, GradientFillAndClipPath) {
    const Raster r = svgOf("<svg width='100' height='10'><defs><linearGradient id='g'><stop offset='0' stop-color='#000'/><stop offset='1' stop-color='#fff'/></linearGradient>"
                           "<clipPath id='c'><rect width='50' height='10'/></clipPath></defs>"
                           "<rect width='100' height='10' fill='url(#g)' clip-path='url(#c)'/></svg>", 100, 10);
    EXPECT_LT(at(r, 2, 5).r, 10);
    EXPECT_NEAR(at(r, 40, 5).r, 103, 6);
    EXPECT_EQ(at(r, 75, 5).a, 0);   // clipped away
}

// Colour and opacity mixed apart, as SVG has it: purple on the way from red to a blue that
// can't be seen, not red (the numbers are Chromium's).
TEST(Svg, GradientsMixColourAndOpacityApart) {
    const Raster r = svgOf("<svg width='100' height='10'><linearGradient id='g'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f' stop-opacity='0'/></linearGradient>"
                           "<rect width='100' height='10' fill='url(#g)'/></svg>", 100, 10);
    EXPECT_NEAR(at(r, 25, 5).r, 189, 3);
    EXPECT_NEAR(at(r, 25, 5).b, 64, 3);
    EXPECT_NEAR(at(r, 25, 5).a, 190, 3);
    EXPECT_NEAR(at(r, 75, 5).b, 193, 3);
}

TEST(Svg, Masks) {
    const Raster r = svgOf("<svg width='90' height='10'>"
                           "<mask id='l'><rect width='30' height='10' fill='white'/><rect x='30' width='30' height='10' fill='#808080'/></mask>"
                           "<mask id='a' style='mask-type:alpha'><rect width='30' height='10' fill='black'/></mask>"
                           "<mask id='self'><rect width='90' height='10' fill='white' mask='url(#self)'/></mask>"
                           "<g mask='url(#l)'><rect width='90' height='5' fill='red'/></g>"
                           "<rect y='5' width='90' height='5' fill='blue' mask='url(#a)'/>"
                           "<rect x='80' width='10' height='10' fill='lime' mask='url(#self)'/></svg>", 90, 10);
    EXPECT_EQ(at(r, 10, 2).a, 255);
    EXPECT_NEAR(at(r, 45, 2).a, 128, 2);
    EXPECT_EQ(at(r, 70, 2).a, 0);
    EXPECT_EQ(at(r, 10, 7).a, 255);
    EXPECT_EQ(at(r, 45, 7).a, 0);
    EXPECT_EQ(at(r, 85, 5).g, 255);
}

// mix-blend-mode: each blended over the red behind it as CSS Compositing says, and
// over nothing as it is (freebsd.org's beastie: highlights screened over its red).
TEST(Svg, BlendModes) {
    const Raster r = svgOf("<svg width='50' height='10'><rect width='40' height='10' fill='#f00'/>"
                           "<rect width='10' height='10' fill='#808080' style='mix-blend-mode:screen'/>"
                           "<rect x='10' width='10' height='10' fill='#808080' style='mix-blend-mode:multiply'/>"
                           "<g style='mix-blend-mode:difference'><rect x='20' width='10' height='10' fill='#fff'/></g>"
                           "<rect x='30' width='10' height='10' fill='#fff' mix-blend-mode='luminosity'/>"
                           "<rect x='40' width='10' height='10' fill='#808080' style='mix-blend-mode:screen'/></svg>", 50, 10);
    const auto rgb = [&](int x) { const auto c = at(r, x, 5); return std::array<int, 4>{c.r, c.g, c.b, c.a}; };
    EXPECT_EQ(rgb(5)[0], 255);   // screen: red stays, the grey lifts the rest
    EXPECT_NEAR(rgb(5)[1], 128, 2);
    EXPECT_NEAR(rgb(15)[0], 128, 2);   // multiply: darker red
    EXPECT_EQ(rgb(15)[1], 0);
    EXPECT_EQ(rgb(25)[0], 0);   // difference with white: cyan
    EXPECT_EQ(rgb(25)[1], 255);
    EXPECT_EQ(rgb(25)[2], 255);
    EXPECT_EQ(rgb(35)[0], 255);   // luminosity of white: white
    EXPECT_EQ(rgb(35)[1], 255);
    EXPECT_NEAR(rgb(45)[0], 128, 2);   // over nothing: itself
    EXPECT_EQ(rgb(45)[3], 255);
}

// filter: a Gaussian blur spreads a shape past its edge; a drop shadow (offset, flood,
// composite in, merge under the shape) lands beside it; one we don't do draws plainly.
TEST(Svg, Filters) {
    const Raster r = svgOf("<svg width='120' height='40'><defs>"
                           "<filter id='b'><feGaussianBlur stdDeviation='3'/></filter>"
                           "<filter id='s'><feOffset in='SourceAlpha' dx='6' dy='0' result='o'/><feFlood flood-color='#00f'/>"
                           "<feComposite in2='o' operator='in'/><feMerge><feMergeNode/><feMergeNode in='SourceGraphic'/></feMerge></filter>"
                           "<filter id='x'><feTurbulence/></filter></defs>"
                           "<rect x='10' y='10' width='20' height='20' fill='#f00' filter='url(#b)'/>"
                           "<rect x='50' y='10' width='20' height='20' fill='#f00' filter='url(#s)'/>"
                           "<rect x='90' y='10' width='20' height='20' fill='#0f0' filter='url(#x)'/></svg>", 120, 40);
    EXPECT_GT(at(r, 8, 20).a, 20);    // blurred out past its left edge
    EXPECT_LT(at(r, 8, 20).a, 200);
    EXPECT_LT(at(r, 11, 20).a, 250);  // and softened inside it
    EXPECT_EQ(at(r, 20, 20).r, 255);  // its middle still red
    EXPECT_EQ(at(r, 60, 20).r, 255);  // the shape, over its shadow
    EXPECT_EQ(at(r, 73, 20).b, 255);  // the blue shadow, 6px to the right
    EXPECT_EQ(at(r, 73, 20).r, 0);
    EXPECT_EQ(at(r, 77, 20).a, 0);
    EXPECT_EQ(at(r, 100, 20).g, 255); // not done: drawn as it is
}

// The shadow Figma writes (alpha made hard, offset, blurred, cut from under the shape, its
// colour by a matrix, blended under it), as comic.naver.com's round buttons have.
TEST(Svg, ColorMatrixAndBlendFilters) {
    const Raster r = svgOf("<svg width='160' height='40'><defs>"
                           "<filter id='f' color-interpolation-filters='sRGB'><feFlood flood-opacity='0' result='bg'/>"
                           "<feColorMatrix in='SourceAlpha' values='0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 127 0' result='hard'/>"
                           "<feOffset dy='4'/><feGaussianBlur stdDeviation='1'/><feComposite in2='hard' operator='out'/>"
                           "<feColorMatrix values='0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0.2 0'/><feBlend in2='bg' result='sh'/>"
                           "<feBlend in='SourceGraphic' in2='sh' result='shape'/></filter>"
                           "<filter id='half' color-interpolation-filters='sRGB'><feColorMatrix values='.5 0 0 0 0 0 1 0 0 0 0 0 1 0 0 0 0 0 1 0'/></filter>"
                           "<filter id='lin'><feColorMatrix values='.5 0 0 0 0 0 1 0 0 0 0 0 1 0 0 0 0 0 1 0'/></filter>"
                           "<filter id='grey' color-interpolation-filters='sRGB'><feColorMatrix type='saturate' values='0'/></filter>"
                           "<filter id='drop'><feDropShadow dx='6' dy='0' stdDeviation='0' flood-color='#00f'/></filter></defs>"
                           "<rect x='5' y='5' width='20' height='20' fill='#fff' filter='url(#f)'/>"
                           "<rect x='35' y='5' width='20' height='20' fill='#f00' filter='url(#half)'/>"
                           "<rect x='65' y='5' width='20' height='20' fill='#f00' filter='url(#lin)'/>"
                           "<rect x='95' y='5' width='20' height='20' fill='#f00' filter='url(#grey)'/>"
                           "<rect x='125' y='5' width='20' height='20' fill='#f00' filter='url(#drop)'/></svg>", 160, 40);
    EXPECT_EQ(at(r, 15, 15).r, 255);          // the shape
    EXPECT_EQ(at(r, 15, 15).a, 255);
    EXPECT_NEAR(at(r, 15, 26).a, 51, 3);      // its shadow under it: black, a fifth
    EXPECT_EQ(at(r, 15, 26).r, 0);
    EXPECT_EQ(at(r, 15, 2).a, 0);             // none above
    EXPECT_NEAR(at(r, 45, 15).r, 128, 1);     // halved as written,
    EXPECT_NEAR(at(r, 75, 15).r, 188, 1);     // or in linear light, as they are unless told
    EXPECT_NEAR(at(r, 105, 15).r, 54, 1);     // as light as red is
    EXPECT_NEAR(at(r, 105, 15).b, 54, 1);
    EXPECT_EQ(at(r, 135, 15).r, 255);
    EXPECT_EQ(at(r, 148, 15).b, 255);         // a drop shadow, to its right
    EXPECT_EQ(at(r, 148, 15).r, 0);
}

TEST(Svg, NaturalSize) {
    auto a = SvgImage::parse("<?xml version='1.0'?><svg width='40' height='20'></svg>");
    ASSERT_TRUE(a);
    EXPECT_FLOAT_EQ(*a->size().width, 40);
    EXPECT_FLOAT_EQ(a->size().ratio, 2);
    auto b = SvgImage::parse("<svg viewBox='0 0 30 10'></svg>");
    ASSERT_TRUE(b);
    EXPECT_FALSE(b->size().width);
    EXPECT_FLOAT_EQ(b->size().ratio, 3);
    EXPECT_FALSE(SvgImage::parse("<html>not an image</html>"));
}

// An SVG shown as an image draws the bitmaps it holds as data: (zum.com's icons), through
// the embedder's decoder; ones it would have to fetch, it doesn't.
TEST(Svg, ImageDrawsItsDataPictures) {
    std::string seen;
    const SvgImage::Decoder decoder = [&seen](const std::string& bytes, const std::string& type) {
        seen += type + ":" + bytes + ";";
        auto r = std::make_shared<Raster>();
        r->width = r->height = 2;
        r->rgba.assign(16, 0);
        for (size_t i = 0; i < 16; i += 4) r->rgba[i + 1] = r->rgba[i + 3] = 255;   // green
        return std::shared_ptr<const Raster>(r);
    };
    auto img = SvgImage::parse("<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' width='20' height='10' viewBox='0 0 20 10'>"
                               "<image width='10' height='10' xlink:href='data:image/png,PIX'/><image x='10' width='10' height='10' href='far.png'/></svg>",
                               decoder);
    ASSERT_TRUE(img);
    EXPECT_EQ(seen, "image/png:PIX;");
    const Raster r = img->render(20, 10);
    ASSERT_EQ(r.width, 20u);
    EXPECT_EQ(at(r, 5, 5).g, 255);
    EXPECT_EQ(at(r, 5, 5).a, 255);
    EXPECT_EQ(at(r, 15, 5).a, 0);
}

TEST(Layout, BackgroundTilesAndWantedImages) {
    const auto doc = parseHtml("<style>body{margin:0}#a{width:35px;height:20px;background:url(a.png) repeat-x}"
                               "#b{width:10px;height:10px;background:url(missing.png)}"
                               "#c{width:50px;height:10px;background:linear-gradient(red,blue)}</style><div id=a></div><div id=b></div><div id=c></div>");
    const StyledDocument styles(*doc, {800, 600});
    FixedText text;
    Sizes sizes;
    const PageLayout page = layoutPage(*doc, styles, text, &sizes, 800, 600);
    int tiles = 0, gradients = 0;
    for (const PaintOp& op : page.ops) {
        if (op.kind == PaintKind::Image && op.text == "a.png") {
            ++tiles;
            EXPECT_FLOAT_EQ(op.w, 10);
            EXPECT_FLOAT_EQ(op.h, 20);
        }
        if (op.kind == PaintKind::Gradient) {
            ++gradients;
            EXPECT_FLOAT_EQ(op.w, 50);
        }
    }
    EXPECT_EQ(tiles, 4);   // 35px of 10px tiles
    EXPECT_EQ(gradients, 1);
    ASSERT_EQ(page.images_wanted.size(), 1u);
    EXPECT_EQ(page.images_wanted[0], "missing.png");
}

TEST(Layout, MaskTintsTheBackgroundColour) {
    const auto doc = parseHtml("<style>#m{width:20px;height:20px;background:#f00;mask:url(a.png) no-repeat}</style><div id=m></div>");
    const StyledDocument styles(*doc, {800, 600});
    FixedText text;
    Sizes sizes;
    const PageLayout page = layoutPage(*doc, styles, text, &sizes, 800, 600);
    bool tinted = false;
    for (const PaintOp& op : page.ops) {
        if (op.kind == PaintKind::Rect) EXPECT_FALSE(op.color == (Color{255, 0, 0, 255}));   // no plain block of it
        if (op.kind == PaintKind::Image && op.tint) {
            tinted = true;
            EXPECT_EQ(op.color, (Color{255, 0, 0, 255}));
        }
    }
    EXPECT_TRUE(tinted);
}

TEST(Layout, SvgImageWithOnlyAShapeFillsTheWidth) {
    const auto doc = parseHtml("<style>body{margin:0;width:300px}</style><img id=i src=shape.svg>");
    const StyledDocument styles(*doc, {800, 600});
    FixedText text;
    Sizes sizes;
    const PageLayout page = layoutPage(*doc, styles, text, &sizes, 800, 600);
    bool found = false;
    for (const ElementBox& b : page.boxes)
        if (b.node->isHtml("img")) {
            found = true;
            EXPECT_FLOAT_EQ(b.w, 300);
            EXPECT_FLOAT_EQ(b.h, 150);
        }
    EXPECT_TRUE(found);
}

// vector-effect: a line as wide as it says however its drawing is stretched; and paint-order:
// a line under what's filled, not half over it.
TEST(Svg, LinesThatArentScaledAndLinesUnderTheFill) {
    const auto alpha = [](const Raster& r, uint32_t x, uint32_t y) { return r.rgba.at((size_t{y} * r.width + x) * 4 + 3); };
    const auto line = [](const std::string& more) {
        return svgOf("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 10' preserveAspectRatio='none'>"
                     "<path d='M0 5H100' stroke='red' stroke-width='2' " + more + "/></svg>", 100, 100);
    };
    const Raster scaled = line(""), same = line("vector-effect='non-scaling-stroke'"), css = line("style='vector-effect: non-scaling-stroke'");
    EXPECT_EQ(alpha(scaled, 50, 56), 255);
    for (const Raster* r : {&same, &css}) {
        EXPECT_EQ(alpha(*r, 50, 50), 255);
        EXPECT_EQ(alpha(*r, 50, 49), 255);
        EXPECT_EQ(alpha(*r, 50, 52), 0);
        EXPECT_EQ(alpha(*r, 50, 47), 0);
    }
    const Raster dashes = line("stroke-dasharray='10 10' vector-effect='non-scaling-stroke'");
    EXPECT_EQ(alpha(dashes, 5, 50), 255);
    EXPECT_EQ(alpha(dashes, 15, 50), 0);
    const auto box = [](const std::string& order) {
        return svgOf("<svg xmlns='http://www.w3.org/2000/svg' width='20' height='20'><g " + order +
                     "><rect x='5' y='5' width='10' height='10' fill='#00f' stroke='#f00' stroke-width='4'/></g></svg>", 20, 20);
    };
    const auto red = [](const Raster& r, uint32_t x, uint32_t y) { return r.rgba.at((size_t{y} * r.width + x) * 4); };
    EXPECT_EQ(red(box(""), 6, 10), 255);
    EXPECT_EQ(red(box("paint-order='stroke'"), 6, 10), 0);      // (inherited)
    EXPECT_EQ(red(box("paint-order='stroke'"), 4, 10), 255);
    EXPECT_EQ(red(box("style='paint-order: fill stroke'"), 6, 10), 255);
}

TEST(Fuzz, HostileSvgAndBackgrounds) {
    // None of this may hang, crash or run out of memory.
    std::string deep = "<rect width='1' height='1'/>";
    for (int i = 0; i < 2000; ++i) deep = "<g opacity='0.5' clip-path='url(#c)'>" + deep + "</g>";
    (void)svgOf("<svg width='50' height='50'><clipPath id='c'><rect width='9' height='9'/></clipPath>" + deep + "</svg>", 50, 50);
    (void)svgOf("<svg width='50' height='50'><g id='a'><use href='#b'/></g><g id='b'><use href='#a'/></g><use href='#a'/></svg>", 50, 50);
    std::string fan = "<svg width='50' height='50'><defs><g id='l0'><rect width='1' height='1'/></g>";
    for (int i = 1; i < 30; ++i) fan += "<g id='l" + std::to_string(i) + "'><use href='#l" + std::to_string(i - 1) + "'/><use href='#l" + std::to_string(i - 1) + "'/></g>";
    (void)svgOf(fan + "</defs><use href='#l29'/></svg>", 50, 50);   // 2^29 copies, if nothing stopped it
    (void)svgOf("<svg width='50' height='50'><path d='M1e30 1e30 L-1e30 5 C 1e38 1e38 1e38 1e38 1e38 1e38 Z' stroke='red' stroke-width='1e9'/></svg>", 50, 50);
    (void)svgOf("<svg width='50' height='50'><path d='M0 0L50 50' stroke='red' stroke-dasharray='0.0001 0.0001'/></svg>", 50, 50);
    (void)svgOf("<svg width='50' height='50'><circle r='1e9' fill='red'/><circle r='1e-9'/><rect width='-5' height='nan'/></svg>", 50, 50);
    (void)svgOf("<svg viewBox='0 0 0 0' width='50' height='50'><polygon points='1 2 3'/></svg>", 50, 50);
    EXPECT_TRUE(renderSvg(*parseHtml("<svg></svg>")->body()->children[0], 100000, 100000, nullptr, {}).empty());

    std::mt19937 rng(11);
    for (int round = 0; round < 300; ++round) {
        std::string d = "M";
        const char* cmds = "MmLlHhVvCcSsQqTtAaZz ,.-0123456789e";
        for (int i = 0; i < 200; ++i) d += cmds[rng() % 36];
        (void)parsePathData(d, 1);
        (void)parseTransform(d);
    }

    const auto run = [](const std::string& html) {
        const auto doc = parseHtml(html);
        const StyledDocument styles(*doc, {800, 600});
        FixedText text;
        Sizes sizes;
        (void)layoutPage(*doc, styles, text, &sizes, 800, 600);
    };
    run("<style>div{width:100000px;height:100000px;background:url(a.png);background-size:0.001px}</style><div></div>");
    run("<style>div{width:100px;height:100px;background:url(a.png) 1e30px 1e30px / 1e-30px 1e-30px}</style><div></div>");
    std::string many = "background:";
    for (int i = 0; i < 5000; ++i) many += "linear-gradient(red,blue),";
    run("<style>div{width:10px;height:10px;" + many + "red}</style><div></div>");
    std::string stops = "linear-gradient(";
    for (int i = 0; i < 5000; ++i) stops += "red " + std::to_string(i) + "px,";
    run("<style>div{background:" + stops + "blue)}</style><div></div>");
}

TEST(BoxPaint, DashedSideHasGaps) {
    BoxPaint b;
    b.part = BoxPaint::Part::Border;
    b.w = 100;
    b.h = 20;
    b.border[2] = 3;
    b.colors[2] = {0, 0, 0, 255};
    b.styles[2] = BorderStyle::Dashed;
    const Raster r = renderBoxPaint(b, 100, 20, 100, 20);
    int on = 0, off = 0;
    for (uint32_t x = 0; x < 100; ++x) (at(r, x, 18).a > 128 ? on : off)++;
    EXPECT_GT(on, 40);
    EXPECT_GT(off, 20);
    EXPECT_EQ(at(r, 50, 5).a, 0);
}

TEST(Style, BorderStylesPerSide) {
    const auto doc = parseHtml("<style>#a{border-top:5px solid #333;border-bottom:3px dashed #333}"
                               "#b{border:2px dotted red;border-left-style:double;border-radius:10px 20px / 5px}</style><div id=a></div><div id=b></div>");
    const StyledDocument styles(*doc, {800, 600});
    const ComputedStyle* a = styleById(*doc, styles, "a");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->border_style[Top], BorderStyle::Solid);
    EXPECT_EQ(a->border_style[Bottom], BorderStyle::Dashed);
    EXPECT_FLOAT_EQ(a->border_width[Left], 0);
    const ComputedStyle* b = styleById(*doc, styles, "b");
    EXPECT_EQ(b->border_style[Left], BorderStyle::Double);
    EXPECT_EQ(b->border_style[Top], BorderStyle::Dotted);
    EXPECT_FLOAT_EQ(b->radius[1][0].px, 20);
    EXPECT_FLOAT_EQ(b->radius[3][0].px, 20);
    EXPECT_FLOAT_EQ(b->radius[2][1].px, 5);
}

TEST(BoxPaint, ARingShowsItsPaintOnlyNearTheEdge) {
    BoxPaint b;
    b.part = BoxPaint::Part::Ring;
    b.w = 60;
    b.h = 40;
    for (float& w : b.border) w = 4;
    b.background = {0, 0, 255, 255};
    auto g = std::make_shared<Gradient>();
    g->stops = {{Color{255, 0, 0, 255}}, {Color{255, 0, 0, 255}}};
    b.gradients.push_back(g);
    const Raster r = renderBoxPaint(b, 60, 40, 60, 40);
    EXPECT_EQ(at(r, 1, 20).a, 255);
    EXPECT_EQ(at(r, 1, 20).r, 255);   // the gradient, over the colour
    EXPECT_EQ(at(r, 30, 2).a, 255);
    EXPECT_EQ(at(r, 30, 20).a, 0);    // the middle is cut out
    EXPECT_EQ(at(r, 10, 10).a, 0);
}

// A gradient mask: the paint shows as much as the mask's alpha (a fade, top to bottom
// here); layers combine by mask-composite.
TEST(BoxPaint, GradientMasksShowThePaintThroughTheirAlpha) {
    const auto stops = [](uint8_t a0, uint8_t a1) {
        auto g = std::make_shared<Gradient>();
        g->stops = {{Color{0, 0, 0, a0}}, {Color{0, 0, 0, a1}}};
        return g;
    };
    BoxPaint b;
    b.part = BoxPaint::Part::Masked;
    b.w = b.h = 40;
    b.background = {0, 128, 0, 255};
    b.masks.push_back(stops(255, 0));
    const Raster r = renderBoxPaint(b, 40, 40, 40, 40);
    EXPECT_GT(at(r, 20, 1).a, 240);
    EXPECT_EQ(at(r, 20, 1).g, 128);
    EXPECT_NEAR(at(r, 20, 20).a, 128, 12);
    EXPECT_LT(at(r, 20, 38).a, 15);
    // Opaque over transparent: added, all of it; intersected, none.
    BoxPaint c = b;
    c.masks = {stops(255, 255), stops(0, 0)};
    EXPECT_EQ(at(renderBoxPaint(c, 40, 40, 40, 40), 20, 20).a, 255);
    c.mask_composite = 2;
    EXPECT_EQ(at(renderBoxPaint(c, 40, 40, 40, 40), 20, 20).a, 0);
}

TEST(BoxPaint, ShadowsAndCorners) {
    // An inset shadow darkens the edges, not the middle.
    BoxPaint b;
    b.part = BoxPaint::Part::InsetShadow;
    b.w = 60;
    b.h = 60;
    b.shadow.blur = 10;
    b.shadow.color = {0, 0, 0, 255};
    const Raster r = renderBoxPaint(b, 60, 60, 60, 60);
    EXPECT_GT(at(r, 1, 30).a, 60);
    EXPECT_LT(at(r, 30, 30).a, 5);
    // An outer one spreads beyond the box, but not under it.
    BoxPaint o;
    o.part = BoxPaint::Part::OuterShadow;
    o.w = o.h = 20;
    o.ox = o.oy = 10;
    o.shadow.spread = 5;
    o.shadow.color = {255, 0, 0, 255};
    const Raster s = renderBoxPaint(o, 40, 40, 40, 40);
    EXPECT_EQ(at(s, 7, 20).a, 255);
    EXPECT_EQ(at(s, 20, 20).a, 0);
    EXPECT_EQ(at(s, 2, 20).a, 0);
    // Uneven corners: the rounded one is cut, the square one isn't.
    BoxPaint c;
    c.part = BoxPaint::Part::Background;
    c.w = c.h = 40;
    c.radii[0][0] = c.radii[0][1] = 20;
    c.background = {0, 0, 255, 255};
    const Raster t = renderBoxPaint(c, 40, 40, 40, 40);
    EXPECT_EQ(at(t, 1, 1).a, 0);
    EXPECT_EQ(at(t, 38, 1).a, 255);
    float radii[4][2] = {{100, 100}, {100, 100}, {0, 0}, {0, 0}};
    fitRadii(radii, 50, 300);
    EXPECT_FLOAT_EQ(radii[0][0], 25);
}

TEST(Fuzz, HostileBoxes) {
    const auto run = [](const std::string& html) {
        const auto doc = parseHtml(html);
        const StyledDocument styles(*doc, {800, 600});
        FixedText text;
        const PageLayout page = layoutPage(*doc, styles, text, nullptr, 800, 600);
        for (const PaintOp& op : page.ops)
            if (op.kind == PaintKind::Box && op.box) {
                const float w = std::min(op.w, 300.0f), h = std::min(op.h, 300.0f);
                (void)renderBoxPaint(*op.box, w, h, static_cast<uint32_t>(std::max(1.0f, w)), static_cast<uint32_t>(std::max(1.0f, h)));
            }
    };
    run("<div style='width:50px;height:50px;box-shadow:0 0 1e9px 1e9px red, inset 1e9px 0 0 -1e9px blue'></div>");
    run("<div style='width:50px;height:50px;border-radius:1e9px 0 / 0 1e9px;border:1e9px dashed red'></div>");
    run("<div style='width:100000px;height:1px;border:1px dotted red;border-radius:50%'></div>");
    run("<div style='width:0;height:0;border:5px double red;border-radius:3px;box-shadow:inset 0 0 5px red'></div>");
    std::string many = "box-shadow:";
    for (int i = 0; i < 100; ++i) many += "1px 1px 30px red,";
    run("<div style='width:20px;height:20px;" + many + "0 0 red'></div>");
    run("<div style='width:20px;height:20px;border-style:groove ridge inset outset;border-width:1e-9px 7px 3px nanpx;border-radius:-5px'></div>");
}

TEST(Raster, DrawsAnImageThroughAMatrix) {
    // A 4x2 image, left half red and right half blue, turned a quarter about its corner.
    Raster img;
    img.width = 4;
    img.height = 2;
    for (uint32_t y = 0; y < 2; ++y)
        for (uint32_t x = 0; x < 4; ++x) {
            const bool left = x < 2;
            img.rgba.insert(img.rgba.end(), {static_cast<uint8_t>(left ? 255 : 0), 0, static_cast<uint8_t>(left ? 0 : 255), 255});
        }
    Canvas c(10, 10);
    const Matrix quarter{0, 1, -1, 0, 0, 0};   // (x, y) -> (-y, x)
    c.drawRaster(img, Matrix::translate(5, 2).after(quarter), 1);
    const Raster r = c.toRaster();
    // The image now runs down from (3..5, 2) to (3..5, 6): red on top, blue below.
    EXPECT_GT(at(r, 4, 2).r, 200);
    EXPECT_GT(at(r, 4, 5).b, 200);
    EXPECT_EQ(at(r, 6, 3).a, 0);
    EXPECT_EQ(at(r, 4, 7).a, 0);
}

TEST(Raster, AnImageAtItsOwnSizeIsCopiedPixelForPixel) {
    // Through a matrix that only moves it by whole pixels, on and past every edge, over
    // what's there: as drawn into the same rectangle.
    Raster img;
    img.width = 5;
    img.height = 4;
    for (uint32_t i = 0; i < 20; ++i)
        img.rgba.insert(img.rgba.end(), {static_cast<uint8_t>(i * 12), static_cast<uint8_t>(255 - i * 9), static_cast<uint8_t>(i * 37), static_cast<uint8_t>(i * 13)});
    Raster under;
    under.width = under.height = 1;
    under.rgba = {200, 40, 90, 160};
    for (int y = -6; y <= 10; ++y)
        for (int x = -7; x <= 10; ++x) {
            Canvas moved(8, 7), placed(8, 7);
            for (Canvas* c : {&moved, &placed}) c->drawRaster(under, 1, 1, 5, 5, 1);
            const float fx = static_cast<float>(x), fy = static_cast<float>(y);
            moved.drawRaster(img, Matrix::translate(fx, fy), 0.7f);
            placed.drawRaster(img, fx, fy, 5, 4, 0.7f);
            const Raster a = moved.toRaster(), b = placed.toRaster();
            ASSERT_EQ(a.rgba.size(), b.rgba.size());
            for (size_t i = 0; i < a.rgba.size(); ++i) ASSERT_NEAR(a.rgba[i], b.rgba[i], 1) << x << ',' << y << " at " << i;
        }
}

TEST(Raster, RoundedCornersCutTheAlpha) {
    Raster img;
    img.width = img.height = 20;
    img.rgba.assign(20 * 20 * 4, 255);
    roundCorners(img, 10, 10);   // a circle
    EXPECT_EQ(at(img, 0, 0).a, 0);
    EXPECT_EQ(at(img, 19, 19).a, 0);
    EXPECT_EQ(at(img, 10, 10).a, 255);
    EXPECT_GT(at(img, 10, 0).a, 240);   // the top middle, all but touching the edge
    const int edge = at(img, 3, 3).a;   // (3.5, 3.5) is about 9.2 from the centre: inside
    EXPECT_GT(edge, 200);
    EXPECT_EQ(at(img, 1, 1).a, 0);
}

TEST(Raster, FiltersChangeColoursAndBlurSpreads) {
    Raster r;
    r.width = 9;
    r.height = 1;
    r.rgba.assign(9 * 4, 0);
    for (int i = 0; i < 9; ++i) r.rgba[i * 4 + 3] = 255;        // black, opaque
    r.rgba[4 * 4] = 255;                                         // a red pixel in the middle
    Raster inv = r;
    applyFilters(inv, {Filter{Filter::Kind::Invert, 1}}, 1);
    EXPECT_EQ(inv.rgba[0], 255);                                 // black turned white
    EXPECT_EQ(inv.rgba[4 * 4], 0);                               // red turned cyan
    EXPECT_EQ(inv.rgba[4 * 4 + 1], 255);
    Raster grey = r;
    applyFilters(grey, {Filter{Filter::Kind::Grayscale, 1}}, 1);
    EXPECT_EQ(grey.rgba[4 * 4], grey.rgba[4 * 4 + 1]);          // red is grey now
    Raster blurred = r;
    applyFilters(blurred, {Filter{Filter::Kind::Blur, 1.5f}}, 1);
    EXPECT_LT(blurred.rgba[4 * 4], 255);                         // the red spread out...
    EXPECT_GT(blurred.rgba[3 * 4], 0);                           // ...to its neighbours
}

// Three values with center first: center takes the axis the other keyword leaves
// (aladin.co.kr's "center right 10px" arrows lost their whole background).
TEST(Style, BackgroundPositionCenterThenEdgeOffset) {
    const auto doc = parseHtml("<style>#a{background:url(a.svg) no-repeat center right 10px / 6px auto}"
                               "#b{background-position:bottom 5px center}#c{background-position:center center 5px}</style>"
                               "<div id=a></div><div id=b></div><div id=c></div>");
    const StyledDocument styles(*doc, {800, 600});
    const ComputedStyle* a = styleById(*doc, styles, "a");
    ASSERT_TRUE(a && a->background_layers);
    EXPECT_EQ(a->background_layers->images[0].url, "a.svg");
    EXPECT_FLOAT_EQ(a->background_layers->positions[0].first.percent, 100);
    EXPECT_FLOAT_EQ(a->background_layers->positions[0].first.px, -10);
    EXPECT_FLOAT_EQ(a->background_layers->positions[0].second.percent, 50);
    const ComputedStyle* b = styleById(*doc, styles, "b");
    ASSERT_TRUE(b && b->background_layers);
    EXPECT_FLOAT_EQ(b->background_layers->positions[0].first.percent, 50);
    EXPECT_FLOAT_EQ(b->background_layers->positions[0].second.percent, 100);
    EXPECT_FLOAT_EQ(b->background_layers->positions[0].second.px, -5);
    const ComputedStyle* c = styleById(*doc, styles, "c");
    EXPECT_FALSE(c && c->background_layers && !c->background_layers->positions.empty() &&
                 c->background_layers->positions[0].first.px != 0);   // center takes no offset: invalid, so unset
}

// "border-color: inherit" is the parent's colour alone, not its whole border (lotteon.com's
// search box: a width and a style, then the colour inherited, and no outline at all).
TEST(Style, BorderPartInheritsAlone) {
    const auto doc = parseHtml("<div style='color:red;border:3px dashed blue'><p id=a style='border-style:solid;border-width:2px;border-color:inherit'></p>"
                               "<p id=b style='border:1px solid green;border-top-width:inherit'></p></div>");
    const StyledDocument styles(*doc, {800, 600});
    const ComputedStyle* a = styleById(*doc, styles, "a");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->border_style[Left], BorderStyle::Solid);
    EXPECT_FLOAT_EQ(a->border_width[Left], 2);
    EXPECT_EQ(a->border_color[Left], (Color{0, 0, 255, 255}));
    const ComputedStyle* b = styleById(*doc, styles, "b");
    ASSERT_TRUE(b);
    EXPECT_FLOAT_EQ(b->border_width[Top], 3);
    EXPECT_FLOAT_EQ(b->border_width[Bottom], 1);
    EXPECT_EQ(b->border_style[Top], BorderStyle::Solid);
}

// transform-origin's keywords in either order, and a z length after them (toss.im's hero,
// "top left", was scaled about its middle and sat 300 px to the right).
TEST(Style, TransformOriginKeywordsEitherOrder) {
    const auto doc = parseHtml("<div id=a style='transform-origin:top left'></div><div id=b style='transform-origin:right bottom 4px'></div>"
                               "<div id=c style='transform-origin:top'></div><div id=d style='transform-origin:10px'></div>");
    const StyledDocument styles(*doc, {800, 600});
    const ComputedStyle* a = styleById(*doc, styles, "a");
    const ComputedStyle* b = styleById(*doc, styles, "b");
    const ComputedStyle* c = styleById(*doc, styles, "c");
    const ComputedStyle* d = styleById(*doc, styles, "d");
    ASSERT_TRUE(a && b && c && d);
    EXPECT_FLOAT_EQ(a->transform_origin[0].percent, 0);
    EXPECT_FLOAT_EQ(a->transform_origin[1].percent, 0);
    EXPECT_FLOAT_EQ(b->transform_origin[0].percent, 100);
    EXPECT_FLOAT_EQ(b->transform_origin[1].percent, 100);
    EXPECT_FLOAT_EQ(c->transform_origin[0].percent, 50);
    EXPECT_FLOAT_EQ(c->transform_origin[1].percent, 0);
    EXPECT_FLOAT_EQ(d->transform_origin[0].px, 10);
    EXPECT_FLOAT_EQ(d->transform_origin[1].percent, 50);
}

// An <svg>'s width and height attributes take a custom property, as browsers do (ohou.se's
// search icon, width="var(--ds-searchField-icon-size)", was drawn 300 px across).
TEST(Style, SvgSizeAttributeTakesVar) {
    const auto doc = parseHtml("<div style='--sz:24px'><svg id=a width='var(--sz)' height='var(--sz)' viewBox='0 0 10 10'></svg></div>");
    const StyledDocument styles(*doc, {800, 600});
    const ComputedStyle* a = styleById(*doc, styles, "a");
    ASSERT_TRUE(a);
    EXPECT_FLOAT_EQ(a->width.px, 24);
    EXPECT_FLOAT_EQ(a->height.px, 24);
}

// overflow's initial, unset and revert are its initial value, visible (megabox.co.kr's popup,
// overflow: unset over an earlier hidden, cut its close button in four).
TEST(Style, OverflowResetKeywords) {
    const auto doc = parseHtml("<style>.a{overflow:hidden}.a.u{overflow:unset}.a.i{overflow:initial}.a.r{overflow:revert}</style>"
                               "<div id=u class='a u'></div><div id=i class='a i'></div><div id=r class='a r'></div><div id=h class=a></div>");
    const StyledDocument styles(*doc, {800, 600});
    for (const char* id : {"u", "i", "r"}) {
        const ComputedStyle* s = styleById(*doc, styles, id);
        ASSERT_TRUE(s);
        EXPECT_FALSE(s->overflow_clip) << id;
    }
    EXPECT_TRUE(styleById(*doc, styles, "h")->overflow_clip);
}

// CSS gradients drawn pixel by pixel: each has the colour GradientPaint::at gives its
// middle; a conic one turned, recoloured, moved and resized between pictures too (its
// angles are kept from one to the next).
TEST(Paint, GradientPixels) {
    const auto stop = [](Color c, float percent) {
        GradientStop s;
        s.color = c;
        s.has_position = true;
        s.position.percent = percent;
        return s;
    };
    Gradient g;
    g.kind = Gradient::Kind::Conic;
    g.stops = {stop({0, 0, 0, 0}, 0), stop({0, 0, 0, 0}, 20), stop({0, 216, 192, 128}, 40), stop({26, 236, 240, 255}, 70), stop({0, 0, 0, 0}, 100)};
    for (const auto& [from, cx, w, h] : {std::tuple{0.0f, 50.0f, 40u, 40u}, {75.0f, 50.0f, 40u, 40u}, {-400.0f, 50.0f, 40u, 40u}, {75.0f, 10.0f, 40u, 40u}, {75.0f, 10.0f, 25u, 64u}}) {
        g.from = from;
        g.center_x.percent = cx;
        g.center_y.percent = 50;
        g.stops[2].color.a = static_cast<uint8_t>(static_cast<int>(from) + 100);
        const Raster r = renderGradient(g, static_cast<float>(w), static_cast<float>(h), w, h);
        GradientPaint p;
        p.kind = GradientPaint::Kind::Conic;
        p.cx = static_cast<float>(w) * cx / 100;
        p.cy = static_cast<float>(h) / 2;
        p.start_angle = from * 3.14159265358979323846f / 180.0f;
        for (const GradientStop& s : g.stops) p.stops.push_back({s.position.percent / 100.0f, s.color});
        ASSERT_EQ(r.rgba.size(), static_cast<size_t>(w) * h * 4);
        size_t off = 0;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const Color c = p.at({static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
                const uint8_t* q = &r.rgba[(static_cast<size_t>(y) * w + x) * 4];
                off += std::abs(q[0] - c.r) > 1 || std::abs(q[1] - c.g) > 1 || std::abs(q[2] - c.b) > 1 || std::abs(q[3] - c.a) > 1;
            }
        EXPECT_EQ(off, 0u) << "from " << from << " " << w << "x" << h;
    }
}
