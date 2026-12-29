// 2D canvases: the raster work behind CanvasRenderingContext2D. The context itself (its
// state, transforms and paths) is written in JavaScript in the prelude; what it draws
// comes here, as polygons in canvas pixels, onto a Canvas kept for each <canvas>.

#include <cstring>
#include <zlib.h>

#include "script_impl.h"
#include "xweb/css.h"
#include "xweb/layout.h"
#include "xweb/style.h"

namespace fbx::xweb {

using js::Object;
using js::PropertyKey;
using js::Runtime;
using js::Value;

namespace {

// A canvas's size from its attributes: 300 by 150 unless they say otherwise.
std::pair<uint32_t, uint32_t> sizeOf(const Node* canvas) {
    const auto dim = [&](const char* name, uint32_t fallback) {
        const std::string* v = canvas->attr(name);
        if (!v) return fallback;
        char* end = nullptr;
        const long n = std::strtol(v->c_str(), &end, 10);
        if (end == v->c_str() || n < 0) return fallback;
        return static_cast<uint32_t>(std::min<long>(n, kMaxRasterSide));
    };
    uint32_t w = dim("width", 300), h = dim("height", 150);
    // Not more than a raster may cost: what's beyond is left off.
    while (static_cast<uint64_t>(w) * h > kMaxRasterPixels && h > 1) h /= 2;
    return {w, h};
}

}  // namespace

std::pair<uint32_t, uint32_t> canvasSize(const Node* canvas) { return sizeOf(canvas); }

std::shared_ptr<const Raster> PageScript::Impl::canvasPixels(Node* canvas) {
    CanvasSurface& s = surfaceOf(canvas);
    if (s.gl) return glFrame(*s.gl);
    auto r = std::make_shared<Raster>(s.pixels->toRaster());
    r->tainted = s.tainted;
    return r;
}

namespace {

// Numbers a typed array holds (Float32Array or Int32Array), as floats.
std::vector<float> floatsOf(Runtime& rt, const Value& v, bool ints) {
    std::string bytes;
    std::vector<float> out;
    if (!rt.bufferBytes(v, bytes)) return out;
    const size_t n = bytes.size() / 4;
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
        if (ints) {
            int32_t x;
            std::memcpy(&x, &bytes[i * 4], 4);
            out[i] = static_cast<float>(x);
        } else {
            std::memcpy(&out[i], &bytes[i * 4], 4);
        }
    }
    return out;
}

// Points and the length of each contour, flattened by the prelude, back into polygons.
Contours contoursOf(Runtime& rt, const Value& points, const Value& counts) {
    const std::vector<float> p = floatsOf(rt, points, false);
    const std::vector<float> c = floatsOf(rt, counts, true);
    Contours out;
    size_t at = 0;
    for (const float n : c) {
        const size_t count = static_cast<size_t>(std::max(0.0f, n));
        if (at + count * 2 > p.size()) break;
        std::vector<Point> contour(count);
        for (size_t i = 0; i < count; ++i) contour[i] = {p[at + i * 2], p[at + i * 2 + 1]};
        at += count * 2;
        out.push_back(std::move(contour));
    }
    return out;
}

bool colorOf(const std::string& text, Color& out) {
    const std::vector<css::Token> tokens = css::tokenize(text);
    return parseColor(tokens, Color{0, 0, 0, 255}, out);
}

Matrix matrixOf(Runtime& rt, const Value& v) {
    const std::vector<float> m = floatsOf(rt, v, false);
    if (m.size() < 6) return {};
    return {m[0], m[1], m[2], m[3], m[4], m[5]};
}

// A fill or stroke style: a CSS colour, or a gradient the prelude described
// ({kind, coords: Float32Array, stops: [[offset, colour]...]}) with the transform it's under.
bool paintOf(Runtime& rt, const Value& style, const Value& matrix, float alpha, Paint& out) {
    out.opacity = std::clamp(alpha, 0.0f, 1.0f);
    if (style.isString()) return colorOf(js::utf8(style.asString()), out.color);
    if (!style.isObject()) return false;
    auto g = std::make_shared<GradientPaint>();
    g->apart = true;
    const std::string kind = js::utf8(rt.toStringValue(rt.get(style, u"kind")));
    const std::vector<float> c = floatsOf(rt, rt.get(style, u"coords"), false);
    if (kind == "linear" && c.size() >= 4) {
        g->kind = GradientPaint::Kind::Linear;
        g->x1 = c[0], g->y1 = c[1], g->x2 = c[2], g->y2 = c[3];
    } else if (kind == "radial" && c.size() >= 6) {
        // Two circles; drawn as the second, focused at the first's centre.
        g->kind = GradientPaint::Kind::Radial;
        g->fx = c[0], g->fy = c[1], g->cx = c[3], g->cy = c[4], g->r = std::max(0.001f, c[5]);
    } else if (kind == "conic" && c.size() >= 3) {
        g->kind = GradientPaint::Kind::Conic;
        g->start_angle = c[0] + 1.5707963f;   // canvas starts at 3 o'clock, ours at 12
        g->cx = c[1], g->cy = c[2];
    } else {
        return false;
    }
    const Value stops = rt.get(style, u"stops");
    const double n = rt.toNumber(rt.get(stops, u"length"));
    for (double i = 0; i < n && i < 256; ++i) {
        const Value s = rt.get(stops, PropertyKey(Runtime::numberToString(i)));
        ColorStop stop;
        stop.offset = std::clamp(static_cast<float>(rt.toNumber(rt.get(s, u"0"))), 0.0f, 1.0f);
        if (!colorOf(js::utf8(rt.toStringValue(rt.get(s, u"1"))), stop.color)) continue;
        g->stops.push_back(stop);
    }
    if (g->stops.empty()) return false;
    std::stable_sort(g->stops.begin(), g->stops.end(), [](const ColorStop& a, const ColorStop& b) { return a.offset < b.offset; });
    g->to_canvas = matrixOf(rt, matrix);
    out.gradient = std::move(g);
    return true;
}

// A picture repeated: its pixels, how it goes across the canvas, and which ways it repeats.
struct PatternPaint {
    std::shared_ptr<const Raster> tile;
    Matrix to_canvas;
    bool across = true, down = true;
};

// `x0`, `y0` on, w by h: what's of it there (bilinear; the very pixels where they fall on the canvas's).
Raster patternAt(const PatternPaint& p, int x0, int y0, int w, int h) {
    Raster out;
    const std::optional<Matrix> back = p.to_canvas.inverse();
    if (!back || w <= 0 || h <= 0) return out;
    out.width = static_cast<uint32_t>(w);
    out.height = static_cast<uint32_t>(h);
    out.rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 0);
    const Raster& t = *p.tile;
    const int64_t tw = t.width, th = t.height;
    // A pixel of it by place, wrapped the ways it repeats; null: there's none there.
    const auto at = [&](int64_t x, int64_t y) -> const uint8_t* {
        if (p.across) x = ((x % tw) + tw) % tw;
        else if (x < 0 || x >= tw) return nullptr;
        if (p.down) y = ((y % th) + th) % th;
        else if (y < 0 || y >= th) return nullptr;
        return &t.rgba[static_cast<size_t>(y * tw + x) * 4];
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const Point q = back->apply({static_cast<float>(x0 + x) + 0.5f, static_cast<float>(y0 + y) + 0.5f});
            const float u = q.x - 0.5f, v = q.y - 0.5f;
            if (!(std::abs(u) < 1e9f && std::abs(v) < 1e9f)) continue;
            const float fu = std::floor(u + 1.0f / 512), fv = std::floor(v + 1.0f / 512);
            const float du = std::max(0.0f, u - fu), dv = std::max(0.0f, v - fv);
            const auto iu = static_cast<int64_t>(fu), iv = static_cast<int64_t>(fv);
            uint8_t* to = &out.rgba[(static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4];
            if (du < 1.0f / 256 && dv < 1.0f / 256) {
                if (const uint8_t* c = at(iu, iv)) std::memcpy(to, c, 4);
                continue;
            }
            float rgb[3] = {}, a = 0;   // (by how much of each there is: a clear pixel's colour counts for nothing)
            for (int k = 0; k < 4; ++k) {
                const float part = (k & 1 ? du : 1 - du) * (k & 2 ? dv : 1 - dv);
                const uint8_t* c = part > 0 ? at(iu + (k & 1), iv + (k >> 1)) : nullptr;
                if (!c) continue;
                const float weight = part * static_cast<float>(c[3]);
                a += weight;
                for (int i = 0; i < 3; ++i) rgb[i] += weight * static_cast<float>(c[i]);
            }
            if (a <= 0) continue;
            for (int i = 0; i < 3; ++i) to[i] = static_cast<uint8_t>(std::clamp(rgb[i] / a + 0.5f, 0.0f, 255.0f));
            to[3] = static_cast<uint8_t>(std::clamp(a + 0.5f, 0.0f, 255.0f));
        }
    return out;
}

// Whether a point is in what these go round (nonzero).
bool goRound(const Contours& contours, float x, float y) {
    int winding = 0;
    for (const auto& c : contours)
        for (size_t i = 0; i < c.size(); ++i) {
            const Point a = c[i], b = c[(i + 1) % c.size()];
            if ((a.y <= y) == (b.y <= y)) continue;
            if (a.x + (y - a.y) / (b.y - a.y) * (b.x - a.x) > x) winding += a.y <= y ? 1 : -1;
        }
    return winding != 0;
}

// A PNG of these pixels, each row filtered as it packs smallest and the whole deflated, as
// browsers make them: a canvas's data URL is a few KB, not its 4 bytes a pixel (daum.net
// hashes one in script: 240 KB of it took 0.6 s).
std::string encodePng(const Raster& r) {
    const auto be32 = [](std::string& s, uint32_t v) {
        for (int i = 3; i >= 0; --i) s += static_cast<char>((v >> (i * 8)) & 0xFF);
    };
    std::string out = "\x89PNG\r\n\x1a\n";
    const auto chunk = [&](const char* type, const std::string& data) {
        be32(out, static_cast<uint32_t>(data.size()));
        const std::string body = std::string(type, 4) + data;
        out += body;
        be32(out, static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(body.data()), static_cast<uInt>(body.size()))));
    };
    std::string ihdr;
    be32(ihdr, r.width);
    be32(ihdr, r.height);
    ihdr += std::string("\x08\x06\x00\x00\x00", 5);   // 8 bits, RGBA, deflate, adaptive filters, no interlace
    chunk("IHDR", ihdr);
    const size_t stride = static_cast<size_t>(r.width) * 4;
    std::string raw;
    raw.reserve(static_cast<size_t>(r.height) * (stride + 1));
    std::vector<uint8_t> rows[5];
    for (auto& row : rows) row.resize(stride);
    const std::vector<uint8_t> zeros(stride, 0);
    for (uint32_t y = 0; y < r.height; ++y) {
        const uint8_t* now = &r.rgba[y * stride];
        const uint8_t* up = y ? &r.rgba[(y - 1) * stride] : zeros.data();
        // None, Sub, Up, Average, Paeth; the one whose bytes (as signed) sum least. (Each a
        // loop of its own, with nothing to decide in it: done many bytes at a time.)
        size_t best = 0;
        uint64_t least = UINT64_MAX;
        const auto filtered = [&](size_t f, auto predict) {
            uint8_t* out_row = rows[f].data();
            const size_t first = std::min<size_t>(4, stride);
            for (size_t i = 0; i < first; ++i) out_row[i] = static_cast<uint8_t>(now[i] - predict(0, up[i], 0));
            for (size_t i = 4; i < stride; ++i) out_row[i] = static_cast<uint8_t>(now[i] - predict(now[i - 4], up[i], up[i - 4]));
            uint32_t sum = 0;   // (128 a byte at most, of a row under 2^25)
            for (size_t i = 0; i < stride; ++i) sum += static_cast<uint32_t>(std::abs(static_cast<int>(static_cast<int8_t>(out_row[i]))));
            if (sum < least) least = sum, best = f;
        };
        filtered(0, [](int, int, int) { return 0; });
        filtered(1, [](int a, int, int) { return a; });
        filtered(2, [](int, int b, int) { return b; });
        filtered(3, [](int a, int b, int) { return (a + b) / 2; });
        filtered(4, [](int a, int b, int c) {
            const int pa = std::abs(b - c), pb = std::abs(a - c), pc = std::abs(a + b - 2 * c);
            return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
        });
        raw += static_cast<char>(best);
        raw.append(reinterpret_cast<const char*>(rows[best].data()), stride);
    }
    uLongf size = compressBound(static_cast<uLong>(raw.size()));
    std::string z(size, '\0');
    if (compress2(reinterpret_cast<Bytef*>(z.data()), &size, reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size()), 6) != Z_OK)
        return {};
    z.resize(size);
    chunk("IDAT", z);
    chunk("IEND", "");
    return out;
}

