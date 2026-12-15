// xweb_paint file.html width height out.png — the page's first screenful, painted on
// the CPU: boxes, borders, images, SVG, gradients and masks, but no text (glyphs are the
// compositor's). scripts/xweb-pixels.py checks it against Chromium's, with text hidden.

#include <deque>
#include <png.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "xrender/font_manager.h"
#include "xrender/image_decoder.h"
#include "xweb/html_parser.h"
#include "xweb/layout.h"
#include "xweb/paint.h"
#include "xweb/style.h"
#include "xweb/text_measurer.h"
#include "xweb/url.h"
#include "file_images.h"

namespace {

using namespace fbx::xweb;
using fbx::xweb::tools::FileImages;
using fbx::xweb::tools::Loaded;

bool writePng(const char* path, const Raster& r) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        std::fclose(f);
        return false;
    }
    png_init_io(png, f);
    png_set_IHDR(png, info, r.width, r.height, 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    for (uint32_t y = 0; y < r.height; ++y) png_write_row(png, const_cast<png_bytep>(r.rgba.data() + static_cast<size_t>(y) * r.width * 4));
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    std::fclose(f);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::cerr << "usage: xweb_paint file.html width height out.png\n";
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    if (!in) {
        std::cerr << "can't read " << argv[1] << "\n";
        return 1;
    }
    const std::string html((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto w = static_cast<uint32_t>(std::atoi(argv[2]));
    const auto h = static_cast<uint32_t>(std::atoi(argv[3]));
    if (w == 0 || h == 0 || w > 4096 || h > 4096) return 2;
    fbx::xrender::FontManager::init();
    const auto doc = parseHtml(html);
    const std::filesystem::path page_path(argv[1]);
    const std::filesystem::path base = page_path.has_parent_path() ? page_path.parent_path() : std::filesystem::path(".");
    XrenderTextMeasurer text;
    const auto sheet_text = [&](const std::string& href) -> std::string {
        std::ifstream sheet(base / href.substr(0, href.find_first_of("?#")), std::ios::binary);
        return {std::istreambuf_iterator<char>(sheet), std::istreambuf_iterator<char>()};
    };
    const auto ch = [&](const ComputedStyle& s) { return chWidth(text, s); };
    const StyledDocument styles(*doc, {static_cast<float>(w), static_cast<float>(h)}, sheet_text, ch);
    FileImages images(base);
    const PageLayout page = layoutPage(*doc, styles, text, &images, static_cast<float>(w), static_cast<float>(h));

    // XWEB_PAINT_OPS=1 lists what's painted besides text, for finding what drew what.
    if (std::getenv("XWEB_PAINT_OPS")) {
        static const char* kNames[] = {"rect", "text", "image", "clip", "unclip", "gradient", "svg", "box", "transform", "untransform"};
        for (const PaintOp& op : page.ops)
            if (op.kind != PaintKind::Text)
                std::fprintf(stderr, "%s %.1f %.1f %.1f %.1f %s%s\n", kNames[static_cast<int>(op.kind)], op.x, op.y, op.w, op.h, op.text.substr(0, 60).c_str(), op.tint ? " (tint)" : "");
    }
    Canvas page_canvas(w, h);
    // What's drawn on: the page, or a clip-path's group's own layer (masked by its shape when it ends).
    std::deque<Canvas> layers;
    Canvas* cv = &page_canvas;
    cv->fillRect(0, 0, static_cast<float>(w), static_cast<float>(h), page.canvas);
    std::vector<PaintOp> clips;
    const auto applyClip = [&] {
        float l = 0, t = 0, r = static_cast<float>(w), b = static_cast<float>(h);
        for (const PaintOp& c : clips) {
            if (c.w < 0) continue;   // begun inside a transform: a rectangle can't follow it
            l = std::max(l, c.x);
            t = std::max(t, c.y);
            r = std::min(r, c.x + c.w);
            b = std::min(b, c.y + c.h);
        }
        cv->setClip(l, t, std::max(0.0f, r - l), std::max(0.0f, b - t));
    };
    // Transforms in force: what's drawn goes through the innermost.
    std::vector<Matrix> transforms;
    struct Group {
        std::shared_ptr<const Contours> shape;
        bool even_odd = false;
        Matrix to_page;
    };
    std::vector<Group> groups;
    const auto draw = [&](const Raster& r, float x, float y, float rw, float rh, float opacity = 1, const Color* tint = nullptr) {
        if (transforms.empty()) {
            cv->drawRaster(r, x, y, rw, rh, opacity, tint);
            return;
        }
        const Matrix place = Matrix::translate(x, y).after(Matrix::scaling(rw / static_cast<float>(std::max(1u, r.width)), rh / static_cast<float>(std::max(1u, r.height))));
        cv->drawRaster(r, transforms.back().after(place), opacity, tint);
    };
    for (const PaintOp& raw : page.ops) {
        if (raw.kind == PaintKind::TransformBegin) {
            transforms.push_back(transforms.empty() ? raw.transform : transforms.back().after(raw.transform));
            groups.push_back({raw.clip_shape, raw.clip_even_odd, transforms.back()});
            if (raw.clip_shape) {
                layers.emplace_back(w, h);
                cv = &layers.back();
                applyClip();
            }
            continue;
        }
        if (raw.kind == PaintKind::TransformEnd) {
            if (!transforms.empty()) transforms.pop_back();
            if (groups.empty()) continue;
            const Group g = groups.back();
            groups.pop_back();
            if (!g.shape || layers.empty()) continue;
            Contours mapped = *g.shape;
            for (auto& contour : mapped)
                for (Point& p : contour) p = g.to_page.apply(p);
            const Canvas mask = Canvas::coverage(w, h, mapped, g.even_odd);
            const Canvas layer = std::move(layers.back());
            layers.pop_back();
            cv = layers.empty() ? &page_canvas : &layers.back();
            cv->composite(layer, 1.0f, &mask);
            continue;
        }
        // The compositor fills a quad's pixels whose centres are inside it, so square
        // edges land on whole pixels; as Chromium snaps them too.
        PaintOp op = raw;
        if (op.kind != PaintKind::Text && op.kind != PaintKind::ClipBegin && op.kind != PaintKind::ClipEnd && op.radius == 0) {
            const float x0 = std::round(op.x), y0 = std::round(op.y);
            op.w = std::round(op.x + op.w) - x0;
            op.h = std::round(op.y + op.h) - y0;
            op.x = x0;
            op.y = y0;
            if (op.w <= 0 || op.h <= 0) continue;
        }
        switch (op.kind) {
            case PaintKind::ClipBegin:
                clips.push_back(op);
                if (!transforms.empty()) clips.back().w = -1;
                applyClip();
                break;
            case PaintKind::ClipEnd: if (!clips.empty()) clips.pop_back(); applyClip(); break;
            case PaintKind::Rect:
                if (transforms.empty()) cv->fillRect(op.x, op.y, op.w, op.h, op.color, op.radius);
                else cv->fill(transformed(roundedRect(op.x, op.y, op.w, op.h, op.radius, op.radius), transforms.back()), false, Paint{op.color, nullptr, 1});
                break;
            case PaintKind::Text: break;
            case PaintKind::TransformBegin: case PaintKind::TransformEnd: break;
            case PaintKind::Gradient: {
                if (!op.gradient) break;
                const auto pw = static_cast<uint32_t>(std::clamp(std::ceil(op.w), 1.0f, 2048.0f));
                const auto ph = static_cast<uint32_t>(std::clamp(std::ceil(op.h), 1.0f, 2048.0f));
                const Raster r = renderGradient(*op.gradient, op.w, op.h, pw, ph);
                draw(r, op.x, op.y, op.w, op.h, op.color.a / 255.0f);
                break;
            }
            case PaintKind::Box: {
                if (!op.box) break;
                // Unsnapped: it holds its own edges, at fractions too.
                // Drawn on whole pixels, its fraction moved inside it, so nothing is resampled.
                const float x0 = std::floor(raw.x), y0 = std::floor(raw.y);
                BoxPaint box = *op.box;
                box.ox += raw.x - x0;
                box.oy += raw.y - y0;
                const auto pw = static_cast<uint32_t>(std::clamp(std::ceil(raw.w + raw.x - x0), 1.0f, 4096.0f));
                const auto ph = static_cast<uint32_t>(std::clamp(std::ceil(raw.h + raw.y - y0), 1.0f, 4096.0f));
                const Raster r = renderBoxPaint(box, static_cast<float>(pw), static_cast<float>(ph), pw, ph);
                draw(r, x0, y0, static_cast<float>(pw), static_cast<float>(ph));
                break;
            }
            case PaintKind::Svg: {
                if (!op.node) break;
                const auto pw = static_cast<uint32_t>(std::clamp(std::lround(op.w), 1L, 4096L));
                const auto ph = static_cast<uint32_t>(std::clamp(std::lround(op.h), 1L, 4096L));
                Raster r = renderSvg(*op.node, pw, ph, &styles, op.color);
                for (size_t p = 3; p < r.rgba.size(); p += 4) r.rgba[p] = static_cast<uint8_t>(std::lround(r.rgba[p] * op.opacity));
                draw(r, op.x, op.y, op.w, op.h);
                break;
            }
            case PaintKind::Image: {
                const Loaded* l = images.get(op.text);
                if (!l) break;
                Raster svg_raster;
                const Raster* r = &l->bitmap;
                const bool cropped = op.u0 > 0 || op.v0 > 0 || op.u1 < 1 || op.v1 < 1;
                if (l->svg) {
                    // The whole picture at the size it's drawn at (the part shown is op.w x op.h).
                    const float full_w = cropped ? op.w / std::max(0.001f, op.u1 - op.u0) : op.w;
                    const float full_h = cropped ? op.h / std::max(0.001f, op.v1 - op.v0) : op.h;
                    const auto pw = static_cast<uint32_t>(std::clamp(std::lround(full_w), 1L, 4096L));
                    const auto ph = static_cast<uint32_t>(std::clamp(std::lround(full_h), 1L, 4096L));
                    svg_raster = l->svg->render(pw, ph);
                    r = &svg_raster;
                }
                Raster crop;
                if (cropped && r->width > 0 && r->height > 0) {
                    const auto at = [](float f, uint32_t n) { return std::min<uint32_t>(n, static_cast<uint32_t>(std::max(0.0f, std::round(f * static_cast<float>(n))))); };
                    const uint32_t x0 = at(op.u0, r->width), x1 = std::max(x0 + 1, at(op.u1, r->width));
                    const uint32_t y0 = at(op.v0, r->height), y1 = std::max(y0 + 1, at(op.v1, r->height));
                    if (x1 <= r->width && y1 <= r->height) {
                        crop.width = x1 - x0;
                        crop.height = y1 - y0;
                        crop.rgba.resize(static_cast<size_t>(crop.width) * crop.height * 4);
                        for (uint32_t row = 0; row < crop.height; ++row)
                            std::memcpy(&crop.rgba[static_cast<size_t>(row) * crop.width * 4], &r->rgba[(static_cast<size_t>(y0 + row) * r->width + x0) * 4],
                                        static_cast<size_t>(crop.width) * 4);
                        r = &crop;
                    }
                }
                Raster filtered;
                if (op.filter && !op.filter->empty() && op.w > 0 && op.h > 0) {
                    // At the size it's shown, so a blur's radius means what it says.
                    const auto pw = static_cast<uint32_t>(std::clamp(std::ceil(op.w), 1.0f, 4096.0f));
                    const auto ph = static_cast<uint32_t>(std::clamp(std::ceil(op.h), 1.0f, 4096.0f));
                    filtered = resampled(*r, pw, ph);
                    applyFilters(filtered, *op.filter, static_cast<float>(pw) / op.w);
                    r = &filtered;
                }
                Raster rounded;
                if (raw.radius > 0 && raw.w > 0 && raw.h > 0) {
                    // At the size it's shown, so the edge is crisp.
                    const auto pw = static_cast<uint32_t>(std::clamp(std::ceil(raw.w), 1.0f, 4096.0f));
                    const auto ph = static_cast<uint32_t>(std::clamp(std::ceil(raw.h), 1.0f, 4096.0f));
                    rounded = resampled(*r, pw, ph);
                    roundCorners(rounded, raw.radius * static_cast<float>(pw) / raw.w, raw.radius_y * static_cast<float>(ph) / raw.h);
                    r = &rounded;
                }
                draw(*r, op.x, op.y, op.w, op.h, op.tint ? 1.0f : op.color.a / 255.0f, op.tint ? &op.color : nullptr);
                break;
            }
        }
    }
    const bool ok = writePng(argv[4], page_canvas.toRaster());
    fbx::xrender::FontManager::cleanup();
    return ok ? 0 : 1;
}
