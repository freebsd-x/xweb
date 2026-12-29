// SVG, drawn from the document tree: the shapes, paths, groups, <use>, gradients and
// clip paths that icons and logos are made of. Styles come from the cascade, which has
// already turned presentation attributes into declarations; what an element doesn't set
// itself it inherits from whatever it's drawn inside, which for a <use> is the <use>.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>

#include "xweb/css.h"
#include "xweb/html_parser.h"
#include "xweb/paint.h"
#include "xweb/url.h"

namespace fbx::xweb {

namespace {

constexpr size_t kMaxSvgElements = 200'000;   // drawn, in one image
constexpr int kMaxSvgDepth = 256;
constexpr int kMaxLayerDepth = 8;   // nested group opacity and clip paths
constexpr size_t kMaxDashPieces = 100'000;

bool isSvg(const Node* n, std::string_view name) {
    return n && n->type == NodeType::Element && n->ns == Namespace::Svg && n->name == name;
}

// A number, maybe with a unit or percent. Percentages come back in `percent`.
bool parseLength(const std::string& text, float& value, bool& percent) {
    const char* s = text.c_str();
    while (*s == ' ' || *s == '\t' || *s == '\n') ++s;
    char* end = nullptr;
    value = std::strtof(s, &end);
    if (end == s || !std::isfinite(value)) return false;
    std::string unit(end);
    while (!unit.empty() && (unit.back() == ' ' || unit.back() == '\t' || unit.back() == '\n')) unit.pop_back();
    percent = false;
    if (unit.empty() || unit == "px") return true;
    if (unit == "%") { percent = true; return true; }
    if (unit == "em") { value *= 16; return true; }
    if (unit == "pt") { value *= 4.0f / 3.0f; return true; }
    if (unit == "pc") { value *= 16; return true; }
    if (unit == "in") { value *= 96; return true; }
    if (unit == "cm") { value *= 96 / 2.54f; return true; }
    if (unit == "mm") { value *= 96 / 25.4f; return true; }
    return false;
}

std::optional<float> lengthAttr(const Node* n, const char* name, float percent_of) {
    const std::string* v = n->attr(name);
    if (!v) return std::nullopt;
    float value = 0;
    bool percent = false;
    if (!parseLength(*v, value, percent)) return std::nullopt;
    return percent ? value * percent_of / 100.0f : value;
}

std::vector<float> numberList(const std::string& text) {
    std::vector<float> out;
    const char* s = text.c_str();
    while (*s && out.size() < 1'000'000) {
        while (*s == ' ' || *s == ',' || *s == '\t' || *s == '\n' || *s == '\r') ++s;
        if (!*s) break;
        char* end = nullptr;
        const float v = std::strtof(s, &end);
        if (end == s || !std::isfinite(v)) break;
        out.push_back(v);
        s = end;
    }
    return out;
}

const std::string* hrefOf(const Node* n) {
    if (const std::string* h = n->attr("href")) return h;
    return n->attr("xlink:href");
}

struct ViewBox {
    float x = 0, y = 0, w = 0, h = 0;
};

std::optional<ViewBox> viewBoxOf(const Node* n) {
    const std::string* v = n->attr("viewBox");
    if (!v) return std::nullopt;
    const std::vector<float> nums = numberList(*v);
    if (nums.size() != 4 || nums[2] <= 0 || nums[3] <= 0) return std::nullopt;
    return ViewBox{nums[0], nums[1], nums[2], nums[3]};
}

// What viewBox and preserveAspectRatio make of a viewport this size.
Matrix viewBoxTransform(const Node* n, const ViewBox& vb, float width, float height) {
    std::string par = n->attr("preserveAspectRatio") ? *n->attr("preserveAspectRatio") : "xMidYMid meet";
    float sx = width / vb.w, sy = height / vb.h;
    if (par.find("none") != std::string::npos) return Matrix::scaling(sx, sy).after(Matrix::translate(-vb.x, -vb.y));
    const bool slice = par.find("slice") != std::string::npos;
    const float s = slice ? std::max(sx, sy) : std::min(sx, sy);
    float tx = -vb.x * s, ty = -vb.y * s;
    const float extra_w = width - vb.w * s, extra_h = height - vb.h * s;
    if (par.find("xMid") != std::string::npos) tx += extra_w / 2;
    else if (par.find("xMax") != std::string::npos) tx += extra_w;
    if (par.find("YMid") != std::string::npos) ty += extra_h / 2;
    else if (par.find("YMax") != std::string::npos) ty += extra_h;
    return {s, 0, 0, s, tx, ty};
}

// Polylines into dashes.
std::vector<std::vector<Point>> dashed(const std::vector<Point>& in, bool closed, const std::vector<float>& dashes, float offset) {
    std::vector<std::vector<Point>> out;
    float total = 0;
    for (float d : dashes) total += d;
    if (total <= 0 || in.size() < 2) return {in};
    std::vector<Point> pts = in;
    if (closed) pts.push_back(in.front());
    size_t idx = 0;
    float left = 0;
    offset = std::fmod(offset, total);
    if (offset < 0) offset += total;
    while (offset > 0) {
        if (offset >= dashes[idx]) {
            offset -= dashes[idx];
            idx = (idx + 1) % dashes.size();
        } else {
            left = dashes[idx] - offset;
            offset = 0;
            break;
        }
    }
    if (left == 0) left = dashes[idx];
    bool on = idx % 2 == 0;
    std::vector<Point> piece;
    if (on) piece.push_back(pts[0]);
    for (size_t i = 0; i + 1 < pts.size() && out.size() < kMaxDashPieces; ++i) {
        Point a = pts[i];
        const Point b = pts[i + 1];
        float seg = std::hypot(b.x - a.x, b.y - a.y);
        while (seg > 0 && out.size() < kMaxDashPieces) {
            if (left >= seg) {
                left -= seg;
                if (on) piece.push_back(b);
                seg = 0;
            } else {
                const float t = left / seg;
                const Point m{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
                if (on) {
                    piece.push_back(m);
                    out.push_back(std::move(piece));
                    piece.clear();
                } else {
                    piece = {m};
                }
                on = !on;
                seg -= left;
                a = m;
                idx = (idx + 1) % dashes.size();
                left = dashes[idx];
            }
        }
    }
    if (on && piece.size() > 1) out.push_back(std::move(piece));
    return out;
}

// What's inherited as drawing goes down the tree.
struct State {
    Matrix m;
    SvgPaint fill{SvgPaint::Kind::Color, Color{0, 0, 0, 255}};
    SvgPaint stroke;
    float stroke_width = 1, miter = 4, dash_offset = 0, fill_opacity = 1, stroke_opacity = 1;
    bool even_odd = false, hidden = false;
    uint8_t cap = 0, join = 0;
    bool stroke_first = false, non_scaling = false;   // paint-order; vector-effect (its own alone)
    std::shared_ptr<const std::vector<float>> dashes;
    Color color{0, 0, 0, 255};
    float vp_w = 0, vp_h = 0;   // the nearest viewport, for percentages
};

struct Shape {
    std::vector<std::pair<std::vector<Point>, bool>> contours;   // user space; closed?
    bool fillable = true;
};

class Renderer {
public:
    const SvgUseResolver* external_ = nullptr;
    const SvgImageResolver* images_ = nullptr;
    const SvgTextResolver* texts_ = nullptr;
    float pixel_ = 1;   // the canvas's pixels to one of the page's
    Renderer(const Node& root, Canvas& canvas, const StyledDocument* styles) : canvas_(canvas), styles_(styles) {
        const Node* top = &root;
        while (top->parent) top = top->parent;
        std::vector<const Node*> todo{top};
        while (!todo.empty() && ids_.size() < 200'000) {
            const Node* n = todo.back();
            todo.pop_back();
            if (n->isElement())
                if (const std::string* id = n->attr("id")) ids_.emplace(*id, n);
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
    }

    // A picture: a bitmap or another SVG file, which the embedder has fetched (images_),
    // in its box (x, y, width, height; its own size where they're not given) as
    // preserveAspectRatio places it.
    void drawImage(const Node* n, const State& s, Canvas& into, float opacity) {
        const std::string* href = hrefOf(n);
        if (!href || href->empty() || !images_ || !*images_) return;
        const float x = lengthAttr(n, "x", s.vp_w).value_or(0), y = lengthAttr(n, "y", s.vp_h).value_or(0);
        std::optional<float> w = lengthAttr(n, "width", s.vp_w), h = lengthAttr(n, "height", s.vp_h);
        if ((w && *w <= 0) || (h && *h <= 0)) return;
        const float scale = s.m.scale();
        const auto device = [scale](std::optional<float> v) {
            return v ? static_cast<uint32_t>(std::clamp(std::ceil(*v * scale), 1.0f, 4096.0f)) : 0u;
        };
        std::shared_ptr<const Raster> pixels = (*images_)(*href, w && h ? device(w) : 0, w && h ? device(h) : 0);
        if (!pixels || pixels->empty()) return;
        const float rw = static_cast<float>(pixels->width), rh = static_cast<float>(pixels->height);
        // Its own size where none is given (in its pixels, as the page's CSS pixels).
        if (!w && !h) {
            w = rw / std::max(scale, 1e-6f);
            h = rh / std::max(scale, 1e-6f);
        } else if (!w) {
            w = *h * rw / rh;
        } else if (!h) {
            h = *w * rh / rw;
        }
        const Matrix place = viewBoxTransform(n, ViewBox{0, 0, rw, rh}, *w, *h);
        into.drawRaster(*pixels, s.m.after(Matrix::translate(x, y)).after(place), opacity);
    }

    // ── Text ──
    // A <text>: its characters (and its <tspan>s', each where it says, or on from the last),
    // in its font, from x, y (and dx, dy) on its baseline, as text-anchor puts it; filled.
    // The glyphs are the embedder's (texts_).
    static float textLength(const std::string* v, float em, float percent_of, float fallback) {
        if (!v) return fallback;
        const std::string first = v->substr(0, v->find_first_of(" ,\t\n"));
        if (first.empty()) return fallback;
        char* end = nullptr;
        const float n = std::strtof(first.c_str(), &end);
        if (end == first.c_str() || !std::isfinite(n)) return fallback;
        const std::string unit(end);
        if (unit == "em") return n * em;
        if (unit == "ex") return n * em / 2;
        if (unit == "%") return n * percent_of / 100;
        if (unit == "pt") return n * 4 / 3;
        return n;
    }
    static std::string anchorOf(const Node* n) {
        for (const Node* a = n; a && a->isElement(); a = a->parent) {
            if (const std::string* v = a->attr("text-anchor")) return *v;
            if (const std::string* st = a->attr("style")) {
                const size_t at = st->find("text-anchor");
                if (at != std::string::npos) {
                    const size_t colon = st->find(':', at);
                    if (colon != std::string::npos) {
                        std::string v = st->substr(colon + 1, st->find(';', colon) - colon - 1);
                        v.erase(0, v.find_first_not_of(' '));
                        v.erase(v.find_last_not_of(' ') + 1);
                        return v;
                    }
                }
            }
            if (isSvg(a, "svg")) break;
        }
        return "start";
    }
    // Its font: the cascade's, with the presentation attributes (font-size="24") where no
    // style sheet set the property (it's then what the parent has, a presentation
    // attribute being below any rule), and what such an attribute on an ancestor (a <g>, the
    // <text> around a <tspan>) gave it otherwise.
    struct Font {
        float size = 16;
        int weight = 400;
        bool italic = false;
        std::string family = "sans-serif";
    };
    Font fontParts(const Node* n, int depth = 0) const {
        const ComputedStyle* st = styleOf(n);
        Font f;
        if (st) f = {st->font_size, st->font_weight, st->italic, st->font_family};
        const bool svg_parent = n->parent && n->parent->isElement() && n->parent->ns == Namespace::Svg && !isSvg(n, "svg") && depth < 32;
        if (!svg_parent) return f;
        const ComputedStyle* up = styleOf(n->parent);
        const Font inherited = fontParts(n->parent, depth + 1);
        // (Unset by the cascade: the same as the parent's in it.)
        if (!st || !up || st->font_size == up->font_size) f.size = inherited.size;
        if (!st || !up || st->font_weight == up->font_weight) f.weight = inherited.weight;
        if (!st || !up || st->italic == up->italic) f.italic = inherited.italic;
        if (!st || !up || st->font_family == up->font_family) f.family = inherited.family;
        if (const std::string* v = n->attr("font-size"); v && (!st || !up || st->font_size == up->font_size))
            f.size = std::clamp(textLength(v, inherited.size, inherited.size, f.size), 1.0f, 1000.0f);
        if (const std::string* v = n->attr("font-weight"); v && (!st || !up || st->font_weight == up->font_weight)) {
            if (*v == "bold" || *v == "bolder") f.weight = 700;
            else if (*v == "normal") f.weight = 400;
            else if (*v == "lighter") f.weight = 300;
            else if (const int w = std::atoi(v->c_str()); w >= 100 && w <= 900) f.weight = w;
        }
        if (const std::string* v = n->attr("font-style"); v && (!st || !up || st->italic == up->italic)) f.italic = *v == "italic" || *v == "oblique";
        if (const std::string* v = n->attr("font-family"); v && !v->empty() && (!st || !up || st->font_family == up->font_family)) f.family = *v;
        return f;
    }
    std::string fontOf(const Node* n, float& size) const {
        const Font f = fontParts(n);
        size = f.size;
        char px[48];
        std::snprintf(px, sizeof px, "%d %gpx ", f.weight, static_cast<double>(f.size));
        return (f.italic ? std::string("italic ") : std::string()) + px + f.family;
    }
    // A <text> whose words follow a <textPath>'s path (MDN's mandala, text round circles):
    // each character at its distance along the path (from startOffset, spread to
    // textLength if given), turned to the path's direction there, dy across it.
    void drawTextOnPath(const Node* n, const Node* tp, const State& s, Canvas& into, float opacity) {
        const std::string* href = hrefOf(tp);
        if (!href || href->empty()) return;
        const Node* target = lookup(*href);
        if (!target || target->ns != Namespace::Svg || target->name != "path") return;
        const Shape shape = shapeOf(target, s);
        // The path as distances along it, its pieces one after another (a move between
        // them adds nothing: "M200,200 m-150,0 a..." is a lone point and then a circle).
        std::vector<Point> pts;
        std::vector<float> at;
        for (const auto& [contour, closed] : shape.contours) {
            for (size_t i = 0; i <= contour.size(); ++i) {
                if (i == contour.size() && !(closed && contour.size() > 1)) break;
                const Point p = contour[i % contour.size()];
                const bool jump = i == 0;   // (from the last piece: no length)
                at.push_back(pts.empty() ? 0 : at.back() + (jump ? 0 : std::hypot(p.x - pts.back().x, p.y - pts.back().y)));
                pts.push_back(p);
            }
        }
        if (pts.size() < 2) return;
        const float total = at.back();
        if (!(total > 0)) return;
        // The characters, each with the element whose fill it takes.
        struct Ch {
            const Node* el;
            std::string text;
        };
        std::vector<Ch> chars;
        bool space = true;
        const auto collect = [&](const auto& self, const Node* el) -> void {
            for (const Node* c : el->children) {
                if (c->type == NodeType::Text) {
                    const std::string& d = c->data;
                    for (size_t i = 0; i < d.size() && chars.size() < 4000;) {
                        const unsigned char b = static_cast<unsigned char>(d[i]);
                        const size_t len = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
                        const std::string one = d.substr(i, len);
                        i += len;
                        const bool white = one == " " || one == "\n" || one == "\t" || one == "\r";
                        if (white) {
                            if (!space) chars.push_back({el, " "});
                            space = true;
                        } else {
                            chars.push_back({el, one == "\xC2\xA0" ? std::string(" ") : one});
                            space = false;
                        }
                    }
                } else if (c->isElement() && c->ns == Namespace::Svg && (c->name == "tspan" || c->name == "a")) {
                    self(self, c);
                }
            }
        };
        collect(collect, tp);
        while (!chars.empty() && chars.back().text == " ") chars.pop_back();
        if (chars.empty()) return;
        const float scale = std::clamp(s.m.scale(), 0.25f, 8.0f);
        std::map<std::string, std::optional<SvgTextRun>> cache;   // by font and character
        std::vector<const std::optional<SvgTextRun>*> glyphs(chars.size(), nullptr);
        float advance = 0;
        for (size_t i = 0; i < chars.size(); ++i) {
            float size = 16;
            const std::string font = fontOf(chars[i].el, size);
            const std::string key = font + '\n' + chars[i].text;
            auto it = cache.find(key);
            if (it == cache.end()) it = cache.emplace(key, (*texts_)(chars[i].text, font, scale)).first;
            glyphs[i] = &it->second;
            if (it->second) advance += it->second->advance;
        }
        float em = 16;
        (void)fontOf(n, em);
        float pos = textLength(tp->attr("startOffset"), em, total, 0);
        if (const std::string* so = tp->attr("startOffset"); so && so->find('%') != std::string::npos) pos = total * std::strtof(so->c_str(), nullptr) / 100;
        pos += textLength(n->attr("dx"), em, s.vp_w, 0);
        const float across = textLength(n->attr("dy"), em, s.vp_h, 0) + textLength(tp->attr("dy"), em, s.vp_h, 0);
        // textLength: the space between the characters made up to it (lengthAdjust="spacing").
        float spacing = 0;
        if (const std::string* tl = tp->attr("textLength") ? tp->attr("textLength") : n->attr("textLength"))
            if (const float want = textLength(tl, em, total, 0); want > 0 && chars.size() > 1) spacing = (want - advance) / static_cast<float>(chars.size());
        const std::string anchor = tp->attr("text-anchor") ? anchorOf(tp) : anchorOf(n);
        if (anchor == "middle") pos -= (advance + spacing * static_cast<float>(chars.size())) / 2;
        else if (anchor == "end") pos -= advance + spacing * static_cast<float>(chars.size());
        size_t seg = 1;
        for (size_t i = 0; i < chars.size(); ++i) {
            const std::optional<SvgTextRun>& g = *glyphs[i];
            if (!g) continue;
            const float mid = pos + g->advance / 2;
            pos += g->advance + spacing;
            if (mid < 0 || mid > total || g->mask.empty()) continue;   // off the path: not drawn
            while (seg + 1 < at.size() && at[seg] < mid) ++seg;
            while (seg > 1 && at[seg - 1] > mid) --seg;
            const Point a = pts[seg - 1], b = pts[seg];
            const float len = at[seg] - at[seg - 1];
            const float t = len > 0 ? (mid - at[seg - 1]) / len : 0;
            const Point here{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
            const float angle = len > 0 ? std::atan2(b.y - a.y, b.x - a.x) : 0;
            // Its fill: the textPath's and each tspan's it's in, outermost first.
            State rs = s;
            std::vector<const Node*> chain;
            for (const Node* up = chars[i].el; up && up != n && chain.size() < 16; up = up->parent) chain.push_back(up);
            for (auto e = chain.rbegin(); e != chain.rend(); ++e) apply(*e, rs);
            const Shape none;
            const std::optional<Paint> paint = paintFor(rs.fill, rs, none, rs.fill_opacity * opacity);
            if (!paint) continue;
            Color color = paint->gradient && !paint->gradient->stops.empty() ? paint->gradient->stops.front().color : paint->color;
            const float alpha = paint->opacity * static_cast<float>(color.a) / 255.0f;
            color.a = 255;
            const float cs = std::cos(angle), sn = std::sin(angle);
            const Matrix turn{cs, sn, -sn, cs, here.x, here.y};
            const Matrix place{1 / scale, 0, 0, 1 / scale, -g->advance / 2, across - g->ascent};
            into.drawRaster(g->mask, s.m.after(turn).after(place), alpha, &color);
        }
    }

    void drawText(const Node* n, const State& s, Canvas& into, float opacity) {
        if (!texts_ || !*texts_) return;
        for (const Node* c : n->children)
            if (c->isElement() && c->ns == Namespace::Svg && c->name == "textPath") {
                drawTextOnPath(n, c, s, into, opacity);
                return;
            }
        struct Run {
            const Node* el;
            std::string text;
            std::optional<float> x, y;
            float dx = 0, dy = 0;
        };
        std::vector<Run> runs;
        float em = 16;
        (void)fontOf(n, em);
        runs.push_back({n, {}, textLength(n->attr("x"), em, s.vp_w, 0), textLength(n->attr("y"), em, s.vp_h, 0),
                        textLength(n->attr("dx"), em, s.vp_w, 0), textLength(n->attr("dy"), em, s.vp_h, 0)});
        const auto collect = [&](const auto& self, const Node* el) -> void {
            for (const Node* c : el->children) {
                if (c->type == NodeType::Text) {
                    runs.back().text += c->data;
                } else if (c->isElement() && c->ns == Namespace::Svg && (c->name == "tspan" || c->name == "a")) {
                    float cem = em;
                    (void)fontOf(c, cem);
                    Run r{c, {}, std::nullopt, std::nullopt, textLength(c->attr("dx"), cem, s.vp_w, 0), textLength(c->attr("dy"), cem, s.vp_h, 0)};
                    if (c->attr("x")) r.x = textLength(c->attr("x"), cem, s.vp_w, 0);
                    if (c->attr("y")) r.y = textLength(c->attr("y"), cem, s.vp_h, 0);
                    runs.push_back(std::move(r));
                    self(self, c);
                    runs.push_back({el, {}, std::nullopt, std::nullopt, 0, 0});   // the parent's again after it
                }
            }
        };
        collect(collect, n);
        // Spaces as XML has them by default: runs of white space one, none at the ends.
        bool space = true;
        for (Run& r : runs) {
            std::string out;
            for (const char c : r.text) {
                const bool white = c == ' ' || c == '\n' || c == '\t' || c == '\r';
                if (white) {
                    if (!space) out += ' ';
                    space = true;
                } else {
                    out += c;
                    space = false;
                }
            }
            r.text = std::move(out);
        }
        for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
            if (it->text.empty()) continue;
            if (it->text.back() == ' ') it->text.pop_back();
            break;
        }
        const std::string anchor = anchorOf(n);
        const float scale = std::clamp(s.m.scale(), 0.25f, 8.0f);
        // Each run's glyphs first: an anchor moves a whole chunk (the runs from one with an x
        // up to the next), so its width has to be known before any of it is placed.
        std::vector<std::optional<SvgTextRun>> glyphs(runs.size());
        for (size_t i = 0; i < runs.size(); ++i) {
            if (runs[i].text.empty()) continue;
            float size = 16;
            glyphs[i] = (*texts_)(runs[i].text, fontOf(runs[i].el, size), scale);
        }
        float pen_x = 0, pen_y = 0;
        for (size_t i = 0; i < runs.size(); ++i) {
            Run& r = runs[i];
            if (r.x) pen_x = *r.x;
            if (r.y) pen_y = *r.y;
            if ((i == 0 || r.x) && anchor != "start") {
                float chunk = r.dx;
                for (size_t k = i; k < runs.size() && (k == i || !runs[k].x); ++k) {
                    if (k != i) chunk += runs[k].dx;
                    if (glyphs[k]) chunk += glyphs[k]->advance;
                }
                pen_x -= anchor == "middle" ? chunk / 2 : anchor == "end" ? chunk : 0.0f;
            }
            pen_x += r.dx;
            pen_y += r.dy;
            if (r.text.empty() || !glyphs[i]) continue;
            const std::optional<SvgTextRun>& got = glyphs[i];
            State rs = s;
            if (r.el != n) apply(r.el, rs);
            const Shape none;
            const std::optional<Paint> paint = paintFor(rs.fill, rs, none, rs.fill_opacity * opacity);
            const float left = pen_x;
            if (paint && !got->mask.empty()) {
                Color color = paint->gradient && !paint->gradient->stops.empty() ? paint->gradient->stops.front().color : paint->color;
                const float alpha = paint->opacity * static_cast<float>(color.a) / 255.0f;
                color.a = 255;
                const Matrix place{1 / scale, 0, 0, 1 / scale, left, pen_y - got->ascent};
                into.drawRaster(got->mask, s.m.after(place), alpha, &color);
            }
            pen_x = left + got->advance;
        }
    }

    void drawRoot(const Node& svg, float width, float height, Color color, const SvgSize* natural) {
        State s;
        s.color = color;
        s.vp_w = width;
        s.vp_h = height;
        if (auto vb = viewBoxOf(&svg)) {
            s.m = viewBoxTransform(&svg, *vb, width, height);
            s.vp_w = vb->w;
            s.vp_h = vb->h;
        } else if (natural && natural->width && natural->height && *natural->width > 0 && *natural->height > 0) {
            s.m = Matrix::scaling(width / *natural->width, height / *natural->height);
            s.vp_w = *natural->width;
            s.vp_h = *natural->height;
        }
        // (In a page, with what its ancestors there give it: fill: currentColor on a button.)
        apply(&svg, s, natural ? 0 : ~0u);
        // An image's own opacity, all of it faded together (htmx.org's topo.svg at
        // .022). In a page, the page's box fades it.
        if (natural)
            if (const float opacity = elementOpacity(&svg); opacity < 1) {
                if (opacity <= 0) return;
                Canvas layer(canvas_.width(), canvas_.height());
                ++layers_;
                children(&svg, s, 0, layer);
                --layers_;
                canvas_.composite(layer, opacity, nullptr, BlendMode::Normal);
                return;
            }
        children(&svg, s, 0, canvas_);
    }

private:
    const ComputedStyle* styleOf(const Node* n) const { return styles_ ? styles_->styleOf(n) : nullptr; }

    // An element's own settings over what it inherits.
    void apply(const Node* n, State& s, uint32_t inherited = 0) const {
        const ComputedStyle* st = styleOf(n);
        if (!st) {
            attributeFallback(n, s);
            return;
        }
        const uint32_t set = st->svg_set | inherited;
        if (set & kSetColor) s.color = st->color;
        if (set & kSetFill) s.fill = st->fill;
        if (set & kSetStroke) s.stroke = st->stroke;
        if (set & kSetStrokeWidth) s.stroke_width = st->stroke_width;
        if (set & kSetMiter) s.miter = st->stroke_miterlimit;
        if (set & kSetDashOffset) s.dash_offset = st->stroke_dashoffset;
        if (set & kSetFillOpacity) s.fill_opacity = st->fill_opacity;
        if (set & kSetStrokeOpacity) s.stroke_opacity = st->stroke_opacity;
        if (set & kSetFillRule) s.even_odd = st->fill_evenodd;
        if (set & kSetLinecap) s.cap = st->stroke_linecap;
        if (set & kSetLinejoin) s.join = st->stroke_linejoin;
        if (set & kSetPaintOrder) s.stroke_first = st->stroke_first;
        s.non_scaling = st->non_scaling_stroke;
        if (set & kSetDash) s.dashes = st->stroke_dasharray;
        if (set & kSetVisibility) s.hidden = st->hidden;
    }

    // No cascade for this element: its fill and stroke attributes, at least.
    static void attributeFallback(const Node* n, State& s) {
        const auto paint = [&](const char* name, SvgPaint& into) {
            const std::string* v = n->attr(name);
            if (!v) return;
            const std::string t = *v;
            if (t == "none") { into = {}; return; }
            if (t == "currentColor" || t == "currentcolor") { into = {SvgPaint::Kind::CurrentColor}; return; }
            if (t.starts_with("url(")) {
                const size_t hash = t.find('#'), close = t.find(')');
                if (hash != std::string::npos && close != std::string::npos && close > hash) into = {SvgPaint::Kind::Url, {}, t.substr(hash, close - hash)};
                return;
            }
            Color c;
            if (parseColor(css::tokenize(t), s.color, c)) into = {SvgPaint::Kind::Color, c};
        };
        paint("fill", s.fill);
        paint("stroke", s.stroke);
        if (auto w = lengthAttr(n, "stroke-width", 100)) s.stroke_width = std::max(0.0f, *w);
        if (const std::string* v = n->attr("fill-rule")) s.even_odd = *v == "evenodd";
        const std::string* effect = n->attr("vector-effect");
        s.non_scaling = effect && *effect == "non-scaling-stroke";
    }

    float elementOpacity(const Node* n) const {
        const ComputedStyle* st = styleOf(n);
        if (st) return st->opacity;
        if (auto o = lengthAttr(n, "opacity", 1)) return std::clamp(*o, 0.0f, 1.0f);
        return 1;
    }

    // A filter="url(#id)": what it makes of the element drawn alone (`source`), in its user
    // space `m`; null when it has a primitive or unit we don't do (then it's drawn as it is).
    // Gaussian blur, offset, flood, composite (over, in, out, atop), merge, colour matrix,
    // blend, drop shadow: shadows and glows (freebsd.org's beastie's blurred shadow and
    // highlight; the shadows Figma writes, comic.naver.com's round buttons').
    std::optional<Canvas> filtered(const Node* f, const Canvas& source, const Matrix& m) const {
        // Where nothing's drawn nothing comes of most filters, further off than they reach:
        // only the rest is worked on (11st.co.kr's sheet of icons has four with shadows, 25
        // pixels each, and all 435x404 of it was blurred for every step of each: 150 ms).
        if (const auto reach = filterReach(f, m)) {
            std::array<int, 4> box = source.covered().box;
            if (box[2] <= box[0]) return std::nullopt;   // (nothing drawn, nothing made)
            const int w = static_cast<int>(source.width()), h = static_cast<int>(source.height());
            box = {std::max(0, box[0] - reach->first), std::max(0, box[1] - reach->second), std::min(w, box[2] + reach->first), std::min(h, box[3] + reach->second)};
            if (static_cast<int64_t>(box[2] - box[0]) * (box[3] - box[1]) < static_cast<int64_t>(w) * h * 3 / 4) {
                const auto part = filteredWhole(f, source.cropped(box), m);
                if (!part) return std::nullopt;
                Canvas out(source.width(), source.height());
                out.put(*part, box[0], box[1]);
                return out;
            }
        }
        return filteredWhole(f, source, m);
    }
    static void twoNumbers(const std::string* v, float& a, float& b) {
        a = b = 0;
        if (!v) return;
        char* end = nullptr;
        a = std::strtof(v->c_str(), &end);
        while (end && (*end == ' ' || *end == ',')) ++end;
        b = end && *end ? std::strtof(end, nullptr) : a;
    }
    // How far, across and down, what a filter makes can be from what it's given; null when
    // it makes something everywhere (a flood seen, a matrix adding alpha), or can't be told.
    std::optional<std::pair<int, int>> filterReach(const Node* f, const Matrix& m) const {
        constexpr int64_t kMost = 1 << 20;
        const float scale_x = std::hypot(m.a, m.b), scale_y = std::hypot(m.c, m.d);
        int64_t across = 0, down = 0;
        std::map<std::string, bool> named;   // whether each result is everywhere
        bool last = false;
        const auto everywhere = [&](const Node* p, const char* attr) {
            const std::string* in = p->attr(attr);
            if (!in || in->empty()) return last;
            const auto it = named.find(*in);
            return it != named.end() && it->second;   // (one there isn't: the filter's given up)
        };
        const auto moved = [&](float dx, float dy) {
            across += std::min<int64_t>(kMost, std::llabs(std::llround(std::clamp(m.a * dx + m.c * dy, -1e6f, 1e6f))));
            down += std::min<int64_t>(kMost, std::llabs(std::llround(std::clamp(m.b * dx + m.d * dy, -1e6f, 1e6f))));
        };
        const auto blurred = [&](float sx, float sy) {
            across += Canvas::blurReach(sx * scale_x);
            down += Canvas::blurReach(sy * scale_y);
        };
        const auto alpha = [&](const Node* p) {
            Color c{0, 0, 0, 255};
            if (const std::string* fc = p->attr("flood-color")) (void)parseColor(css::tokenize(*fc), Color{0, 0, 0, 255}, c);
            return c.a > 0 && lengthAttr(p, "flood-opacity", 1).value_or(1) > 0;
        };
        for (const Node* p : f->children) {
            if (!p->isElement() || p->ns != Namespace::Svg) continue;
            bool out = false;
            if (p->name == "feGaussianBlur" || p->name == "feOffset" || p->name == "feDropShadow") {
                // (What's everywhere has edges to move or blur: the canvas's own.)
                if (everywhere(p, "in")) return std::nullopt;
                float sx = 0, sy = 0;
                const bool shadow = p->name == "feDropShadow";
                if (shadow) sx = sy = 2;
                if (const std::string* sd = p->attr("stdDeviation"); sd && p->name != "feOffset") twoNumbers(sd, sx, sy);
                blurred(sx, sy);
                if (p->name != "feGaussianBlur") moved(lengthAttr(p, "dx", 0).value_or(shadow ? 2.0f : 0.0f), lengthAttr(p, "dy", 0).value_or(shadow ? 2.0f : 0.0f));
            } else if (p->name == "feFlood") {
                out = alpha(p);
            } else if (p->name == "feColorMatrix") {
                const auto matrix = colorMatrixOf(p);
                if (!matrix) return std::nullopt;
                out = everywhere(p, "in") || (*matrix)[19] > 0;
            } else if (p->name == "feComposite") {
                const bool a = everywhere(p, "in"), b = everywhere(p, "in2");
                const std::string* op = p->attr("operator");
                out = !op || *op == "over" ? a || b : *op == "in" ? a && b : *op == "atop" ? b : a;
            } else if (p->name == "feBlend") {
                out = everywhere(p, "in") || everywhere(p, "in2");
            } else if (p->name == "feMerge") {
                for (const Node* k : p->children)
                    if (k->isElement() && k->name == "feMergeNode" && everywhere(k, "in")) out = true;
            } else {
                return std::nullopt;
            }
            if (across > kMost || down > kMost) return std::nullopt;
            if (const std::string* r = p->attr("result"); r && !r->empty()) named[*r] = out;
            last = out;
        }
        if (last) return std::nullopt;
        return std::pair{static_cast<int>(across), static_cast<int>(down)};
    }
    std::optional<Canvas> filteredWhole(const Node* f, const Canvas& source, const Matrix& m) const {
        if (const std::string* u = f->attr("primitiveUnits"); u && *u == "objectBoundingBox") return std::nullopt;
        const float scale_x = std::hypot(m.a, m.b), scale_y = std::hypot(m.c, m.d);
        std::map<std::string, Canvas> named;
        std::optional<Canvas> last;
        std::optional<Canvas> source_alpha;
        const auto input = [&](const Node* p, const char* attr) -> std::optional<Canvas> {
            const std::string* in = p->attr(attr);
            if (!in || in->empty()) return last ? last : std::optional<Canvas>(source);
            if (*in == "SourceGraphic") return source;
            if (*in == "SourceAlpha") {
                if (!source_alpha) {
                    source_alpha = source;
                    source_alpha->alphaOnly();
                }
                return source_alpha;
            }
            if (const auto it = named.find(*in); it != named.end()) return it->second;
            return std::nullopt;   // (BackgroundImage, FillPaint, a name not made yet)
        };
        int primitives = 0;
        for (const Node* p : f->children) {
            if (!p->isElement() || p->ns != Namespace::Svg) continue;
            if (++primitives > 16) return std::nullopt;
            std::optional<Canvas> out;
            if (p->name == "feGaussianBlur") {
                out = input(p, "in");
                if (!out) return std::nullopt;
                float sx, sy;
                twoNumbers(p->attr("stdDeviation"), sx, sy);
                out->gaussianBlur(sx * scale_x, sy * scale_y);
            } else if (p->name == "feOffset") {
                out = input(p, "in");
                if (!out) return std::nullopt;
                float dx = lengthAttr(p, "dx", 0).value_or(0), dy = lengthAttr(p, "dy", 0).value_or(0);
                out->offset(static_cast<int>(std::lround(m.a * dx + m.c * dy)), static_cast<int>(std::lround(m.b * dx + m.d * dy)));
            } else if (p->name == "feFlood") {
                out = Canvas(source.width(), source.height());
                Color c{0, 0, 0, 255};
                if (const std::string* fc = p->attr("flood-color")) (void)parseColor(css::tokenize(*fc), Color{0, 0, 0, 255}, c);
                out->flood(c, lengthAttr(p, "flood-opacity", 1).value_or(1));
            } else if (p->name == "feComposite") {
                auto a = input(p, "in"), b = input(p, "in2");
                if (!a || !b) return std::nullopt;
                const std::string* op = p->attr("operator");
                const std::string o = op ? *op : "over";
                if (o == "over") {
                    out = std::move(*b);
                    out->composite(*a, 1);
                } else if (o == "in" || o == "out") {
                    out = std::move(*a);
                    out->keepWhere(*b, o == "in");
                } else if (o == "atop") {
                    a->keepWhere(*b, true);
                    Canvas under = std::move(*b);
                    under.keepWhere(*a, false);   // (b where a isn't: a's alpha, as kept)
                    under.composite(*a, 1);
                    out = std::move(under);
                } else {
                    return std::nullopt;   // xor, arithmetic
                }
            } else if (p->name == "feColorMatrix") {
                out = input(p, "in");
                const auto matrix = colorMatrixOf(p);
                if (!out || !matrix) return std::nullopt;
                const std::string* space = p->attr("color-interpolation-filters");
                if (!space) space = f->attr("color-interpolation-filters");
                out->colorMatrix(*matrix, !space || *space != "sRGB");
            } else if (p->name == "feBlend") {
                auto top = input(p, "in");
                out = input(p, "in2");
                if (!top || !out) return std::nullopt;
                const std::string* mode = p->attr("mode");
                out->composite(*top, 1, nullptr, mode ? blendModeNamed(*mode).value_or(BlendMode::Normal) : BlendMode::Normal);
            } else if (p->name == "feDropShadow") {
                const auto in = input(p, "in");
                if (!in) return std::nullopt;
                float sx = 2, sy = 2;
                if (const std::string* sd = p->attr("stdDeviation")) twoNumbers(sd, sx, sy);
                const float dx = lengthAttr(p, "dx", 0).value_or(2), dy = lengthAttr(p, "dy", 0).value_or(2);
                Canvas shape = *in;
                shape.gaussianBlur(sx * scale_x, sy * scale_y);
                shape.offset(static_cast<int>(std::lround(m.a * dx + m.c * dy)), static_cast<int>(std::lround(m.b * dx + m.d * dy)));
                out = Canvas(source.width(), source.height());
                Color c{0, 0, 0, 255};
                if (const std::string* fc = p->attr("flood-color")) (void)parseColor(css::tokenize(*fc), Color{0, 0, 0, 255}, c);
                out->flood(c, lengthAttr(p, "flood-opacity", 1).value_or(1));
                out->keepWhere(shape, true);
                out->composite(*in, 1);
            } else if (p->name == "feMerge") {
                out = Canvas(source.width(), source.height());
                for (const Node* k : p->children) {
                    if (!k->isElement() || k->name != "feMergeNode") continue;
                    auto in = input(k, "in");
                    if (!in) return std::nullopt;
                    out->composite(*in, 1);
                }
            } else {
                return std::nullopt;
            }
            if (const std::string* r = p->attr("result"); r && !r->empty()) named.insert_or_assign(*r, *out);
            last = std::move(out);
        }
        if (!last) return std::nullopt;
        return last;
    }

    // An feColorMatrix's 4x5 matrix; null for a type we don't know.
    static std::optional<std::array<float, 20>> colorMatrixOf(const Node* p) {
        std::vector<float> v;
        if (const std::string* values = p->attr("values")) {
            const char* at = values->c_str();
            while (v.size() <= 20) {
                while (*at == ' ' || *at == ',' || *at == '\n' || *at == '\t' || *at == '\r') ++at;
                char* end = nullptr;
                const float x = std::strtof(at, &end);
                if (end == at) break;
                v.push_back(std::isfinite(x) ? x : 0);
                at = end;
            }
        }
        const std::string* t = p->attr("type");
        const std::string type = t ? *t : "matrix";
        std::array<float, 20> m{1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
        if (type == "matrix") {
            if (v.size() == 20) std::copy(v.begin(), v.end(), m.begin());
            return m;
        }
        if (type == "luminanceToAlpha") return std::array<float, 20>{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.2125f, 0.7154f, 0.0721f, 0, 0};
        // The two between the colour's luminance and itself: k for that, s across.
        static constexpr float kLum[3] = {0.213f, 0.715f, 0.072f};
        if (type == "saturate") {
            const float s = v.empty() ? 1 : v[0];
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) m[r * 5 + c] = kLum[c] * (1 - s) + (r == c ? s : 0);
            return m;
        }
        if (type == "hueRotate") {
            const float a = (v.empty() ? 0 : v[0]) * 3.14159265f / 180, cs = std::cos(a), sn = std::sin(a);
            static constexpr float kSin[9] = {-0.213f, -0.715f, 0.928f, 0.143f, 0.140f, -0.283f, -0.787f, 0.715f, 0.072f};
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) m[r * 5 + c] = kLum[c] + cs * ((r == c ? 1 : 0) - kLum[c]) + sn * kSin[r * 3 + c];
            return m;
        }
        return std::nullopt;
    }

    const Node* filterOf(const Node* n) const {
        const std::string* v = n->attr("filter");
        if (!v || !v->starts_with("url(")) return nullptr;
        const size_t h = v->find('#'), e = v->find_first_of("\"')", h == std::string::npos ? 0 : h);
        if (h == std::string::npos || e == std::string::npos) return nullptr;
        const Node* f = lookup(v->substr(h, e - h));
        return f && isSvg(f, "filter") && !active_.count(f) ? f : nullptr;
    }

    BlendMode elementBlend(const Node* n) const {
        if (const ComputedStyle* st = styleOf(n)) return st->blend;
        if (const std::string* v = n->attr("mix-blend-mode"))
            if (const auto b = blendModeNamed(*v)) return *b;
        return BlendMode::Normal;
    }

    bool displayed(const Node* n) const {
        const ComputedStyle* st = styleOf(n);
        if (st) return st->display != Display::None;
        const std::string* d = n->attr("display");
        return !d || *d != "none";
    }

    void children(const Node* n, const State& s, int depth, Canvas& into) {
        for (const Node* c : n->children) {
            if (!c->isElement() || c->ns != Namespace::Svg) continue;
            element(c, s, depth + 1, into);
            if (isSvg(n, "switch")) break;   // the first it can draw: we can draw them all
        }
    }

    void element(const Node* n, const State& parent, int depth, Canvas& into) {
        if (depth > kMaxSvgDepth || ++drawn_ > kMaxSvgElements) return;
        const std::string& name = n->name;
        if (name == "defs" || name == "symbol" || name == "clipPath" || name == "mask" || name == "linearGradient" ||
            name == "radialGradient" || name == "pattern" || name == "marker" || name == "style" || name == "script" ||
            name == "title" || name == "desc" || name == "metadata" || name == "filter" || name == "foreignObject")
            return;
        if (!displayed(n)) return;
        State s = parent;
        apply(n, s);
        if (const std::string* t = n->attr("transform")) s.m = s.m.after(parseTransform(*t));

        // Opacity on a group, or a clip path, means drawing it apart first.
        const float opacity = elementOpacity(n);
        const ComputedStyle* st = styleOf(n);
        std::string clip_id = st ? st->clip_path : std::string{};
        if (!st)
            if (const std::string* cp = n->attr("clip-path"); cp && cp->find('#') != std::string::npos) {
                const size_t h = cp->find('#'), e = cp->find(')', h);
                clip_id = cp->substr(h, e == std::string::npos ? std::string::npos : e - h);
            }
        const Node* clip = clip_id.size() > 1 ? lookup(clip_id) : nullptr;
        if (clip && !isSvg(clip, "clipPath")) clip = nullptr;
        if (opacity <= 0) return;
        const bool container = name == "g" || name == "svg" || name == "a" || name == "switch" || name == "use";
        const Node* masked = nullptr;
        if (const std::string* mk = n->attr("mask"); mk && mk->starts_with("url(")) {
            const size_t h = mk->find('#'), e = mk->find_first_of("\"')", h == std::string::npos ? 0 : h);
            if (h != std::string::npos && e != std::string::npos) masked = lookup(mk->substr(h, e - h));
            // (Not of one bounding box's size, nor inside itself.)
            const std::string* units = masked ? masked->attr("maskContentUnits") : nullptr;
            if (masked && (!isSvg(masked, "mask") || (units && *units == "objectBoundingBox") || active_.count(masked))) masked = nullptr;
        }
        // (Blended with what's behind it, it's drawn apart too, all of it faded together.)
        const BlendMode blend = elementBlend(n);
        const bool apart = container || blend != BlendMode::Normal;
        const Node* filter = filterOf(n);
        const bool layered = (clip || masked || filter || (container && opacity < 1) || blend != BlendMode::Normal) && layers_ < kMaxLayerDepth;
        if (layered) {
            ++layers_;
            Canvas layer = blank();
            drawElement(n, s, depth, layer, apart ? 1.0f : opacity);
            // (Filtered first, then clipped, masked, faded: as the spec orders them.)
            if (filter)
                if (auto made = filtered(filter, layer, s.m)) layer = std::move(*made);
            std::optional<Canvas> mask;
            if (clip) mask = clipCoverage(clip, s, depth);
            if (masked) {
                Canvas through = maskCoverage(masked, s, depth, mask ? &*mask : nullptr);
                if (mask) done(std::move(*mask));
                mask = std::move(through);
            }
            into.composite(layer, apart ? opacity : 1.0f, mask ? &*mask : nullptr, blend);
            done(std::move(layer));
            if (mask) done(std::move(*mask));
            --layers_;
            return;
        }
        drawElement(n, s, depth, into, container ? 1.0f : opacity);
    }

    void drawElement(const Node* n, State& s, int depth, Canvas& into, float opacity) {
        const std::string& name = n->name;
        if (name == "g" || name == "a" || name == "switch") {
            children(n, s, depth, into);
            return;
        }
        if (name == "svg") {
            // A nested viewport.
            const float x = lengthAttr(n, "x", s.vp_w).value_or(0), y = lengthAttr(n, "y", s.vp_h).value_or(0);
            const float w = lengthAttr(n, "width", s.vp_w).value_or(s.vp_w), h = lengthAttr(n, "height", s.vp_h).value_or(s.vp_h);
            if (w <= 0 || h <= 0) return;
            s.m = s.m.after(Matrix::translate(x, y));
            s.vp_w = w;
            s.vp_h = h;
            if (auto vb = viewBoxOf(n)) {
                s.m = s.m.after(viewBoxTransform(n, *vb, w, h));
                s.vp_w = vb->w;
                s.vp_h = vb->h;
            }
            children(n, s, depth, into);
            return;
        }
        if (name == "image") {
            drawImage(n, s, into, opacity);
            return;
        }
        if (name == "text") {
            drawText(n, s, into, opacity);
            return;
        }
        if (name == "use") {
            const std::string* href = hrefOf(n);
            if (!href || href->empty()) return;
            const Node* target = lookup(*href);
            if (!target || target->ns != Namespace::Svg || active_.count(target) || active_.size() > 32) return;
            for (const Node* up = n; up; up = up->parent)
                if (up == target) return;   // a <use> inside what it uses
            active_.insert(target);
            const float x = lengthAttr(n, "x", s.vp_w).value_or(0), y = lengthAttr(n, "y", s.vp_h).value_or(0);
            s.m = s.m.after(Matrix::translate(x, y));
            if (target->name == "symbol" || target->name == "svg") {
                const float w = lengthAttr(n, "width", s.vp_w).value_or(lengthAttr(target, "width", s.vp_w).value_or(s.vp_w));
                const float h = lengthAttr(n, "height", s.vp_h).value_or(lengthAttr(target, "height", s.vp_h).value_or(s.vp_h));
                if (w > 0 && h > 0 && displayedAsUsed(target)) {
                    State inner = s;
                    apply(target, inner);
                    if (const std::string* t = target->attr("transform"); t && target->name == "svg") inner.m = inner.m.after(parseTransform(*t));
                    if (auto vb = viewBoxOf(target)) {
                        inner.m = inner.m.after(viewBoxTransform(target, *vb, w, h));
                        inner.vp_w = vb->w;
                        inner.vp_h = vb->h;
                    } else {
                        inner.vp_w = w;
                        inner.vp_h = h;
                    }
                    children(target, inner, depth + 1, into);
                }
            } else {
                element(target, s, depth + 1, into);
            }
            active_.erase(target);
            return;
        }
        Shape shape = shapeOf(n, s);
        if (shape.contours.empty()) return;
        if (s.hidden) return;
        drawShape(shape, s, into, opacity);
    }

    // A symbol is drawn by <use> even though it isn't drawn where it is.
    bool displayedAsUsed(const Node* target) const {
        const ComputedStyle* st = styleOf(target);
        if (!st) return true;
        return st->display != Display::None || target->name == "symbol";
    }


    const Node* lookup(const std::string& ref) const {
        if (!ref.empty() && ref[0] != '#') return external_ && *external_ ? (*external_)(ref) : nullptr;   // another file's
        if (ref.size() < 2 || ref[0] != '#') return nullptr;
        const auto it = ids_.find(ref.substr(1));
        return it == ids_.end() ? nullptr : it->second;
    }

    Shape shapeOf(const Node* n, const State& s) const {
        Shape out;
        const std::string& name = n->name;
        const float diag = std::sqrt((s.vp_w * s.vp_w + s.vp_h * s.vp_h) / 2);
        const float scale = s.m.scale();
        if (name == "path") {
            if (const std::string* d = n->attr("d")) out.contours = parsePathData(*d, scale);
        } else if (name == "rect") {
            const float x = lengthAttr(n, "x", s.vp_w).value_or(0), y = lengthAttr(n, "y", s.vp_h).value_or(0);
            const float w = lengthAttr(n, "width", s.vp_w).value_or(0), h = lengthAttr(n, "height", s.vp_h).value_or(0);
            if (w <= 0 || h <= 0) return out;
            std::optional<float> rx = lengthAttr(n, "rx", s.vp_w), ry = lengthAttr(n, "ry", s.vp_h);
            if (rx && *rx < 0) rx.reset();
            if (ry && *ry < 0) ry.reset();
            if (rx && !ry) ry = rx;
            if (ry && !rx) rx = ry;
            Contours c = roundedRect(x, y, w, h, rx.value_or(0), ry.value_or(0));
            if (!c.empty()) out.contours.push_back({c[0], true});
        } else if (name == "circle" || name == "ellipse") {
            const float cx = lengthAttr(n, "cx", s.vp_w).value_or(0), cy = lengthAttr(n, "cy", s.vp_h).value_or(0);
            float rx = 0, ry = 0;
            if (name == "circle") {
                rx = ry = lengthAttr(n, "r", diag).value_or(0);
            } else {
                std::optional<float> a = lengthAttr(n, "rx", s.vp_w), b = lengthAttr(n, "ry", s.vp_h);
                if (a && !b) b = a;
                if (b && !a) a = b;
                rx = a.value_or(0);
                ry = b.value_or(0);
            }
            if (rx <= 0 || ry <= 0) return out;
            Contours c = ellipse(cx, cy, rx, ry, scale);
            if (!c.empty()) out.contours.push_back({c[0], true});
        } else if (name == "line") {
            const Point a{lengthAttr(n, "x1", s.vp_w).value_or(0), lengthAttr(n, "y1", s.vp_h).value_or(0)};
            const Point b{lengthAttr(n, "x2", s.vp_w).value_or(0), lengthAttr(n, "y2", s.vp_h).value_or(0)};
            out.contours.push_back({{a, b}, false});
            out.fillable = false;
        } else if (name == "polyline" || name == "polygon") {
            const std::string* p = n->attr("points");
            if (!p) return out;
            std::vector<float> nums = numberList(*p);
            if (nums.size() % 2) nums.pop_back();
            std::vector<Point> pts;
            for (size_t i = 0; i + 1 < nums.size(); i += 2) pts.push_back({nums[i], nums[i + 1]});
            if (pts.size() >= 2) out.contours.push_back({std::move(pts), name == "polygon"});
        }
        return out;
    }

    static void bounds(const Shape& shape, float& x0, float& y0, float& x1, float& y1) {
        x0 = y0 = 1e30f;
        x1 = y1 = -1e30f;
        for (const auto& [pts, closed] : shape.contours)
            for (const Point& p : pts) {
                x0 = std::min(x0, p.x);
                y0 = std::min(y0, p.y);
                x1 = std::max(x1, p.x);
                y1 = std::max(y1, p.y);
            }
    }

    // A paint as something the canvas can fill with, or nothing.
    std::optional<Paint> paintFor(const SvgPaint& p, const State& s, const Shape& shape, float opacity) const {
        Paint out;
        out.opacity = opacity;
        switch (p.kind) {
            case SvgPaint::Kind::None: return std::nullopt;
            case SvgPaint::Kind::Color: out.color = p.color; return out;
            case SvgPaint::Kind::CurrentColor: out.color = s.color; return out;
            case SvgPaint::Kind::Url: break;
        }
        const Node* server = lookup(p.url);
        if (server && (isSvg(server, "linearGradient") || isSvg(server, "radialGradient"))) {
            float x0, y0, x1, y1;
            bounds(shape, x0, y0, x1, y1);
            auto g = gradientFor(server, s, x0, y0, x1 - x0, y1 - y0);
            if (g) {
                if (g->stops.size() == 1) {
                    out.color = g->stops[0].color;
                    return out;
                }
                out.gradient = std::move(g);
                return out;
            }
            if (gradient_none_) return std::nullopt;
        }
        switch (p.fallback) {
            case SvgPaint::Kind::Color: out.color = p.fallback_color; return out;
            case SvgPaint::Kind::CurrentColor: out.color = s.color; return out;
            default: return std::nullopt;
        }
    }

    // A gradient element, with what it inherits by href, mapped for this shape.
    std::shared_ptr<GradientPaint> gradientFor(const Node* el, const State& s, float bx, float by, float bw, float bh) const {
        gradient_none_ = false;
        std::vector<const Node*> chain;
        for (const Node* g = el; g && chain.size() < 16; ) {
            if (std::find(chain.begin(), chain.end(), g) != chain.end()) break;
            chain.push_back(g);
            const std::string* h = hrefOf(g);
            const Node* next = h ? lookup(*h) : nullptr;
            g = next && (isSvg(next, "linearGradient") || isSvg(next, "radialGradient")) ? next : nullptr;
        }
        const auto attr = [&](const char* name) -> const std::string* {
            for (const Node* g : chain)
                if (const std::string* v = g->attr(name)) return v;
            return nullptr;
        };
        const Node* stops_from = nullptr;
        for (const Node* g : chain) {
            for (const Node* c : g->children)
                if (isSvg(c, "stop")) { stops_from = g; break; }
            if (stops_from) break;
        }
        auto out = std::make_shared<GradientPaint>();
        out->apart = true;
        if (stops_from) {
            float last = 0;
            for (const Node* c : stops_from->children) {
                if (!isSvg(c, "stop")) continue;
                float offset = 0;
                if (const std::string* o = c->attr("offset")) {
                    bool pct = false;
                    if (parseLength(*o, offset, pct) && pct) offset /= 100;
                }
                offset = std::clamp(offset, last, 1.0f);
                last = offset;
                Color color{0, 0, 0, 255};
                float stop_opacity = 1;
                if (const ComputedStyle* st = styleOf(c)) {
                    color = st->stop_color;
                    stop_opacity = st->stop_opacity;
                } else {
                    if (const std::string* sc = c->attr("stop-color")) (void)parseColor(css::tokenize(*sc), s.color, color);
                    if (auto so = lengthAttr(c, "stop-opacity", 1)) stop_opacity = std::clamp(*so, 0.0f, 1.0f);
                }
                color.a = static_cast<uint8_t>(std::lround(color.a * stop_opacity));
                out->stops.push_back({offset, color});
            }
        }
        if (out->stops.empty()) {
            gradient_none_ = true;   // no stops: as if painted none
            return nullptr;
        }
        const std::string* units = attr("gradientUnits");
        const bool user_space = units && *units == "userSpaceOnUse";
        if (!user_space && (bw <= 0 || bh <= 0)) return nullptr;
        const float pw = user_space ? s.vp_w : 1, ph = user_space ? s.vp_h : 1;
        const float pd = user_space ? std::sqrt((s.vp_w * s.vp_w + s.vp_h * s.vp_h) / 2) : 1;
        const auto len = [&](const char* name, float def, float of) {
            const std::string* v = attr(name);
            if (!v) return def;
            float value = 0;
            bool pct = false;
            if (!parseLength(*v, value, pct)) return def;
            return pct ? value * of / 100.0f : value;
        };
        if (el->name == "linearGradient") {
            out->kind = GradientPaint::Kind::Linear;
            out->x1 = len("x1", 0, pw);
            out->y1 = len("y1", 0, ph);
            out->x2 = len("x2", pw, pw);
            out->y2 = len("y2", 0, ph);
        } else {
            out->kind = GradientPaint::Kind::Radial;
            out->cx = len("cx", pw / 2, pw);
            out->cy = len("cy", ph / 2, ph);
            out->r = len("r", pd / 2, pd);
            out->fx = len("fx", out->cx, pw);
            out->fy = len("fy", out->cy, ph);
            if (out->r <= 0) {
                out->stops = {out->stops.back()};
                return out;
            }
        }
        if (const std::string* sp = attr("spreadMethod")) {
            if (*sp == "repeat") out->spread = GradientPaint::Spread::Repeat;
            else if (*sp == "reflect") out->spread = GradientPaint::Spread::Reflect;
        }
        Matrix m = s.m;
        if (!user_space) m = m.after(Matrix::translate(bx, by)).after(Matrix::scaling(bw, bh));
        if (const std::string* t = attr("gradientTransform")) m = m.after(parseTransform(*t));
        out->to_canvas = m;
        return out;
    }

    void drawShape(const Shape& shape, const State& s, Canvas& into, float opacity) const {
        const auto toCanvas = [&](const std::vector<Point>& pts) {
            std::vector<Point> out;
            out.reserve(pts.size());
            for (const Point& p : pts) out.push_back(s.m.apply(p));
            return out;
        };
        if (s.stroke_first) drawLine(shape, s, into, opacity);
        if (shape.fillable) {
            if (auto paint = paintFor(s.fill, s, shape, s.fill_opacity * opacity)) {
                Contours c;
                for (const auto& [pts, closed] : shape.contours)
                    if (pts.size() >= 3) c.push_back(toCanvas(pts));
                into.fill(c, s.even_odd, *paint);
            }
        }
        if (!s.stroke_first) drawLine(shape, s, into, opacity);
    }

    void drawLine(const Shape& shape, const State& s, Canvas& into, float opacity) const {
        const auto toCanvas = [&](const std::vector<Point>& pts) {
            std::vector<Point> out;
            out.reserve(pts.size());
            for (const Point& p : pts) out.push_back(s.m.apply(p));
            return out;
        };
        if (s.stroke_width > 0) {
            if (auto paint = paintFor(s.stroke, s, shape, s.stroke_opacity * opacity)) {
                StrokeStyle style{s.stroke_width, s.cap, s.join, s.miter};
                Contours c;
                const float scale = s.m.scale();
                // Drawn where it lands, as wide as it says there (a chart stretched to its box:
                // its line was as much thicker one way as the other).
                if (s.non_scaling) {
                    style.width *= pixel_;
                    std::vector<float> dashes = s.dashes ? *s.dashes : std::vector<float>{};
                    for (float& d : dashes) d *= pixel_;
                    for (const auto& [pts, closed] : shape.contours) {
                        const std::vector<Point> there = toCanvas(pts);
                        std::vector<std::vector<Point>> pieces;
                        if (!dashes.empty()) pieces = dashed(there, closed, dashes, s.dash_offset * pixel_);
                        const bool whole = pieces.empty();
                        if (whole) pieces.push_back(there);
                        for (const auto& piece : pieces)
                            for (auto& poly : strokeOutline(piece, whole && closed, style, 1)) c.push_back(std::move(poly));
                    }
                    into.fill(c, false, *paint);
                    return;
                }
                for (const auto& [pts, closed] : shape.contours) {
                    std::vector<std::vector<Point>> pieces;
                    if (s.dashes && !s.dashes->empty()) pieces = dashed(pts, closed, *s.dashes, s.dash_offset);
                    const bool whole = pieces.empty();
                    if (whole) pieces.push_back(pts);
                    for (const auto& piece : pieces)
                        for (auto& poly : strokeOutline(piece, whole && closed, style, scale)) c.push_back(toCanvas(poly));
                }
                into.fill(c, false, *paint);
            }
        }
    }

    // A <mask>'s own drawing as coverage: how light it is, or (mask-type: alpha) how opaque.
    Canvas maskCoverage(const Node* mask, const State& s, int depth, const Canvas* clip) {
        State ms;
        ms.m = s.m;
        ms.color = s.color;
        ms.vp_w = s.vp_w;
        ms.vp_h = s.vp_h;
        apply(mask, ms);
        Canvas drawn = blank();
        active_.insert(mask);
        children(mask, ms, depth + 1, drawn);
        active_.erase(mask);
        const std::string* type = mask->attr("mask-type");
        const std::string* css = mask->attr("style");
        bool alpha = type && *type == "alpha";
        if (css)
            if (const size_t at = css->find("mask-type:"); at != std::string::npos) {
                const size_t v = css->find_first_not_of(' ', at + 10);
                alpha = v != std::string::npos && css->compare(v, 5, "alpha") == 0;
            }
        drawn.toMask(!alpha, clip);
        return drawn;
    }

    Canvas clipCoverage(const Node* clip, const State& s, int depth) {
        Matrix m = s.m;
        if (const std::string* t = clip->attr("transform")) m = m.after(parseTransform(*t));
        Contours all;
        bool even_odd = false;
        for (const Node* c : clip->children) {
            if (!c->isElement() || c->ns != Namespace::Svg || !displayed(c) || depth > kMaxSvgDepth) continue;
            const Node* shape_el = c;
            Matrix cm = m;
            if (const std::string* t = c->attr("transform")) cm = cm.after(parseTransform(*t));
            if (c->name == "use") {
                const std::string* href = hrefOf(c);
                shape_el = href ? lookup(*href) : nullptr;
                if (!shape_el || shape_el == clip) continue;
                cm = cm.after(Matrix::translate(lengthAttr(c, "x", s.vp_w).value_or(0), lengthAttr(c, "y", s.vp_h).value_or(0)));
            }
            State cs = s;
            cs.m = cm;
            if (const ComputedStyle* st = styleOf(shape_el)) even_odd = st->fill_evenodd;
            for (const auto& [pts, closed] : shapeOf(shape_el, cs).contours) {
                std::vector<Point> out;
                for (const Point& p : pts) out.push_back(cm.apply(p));
                all.push_back(std::move(out));
            }
        }
        Canvas mask = blank();
        mask.cover(all, even_odd);
        return mask;
    }

    // A canvas of the picture's size with nothing in it, and one done with, for the next: each
    // clip, mask and faded group has some, and most of their time went to getting the memory
    // (11st.co.kr's sheet of icons: 40 of them, 3 MB each).
    Canvas blank() {
        if (spare_.empty()) return Canvas(canvas_.width(), canvas_.height());
        Canvas c = std::move(spare_.back());
        spare_.pop_back();
        c.clear();
        return c;
    }
    void done(Canvas&& c) {
        if (spare_.size() < 4 && c.width() == canvas_.width() && c.height() == canvas_.height()) spare_.push_back(std::move(c));
    }

    Canvas& canvas_;
    std::vector<Canvas> spare_;
    const StyledDocument* styles_;
    std::unordered_map<std::string, const Node*> ids_;
    std::set<const Node*> active_;
    size_t drawn_ = 0;
    int layers_ = 0;
    mutable bool gradient_none_ = false;
};

}  // namespace

SvgSize svgNaturalSize(const Node& svg) {
    SvgSize out;
    const auto size_attr = [&](const char* name) -> std::optional<float> {
        const std::string* v = svg.attr(name);
        if (!v) return std::nullopt;
        float value = 0;
        bool pct = false;
        if (!parseLength(*v, value, pct) || pct || value < 0 || value > 1e6f) return std::nullopt;
        return value;
    };
    out.width = size_attr("width");
    out.height = size_attr("height");
    if (auto vb = viewBoxOf(&svg)) out.ratio = vb->w / vb->h;
    else if (out.width && out.height && *out.height > 0) out.ratio = *out.width / *out.height;
    return out;
}

const Node* findSvgRoot(const Document& doc) {
    std::vector<const Node*> todo{doc.root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (isSvg(n, "svg")) return n;
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    return nullptr;
}

Raster renderSvg(const Node& svg, uint32_t width, uint32_t height, const StyledDocument* styles, Color color, const SvgSize* natural,
                 const SvgUseResolver* external, const SvgImageResolver* images, const SvgTextResolver* texts, float pixel_ratio) {
    if (width == 0 || height == 0 || width > kMaxRasterSide || height > kMaxRasterSide ||
        static_cast<uint64_t>(width) * height > kMaxRasterPixels)
        return {};
    Canvas canvas(width, height);
    Renderer r(svg, canvas, styles);
    r.external_ = external;
    r.images_ = images;
    r.texts_ = texts;
    r.pixel_ = natural && natural->width && *natural->width > 0 ? static_cast<float>(width) / *natural->width : pixel_ratio;
    r.drawRoot(svg, static_cast<float>(width), static_cast<float>(height), color, natural);
    return canvas.toRaster();
}

std::shared_ptr<const SvgImage> SvgImage::parse(std::string_view text, const Decoder& decoder) {
    auto out = std::make_shared<SvgImage>();
    // The HTML parser reads SVG well enough: <svg> takes it into foreign content, where
    // self-closing tags and CDATA mean what they do in XML.
    std::string html(text);
    if (html.starts_with("<?xml")) {
        const size_t end = html.find("?>");
        if (end != std::string::npos) html.erase(0, end + 2);
    }
    out->doc_ = parseHtml(html);
    out->root_ = findSvgRoot(*out->doc_);
    if (!out->root_) return nullptr;
    out->size_ = svgNaturalSize(*out->root_);
    const float w = out->size_.width.value_or(300), h = out->size_.height.value_or(150);
    out->styles_ = std::make_unique<StyledDocument>(*out->doc_, css::MediaContext{w, h});
    if (decoder) {
        // Its <image>s of data: bitmaps (zum.com's menu icons are a PNG in an SVG).
        std::vector<const Node*> todo{out->root_};
        while (!todo.empty() && out->pictures_.size() < 32) {
            const Node* n = todo.back();
            todo.pop_back();
            if (n->isElement() && n->ns == Namespace::Svg && n->name == "image")
                if (const std::string* href = hrefOf(n); href && href->starts_with("data:") && !out->pictures_.count(*href)) {
                    std::string body, type;
                    if (decodeDataUrl(*href, body, type) && !type.starts_with("image/svg"))
                        if (auto pixels = decoder(body, type); pixels && !pixels->empty()) out->pictures_.emplace(*href, std::move(pixels));
                }
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
    }
    return out;
}

const Node* SvgImage::elementById(std::string_view id) const {
    if (!doc_) return nullptr;
    std::vector<const Node*> todo{doc_->root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n->isElement())
            if (const std::string* a = n->attr("id"); a && *a == id) return n;
        todo.insert(todo.end(), n->children.begin(), n->children.end());
    }
    return nullptr;
}

Raster SvgImage::render(uint32_t width, uint32_t height, const SvgTextResolver* texts) const {
    if (pictures_.empty()) return renderSvg(*root_, width, height, styles_.get(), Color{0, 0, 0, 255}, &size_, nullptr, nullptr, texts);
    const SvgImageResolver pictures = [this](const std::string& href, uint32_t, uint32_t) -> std::shared_ptr<const Raster> {
        const auto it = pictures_.find(href);
        return it == pictures_.end() ? nullptr : it->second;
    };
    return renderSvg(*root_, width, height, styles_.get(), Color{0, 0, 0, 255}, &size_, nullptr, &pictures, texts);
}

bool SvgImage::sniff(std::string_view bytes, std::string_view content_type, std::string_view url) {
    if (content_type.starts_with("image/svg")) return true;
    std::string_view path = url.substr(0, url.find_first_of("?#"));
    if (path.size() >= 4 && (path.ends_with(".svg") || path.ends_with(".SVG"))) return true;
    const std::string_view head = bytes.substr(0, 512);
    return head.find("<svg") != std::string_view::npos;
}

}  // namespace fbx::xweb