std::u16string base64(const std::string& in, std::u16string_view before) {
    static const char* const table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::u16string out(before.size() + (in.size() + 2) / 3 * 4, u'=');
    std::copy(before.begin(), before.end(), out.begin());
    char16_t* to = out.data() + before.size();
    const auto* from = reinterpret_cast<const uint8_t*>(in.data());
    size_t left = in.size();
    for (; left >= 3; left -= 3, from += 3, to += 4) {
        const uint32_t n = static_cast<uint32_t>(from[0]) << 16 | static_cast<uint32_t>(from[1]) << 8 | from[2];
        to[0] = static_cast<char16_t>(table[n >> 18]);
        to[1] = static_cast<char16_t>(table[(n >> 12) & 63]);
        to[2] = static_cast<char16_t>(table[(n >> 6) & 63]);
        to[3] = static_cast<char16_t>(table[n & 63]);
    }
    if (left) {
        const uint32_t n = static_cast<uint32_t>(from[0]) << 16 | (left > 1 ? static_cast<uint32_t>(from[1]) << 8 : 0);
        to[0] = static_cast<char16_t>(table[n >> 18]);
        to[1] = static_cast<char16_t>(table[(n >> 12) & 63]);
        if (left > 1) to[2] = static_cast<char16_t>(table[(n >> 6) & 63]);
    }
    return out;
}

}  // namespace

PageScript::Impl::CanvasSurface& PageScript::Impl::surfaceOf(Node* canvas) {
    auto& slot = canvases[canvas];
    if (!slot) {
        slot = std::make_unique<CanvasSurface>();
        const auto [w, h] = sizeOf(canvas);
        slot->pixels = std::make_unique<Canvas>(std::max(1u, w), std::max(1u, h));
        rt.noteExternal(size_t{4} * std::max(1u, w) * std::max(1u, h));
    }
    return *slot;
}

void PageScript::Impl::installCanvas() {
    Impl* self = this;
    Object* n = rt.newObject();
    const auto canvasArg = [self](Runtime& r, Args a) -> Node* {
        Node* c = self->node(arg(a, 0));
        if (!c || !c->isHtml("canvas")) r.throwError("TypeError", "not a canvas");
        return c;
    };
    // Something was drawn: the page shows it at the next paint.
    const auto changed = [self](CanvasSurface& s) {
        ++s.version;
        self->dirty.set = true;   // (painted again: nothing restyled for it)
        self->canvas_drawn = true;
    };
    // Draws `draw` onto the canvas, through its clip if it has one.
    const auto clipped = [](CanvasSurface& s, const std::function<void(Canvas&)>& draw) {
        const bool plain = s.op == CompositeOp::SourceOver && s.blend == BlendMode::Normal;
        const auto within = [&s](Canvas& c) {
            if (const auto& b = s.clip_box) c.setClip(static_cast<float>((*b)[0]), static_cast<float>((*b)[1]), static_cast<float>((*b)[2] - (*b)[0]), static_cast<float>((*b)[3] - (*b)[1]));
        };
        within(*s.pixels);
        if (!s.clip && plain) {
            draw(*s.pixels);
        } else {
            Canvas layer(s.pixels->width(), s.pixels->height());
            within(layer);
            draw(layer);
            if (s.op != CompositeOp::SourceOver) s.pixels->composite(layer, s.op, s.clip.get());
            else s.pixels->composite(layer, 1, s.clip.get(), s.blend);
        }
        s.pixels->resetClip();
    };
    // A pattern's style ({tile: a canvas, repeat: 0 to 3 (across 1, down 2), at: its transform}); none: another's.
    const auto patternOf = [self](Runtime& r, const Value& style, const Value& matrix) -> std::optional<PatternPaint> {
        if (!style.isObject()) return std::nullopt;
        const Value tile = r.get(style, u"tile");
        Node* const from = tile.isObject() ? self->node(tile) : nullptr;
        if (!from || !from->isHtml("canvas")) return std::nullopt;
        PatternPaint p;
        p.tile = self->canvasPixels(from);
        p.to_canvas = matrixOf(r, matrix).after(matrixOf(r, r.get(style, u"at")));
        const int repeat = static_cast<int>(std::clamp(r.toNumber(r.get(style, u"repeat")), 0.0, 3.0));
        p.across = repeat & 1;
        p.down = repeat & 2;
        return p;
    };
    // The shape in it, `alpha` of it.
    const auto fillPattern = [clipped](CanvasSurface& s, const Contours& shape, bool even_odd, const PatternPaint& p, float alpha) {
        if (!p.tile || p.tile->empty()) return;
        if (p.tile->tainted) s.tainted = true;
        const float w = static_cast<float>(s.pixels->width()), h = static_cast<float>(s.pixels->height());
        float x0 = w, y0 = h, x1 = 0, y1 = 0;
        for (const auto& c : shape)
            for (const Point& q : c) x0 = std::min(x0, q.x), y0 = std::min(y0, q.y), x1 = std::max(x1, q.x), y1 = std::max(y1, q.y);
        if (const auto& b = s.clip_box) {
            x0 = std::max(x0, static_cast<float>((*b)[0])), y0 = std::max(y0, static_cast<float>((*b)[1]));
            x1 = std::min(x1, static_cast<float>((*b)[2])), y1 = std::min(y1, static_cast<float>((*b)[3]));
        }
        const int left = static_cast<int>(std::floor(std::max(0.0f, x0))), top = static_cast<int>(std::floor(std::max(0.0f, y0)));
        const int right = static_cast<int>(std::ceil(std::min(w, x1))), bottom = static_cast<int>(std::ceil(std::min(h, y1)));
        if (right <= left || bottom <= top) return;
        Canvas layer(s.pixels->width(), s.pixels->height());
        layer.writeRect(patternAt(p, left, top, right - left, bottom - top), left, top);
        const Canvas cover = Canvas::coverage(s.pixels->width(), s.pixels->height(), shape, even_odd);
        clipped(s, [&](Canvas& c) { c.composite(layer, std::clamp(alpha, 0.0f, 1.0f), &cover); });
    };
    // composite(canvas, name): the context's globalCompositeOperation; false for one that
    // isn't one (left as it was). (swift.org's hero stroked each swoop and drew its picture
    // source-in, only where the stroke was: drawn over it, the swoops were black.)
    rt.method(n, u"composite", 2, [self, canvasArg](Runtime& r, const Value&, Args a) {
        const std::string name = js::utf8(r.toStringValue(arg(a, 1)));
        static const std::pair<const char*, CompositeOp> kOps[] = {
            {"source-over", CompositeOp::SourceOver}, {"source-in", CompositeOp::SourceIn}, {"source-out", CompositeOp::SourceOut},
            {"source-atop", CompositeOp::SourceAtop}, {"destination-over", CompositeOp::DestinationOver},
            {"destination-in", CompositeOp::DestinationIn}, {"destination-out", CompositeOp::DestinationOut},
            {"destination-atop", CompositeOp::DestinationAtop}, {"xor", CompositeOp::Xor}, {"copy", CompositeOp::Copy}};
        std::optional<CompositeOp> op;
        std::optional<BlendMode> blend;
        for (const auto& [n, o] : kOps)
            if (name == n) op = o;
        if (!op) {
            if (name == "lighter") blend = BlendMode::PlusLighter;
            else if (name != "normal" && name != "plus-lighter") blend = blendModeNamed(name);
        }
        if (!op && !blend) return Value::boolean(false);
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        s.op = op.value_or(CompositeOp::SourceOver);
        s.blend = blend.value_or(BlendMode::Normal);
        return Value::boolean(true);
    });
    rt.method(n, u"size", 1, [canvasArg](Runtime& r, const Value&, Args a) {
        const auto [w, h] = sizeOf(canvasArg(r, a));
        return Value::object(r.newArray({Value::number(w), Value::number(h)}));
    });
    // A new size (or the same one set again): a fresh, clear bitmap.
    rt.method(n, u"reset", 1, [self, canvasArg, changed](Runtime& r, const Value&, Args a) {
        Node* c = canvasArg(r, a);
        auto it = self->canvases.find(c);
        if (it == self->canvases.end()) return Value::undefined();
        const auto [w, h] = sizeOf(c);
        if (it->second->gl) {
            self->glResize(*it->second->gl, w, h);
            return Value::undefined();
        }
        it->second->pixels = std::make_unique<Canvas>(std::max(1u, w), std::max(1u, h));
        it->second->clip.reset();
        it->second->clip_box.reset();
        it->second->tainted = false;
        it->second->op = CompositeOp::SourceOver;
        it->second->blend = BlendMode::Normal;
        changed(*it->second);
        return Value::undefined();
    });
    // fill(canvas, points, counts, evenOdd, style, matrix, alpha)
    rt.method(n, u"fill", 7, [self, canvasArg, changed, clipped, patternOf, fillPattern](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        const Contours shape = contoursOf(r, arg(a, 1), arg(a, 2));
        if (const auto p = shape.empty() ? std::nullopt : patternOf(r, arg(a, 4), arg(a, 5))) {
            fillPattern(s, shape, r.toBoolean(arg(a, 3)), *p, static_cast<float>(r.toNumber(arg(a, 6))));
            changed(s);
            return Value::undefined();
        }
        Paint paint;
        if (shape.empty() || !paintOf(r, arg(a, 4), arg(a, 5), static_cast<float>(r.toNumber(arg(a, 6))), paint)) return Value::undefined();
        const bool even_odd = r.toBoolean(arg(a, 3));
        clipped(s, [&](Canvas& c) { c.fill(shape, even_odd, paint); });
        changed(s);
        return Value::undefined();
    });
    // stroke(canvas, points, counts, closed (Int32Array), width, cap, join, miter, style, matrix, alpha)
    // The outline of a line drawn along these: the arguments from the points to the miter.
    const auto strokeOf = [](Runtime& r, Args a) {
        const Contours lines = contoursOf(r, arg(a, 1), arg(a, 2));
        const std::vector<float> closed = floatsOf(r, arg(a, 3), true);
        StrokeStyle style;
        style.width = std::max(0.0f, static_cast<float>(r.toNumber(arg(a, 4))));
        style.cap = static_cast<uint8_t>(std::clamp(r.toNumber(arg(a, 5)), 0.0, 2.0));
        style.join = static_cast<uint8_t>(std::clamp(r.toNumber(arg(a, 6)), 0.0, 2.0));
        style.miter_limit = static_cast<float>(r.toNumber(arg(a, 7)));
        Contours outline;
        for (size_t i = 0; style.width > 0 && i < lines.size(); ++i) {
            if (lines[i].size() < 2) continue;
            Contours part = strokeOutline(lines[i], i < closed.size() && closed[i] != 0, style, 1);
            outline.insert(outline.end(), part.begin(), part.end());
        }
        return outline;
    };
    // strokeHas(canvas, points, counts, closed, width, cap, join, miter, x, y): whether the line covers that point.
    rt.method(n, u"strokeHas", 10, [strokeOf](Runtime& r, const Value&, Args a) {
        const Contours outline = strokeOf(r, a);
        const auto x = static_cast<float>(r.toNumber(arg(a, 8))), y = static_cast<float>(r.toNumber(arg(a, 9)));
        // (Its pieces may go round either way: in any of them.)
        return Value::boolean(std::ranges::any_of(outline, [&](const auto& c) { return goRound({c}, x, y); }));
    });
    rt.method(n, u"stroke", 11, [self, canvasArg, changed, clipped, strokeOf, patternOf, fillPattern](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        const Contours outline = strokeOf(r, a);
        if (outline.empty()) return Value::undefined();
        if (const auto p = patternOf(r, arg(a, 8), arg(a, 9))) {
            fillPattern(s, outline, false, *p, static_cast<float>(r.toNumber(arg(a, 10))));
            changed(s);
            return Value::undefined();
        }
        Paint paint;
        if (!paintOf(r, arg(a, 8), arg(a, 9), static_cast<float>(r.toNumber(arg(a, 10))), paint)) return Value::undefined();
        clipped(s, [&](Canvas& c) { c.fill(outline, false, paint); });
        changed(s);
        return Value::undefined();
    });
    // clip(canvas, points, counts, evenOdd): the clip narrows to this shape too.
    rt.method(n, u"clip", 4, [self, canvasArg](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        Canvas shape = Canvas::coverage(s.pixels->width(), s.pixels->height(), contoursOf(r, arg(a, 1), arg(a, 2)), r.toBoolean(arg(a, 3)));
        if (s.clip_box) {
            const auto& b = *s.clip_box;
            Canvas both(s.pixels->width(), s.pixels->height());
            both.setClip(static_cast<float>(b[0]), static_cast<float>(b[1]), static_cast<float>(b[2] - b[0]), static_cast<float>(b[3] - b[1]));
            both.composite(shape, 1, s.clip.get());
            both.resetClip();
            shape = std::move(both);
        }
        // Whole pixels of a rectangle need no mask, nor a layer for each thing drawn through
        // it: just that rectangle drawn in. (11st.co.kr's banner clips to all of its canvas.)
        const Canvas::Covered covered = shape.covered();
        s.clip_box = covered.box;
        s.clip = covered.whole ? nullptr : std::make_unique<Canvas>(std::move(shape));
        return Value::undefined();
    });
    rt.method(n, u"unclip", 1, [self, canvasArg](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        s.clip.reset();
        s.clip_box.reset();
        return Value::undefined();
    });
    rt.method(n, u"clearRect", 5, [self, canvasArg, changed](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        const auto i = [&](size_t k) { return static_cast<int>(std::clamp(std::floor(r.toNumber(arg(a, k))), -1e8, 1e8)); };
        const int x = i(1), y = i(2);
        const int x1 = static_cast<int>(std::clamp(std::ceil(r.toNumber(arg(a, 1)) + r.toNumber(arg(a, 3))), -1e8, 1e8));
        const int y1 = static_cast<int>(std::clamp(std::ceil(r.toNumber(arg(a, 2)) + r.toNumber(arg(a, 4))), -1e8, 1e8));
        s.pixels->clearRect(x, y, x1 - x, y1 - y);
        changed(s);
        return Value::undefined();
    });
    // getImageData(canvas, x, y, w, h): the RGBA bytes, unpremultiplied. This and those that
    // make a file of it give null for a canvas with another site's picture on it.
    rt.method(n, u"read", 5, [self, canvasArg](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        if (s.tainted) return Value::null();
        const auto i = [&](size_t k) { return static_cast<int>(std::clamp(r.toNumber(arg(a, k)), -1e8, 1e8)); };
        const int w = i(3), h = i(4);
        if (w <= 0 || h <= 0 || static_cast<uint64_t>(w) * h > kMaxRasterPixels) r.throwError("RangeError", "IndexSizeError: bad image data size");
        const Raster got = s.pixels->readRect(i(1), i(2), w, h);
        return Value::object(r.newArrayBuffer(std::string_view(reinterpret_cast<const char*>(got.rgba.data()), got.rgba.size())));
    });
    // putImageData(canvas, bytes, w, h, dx, dy)
    rt.method(n, u"write", 6, [self, canvasArg, changed](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        Raster img;
        img.width = static_cast<uint32_t>(std::clamp(r.toNumber(arg(a, 2)), 0.0, 1e5));
        img.height = static_cast<uint32_t>(std::clamp(r.toNumber(arg(a, 3)), 0.0, 1e5));
        std::string bytes;
        if (!r.bufferBytes(arg(a, 1), bytes) || bytes.size() < static_cast<size_t>(img.width) * img.height * 4) return Value::undefined();
        img.rgba.assign(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(img.width) * img.height * 4));
        s.pixels->writeRect(img, static_cast<int>(std::clamp(r.toNumber(arg(a, 4)), -1e8, 1e8)), static_cast<int>(std::clamp(r.toNumber(arg(a, 5)), -1e8, 1e8)));
        changed(s);
        return Value::undefined();
    });
    // drawCanvas(target, source, matrix (source pixels to target), alpha)
    rt.method(n, u"drawCanvas", 4, [self, canvasArg, changed, clipped](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        Node* src = self->node(arg(a, 1));
        if (!src || !src->isHtml("canvas")) return Value::undefined();
        const std::shared_ptr<const Raster> image = self->canvasPixels(src);
        const Matrix m = matrixOf(r, arg(a, 2));
        const float alpha = static_cast<float>(std::clamp(r.toNumber(arg(a, 3)), 0.0, 1.0));
        if (!image || image->empty()) return Value::undefined();
        if (image->tainted) s.tainted = true;
        clipped(s, [&](Canvas& c) { c.drawRaster(*image, m, alpha); });
        changed(s);
        return Value::undefined();
    });
    // text(canvas, text, font, x, y, align (-1 left, 0 centre, 1 right), baseline shift
    // (fraction: 0 alphabetic, 1 top, 0.5 middle, -1 bottom), matrix, style, alpha, maxWidth)
    rt.method(n, u"text", 11, [self, canvasArg, changed, clipped, patternOf](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        if (!self->host.canvas_text) return Value::undefined();
        const std::string text = js::utf8(r.toStringValue(arg(a, 1)));
        const std::string font = js::utf8(r.toStringValue(arg(a, 2)));
        const Matrix m = matrixOf(r, arg(a, 7));
        const float scale = std::clamp(m.scale(), 0.05f, 16.0f);
        const auto got = self->host.canvas_text(text, font, scale, true);
        if (!got || got->mask.empty()) return Value::undefined();
        Paint paint;
        if (const auto p = patternOf(r, arg(a, 8), arg(a, 7))) {
            // (Text in a pattern: in what its colours come to, as a mask takes one colour.)
            if (!p->tile || p->tile->empty()) return Value::undefined();
            if (p->tile->tainted) s.tainted = true;
            uint64_t sum[4] = {};
            for (size_t i = 0; i + 3 < p->tile->rgba.size(); i += 4) {
                const uint64_t w = p->tile->rgba[i + 3];
                for (size_t k = 0; k < 3; ++k) sum[k] += w * p->tile->rgba[i + k];
                sum[3] += w;
            }
            if (!sum[3]) return Value::undefined();
            paint.opacity = std::clamp(static_cast<float>(r.toNumber(arg(a, 9))), 0.0f, 1.0f);
            paint.color = {static_cast<uint8_t>(sum[0] / sum[3]), static_cast<uint8_t>(sum[1] / sum[3]), static_cast<uint8_t>(sum[2] / sum[3]), 255};
        } else if (!paintOf(r, arg(a, 8), arg(a, 7), static_cast<float>(r.toNumber(arg(a, 9))), paint)) {
            return Value::undefined();
        }
        // A gradient's text is drawn in its first colour (as a mask takes one colour).
        Color color = paint.gradient && !paint.gradient->stops.empty() ? paint.gradient->stops.front().color : paint.color;
        const float x = static_cast<float>(r.toNumber(arg(a, 3))), y = static_cast<float>(r.toNumber(arg(a, 4)));
        const double align = r.toNumber(arg(a, 5)), shift = r.toNumber(arg(a, 6));
        float width = got->advance;
        float squeeze = 1;
        const double max_width = r.toNumber(arg(a, 10));
        if (std::isfinite(max_width) && max_width > 0 && width > max_width) squeeze = static_cast<float>(max_width) / width, width = static_cast<float>(max_width);
        const float left = x - (align < 0 ? 0 : align > 0 ? width : width / 2);
        // Where the baseline goes below the top of the text.
        const float drop = shift > 0 ? got->ascent * static_cast<float>(shift) : shift < 0 ? -got->descent : 0;
        const float top = y + drop - got->ascent;
        // The mask's pixels are `scale` to a px: back to px, squeezed, placed, transformed.
        const Matrix place{squeeze / scale, 0, 0, 1 / scale, left, top};
        const Matrix to_canvas = m.after(place);
        const float opacity = paint.opacity * color.a / 255.0f;
        color.a = 255;
        clipped(s, [&](Canvas& c) { c.drawRaster(got->mask, to_canvas, opacity, &color); });
        changed(s);
        return Value::undefined();
    });
    // measure(text, font): [advance, ascent, descent], or null without fonts.
    rt.method(n, u"measure", 2, [self](Runtime& r, const Value&, Args a) {
        if (!self->host.canvas_text) return Value::null();
        const auto got = self->host.canvas_text(js::utf8(r.toStringValue(arg(a, 0))), js::utf8(r.toStringValue(arg(a, 1))), 1, false);
        if (!got) return Value::null();
        return Value::object(r.newArray({Value::number(got->advance), Value::number(got->ascent), Value::number(got->descent)}));
    });
    // drawImage(canvas, url, matrix (image pixels to canvas), alpha): false if it isn't loaded.
    rt.method(n, u"drawImage", 4, [self, canvasArg, changed, clipped](Runtime& r, const Value&, Args a) {
        CanvasSurface& s = self->surfaceOf(canvasArg(r, a));
        if (!self->host.image_pixels) return Value::boolean(false);
        const std::shared_ptr<const Raster> image = self->host.image_pixels(js::utf8(r.toStringValue(arg(a, 1))));
        if (!image || image->empty()) return Value::boolean(false);
        const Matrix m = matrixOf(r, arg(a, 2));
        const float alpha = static_cast<float>(std::clamp(r.toNumber(arg(a, 3)), 0.0, 1.0));
        if (image->tainted) s.tainted = true;
        clipped(s, [&](Canvas& c) { c.drawRaster(*image, m, alpha); });
        changed(s);
        return Value::boolean(true);
    });
    // The name a <video>'s current frame goes by among the page's pictures (for drawImage
    // and texImage2D, as an image's URL would).
    // blobLookup(fn): how a blob: URL's bytes are found (for an <img> of one).
    rt.method(n, u"blobLookup", 1, [self](Runtime&, const Value&, Args a) {
        self->blob_lookup = arg(a, 0);
        return Value::undefined();
    });
    rt.method(n, u"videoKey", 1, [self](Runtime&, const Value&, Args a) {
        Node* v = self->node(arg(a, 0));
        if (!v || !v->isHtml("video")) return Value::string(std::u16string());
        return Value::string(js::utf16(videoSource(v)));
    });
    // decode(bytes, type): an image's bytes (a Blob's, for createImageBitmap) as
    // [width, height, ArrayBuffer of RGBA], or null.
    rt.method(n, u"decode", 2, [self](Runtime& r, const Value&, Args a) {
        std::string bytes;
        if (!self->host.decode_image || !r.bufferBytes(arg(a, 0), bytes)) return Value::null();
        const std::shared_ptr<const Raster> image = self->host.decode_image(bytes, js::utf8(r.toStringValue(arg(a, 1))));
        if (!image || image->empty()) return Value::null();
        const std::string_view rgba(reinterpret_cast<const char*>(image->rgba.data()), image->rgba.size());
        return Value::object(r.newArray({Value::number(image->width), Value::number(image->height), Value::object(r.newArrayBuffer(rgba))}));
    });
    // The size a loaded image's pixels are (0, 0 if it isn't).
    rt.method(n, u"imageSize", 1, [self](Runtime& r, const Value&, Args a) {
        std::shared_ptr<const Raster> image;
        if (self->host.image_pixels) image = self->host.image_pixels(js::utf8(r.toStringValue(arg(a, 0))));
        return Value::object(r.newArray({Value::number(image ? image->width : 0), Value::number(image ? image->height : 0)}));
    });
    // For OffscreenCanvas (the prelude's). twin(canvas, prototype): another object that's
    // this canvas, so what's drawn by it is on the page.
    rt.method(n, u"twin", 2, [self, canvasArg](Runtime& r, const Value&, Args a) {
        Node* c = canvasArg(r, a);
        if (!arg(a, 1).isObject()) r.throwError("TypeError", "no prototype");
        (void)self->wrap(c);   // (kept as long as the canvas's own)
        Object* w = r.allocate<Object>(arg(a, 1).asObject());
        w->host = c;
        w->host_kind = kNodeWrapper;
        return Value::object(w);
    });
    // version(canvas): changes as it's drawn on; 0: never. frame(canvas): [width, height,
    // its pixels] as they'd be shown, whichever its context; null: not to be read.
    rt.method(n, u"version", 1, [self, canvasArg](Runtime& r, const Value&, Args a) {
        const auto it = self->canvases.find(canvasArg(r, a));
        return Value::number(it == self->canvases.end() ? 0 : static_cast<double>(it->second->version));
    });
    rt.method(n, u"frame", 1, [self, canvasArg](Runtime& r, const Value&, Args a) {
        const std::shared_ptr<const Raster> got = self->canvasPixels(canvasArg(r, a));
        if (!got || got->tainted) return Value::null();
        return Value::object(r.newArray({Value::number(got->width), Value::number(got->height),
                                         Value::object(r.newArrayBuffer(std::string_view(reinterpret_cast<const char*>(got->rgba.data()), got->rgba.size())))}));
    });
    // release(canvas): its pixels let go, when it's an ImageBitmap closed or sent away.
    rt.method(n, u"release", 1, [self, canvasArg](Runtime& r, const Value&, Args a) {
        const auto it = self->canvases.find(canvasArg(r, a));
        if (it != self->canvases.end() && !it->second->gl) self->canvases.erase(it);
        return Value::undefined();
    });
    rt.method(n, u"png", 1, [self, canvasArg](Runtime& r, const Value&, Args a) {
        const std::shared_ptr<const Raster> pixels = self->canvasPixels(canvasArg(r, a));
        if (pixels->tainted) return Value::null();
        const std::string png = encodePng(*pixels);
        return Value::object(r.newArrayBuffer(png));
    });
    rt.method(n, u"dataUrl", 1, [self, canvasArg](Runtime& r, const Value&, Args a) {
        const std::shared_ptr<const Raster> pixels = self->canvasPixels(canvasArg(r, a));
        if (pixels->tainted) return Value::null();
        const std::string png = encodePng(*pixels);
        return Value::string(base64(png, u"data:image/png;base64,"));
    });
    rt.put(rt.global(), u"__xwebCanvas2d", Value::object(n), js::kWritable | js::kConfigurable);
    // For live lists (childNodes, children, getElementsBy*): what they hold may have
    // changed once this has.
    rt.put(rt.global(), u"__xwebDomVersion", Value::object(rt.newFunction(u"domVersion", 0, [self](Runtime&, const Value&, Args) {
        return Value::number(static_cast<double>(self->dom_version));
    })), js::kWritable | js::kConfigurable);
    // Marks an object [[IsHTMLDDA]], for document.all (the prelude's; then it's gone).
    rt.put(rt.global(), u"__xwebHTMLDDA", Value::object(rt.newFunction(u"htmlDDA", 1, [](Runtime&, const Value&, Args a) {
        if (!a.empty() && a[0].isObject()) a[0].asObject()->html_dda = true;
        return Value::undefined();
    })), js::kWritable | js::kConfigurable);
}

std::optional<PageScript::GpuFrame> PageScript::canvasOnGpu(const Node* canvas) const {
    const auto it = impl_->canvases.find(canvas);
    if (it == impl_->canvases.end() || !it->second->gl) return std::nullopt;
    return impl_->glOnGpu(*it->second->gl);
}

std::shared_ptr<const Raster> PageScript::canvasImage(const Node* canvas, uint64_t& version) const {
    const auto it = impl_->canvases.find(canvas);
    if (it == impl_->canvases.end()) return nullptr;
    const Impl::CanvasSurface& s = *it->second;
    if (s.gl) return impl_->glShown(*s.gl, version);
    if (!s.shown || s.shown_version != s.version) {
        s.shown = std::make_shared<const Raster>(s.pixels->toRaster());
        s.shown_version = s.version;
    }
    version = s.version;
    return s.shown;
}

}  // namespace fbx::xweb
