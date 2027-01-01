#include "xweb/style.h"

#include <map>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <numbers>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "ua_stylesheet.h"
#include "xweb/forms.h"
#include "xweb/url.h"

namespace fbx::xweb {

// min()/max()/clamp() with percentages, by number: written once, never moved, so reading one
// needs no lock (a style is resolved on whichever thread; the count is published after).
namespace {
struct LengthExprEntry {
    LengthOp op;
    Length args[3];
    Length add;
};
constexpr size_t kMaxLengthExprs = 16384;
LengthExprEntry* lengthExprTable() {
    static LengthExprEntry* table = new LengthExprEntry[kMaxLengthExprs + 1];
    return table;
}
}  // namespace

uint16_t lengthExpr(LengthOp op, const Length* args, size_t count, Length add) noexcept {
    static std::mutex mu;
    static std::atomic<size_t> used{0};
    static std::unordered_map<std::string, uint16_t> known;
    std::string key(1, static_cast<char>(op));
    for (size_t k = 0; k < count; ++k) {
        key.append(reinterpret_cast<const char*>(&args[k].px), sizeof(float));
        key.append(reinterpret_cast<const char*>(&args[k].percent), sizeof(float));
    }
    key.push_back('+');
    key.append(reinterpret_cast<const char*>(&add.px), sizeof(float));
    key.append(reinterpret_cast<const char*>(&add.percent), sizeof(float));
    std::lock_guard<std::mutex> lock(mu);
    if (const auto it = known.find(key); it != known.end()) return it->second;
    const size_t n = used.load(std::memory_order_relaxed) + 1;
    if (n > kMaxLengthExprs) return 0;
    LengthExprEntry& e = lengthExprTable()[n];
    e.op = op;
    for (size_t k = 0; k < count && k < 3; ++k) e.args[k] = args[k];
    e.add = Length{};
    e.add.px = add.px;
    e.add.percent = add.percent;
    used.store(n, std::memory_order_release);
    known.emplace(std::move(key), static_cast<uint16_t>(n));
    return static_cast<uint16_t>(n);
}

uint16_t lengthExprPlus(uint16_t expr, Length add) noexcept {
    const LengthExprEntry& e = lengthExprTable()[expr];
    Length sum;
    sum.px = e.add.px + add.px;
    sum.percent = e.add.percent + add.percent;
    return lengthExpr(e.op, e.args, e.op == LengthOp::Clamp ? 3 : 2, sum);
}

float resolveLengthExpr(uint16_t expr, float base) noexcept {
    const LengthExprEntry& e = lengthExprTable()[expr];
    const auto at = [&](int k) { return e.args[k].px + e.args[k].percent * base / 100.0f; };
    const float add = e.add.px + e.add.percent * base / 100.0f;
    switch (e.op) {
        case LengthOp::Min: return add + std::min(at(0), at(1));
        case LengthOp::Max: return add + std::max(at(0), at(1));
        default: return add + std::max(at(0), std::min(at(1), at(2)));
    }
}

// transition's and animation's longhands, each a list, while they're being gathered.
struct MotionDecls {
    std::vector<std::string> t_props, a_names;
    std::vector<float> t_durations, t_delays, a_durations, a_delays, a_counts;
    std::vector<Easing> t_easings, a_easings;
    std::vector<AnimationSpec::Direction> a_directions;
    std::vector<int> a_fills;
    std::vector<char> a_paused;
};


using css::AttrOp;
using css::Combinator;
using css::ComplexSelector;
using css::CompoundSelector;
using css::Declaration;
using css::SimpleKind;
using css::SimpleSelector;
using css::Token;
using css::TokenType;
using Tokens = std::vector<Token>;

namespace {

constexpr int kSelectorFuel = 20000;          // match steps for one selector at one element
constexpr int kElementFuel = 100000;         // for all of an element's selectors
constexpr int kLeastSelectorFuel = 64;        // each still gets, the element's spent: enough for `*`, `.a .b`
constexpr size_t kMaxContextCompounds = 256;   // :has() compounds asked for another element, tried per anchor restyled
constexpr size_t kMaxVarTokens = 4096;        // tokens one value can expand to
constexpr int kMaxVarDepth = 16;
constexpr int kMaxImportDepth = 4;
constexpr size_t kMaxImports = 64;

// A name or keyword, compared with literals by its length and first letter before its
// bytes: apply()'s hundred-odd tests of the property name (and of its keyword), each a
// call into libc as a string's, were a quarter of applying a declaration.
struct Word : std::string_view {
    Word() = default;
    Word(std::string_view s) : std::string_view(s) {}
    Word(const std::string& s) : std::string_view(s) {}
    template <size_t N>
    [[nodiscard]] bool operator==(const char (&lit)[N]) const {
        return size() == N - 1 && (N == 1 || (front() == lit[0] && std::memcmp(data(), lit, N - 1) == 0));
    }
    template <size_t N>
    [[nodiscard]] bool starts_with(const char (&lit)[N]) const {
        return size() >= N - 1 && (N == 1 || (front() == lit[0] && std::memcmp(data(), lit, N - 1) == 0));
    }
    template <size_t N>
    [[nodiscard]] bool ends_with(const char (&lit)[N]) const {
        return size() >= N - 1 && std::memcmp(data() + size() - (N - 1), lit, N - 1) == 0;
    }
};

// Counts by tag name of a parent's children, as they're gone through: a short list
// looked through, not a hash table made for each parent (most have a few kinds).
struct TypeCounts {
    static constexpr size_t kListed = 24;   // past these kinds, a hash table
    std::vector<std::pair<std::string_view, uint32_t>> counts;
    std::unordered_map<std::string_view, uint32_t> more;
    // (A reference good until the next name not seen yet.)
    uint32_t& operator[](std::string_view name) {
        for (auto& [n, count] : counts)
            if (n == name) return count;
        if (counts.size() < kListed) return counts.emplace_back(name, 0).second;
        return more[name];
    }
};

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; });
    return out;
}

bool isWsChar(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

bool hasWord(std::string_view list, std::string_view word) {
    size_t i = 0;
    while (i < list.size()) {
        while (i < list.size() && isWsChar(list[i])) ++i;
        const size_t b = i;
        while (i < list.size() && !isWsChar(list[i])) ++i;
        if (i > b && list.substr(b, i - b) == word) return true;
    }
    return false;
}

// ── Colours ───────────────────────────────────────────────────────────────────

struct NamedColor {
    const char* name;
    uint32_t rgb;
};
constexpr NamedColor kColors[] = {
    {"aliceblue", 0xf0f8ff}, {"antiquewhite", 0xfaebd7}, {"aqua", 0x00ffff}, {"aquamarine", 0x7fffd4},
    {"azure", 0xf0ffff}, {"beige", 0xf5f5dc}, {"bisque", 0xffe4c4}, {"black", 0x000000},
    {"blanchedalmond", 0xffebcd}, {"blue", 0x0000ff}, {"blueviolet", 0x8a2be2}, {"brown", 0xa52a2a},
    {"burlywood", 0xdeb887}, {"cadetblue", 0x5f9ea0}, {"chartreuse", 0x7fff00}, {"chocolate", 0xd2691e},
    {"coral", 0xff7f50}, {"cornflowerblue", 0x6495ed}, {"cornsilk", 0xfff8dc}, {"crimson", 0xdc143c},
    {"cyan", 0x00ffff}, {"darkblue", 0x00008b}, {"darkcyan", 0x008b8b}, {"darkgoldenrod", 0xb8860b},
    {"darkgray", 0xa9a9a9}, {"darkgreen", 0x006400}, {"darkgrey", 0xa9a9a9}, {"darkkhaki", 0xbdb76b},
    {"darkmagenta", 0x8b008b}, {"darkolivegreen", 0x556b2f}, {"darkorange", 0xff8c00}, {"darkorchid", 0x9932cc},
    {"darkred", 0x8b0000}, {"darksalmon", 0xe9967a}, {"darkseagreen", 0x8fbc8f}, {"darkslateblue", 0x483d8b},
    {"darkslategray", 0x2f4f4f}, {"darkslategrey", 0x2f4f4f}, {"darkturquoise", 0x00ced1}, {"darkviolet", 0x9400d3},
    {"deeppink", 0xff1493}, {"deepskyblue", 0x00bfff}, {"dimgray", 0x696969}, {"dimgrey", 0x696969},
    {"dodgerblue", 0x1e90ff}, {"firebrick", 0xb22222}, {"floralwhite", 0xfffaf0}, {"forestgreen", 0x228b22},
    {"fuchsia", 0xff00ff}, {"gainsboro", 0xdcdcdc}, {"ghostwhite", 0xf8f8ff}, {"gold", 0xffd700},
    {"goldenrod", 0xdaa520}, {"gray", 0x808080}, {"green", 0x008000}, {"greenyellow", 0xadff2f},
    {"grey", 0x808080}, {"honeydew", 0xf0fff0}, {"hotpink", 0xff69b4}, {"indianred", 0xcd5c5c},
    {"indigo", 0x4b0082}, {"ivory", 0xfffff0}, {"khaki", 0xf0e68c}, {"lavender", 0xe6e6fa},
    {"lavenderblush", 0xfff0f5}, {"lawngreen", 0x7cfc00}, {"lemonchiffon", 0xfffacd}, {"lightblue", 0xadd8e6},
    {"lightcoral", 0xf08080}, {"lightcyan", 0xe0ffff}, {"lightgoldenrodyellow", 0xfafad2}, {"lightgray", 0xd3d3d3},
    {"lightgreen", 0x90ee90}, {"lightgrey", 0xd3d3d3}, {"lightpink", 0xffb6c1}, {"lightsalmon", 0xffa07a},
    {"lightseagreen", 0x20b2aa}, {"lightskyblue", 0x87cefa}, {"lightslategray", 0x778899}, {"lightslategrey", 0x778899},
    {"lightsteelblue", 0xb0c4de}, {"lightyellow", 0xffffe0}, {"lime", 0x00ff00}, {"limegreen", 0x32cd32},
    {"linen", 0xfaf0e6}, {"magenta", 0xff00ff}, {"maroon", 0x800000}, {"mediumaquamarine", 0x66cdaa},
    {"mediumblue", 0x0000cd}, {"mediumorchid", 0xba55d3}, {"mediumpurple", 0x9370db}, {"mediumseagreen", 0x3cb371},
    {"mediumslateblue", 0x7b68ee}, {"mediumspringgreen", 0x00fa9a}, {"mediumturquoise", 0x48d1cc},
    {"mediumvioletred", 0xc71585}, {"midnightblue", 0x191970}, {"mintcream", 0xf5fffa}, {"mistyrose", 0xffe4e1},
    {"moccasin", 0xffe4b5}, {"navajowhite", 0xffdead}, {"navy", 0x000080}, {"oldlace", 0xfdf5e6},
    {"olive", 0x808000}, {"olivedrab", 0x6b8e23}, {"orange", 0xffa500}, {"orangered", 0xff4500},
    {"orchid", 0xda70d6}, {"palegoldenrod", 0xeee8aa}, {"palegreen", 0x98fb98}, {"paleturquoise", 0xafeeee},
    {"palevioletred", 0xdb7093}, {"papayawhip", 0xffefd5}, {"peachpuff", 0xffdab9}, {"peru", 0xcd853f},
    {"pink", 0xffc0cb}, {"plum", 0xdda0dd}, {"powderblue", 0xb0e0e6}, {"purple", 0x800080},
    {"rebeccapurple", 0x663399}, {"red", 0xff0000}, {"rosybrown", 0xbc8f8f}, {"royalblue", 0x4169e1},
    {"saddlebrown", 0x8b4513}, {"salmon", 0xfa8072}, {"sandybrown", 0xf4a460}, {"seagreen", 0x2e8b57},
    {"seashell", 0xfff5ee}, {"sienna", 0xa0522d}, {"silver", 0xc0c0c0}, {"skyblue", 0x87ceeb},
    {"slateblue", 0x6a5acd}, {"slategray", 0x708090}, {"slategrey", 0x708090}, {"snow", 0xfffafa},
    {"springgreen", 0x00ff7f}, {"steelblue", 0x4682b4}, {"tan", 0xd2b48c}, {"teal", 0x008080},
    {"thistle", 0xd8bfd8}, {"tomato", 0xff6347}, {"turquoise", 0x40e0d0}, {"violet", 0xee82ee},
    {"wheat", 0xf5deb3}, {"white", 0xffffff}, {"whitesmoke", 0xf5f5f5}, {"yellow", 0xffff00},
    {"yellowgreen", 0x9acd32},
};

uint8_t clampByte(double v) { return static_cast<uint8_t>(std::clamp(std::lround(v), 0L, 255L)); }

double hue(double h, double m1, double m2) {
    h = std::fmod(h, 1.0);
    if (h < 0) h += 1;
    if (h * 6 < 1) return m1 + (m2 - m1) * h * 6;
    if (h * 2 < 1) return m2;
    if (h * 3 < 2) return m1 + (m2 - m1) * (2.0 / 3 - h) * 6;
    return m1;
}

bool colorFromHash(std::string_view hex, Color& out) {
    const auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        c = static_cast<char>(c | 0x20);
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    if (!std::all_of(hex.begin(), hex.end(), [&](char c) { return digit(c) >= 0; })) return false;
    const auto one = [&](size_t i) { return static_cast<uint8_t>(digit(hex[i]) * 17); };
    const auto two = [&](size_t i) { return static_cast<uint8_t>(digit(hex[i]) * 16 + digit(hex[i + 1])); };
    if (hex.size() == 3 || hex.size() == 4) {
        out = {one(0), one(1), one(2), hex.size() == 4 ? one(3) : static_cast<uint8_t>(255)};
        return true;
    }
    if (hex.size() == 6 || hex.size() == 8) {
        out = {two(0), two(2), two(4), hex.size() == 8 ? two(6) : static_cast<uint8_t>(255)};
        return true;
    }
    return false;
}

// Function arguments as numbers, whatever separates them (commas, spaces, '/').
std::vector<Token> colorArgs(const Tokens& v, size_t begin, size_t end) {
    std::vector<Token> args;
    for (size_t i = begin; i < end; ++i)
        if (v[i].type == TokenType::Number || v[i].type == TokenType::Percentage || v[i].type == TokenType::Dimension)
            args.push_back(v[i]);
    return args;
}

// ── Colour spaces ──
// (What's outside sRGB is clipped to it, channel by channel.)

using Triple = std::array<double, 3>;
enum class ColorSpace { Srgb, Linear, Oklab, Oklch, Lab, Lch, Hsl, Hwb, Xyz50, Xyz65, P3 };

double toLinear(double c) { return std::abs(c) <= 0.04045 ? c / 12.92 : std::copysign(std::pow((std::abs(c) + 0.055) / 1.055, 2.4), c); }
double fromLinear(double c) { return std::abs(c) <= 0.0031308 ? c * 12.92 : std::copysign(1.055 * std::pow(std::abs(c), 1 / 2.4) - 0.055, c); }
Triple times(const double (&m)[9], const Triple& v) {
    return {m[0] * v[0] + m[1] * v[1] + m[2] * v[2], m[3] * v[0] + m[4] * v[1] + m[5] * v[2], m[6] * v[0] + m[7] * v[1] + m[8] * v[2]};
}
constexpr double kToXyz[9] = {0.4123907993, 0.3575843394, 0.1804807884, 0.2126390059, 0.7151686788, 0.0721923154, 0.0193308187, 0.1191947798, 0.9505321522};
constexpr double kFromXyz[9] = {3.2409699419, -1.5373831776, -0.4986107603, -0.9692436363, 1.8759675015, 0.0415550574, 0.0556300797, -0.2039769589, 1.0569715142};
constexpr double kTo50[9] = {1.0479297925, 0.0229468705, -0.0501922295, 0.0296278157, 0.9904344845, -0.0170738250, -0.0092430581, 0.0150551448, 0.7518742899};
constexpr double kTo65[9] = {0.9554734214, -0.0230985024, 0.0632592432, -0.0283697093, 1.0099953980, 0.0210415381, 0.0123140016, -0.0205076964, 1.3303659366};
constexpr double kP3ToXyz[9] = {0.4865709486, 0.2656676932, 0.1982172852, 0.2289745641, 0.6917385218, 0.0792869141, 0, 0.0451133819, 1.0439443689};
constexpr double kXyzToP3[9] = {2.4934969119, -0.9313836179, -0.4027107845, -0.8294889696, 1.7626640603, 0.0236246858, 0.0358458302, -0.0761723893, 0.9568845240};
constexpr double kWhite50[3] = {0.9642956764, 1, 0.8251046025};
constexpr double kRadians = 3.14159265358979323846 / 180;

Triple polar(const Triple& v) {
    double h = std::atan2(v[2], v[1]) / kRadians;
    return {v[0], std::hypot(v[1], v[2]), h < 0 ? h + 360 : h};
}
Triple unpolar(const Triple& v) { return {v[0], v[1] * std::cos(v[2] * kRadians), v[1] * std::sin(v[2] * kRadians)}; }
double hueOf(const Triple& c, double max, double min) {
    if (max - min < 1e-9) return 0;
    const double d = max - min;
    const double h = max == c[0] ? (c[1] - c[2]) / d : max == c[1] ? (c[2] - c[0]) / d + 2 : (c[0] - c[1]) / d + 4;
    return h < 0 ? h * 60 + 360 : h * 60;
}
Triple hslToRgb(double h, double s, double l) {
    const auto f = [&](double n) {
        const double k = std::fmod(n + h / 30, 12);
        return l - s * std::min(l, 1 - l) * std::max(-1.0, std::min({k - 3, 9 - k, 1.0}));
    };
    h = std::fmod(h, 360);
    if (h < 0) h += 360;
    return {f(0), f(8), f(4)};
}

Triple linearTo(ColorSpace space, const Triple& c) {
    const Triple rgb{fromLinear(c[0]), fromLinear(c[1]), fromLinear(c[2])};
    switch (space) {
        case ColorSpace::Srgb: return rgb;
        case ColorSpace::Linear: return c;
        case ColorSpace::Oklab: {
            const double l = std::cbrt(0.4122214708 * c[0] + 0.5363325363 * c[1] + 0.0514459929 * c[2]);
            const double m = std::cbrt(0.2119034982 * c[0] + 0.6806995451 * c[1] + 0.1073969566 * c[2]);
            const double s = std::cbrt(0.0883024619 * c[0] + 0.2817188376 * c[1] + 0.6299787005 * c[2]);
            return {0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s, 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
                    0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s};
        }
        case ColorSpace::Oklch: return polar(linearTo(ColorSpace::Oklab, c));
        case ColorSpace::Xyz65: return times(kToXyz, c);
        case ColorSpace::Xyz50: return times(kTo50, times(kToXyz, c));
        case ColorSpace::P3: {
            const Triple p = times(kXyzToP3, times(kToXyz, c));
            return {fromLinear(p[0]), fromLinear(p[1]), fromLinear(p[2])};
        }
        case ColorSpace::Lab: {
            Triple f = linearTo(ColorSpace::Xyz50, c);
            for (size_t i = 0; i < 3; ++i) {
                const double v = f[i] / kWhite50[i];
                f[i] = v > 216.0 / 24389 ? std::cbrt(v) : (24389.0 / 27 * v + 16) / 116;
            }
            return {116 * f[1] - 16, 500 * (f[0] - f[1]), 200 * (f[1] - f[2])};
        }
        case ColorSpace::Lch: return polar(linearTo(ColorSpace::Lab, c));
        case ColorSpace::Hsl: case ColorSpace::Hwb: {
            const double max = std::max({rgb[0], rgb[1], rgb[2]}), min = std::min({rgb[0], rgb[1], rgb[2]});
            const double h = hueOf(rgb, max, min);
            if (space == ColorSpace::Hwb) return {h, min, 1 - max};
            const double l = (max + min) / 2;
            return {h, max - min < 1e-9 ? 0 : (max - l) / std::min(l, 1 - l), l};
        }
    }
    return c;
}

Triple linearFrom(ColorSpace space, const Triple& v) {
    switch (space) {
        case ColorSpace::Srgb: return {toLinear(v[0]), toLinear(v[1]), toLinear(v[2])};
        case ColorSpace::Linear: return v;
        case ColorSpace::Oklab: {
            double l = v[0] + 0.3963377774 * v[1] + 0.2158037573 * v[2];
            double m = v[0] - 0.1055613458 * v[1] - 0.0638541728 * v[2];
            double s = v[0] - 0.0894841775 * v[1] - 1.2914855480 * v[2];
            l = l * l * l;
            m = m * m * m;
            s = s * s * s;
            return {4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s, -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
                    -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s};
        }
        case ColorSpace::Oklch: return linearFrom(ColorSpace::Oklab, unpolar(v));
        case ColorSpace::Xyz65: return times(kFromXyz, v);
        case ColorSpace::Xyz50: return times(kFromXyz, times(kTo65, v));
        case ColorSpace::P3: return times(kFromXyz, times(kP3ToXyz, {toLinear(v[0]), toLinear(v[1]), toLinear(v[2])}));
        case ColorSpace::Lab: {
            const double fy = (v[0] + 16) / 116;
            Triple f{fy + v[1] / 500, fy, fy - v[2] / 200};
            for (size_t i = 0; i < 3; ++i) f[i] = (f[i] > 6.0 / 29 ? f[i] * f[i] * f[i] : (116 * f[i] - 16) * 27 / 24389) * kWhite50[i];
            return linearFrom(ColorSpace::Xyz50, f);
        }
        case ColorSpace::Lch: return linearFrom(ColorSpace::Lab, unpolar(v));
        case ColorSpace::Hsl: return linearFrom(ColorSpace::Srgb, hslToRgb(v[0], std::clamp(v[1], 0.0, 1.0), std::clamp(v[2], 0.0, 1.0)));
        case ColorSpace::Hwb: {
            const double w = std::clamp(v[1], 0.0, 1.0), b = std::clamp(v[2], 0.0, 1.0);
            if (w + b >= 1) return linearFrom(ColorSpace::Srgb, {w / (w + b), w / (w + b), w / (w + b)});
            Triple rgb = hslToRgb(v[0], 1, 0.5);
            for (double& c : rgb) c = c * (1 - w - b) + w;
            return linearFrom(ColorSpace::Srgb, rgb);
        }
    }
    return v;
}

Color colorFromLinear(const Triple& c, double alpha) {
    return {clampByte(fromLinear(c[0]) * 255), clampByte(fromLinear(c[1]) * 255), clampByte(fromLinear(c[2]) * 255), clampByte(alpha * 255)};
}

std::optional<ColorSpace> spaceNamed(const std::string& n) {
    if (n == "srgb") return ColorSpace::Srgb;
    if (n == "srgb-linear") return ColorSpace::Linear;
    if (n == "oklab") return ColorSpace::Oklab;
    if (n == "oklch") return ColorSpace::Oklch;
    if (n == "lab") return ColorSpace::Lab;
    if (n == "lch") return ColorSpace::Lch;
    if (n == "hsl") return ColorSpace::Hsl;
    if (n == "hwb") return ColorSpace::Hwb;
    if (n == "xyz" || n == "xyz-d65") return ColorSpace::Xyz65;
    if (n == "xyz-d50") return ColorSpace::Xyz50;
    if (n == "display-p3") return ColorSpace::P3;
    return std::nullopt;
}

bool isMath(std::string_view fn);
bool colorFromTokens(const Tokens& v, size_t& i, const Color& current, Color& out, int depth = 0);
// A colour function's arguments from `from`, each calc() (min(), max(), clamp()) worked out
// to the number or percentage it comes to; `close` its closing bracket. False if one can't be.
bool colorArgsWorkedOut(const Tokens& v, size_t from, size_t& close, Tokens& out);
std::optional<double> calcPercentage(const Tokens& one);

// oklch(L C H / A) and the like, color(space a b c / A): `v` from `i` to `close`.
bool colorOfSpace(const std::string& fn, const Tokens& v, size_t i, size_t close, Color& out) {
    ColorSpace space = ColorSpace::Srgb;
    Triple c{};
    double alpha = 1;
    size_t n = 0;
    bool slash = false, named = fn != "color";
    if (named) space = *spaceNamed(fn);
    for (; i < close; ++i) {
        const Token& t = v[i];
        if (t.type == TokenType::Whitespace) continue;
        if (t.type == TokenType::Delim && t.text == "/") {
            if (n != 3) return false;
            slash = true;
            continue;
        }
        if (!named) {
            const auto s = t.type == TokenType::Ident ? spaceNamed(lower(t.text)) : std::nullopt;
            if (!s) return false;
            space = *s;
            if (space != ColorSpace::Srgb && space != ColorSpace::Linear && space != ColorSpace::P3 && space != ColorSpace::Xyz50 && space != ColorSpace::Xyz65) return false;
            named = true;
            continue;
        }
        const bool percent = t.type == TokenType::Percentage;
        double x = t.number;
        if (t.type == TokenType::Ident && lower(t.text) == "none") x = 0;
        else if (t.type == TokenType::Dimension) {
            const std::string u = lower(t.text);
            if (u == "turn") x *= 360;
            else if (u == "rad") x /= kRadians;
            else if (u == "grad") x *= 0.9;
            else if (u != "deg") return false;
        } else if (!percent && t.type != TokenType::Number) {
            return false;   // calc(), a relative colour, ...
        }
        if (slash) {
            alpha = std::clamp(percent ? x / 100 : x, 0.0, 1.0);
            ++n;
            continue;
        }
        if (n >= 3) return false;
        if (percent) {
            double whole = 1;   // what 100% is
            if (space == ColorSpace::Lab) whole = n == 0 ? 100 : 125;
            else if (space == ColorSpace::Lch) whole = n == 0 ? 100 : 150;
            else if ((space == ColorSpace::Oklab || space == ColorSpace::Oklch) && n > 0) whole = 0.4;
            x = x / 100 * whole;
        } else if (space == ColorSpace::Hwb && n > 0) {
            x /= 100;
        }
        c[n++] = x;
    }
    if (n < 3 || n > 4) return false;
    if (space == ColorSpace::Lab || space == ColorSpace::Lch) c[0] = std::clamp(c[0], 0.0, 100.0);
    if (space == ColorSpace::Oklab || space == ColorSpace::Oklch) c[0] = std::clamp(c[0], 0.0, 1.0);
    if (space == ColorSpace::Lch || space == ColorSpace::Oklch) c[1] = std::max(c[1], 0.0);
    out = colorFromLinear(linearFrom(space, c), alpha);
    return true;
}

// color-mix(in space [hue method], color [p%], color [p%])
bool colorMix(const Tokens& v, size_t i, size_t close, const Color& current, Color& out, int depth) {
    std::vector<Tokens> parts(1);
    int nesting = 0;
    for (; i < close; ++i) {
        if (v[i].type == TokenType::Function || v[i].type == TokenType::LeftParen) ++nesting;
        else if (v[i].type == TokenType::RightParen) --nesting;
        if (nesting == 0 && v[i].type == TokenType::Comma) parts.emplace_back();
        else if (v[i].type != TokenType::Whitespace || nesting) parts.back().push_back(v[i]);
    }
    if (parts.size() != 3 || parts[0].size() < 2 || lower(parts[0][0].text) != "in") return false;
    const auto space = spaceNamed(lower(parts[0][1].text));
    if (!space) return false;
    const std::string hue_method = parts[0].size() > 2 ? lower(parts[0][2].text) : "shorter";
    Color c[2];
    std::optional<double> p[2];
    for (size_t k = 0; k < 2; ++k) {
        Tokens& t = parts[k + 1];
        // A weight that's a calc() of percentages: JetBrains' theme colours are
        // color-mix(in srgb, light calc(100% * var(--light, 1)), dark calc(100% * var(--dark, 0))),
        // kotlinlang.org's buttons were transparent without them.
        const auto weighed = [&](size_t from, size_t to) -> std::optional<double> {   // [from, to]: a function
            if (t[from].type != TokenType::Function) return std::nullopt;
            const std::string fn = lower(t[from].text);
            if (!isMath(fn)) return std::nullopt;
            return calcPercentage(Tokens(t.begin() + static_cast<ptrdiff_t>(from), t.begin() + static_cast<ptrdiff_t>(to) + 1));
        };
        const auto closing = [&](size_t from) {   // the token closing the function at `from`
            size_t end = from + 1;
            for (int nesting = 1; end < t.size(); ++end) {
                if (t[end].type == TokenType::Function || t[end].type == TokenType::LeftParen) ++nesting;
                else if (t[end].type == TokenType::RightParen && --nesting == 0) break;
            }
            return end;
        };
        if (!t.empty() && t.front().type == TokenType::Percentage) {
            p[k] = t.front().number;
            t.erase(t.begin());
        } else if (!t.empty() && t.back().type == TokenType::Percentage) {
            p[k] = t.back().number;
            t.pop_back();
        } else if (!t.empty() && t.front().type == TokenType::Function && closing(0) < t.size() - 1) {
            const size_t end = closing(0);
            if (const auto w = weighed(0, end)) {
                p[k] = *w;
                t.erase(t.begin(), t.begin() + static_cast<ptrdiff_t>(end) + 1);
            }
        }
        if (!p[k] && t.size() > 1 && t.back().type == TokenType::RightParen) {
            // The last function: from the start, the one whose close is the last token.
            for (size_t from = 1; from < t.size(); ++from) {
                if (t[from].type != TokenType::Function || closing(from) != t.size() - 1) continue;
                if (const auto w = weighed(from, t.size() - 1)) {
                    p[k] = *w;
                    t.erase(t.begin() + static_cast<ptrdiff_t>(from), t.end());
                }
                break;
            }
        }
        if (p[k] && (*p[k] < 0 || *p[k] > 100)) return false;
        size_t at = 0;
        if (t.empty() || !colorFromTokens(t, at, current, c[k], depth + 1) || at != t.size()) return false;
    }
    double p0 = p[0] ? *p[0] : p[1] ? 100 - *p[1] : 50, p1 = p[1] ? *p[1] : 100 - p0;
    const double sum = p0 + p1;
    if (sum <= 0) return false;
    const double share = std::min(1.0, sum / 100);   // less than all of it: the rest is transparent
    p0 /= sum;
    p1 /= sum;
    Triple a[2];
    double alpha[2];
    for (size_t k = 0; k < 2; ++k) {
        alpha[k] = c[k].a / 255.0;
        a[k] = linearTo(*space, {toLinear(c[k].r / 255.0), toLinear(c[k].g / 255.0), toLinear(c[k].b / 255.0)});
    }
    const int hue = *space == ColorSpace::Oklch || *space == ColorSpace::Lch ? 2 : *space == ColorSpace::Hsl || *space == ColorSpace::Hwb ? 0 : -1;
    const double mixed = alpha[0] * p0 + alpha[1] * p1;
    Triple m{};
    for (int n = 0; n < 3; ++n) {
        const auto at = static_cast<size_t>(n);
        if (n == hue) {
            // A grey has none: the other's.
            const auto grey = [&](const Triple& x) {
                return *space == ColorSpace::Hwb ? x[1] + x[2] > 1 - 1e-4 : x[1] < (*space == ColorSpace::Lch ? 1e-2 : 1e-4);
            };
            double h0 = a[0][at], h1 = a[1][at];
            if (grey(a[0])) h0 = h1;
            else if (grey(a[1])) h1 = h0;
            double d = h1 - h0;
            if (hue_method == "longer") { if (d > 0 && d < 180) d -= 360; else if (d > -180 && d <= 0) d += 360; }
            else if (hue_method == "increasing") { if (d < 0) d += 360; }
            else if (hue_method == "decreasing") { if (d > 0) d -= 360; }
            else if (d > 180) d -= 360;
            else if (d < -180) d += 360;
            m[at] = h0 + d * p1;
        } else {
            m[at] = mixed > 0 ? (a[0][at] * alpha[0] * p0 + a[1][at] * alpha[1] * p1) / mixed : 0;
        }
    }
    out = mixed > 0 ? colorFromLinear(linearFrom(*space, m), mixed * share) : Color{0, 0, 0, 0};
    return true;
}

bool colorFromTokens(const Tokens& v, size_t& i, const Color& current, Color& out, int depth) {
    const Token& t = v[i];
    if (t.type == TokenType::Hash) {
        if (!colorFromHash(t.text, out)) return false;
        ++i;
        return true;
    }
    if (t.type == TokenType::Ident) {
        const std::string n = lower(t.text);
        ++i;
        if (n == "transparent") {
            out = {0, 0, 0, 0};
            return true;
        }
        if (n == "currentcolor") {
            out = current;
            return true;
        }
        const auto* end = std::end(kColors);
        const auto* it = std::lower_bound(std::begin(kColors), end, n,
                                          [](const NamedColor& c, const std::string& s) { return s > c.name; });
        if (it != end && n == it->name) {
            out = {static_cast<uint8_t>(it->rgb >> 16), static_cast<uint8_t>(it->rgb >> 8), static_cast<uint8_t>(it->rgb), 255};
            return true;
        }
        --i;
        return false;
    }
    if (t.type != TokenType::Function) return false;
    if (lower(t.text) == "light-dark") {
        // We're always in light mode. The nesting the grammar would allow isn't followed.
        ++i;
        while (i < v.size() && v[i].type == TokenType::Whitespace) ++i;
        if (i >= v.size() || (v[i].type == TokenType::Function && lower(v[i].text) == "light-dark")) return false;
        Color light;
        if (!colorFromTokens(v, i, current, light)) return false;
        // An rgb() or hsl() leaves us on its own first token, so its brackets are counted too.
        int nesting = 1;
        for (; i < v.size() && nesting > 0; ++i) {
            if (v[i].type == TokenType::Function || v[i].type == TokenType::LeftParen) ++nesting;
            else if (v[i].type == TokenType::RightParen) --nesting;
        }
        if (nesting != 0) return false;
        out = light;
        return true;
    }
    if (const std::string fn = lower(t.text); fn == "color-mix" || fn == "color" || fn == "oklab" || fn == "oklch" || fn == "lab" || fn == "lch" || fn == "hwb") {
        size_t end = i + 1;
        for (int nesting = 1; end < v.size(); ++end) {
            if (v[end].type == TokenType::Function || v[end].type == TokenType::LeftParen) ++nesting;
            else if (v[end].type == TokenType::RightParen && --nesting == 0) break;
        }
        if (depth > 16) return false;
        if (fn == "color-mix") {
            if (!colorMix(v, i + 1, end, current, out, depth)) return false;
        } else {
            size_t close = i + 1;
            Tokens worked;
            if (!colorArgsWorkedOut(v, i + 1, close, worked) || !colorOfSpace(fn, worked, 0, worked.size(), out)) return false;
        }
        i = end < v.size() ? end + 1 : end;
        return true;
    }
    const bool rgb = t.text == "rgb" || t.text == "rgba";
    const bool hsl = t.text == "hsl" || t.text == "hsla";
    if (!rgb && !hsl) return false;
    // A relative colour, rgb(from <colour> r g b / alpha): the channels' names are the
    // colour's own, worked out as numbers, in calc() too (nextjs.org's hero fade was
    // rgb(from var(--background) r g b / 0) and wasn't drawn).
    if (rgb) {
        size_t k = i + 1;
        while (k < v.size() && v[k].type == TokenType::Whitespace) ++k;
        if (k < v.size() && v[k].type == TokenType::Ident && lower(v[k].text) == "from") {
            if (depth > 16) return false;
            size_t end = i + 1;
            for (int nesting = 1; end < v.size(); ++end) {
                if (v[end].type == TokenType::Function || v[end].type == TokenType::LeftParen) ++nesting;
                else if (v[end].type == TokenType::RightParen && --nesting == 0) break;
            }
            if (end >= v.size()) return false;
            ++k;
            while (k < end && v[k].type == TokenType::Whitespace) ++k;
            Color origin;
            if (k >= end || !colorFromTokens(v, k, current, origin, depth + 1) || k > end) return false;
            Tokens again{v[i]};
            for (; k <= end; ++k) {
                Token x = v[k];
                if (x.type == TokenType::Ident) {
                    const std::string name = lower(x.text);
                    const double value = name == "r" ? origin.r : name == "g" ? origin.g : name == "b" ? origin.b
                                       : name == "alpha" ? origin.a / 255.0 : -1;
                    if (value < 0) return false;
                    x.type = TokenType::Number;
                    x.text.clear();
                    x.number = value;
                    x.is_integer = false;
                }
                again.push_back(std::move(x));
            }
            size_t j = 0;
            if (!colorFromTokens(again, j, current, out, depth + 1)) return false;
            i = end + 1;
            return true;
        }
    }
    // (Its channels may be calc()s: JetBrains' buttons are rgb(calc(255 - var(--dark) * 230), ...).)
    size_t close = i + 1;
    Tokens worked;
    if (!colorArgsWorkedOut(v, i + 1, close, worked)) return false;
    const auto args = colorArgs(worked, 0, worked.size());
    if (args.size() < 3) return false;
    const auto alpha = [&] {
        if (args.size() < 4) return 255.0;
        return args[3].type == TokenType::Percentage ? args[3].number * 255.0 / 100 : args[3].number * 255.0;
    };
    if (rgb) {
        const auto channel = [](const Token& a) { return a.type == TokenType::Percentage ? a.number * 255.0 / 100 : a.number; };
        out = {clampByte(channel(args[0])), clampByte(channel(args[1])), clampByte(channel(args[2])), clampByte(alpha())};
    } else {
        const double h = args[0].number / 360.0, s = std::clamp(args[1].number / 100.0, 0.0, 1.0),
                     l = std::clamp(args[2].number / 100.0, 0.0, 1.0);
        const double m2 = l <= 0.5 ? l * (s + 1) : l + s - l * s;
        const double m1 = l * 2 - m2;
        out = {clampByte(hue(h + 1.0 / 3, m1, m2) * 255), clampByte(hue(h, m1, m2) * 255),
               clampByte(hue(h - 1.0 / 3, m1, m2) * 255), clampByte(alpha())};
    }
    i = close < v.size() ? close + 1 : close;
    return true;
}

// ── Lengths ───────────────────────────────────────────────────────────────────

struct LengthContext {
    float font_size = 16;
    float root_font_size = 16;
    float viewport_w = 0, viewport_h = 0;
    float cq_w = -1, cq_h = -1;   // the container's, for cqw and the like (-1: the viewport's)
    mutable float ch = 0;   // the width of "0" in this font, if known
    // How to measure it, of which style, when a length asks (most never do: measuring it
    // for every declaration was a twentieth of styling YouTube).
    const std::function<float(const ComputedStyle&)>* measure_ch = nullptr;
    const ComputedStyle* ch_style = nullptr;
    float line_height = 0, root_line_height = 0;   // for lh and rlh (0: 1.2 of the font size)
    bool* ch_asked = nullptr;   // set once ch is
};

bool dimensionPx(const Token& t, const LengthContext& c, float& out) {
    const auto v = static_cast<float>(t.number);
    const std::string& u = t.text;
    if (u == "px") out = v;
    else if (u == "em") out = v * c.font_size;
    else if (u == "rem") out = v * c.root_font_size;
    else if (u == "ch") {
        if (c.ch <= 0 && c.measure_ch && c.ch_style) c.ch = (*c.measure_ch)(*c.ch_style);
        out = v * (c.ch > 0 ? c.ch : c.font_size * 0.5f);
        if (c.ch_asked) *c.ch_asked = true;
    }
    else if (u == "ex") out = v * c.font_size * 0.5f;
    // (Of the root's font, by its size alone; a capital's height, as most fonts have it; and the
    // width of a full-width character.)
    else if (u == "rex" || u == "rch") out = v * c.root_font_size * 0.5f;
    else if (u == "cap" || u == "rcap") out = v * (u == "cap" ? c.font_size : c.root_font_size) * 0.7f;
    else if (u == "ic" || u == "ric") out = v * (u == "ic" ? c.font_size : c.root_font_size);
    else if (u == "lh") out = v * (c.line_height > 0 ? c.line_height : c.font_size * 1.2f);
    else if (u == "rlh") out = v * (c.root_line_height > 0 ? c.root_line_height : c.root_font_size * 1.2f);
    else if (u == "pt") out = v * 96.0f / 72.0f;
    else if (u == "pc") out = v * 16.0f;
    else if (u == "in") out = v * 96.0f;
    else if (u == "cm") out = v * 96.0f / 2.54f;
    else if (u == "mm") out = v * 96.0f / 25.4f;
    else if (u == "q") out = v * 96.0f / 101.6f;
    // (The small, large and dynamic viewports are all the one viewport here: matrix.org's
    // "Try Matrix" button padded by clamp(1em, 3dvw, 2em) had none.)
    else if (u == "vw" || u == "dvw" || u == "svw" || u == "lvw" || u == "vi" || u == "dvi" || u == "svi" || u == "lvi")
        out = v * c.viewport_w / 100.0f;
    else if (u == "vh" || u == "dvh" || u == "svh" || u == "lvh" || u == "vb" || u == "dvb" || u == "svb" || u == "lvb")
        out = v * c.viewport_h / 100.0f;
    else if (u == "cqw" || u == "cqi") out = v * (c.cq_w >= 0 ? c.cq_w : c.viewport_w) / 100.0f;
    else if (u == "cqh" || u == "cqb") out = v * (c.cq_h >= 0 ? c.cq_h : c.viewport_h) / 100.0f;
    else if (u == "cqmin" || u == "cqmax") {
        const float w = c.cq_w >= 0 ? c.cq_w : c.viewport_w, h = c.cq_h >= 0 ? c.cq_h : c.viewport_h;
        out = v * (u == "cqmin" ? std::min(w, h) : std::max(w, h)) / 100.0f;
    }
    else if (u == "vmin" || u == "dvmin" || u == "svmin" || u == "lvmin") out = v * std::min(c.viewport_w, c.viewport_h) / 100.0f;
    else if (u == "vmax" || u == "dvmax" || u == "svmax" || u == "lvmax") out = v * std::max(c.viewport_w, c.viewport_h) / 100.0f;
    else return false;
    // (As far as Chrome's go: 3.40282e38px is a pill's radius in Tailwind's.)
    out = std::clamp(out, -33554432.0f, 33554432.0f);
    return true;
}

// The functions that work a number or a length out.
bool isMath(std::string_view fn) {
    static const std::unordered_set<std::string_view> kAll{"calc", "min", "max", "clamp", "round", "mod", "rem", "abs", "sign", "sin", "cos", "tan",
                                                           "asin", "acos", "atan", "atan2", "pow", "sqrt", "hypot", "log", "exp"};
    return kAll.contains(fn);
}

// calc(), min(), max(), clamp() and the rest: a small recursive descent over tokens.
class CalcParser {
public:
    CalcParser(const Tokens& v, size_t pos, const LengthContext& c) : v_(v), i_(pos), c_(c) {}

    // `unitless`: whether it came to a plain number (calc(3 - 1)), which a product may
    // multiply or divide by (velog's 32px * var(--spacer) / var(--card-count)).
    bool sum(Length& out, int depth, bool* unitless = nullptr) {
        if (depth > 32) return false;
        bool all_numbers = false;
        if (!product(out, depth, all_numbers)) return false;
        while (true) {
            skipWs();
            if (i_ < v_.size() && v_[i_].type == TokenType::Delim && (v_[i_].text == "+" || v_[i_].text == "-")) {
                const bool minus = v_[i_].text == "-";
                ++i_;
                Length rhs;
                bool rhs_number = false;
                if (!product(rhs, depth, rhs_number)) return false;
                all_numbers = all_numbers && rhs_number;
                // A min()/max()/clamp() over the base plus a length stays whole, the length
                // added to it; two of them, or one taken away: its preferred argument, as before.
                uint16_t expr = 0;
                Length signed_rhs;
                signed_rhs.px = minus ? -rhs.px : rhs.px;
                signed_rhs.percent = minus ? -rhs.percent : rhs.percent;
                if (out.expr && !rhs.expr) expr = lengthExprPlus(out.expr, signed_rhs);
                else if (rhs.expr && !out.expr && !minus) expr = lengthExprPlus(rhs.expr, out);
                out.px += signed_rhs.px;
                out.percent += signed_rhs.percent;
                out.expr = expr;
                continue;
            }
            if (unitless) *unitless = all_numbers;
            return true;
        }
    }

    [[nodiscard]] size_t pos() const { return i_; }

    bool closeParen() {
        skipWs();
        if (i_ >= v_.size() || v_[i_].type != TokenType::RightParen) return false;
        ++i_;
        return true;
    }

private:
    void skipWs() {
        while (i_ < v_.size() && v_[i_].type == TokenType::Whitespace) ++i_;
    }

    bool product(Length& out, int depth, bool& unitless) {
        bool is_number = false;
        double number = 0;
        if (!value(out, is_number, number, depth)) return false;
        while (true) {
            skipWs();
            if (i_ < v_.size() && v_[i_].type == TokenType::Delim && (v_[i_].text == "*" || v_[i_].text == "/")) {
                const bool divide = v_[i_].text == "/";
                ++i_;
                out.expr = 0;
                Length rhs;
                bool rhs_number = false;
                double rn = 0;
                if (!value(rhs, rhs_number, rn, depth)) return false;
                if (divide) {
                    if (!rhs_number || rn == 0) return false;
                    if (is_number) number /= rn;
                    else { out.px /= static_cast<float>(rn); out.percent /= static_cast<float>(rn); }
                } else if (rhs_number) {
                    if (is_number) number *= rn;
                    else { out.px *= static_cast<float>(rn); out.percent *= static_cast<float>(rn); }
                } else if (is_number) {
                    out.px = rhs.px * static_cast<float>(number);
                    out.percent = rhs.percent * static_cast<float>(number);
                    is_number = false;
                } else {
                    return false;
                }
                continue;
            }
            break;
        }
        if (is_number) out.px = static_cast<float>(number);
        unitless = is_number;
        return true;
    }

    bool value(Length& out, bool& is_number, double& number, int depth) {
        skipWs();
        if (i_ >= v_.size()) return false;
        const Token& t = v_[i_];
        if (t.type == TokenType::Number) {
            is_number = true;
            number = t.number;
            ++i_;
            return true;
        }
        if (t.type == TokenType::Percentage) {
            out.percent = static_cast<float>(t.number);
            ++i_;
            return true;
        }
        if (t.type == TokenType::Dimension) {
            if (angles_ > 0) {   // (in sin() and the like: as radians)
                const std::string u = lower(t.text);
                const double turn = 2 * std::numbers::pi, one = u == "deg" ? turn / 360 : u == "rad" ? 1 : u == "grad" ? turn / 400 : u == "turn" ? turn : 0;
                if (one != 0) {
                    is_number = true;
                    number = t.number * one;
                    ++i_;
                    return true;
                }
            }
            if (!dimensionPx(t, c_, out.px)) return false;
            ++i_;
            return true;
        }
        if (t.type == TokenType::Ident) {
            // (As far as lengths go: rounded-full is calc(infinity * 1px).)
            const std::string n = lower(t.text);
            if (n == "infinity") number = 33554432;
            else if (n == "-infinity") number = -33554432;
            else if (n == "pi") number = 3.14159265358979f;
            else if (n == "e") number = 2.71828182845905f;
            else return false;
            is_number = true;
            ++i_;
            return true;
        }
        if (t.type == TokenType::LeftParen || (t.type == TokenType::Function && t.text == "calc")) {
            ++i_;
            bool unitless = false;
            if (!sum(out, depth + 1, &unitless) || !closeParen()) return false;
            if (unitless) {
                is_number = true;
                number = out.px;
                out = Length{};
            }
            return true;
        }
        if (t.type == TokenType::Function && (t.text == "min" || t.text == "max" || t.text == "clamp")) {
            const std::string fn = t.text;
            ++i_;
            std::vector<Length> args;
            bool numbers = true;   // (max(1, 2) is a number, which may multiply a length)
            while (true) {
                Length a;
                bool plain = false;
                if (!sum(a, depth + 1, &plain)) return false;
                numbers = numbers && plain;
                args.push_back(a);
                skipWs();
                if (i_ < v_.size() && v_[i_].type == TokenType::Comma) {
                    ++i_;
                    continue;
                }
                break;
            }
            if (!closeParen() || args.empty()) return false;
            // With percentages in play the base isn't known here; the first argument
            // is the usual "preferred" one, so take it.
            const bool any_percent = std::any_of(args.begin(), args.end(), [](const Length& l) { return l.hasPercent(); });
            if (any_percent) {
                // Whole, to be worked out against the base (cnn.com's sidebar is
                // max(340px, calc(33.33% - 24px))); nested ones or longer lists: the preferred.
                out = fn == "clamp" && args.size() == 3 ? args[1] : args[0];
                const bool flat = std::none_of(args.begin(), args.end(), [](const Length& l) { return l.expr != 0 || l.is_auto; });
                const LengthOp op = fn == "min" ? LengthOp::Min : fn == "max" ? LengthOp::Max : LengthOp::Clamp;
                if (flat && args.size() == (op == LengthOp::Clamp ? 3u : 2u)) out.expr = lengthExpr(op, args.data(), args.size());
                return true;
            }
            float r = args[0].px;
            if (fn == "min") for (const auto& a : args) r = std::min(r, a.px);
            else if (fn == "max") for (const auto& a : args) r = std::max(r, a.px);
            else if (args.size() == 3) r = std::max(args[0].px, std::min(args[1].px, args[2].px));
            if (numbers) is_number = true, number = r;
            else out.px = r;
            return true;
        }
        if (t.type == TokenType::Function && isMath(t.text)) return worked(out, is_number, number, depth);
        return false;
    }

    // round(), mod(), sin() and the rest. (Not of percentages: what they're of isn't known here.)
    bool worked(Length& out, bool& is_number, double& number, int depth) {
        const std::string fn = v_[i_++].text;
        std::string way = "nearest";
        if (fn == "round") {
            skipWs();
            if (i_ < v_.size() && v_[i_].type == TokenType::Ident) {
                const std::string k = lower(v_[i_].text);
                if (k == "nearest" || k == "up" || k == "down" || k == "to-zero") {
                    way = k;
                    ++i_;
                    skipWs();
                    if (i_ >= v_.size() || v_[i_].type != TokenType::Comma) return false;
                    ++i_;
                }
            }
        }
        const bool of_angle = fn == "sin" || fn == "cos" || fn == "tan";
        std::vector<double> a;
        size_t plain = 0;
        angles_ += of_angle;
        bool good = true;
        while (good) {
            Length l;
            bool unitless = false;
            good = sum(l, depth + 1, &unitless) && !l.hasPercent() && l.expr == 0;
            if (!good) break;
            a.push_back(l.px);
            plain += unitless;
            skipWs();
            if (i_ >= v_.size() || v_[i_].type != TokenType::Comma) break;
            ++i_;
        }
        angles_ -= of_angle;
        if (!good || !closeParen()) return false;
        const bool numbers = plain == a.size();
        if (!numbers && plain != 0) return false;   // (a length and a number together)
        const auto give = [&](double r, bool as_number) {
            if (!std::isfinite(r)) r = std::isnan(r) ? 0 : r > 0 ? 33554432 : -33554432;
            if (as_number) is_number = true, number = r;
            else out.px = static_cast<float>(std::clamp(r, -33554432.0, 33554432.0));
            return true;
        };
        const size_t n = a.size();
        if (fn == "abs" && n == 1) return give(std::abs(a[0]), numbers);
        if (fn == "sign" && n == 1) return give(a[0] > 0 ? 1 : a[0] < 0 ? -1 : 0, true);
        if (fn == "hypot") {
            double all = 0;
            for (const double x : a) all = std::hypot(all, x);
            return give(all, numbers);
        }
        if ((fn == "mod" || fn == "rem") && n == 2) {
            if (a[1] == 0) return give(0, numbers);
            const double left = std::fmod(a[0], a[1]);
            return give(fn == "mod" && left != 0 && (left < 0) != (a[1] < 0) ? left + a[1] : left, numbers);
        }
        if (fn == "round" && (n == 2 || (n == 1 && numbers))) {
            const double step = n == 2 ? std::abs(a[1]) : 1;
            if (step == 0) return give(0, numbers);
            const double times = a[0] / step;
            return give(step * (way == "up" ? std::ceil(times) : way == "down" ? std::floor(times) : way == "to-zero" ? std::trunc(times) : std::floor(times + 0.5)), numbers);
        }
        if (!numbers) return false;
        if (fn == "sin" && n == 1) return give(std::sin(a[0]), true);
        if (fn == "cos" && n == 1) return give(std::cos(a[0]), true);
        if (fn == "tan" && n == 1) return give(std::tan(a[0]), true);
        if (fn == "pow" && n == 2) return give(std::pow(a[0], a[1]), true);
        if (fn == "sqrt" && n == 1) return give(std::sqrt(a[0]), true);
        if (fn == "exp" && n == 1) return give(std::exp(a[0]), true);
        if (fn == "log" && (n == 1 || n == 2)) return give(n == 2 ? std::log(a[0]) / std::log(a[1]) : std::log(a[0]), true);
        return false;   // (asin() and the others come to angles, which nothing here takes)
    }

    const Tokens& v_;
    size_t i_;
    const LengthContext& c_;
    int angles_ = 0;   // how many sin()s and the like it's in
};

// One length at v[i], which moves past it.
bool lengthAt(const Tokens& v, size_t& i, const LengthContext& c, Length& out, bool allow_auto) {
    if (i >= v.size()) return false;
    const Token& t = v[i];
    if (t.type == TokenType::Ident && allow_auto && lower(t.text) == "auto") {
        out = Length::autoLength();
        ++i;
        return true;
    }
    if (t.type == TokenType::Number && t.number == 0) {
        out = Length::pixels(0);
        ++i;
        return true;
    }
    if (t.type == TokenType::Percentage) {
        out = Length{};
        out.percent = static_cast<float>(t.number);
        ++i;
        return true;
    }
    if (t.type == TokenType::Dimension) {
        out = Length{};
        if (!dimensionPx(t, c, out.px)) return false;
        ++i;
        return true;
    }
    if (t.type == TokenType::Function && isMath(t.text)) {
        CalcParser calc(v, i, c);
        Length l;
        if (!calc.sum(l, 0)) return false;
        out = l;
        i = calc.pos();
        return true;
    }
    return false;
}

void skipWs(const Tokens& v, size_t& i) {
    while (i < v.size() && v[i].type == TokenType::Whitespace) ++i;
}

// A position's x or y keyword as a percentage, or a length: one part of a basic shape's
// `at` (left, center, right; top, bottom).
bool positionPartAt(const Tokens& v, size_t& i, const LengthContext& c, Length& out, bool& vertical_kw) {
    vertical_kw = false;
    if (i < v.size() && v[i].type == TokenType::Ident) {
        const std::string k = lower(v[i].text);
        if (k == "left" || k == "top") out = Length::percentage(0);
        else if (k == "center") out = Length::percentage(50);
        else if (k == "right" || k == "bottom") out = Length::percentage(100);
        else return false;
        vertical_kw = k == "top" || k == "bottom";
        ++i;
        return true;
    }
    return lengthAt(v, i, c, out, false);
}

// polygon(), circle() or ellipse() at v[i] (a function token), or nothing.
std::optional<ClipShape> clipShapeAt(const Tokens& v, size_t i, const LengthContext& c) {
    const std::string name = lower(v[i].text);
    ClipShape out;
    size_t j = i + 1;
    const auto ws = [&] { skipWs(v, j); };
    const auto end = [&] { ws(); return j >= v.size() || v[j].type == TokenType::RightParen; };
    const auto comma = [&] {
        ws();
        if (j < v.size() && v[j].type == TokenType::Comma) { ++j; return true; }
        return false;
    };
    if (name == "polygon") {
        ws();
        if (j < v.size() && v[j].type == TokenType::Ident) {
            const std::string rule = lower(v[j].text);
            if (rule != "nonzero" && rule != "evenodd") return std::nullopt;
            out.even_odd = rule == "evenodd";
            ++j;
            if (!comma()) return std::nullopt;
        }
        while (!end() && out.points.size() < 10000) {
            Length x, y;
            if (!lengthAt(v, j, c, x, false)) return std::nullopt;
            ws();
            if (!lengthAt(v, j, c, y, false)) return std::nullopt;
            out.points.emplace_back(x, y);
            if (!comma()) break;
        }
        if (!end() || out.points.size() < 3) return std::nullopt;
        return out;
    }
    if (name != "circle" && name != "ellipse") return std::nullopt;
    out.kind = name == "circle" ? ClipShape::Kind::Circle : ClipShape::Kind::Ellipse;
    const auto radius = [&](Length& r) {
        ws();
        if (j < v.size() && v[j].type == TokenType::Ident) {
            const std::string k = lower(v[j].text);
            if (k == "closest-side" || k == "farthest-side") {
                r = Length::autoLength();
                r.px = k == "closest-side" ? -1 : -2;
                ++j;
                return true;
            }
            return false;
        }
        return lengthAt(v, j, c, r, false);
    };
    out.rx = Length::autoLength();
    out.rx.px = -1;
    out.ry = out.rx;
    if (radius(out.rx) && out.kind == ClipShape::Kind::Ellipse && !radius(out.ry)) return std::nullopt;
    ws();
    if (j < v.size() && v[j].type == TokenType::Ident && lower(v[j].text) == "at") {
        ++j;
        ws();
        Length a, b = Length::percentage(50);
        bool a_vertical = false, b_vertical = false;
        if (!positionPartAt(v, j, c, a, a_vertical)) return std::nullopt;
        ws();
        (void)positionPartAt(v, j, c, b, b_vertical);
        if (a_vertical) std::swap(a, b);   // "top", "top left": the y first
        out.cx = a;
        out.cy = b;
    }
    if (!end()) return std::nullopt;
    return out;
}

// Whether the value has the keyword (outside any function) anywhere in it.
static bool anyIdent(const Tokens& v, std::string_view word) {
    int nesting = 0;
    for (const Token& t : v) {
        if (t.type == TokenType::Function || t.type == TokenType::LeftParen) ++nesting;
        else if (t.type == TokenType::RightParen) nesting = std::max(0, nesting - 1);
        else if (nesting == 0 && t.type == TokenType::Ident && lower(t.text) == word) return true;
    }
    return false;
}

// A calc() (or min/max/clamp) that comes to a percentage alone: that percentage.
std::optional<double> calcPercentage(const Tokens& one) {
    const LengthContext numbers;   // (kept: the parser holds on to it)
    CalcParser calc(one, 0, numbers);
    Length l;
    bool unitless = false;
    if (!calc.sum(l, 0, &unitless) || unitless || l.px != 0 || l.expr || !std::isfinite(l.percent)) return std::nullopt;
    return l.percent;
}

bool colorArgsWorkedOut(const Tokens& v, size_t from, size_t& close, Tokens& out) {
    size_t k = from;
    while (k < v.size() && v[k].type != TokenType::RightParen) {
        const Token& t = v[k];
        if (t.type == TokenType::Function) {
            const std::string fn = lower(t.text);
            if (!isMath(fn)) return false;   // (a relative colour, ...)
            // The function alone: a channel's calc() before the alpha's "/" was otherwise
            // taken on as dividing by it.
            size_t end = k + 1;
            for (int nesting = 1; end < v.size(); ++end) {
                if (v[end].type == TokenType::Function || v[end].type == TokenType::LeftParen) ++nesting;
                else if (v[end].type == TokenType::RightParen && --nesting == 0) break;
            }
            if (end >= v.size()) return false;
            const Tokens one(v.begin() + static_cast<ptrdiff_t>(k), v.begin() + static_cast<ptrdiff_t>(end) + 1);
            const LengthContext numbers;   // (kept: the parser holds on to it)
            CalcParser calc(one, 0, numbers);
            Length l;
            bool unitless = false;
            if (!calc.sum(l, 0, &unitless)) return false;
            Token n;
            if (l.percent != 0 && l.px == 0) {
                n.type = TokenType::Percentage;
                n.number = l.percent;
            } else {
                n.type = TokenType::Number;
                n.number = l.px;
            }
            out.push_back(n);
            k = end + 1;
            continue;
        }
        if (t.type == TokenType::LeftParen) return false;
        out.push_back(t);
        ++k;
    }
    close = k;
    return true;
}

// A transform's translations, summed: translate(), translateX/Y/3d() and an identity-scaled
// matrix(); anything else in the list is left undrawn. False if the value isn't a list of functions.
// An angle in degrees: deg, rad, grad, turn, or a bare 0.
bool angleDegrees(const Token& t, float& out) {
    if (t.type == TokenType::Number && t.number == 0) { out = 0; return true; }
    if (t.type != TokenType::Dimension) return false;
    const std::string u = lower(t.text);
    const double n = t.number;
    if (u == "deg") out = static_cast<float>(n);
    else if (u == "rad") out = static_cast<float>(n * 180.0 / M_PI);
    else if (u == "grad") out = static_cast<float>(n * 0.9);
    else if (u == "turn") out = static_cast<float>(n * 360.0);
    else return false;
    return std::isfinite(out);
}

static bool stopsAtFull(Filter::Kind k) {
    return k == Filter::Kind::Grayscale || k == Filter::Kind::Invert || k == Filter::Kind::Opacity || k == Filter::Kind::Sepia;
}

// filter: none, or functions in order. False if any isn't understood (the declaration is
// then dropped, as a browser does with what it can't parse; drop-shadow() we skip instead).
bool filterFrom(const Tokens& v, size_t i, const LengthContext& c, std::vector<Filter>& out, Color current) {
    skipWs(v, i);
    if (i < v.size() && v[i].type == TokenType::Ident && lower(v[i].text) == "none") return true;
    while (i < v.size()) {
        if (v[i].type == TokenType::Whitespace) { ++i; continue; }
        if (v[i].type != TokenType::Function) return false;
        const std::string name = lower(v[i].text);
        const size_t open = ++i;
        int depth = 1;
        while (i < v.size() && depth > 0) {
            if (v[i].type == TokenType::Function || v[i].type == TokenType::LeftParen) ++depth;
            else if (v[i].type == TokenType::RightParen) --depth;
            ++i;
        }
        if (depth != 0) return false;
        const size_t close = i - 1;
        // The one argument, if there is one.
        size_t a = open;
        while (a < close && v[a].type == TokenType::Whitespace) ++a;
        const bool none = a >= close;
        using K = Filter::Kind;
        Filter f{K::Blur, 0};
        if (name == "url") continue;   // not drawn
        if (name == "drop-shadow") {
            // A colour and two or three lengths, either way round (crystal-lang.org's
            // buttons, outlined by a faint white one on its dark page).
            f.kind = K::DropShadow;
            f.color = current;
            bool coloured = false;
            float lengths[3] = {0, 0, 0};
            int count = 0;
            size_t k = a;
            while (true) {
                while (k < close && v[k].type == TokenType::Whitespace) ++k;
                if (k >= close) break;
                Length l;
                size_t at = k;
                if (count < 3 && lengthAt(v, at, c, l, false)) {
                    lengths[count++] = l.px;
                    k = at;
                    continue;
                }
                at = k;
                if (!coloured && colorFromTokens(v, at, current, f.color) && at <= close) {
                    coloured = true;
                    k = at;
                    continue;
                }
                return false;
            }
            if (count < 2) return false;
            f.dx = lengths[0];
            f.dy = lengths[1];
            f.amount = std::max(0.0f, lengths[2]);
            if (out.size() < 32) out.push_back(f);
            continue;
        }
        if (name == "blur") {
            f.kind = K::Blur;
            if (!none) {
                Length l;
                size_t k = a;
                if (!lengthAt(v, k, c, l, false)) return false;
                f.amount = std::max(0.0f, l.px);
            }
        } else if (name == "hue-rotate") {
            f.kind = K::HueRotate;
            if (!none) {
                float deg = 0;
                if (angleDegrees(v[a], deg)) f.amount = deg;
                else if (v[a].type == TokenType::Number && v[a].number == 0) f.amount = 0;
                else return false;
            }
        } else {
            static const std::pair<const char*, K> kinds[] = {{"brightness", K::Brightness}, {"contrast", K::Contrast}, {"grayscale", K::Grayscale},
                                                             {"invert", K::Invert}, {"opacity", K::Opacity}, {"saturate", K::Saturate},
                                                             {"sepia", K::Sepia}};
            bool known = false;
            for (const auto& [n, k] : kinds)
                if (name == n) { f.kind = k; known = true; }
            if (!known) return false;
            f.amount = 1;
            if (!none) {
                if (v[a].type == TokenType::Number) f.amount = static_cast<float>(v[a].number);
                else if (v[a].type == TokenType::Percentage) f.amount = static_cast<float>(v[a].number) / 100.0f;
                else return false;
                if (f.amount < 0) return false;
                // These stop at 100%.
                if (stopsAtFull(f.kind)) f.amount = std::min(f.amount, 1.0f);
            }
        }
        if (out.size() < 32) out.push_back(f);
    }
    return true;
}

bool transformShift(const Tokens& v, size_t i, const LengthContext& c, std::vector<TransformFn>& list) {
    bool any = false;
    skipWs(v, i);
    if (i < v.size() && v[i].type == TokenType::Ident && lower(v[i].text) == "none") {
        return true;
    }
    while (i < v.size()) {
        if (v[i].type == TokenType::Whitespace) { ++i; continue; }
        if (v[i].type != TokenType::Function) return false;
        const std::string name = lower(v[i].text);
        ++i;
        std::vector<Length> args;
        std::vector<double> numbers;
        std::vector<float> angles;
        while (i < v.size() && v[i].type != TokenType::RightParen) {
            if (v[i].type == TokenType::Whitespace || v[i].type == TokenType::Comma) { ++i; continue; }
            if (v[i].type == TokenType::Number) numbers.push_back(v[i].number);
            if (v[i].type == TokenType::Percentage) numbers.push_back(v[i].number / 100);   // scale(150%)
            if (float deg = 0; angleDegrees(v[i], deg)) angles.push_back(deg);
            Length l;
            const size_t before = i;
            if (lengthAt(v, i, c, l, false)) { args.push_back(l); continue; }
            i = before;
            // Skip whatever this is (angles, nested functions).
            int depth = 0;
            do {
                if (v[i].type == TokenType::Function || v[i].type == TokenType::LeftParen) ++depth;
                else if (v[i].type == TokenType::RightParen) --depth;
                ++i;
            } while (i < v.size() && depth > 0);
        }
        if (i >= v.size()) return false;
        ++i;   // the )
        any = true;
        using K = TransformFn::Kind;
        TransformFn f;
        const auto num = [&](size_t k, double fallback) { return static_cast<float>(k < numbers.size() ? numbers[k] : fallback); };
        if (name == "translate" || name == "translate3d" || name == "translatex" || name == "translatey") {
            if (name == "translatey") {
                if (!args.empty()) f.y = args[0];
            } else {
                if (!args.empty()) f.x = args[0];
                if (name != "translatex" && args.size() > 1) f.y = args[1];
            }
        } else if ((name == "rotate" || name == "rotatez") && !angles.empty()) {
            f.kind = K::Rotate;
            f.v[0] = angles[0];
        } else if (name == "scale" || name == "scale3d" || name == "scalex" || name == "scaley") {
            f.kind = K::Scale;
            f.v[0] = name == "scaley" ? 1 : num(0, 1);
            f.v[1] = name == "scaley" ? num(0, 1) : name == "scalex" ? 1 : num(1, f.v[0]);
        } else if ((name == "skew" || name == "skewx" || name == "skewy") && !angles.empty()) {
            f.kind = K::Skew;
            f.v[name == "skewy" ? 1 : 0] = angles[0];
            if (name == "skew" && angles.size() > 1) f.v[1] = angles[1];
        } else if (name == "matrix" && numbers.size() == 6) {
            f.kind = K::Matrix;
            for (int k = 0; k < 4; ++k) f.v[k] = static_cast<float>(numbers[static_cast<size_t>(k)]);
            f.x.px = static_cast<float>(numbers[4]);
            f.y.px = static_cast<float>(numbers[5]);
        } else {
            continue;   // out of the plane: not drawn
        }
        if (!std::all_of(std::begin(f.v), std::end(f.v), [](float k) { return std::isfinite(k); })) return false;
        if (list.size() < 100) list.push_back(f);
    }
    return any;
}

// ── Grid values ───────────────────────────────────────────────────────────────

constexpr size_t kMaxGridListTracks = 1000;   // what one template may spell out

bool gridSizeAt(const Tokens& v, size_t& i, const LengthContext& c, GridSize& out) {
    skipWs(v, i);
    if (i >= v.size()) return false;
    const Token& t = v[i];
    if (t.type == TokenType::Ident) {
        const std::string k = lower(t.text);
        if (k == "auto") out.kind = GridSize::Auto;
        else if (k == "min-content") out.kind = GridSize::MinContent;
        else if (k == "max-content") out.kind = GridSize::MaxContent;
        else return false;
        ++i;
        return true;
    }
    if (t.type == TokenType::Dimension && lower(t.text) == "fr") {
        if (t.number < 0) return false;
        out.kind = GridSize::Fr;
        out.fr = static_cast<float>(std::min(t.number, 1e6));
        ++i;
        return true;
    }
    Length l;
    // (A calc()'s parts may be negative, calc(33.33% - 21px), as velog's columns are; a
    // plain negative length is no size.)
    const bool computed = t.type == TokenType::Function;
    if (!lengthAt(v, i, c, l, false) || (!computed && (l.px < 0 || l.percent < 0))) return false;
    out.kind = GridSize::Fixed;
    out.length = l;
    return true;
}

bool closesFunction(const Tokens& v, size_t& i) {
    skipWs(v, i);
    if (i >= v.size() || v[i].type != TokenType::RightParen) return false;
    ++i;
    return true;
}

bool gridTrackAt(const Tokens& v, size_t& i, const LengthContext& c, GridTrack& out) {
    skipWs(v, i);
    if (i >= v.size()) return false;
    if (v[i].type == TokenType::Function && lower(v[i].text) == "minmax") {
        ++i;
        if (!gridSizeAt(v, i, c, out.min) || out.min.kind == GridSize::Fr) return false;
        skipWs(v, i);
        if (i >= v.size() || v[i].type != TokenType::Comma) return false;
        ++i;
        if (!gridSizeAt(v, i, c, out.max)) return false;
        return closesFunction(v, i);
    }
    if (v[i].type == TokenType::Function && lower(v[i].text) == "fit-content") {
        ++i;
        skipWs(v, i);
        out.min.kind = GridSize::Auto;
        out.max.kind = GridSize::MaxContent;
        out.fit_content = true;
        if (!lengthAt(v, i, c, out.fit_limit, false)) return false;
        return closesFunction(v, i);
    }
    GridSize size;
    if (!gridSizeAt(v, i, c, size)) return false;
    out.max = size;
    out.min = size;
    if (size.kind == GridSize::Fr) out.min = GridSize{};
    return true;
}

// [ name name ], adding to what a line is already called.
bool lineNamesAt(const Tokens& v, size_t& i, std::vector<std::string>& into) {
    skipWs(v, i);
    if (i >= v.size() || v[i].type != TokenType::LeftBracket) return false;
    ++i;
    while (i < v.size() && v[i].type != TokenType::RightBracket) {
        if (v[i].type == TokenType::Ident) into.push_back(v[i].text);
        ++i;
    }
    if (i < v.size()) ++i;
    return true;
}

bool isSlash(const Token& t) { return t.type == TokenType::Delim && t.text == "/"; }

// A track list up to `end` or a slash.
bool trackListAt(const Tokens& v, size_t& i, const LengthContext& c, GridTrackList& out) {
    out.names.assign(1, {});
    bool any = false, have_repeat = false;
    while (true) {
        skipWs(v, i);
        if (i >= v.size() || isSlash(v[i])) break;
        std::vector<std::string>& line = have_repeat && out.repeat_at == out.tracks.size() ? out.names_after_repeat : out.names.back();
        if (lineNamesAt(v, i, line)) continue;
        if (v[i].type == TokenType::Function && lower(v[i].text) == "repeat") {
            ++i;
            skipWs(v, i);
            if (i >= v.size()) return false;
            int count = 0;
            bool automatic = false;
            if (v[i].type == TokenType::Ident && (lower(v[i].text) == "auto-fill" || lower(v[i].text) == "auto-fit")) {
                automatic = true;
                out.auto_fit = lower(v[i].text) == "auto-fit";
            } else if (v[i].type == TokenType::Number && v[i].is_integer && v[i].number >= 1) {
                count = static_cast<int>(std::min(v[i].number, 1e6));
            } else {
                return false;
            }
            ++i;
            skipWs(v, i);
            if (i >= v.size() || v[i].type != TokenType::Comma) return false;
            ++i;
            std::vector<GridTrack> tracks;
            std::vector<std::vector<std::string>> names(1);
            while (true) {
                skipWs(v, i);
                if (i >= v.size()) return false;
                if (v[i].type == TokenType::RightParen) { ++i; break; }
                if (lineNamesAt(v, i, names.back())) continue;
                GridTrack t;
                if (!gridTrackAt(v, i, c, t)) return false;
                tracks.push_back(std::move(t));
                names.emplace_back();
                if (tracks.size() > kMaxGridListTracks) return false;
            }
            if (tracks.empty()) return false;
            if (automatic) {
                if (have_repeat) return false;   // only one may be automatic
                have_repeat = true;
                out.repeat = std::move(tracks);
                out.repeat_names = std::move(names);
                out.repeat_at = out.tracks.size();
            } else {
                for (int n = 0; n < count && out.tracks.size() < kMaxGridListTracks; ++n) {
                    for (size_t t = 0; t < tracks.size() && out.tracks.size() < kMaxGridListTracks; ++t) {
                        auto& before = out.names.back();
                        before.insert(before.end(), names[t].begin(), names[t].end());
                        out.tracks.push_back(tracks[t]);
                        out.names.emplace_back();
                    }
                    auto& after = out.names.back();
                    after.insert(after.end(), names.back().begin(), names.back().end());
                }
            }
            any = true;
            continue;
        }
        GridTrack t;
        if (!gridTrackAt(v, i, c, t)) return false;
        out.tracks.push_back(std::move(t));
        out.names.emplace_back();
        any = true;
        if (out.tracks.size() > kMaxGridListTracks) return false;
    }
    return any;
}

// The rows of grid-template-areas. A name has to make a rectangle.
bool addAreaRow(const std::string& row, GridAreas& out, std::map<std::string, int>& cells) {
    int column = 0;
    size_t pos = 0;
    while (pos < row.size()) {
        const unsigned char ch = static_cast<unsigned char>(row[pos]);
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\f' || ch == '\r') { ++pos; continue; }
        if (ch == '.') {
            while (pos < row.size() && row[pos] == '.') ++pos;
            ++column;
            continue;
        }
        const size_t from = pos;
        while (pos < row.size() && row[pos] != ' ' && row[pos] != '\t' && row[pos] != '\n' && row[pos] != '\f' && row[pos] != '\r' && row[pos] != '.') ++pos;
        const std::string name = row.substr(from, pos - from);
        auto [it, fresh] = out.areas.try_emplace(name, GridAreaRect{out.rows, out.rows + 1, column, column + 1});
        if (!fresh) {
            it->second.row_end = out.rows + 1;
            it->second.column_start = std::min(it->second.column_start, column);
            it->second.column_end = std::max(it->second.column_end, column + 1);
        }
        ++cells[name];
        ++column;
    }
    if (column == 0) return false;
    if (out.rows > 0 && column != out.columns) return false;
    out.columns = column;
    ++out.rows;
    return static_cast<size_t>(out.rows) * static_cast<size_t>(out.columns) <= kMaxGridListTracks * 10;
}

bool areasAreRectangles(const GridAreas& a, const std::map<std::string, int>& cells) {
    for (const auto& [name, r] : a.areas)
        if ((r.row_end - r.row_start) * (r.column_end - r.column_start) != cells.at(name)) return false;
    return true;
}

// One end of a placement, up to a slash.
bool gridLineAt(const Tokens& v, size_t& i, GridLine& out) {
    out = GridLine{};
    bool span = false, any = false;
    int number = 0;
    for (; i < v.size() && !isSlash(v[i]); ++i) {
        const Token& t = v[i];
        if (t.type == TokenType::Whitespace) continue;
        any = true;
        if (t.type == TokenType::Number && t.is_integer && t.number != 0) {
            number = static_cast<int>(std::clamp(t.number, -100000.0, 100000.0));
        } else if (t.type == TokenType::Ident) {
            const std::string k = lower(t.text);
            if (k == "span") span = true;
            else if (k != "auto") out.name = t.text;
        } else {
            return false;
        }
    }
    if (!any) return false;
    if (span) {
        out.span = number > 0 ? number : 1;
    } else {
        out.line = number;
    }
    return true;
}


// Top-level values of a declaration, without whitespace, functions kept whole by
// index (start of each value in `v`).
std::vector<size_t> valueStarts(const Tokens& v) {
    std::vector<size_t> starts;
    int depth = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        const TokenType ty = v[i].type;
        if (depth == 0 && ty != TokenType::Whitespace && ty != TokenType::RightParen) starts.push_back(i);
        if (ty == TokenType::Function || ty == TokenType::LeftParen) ++depth;
        else if (ty == TokenType::RightParen && depth > 0) --depth;
    }
    return starts;
}

std::string keyword(const Tokens& v) {
    size_t i = 0;
    skipWs(v, i);
    if (i >= v.size() || v[i].type != TokenType::Ident) return {};
    std::string w = lower(v[i].text);
    ++i;
    skipWs(v, i);
    return i == v.size() ? w : std::string{};
}

// ── Backgrounds, masks and gradients ──────────────────────────────────────────

constexpr size_t kMaxBackgroundLayers = 32;
constexpr size_t kMaxGradientStops = 256;

// A value's top-level comma-separated parts.
std::vector<Tokens> commaParts(const Tokens& v, size_t begin = 0, size_t end = SIZE_MAX) {
    std::vector<Tokens> parts(1);
    int depth = 0;
    end = std::min(end, v.size());
    for (size_t i = begin; i < end; ++i) {
        const TokenType ty = v[i].type;
        if (ty == TokenType::Function || ty == TokenType::LeftParen) ++depth;
        else if (ty == TokenType::RightParen && depth > 0) --depth;
        if (depth == 0 && ty == TokenType::Comma) {
            parts.emplace_back();
            continue;
        }
        parts.back().push_back(v[i]);
    }
    return parts;
}

// Where the function opened at v[i] closes.
size_t closingParen(const Tokens& v, size_t i) {
    int depth = 0;
    for (; i < v.size(); ++i) {
        if (v[i].type == TokenType::Function || v[i].type == TokenType::LeftParen) ++depth;
        else if (v[i].type == TokenType::RightParen && --depth == 0) return i;
    }
    return v.size();
}

bool angleOf(const Token& t, float& deg) {
    if (t.type == TokenType::Number && t.number == 0) {
        deg = 0;
        return true;
    }
    if (t.type != TokenType::Dimension) return false;
    const std::string u = lower(t.text);
    const auto n = static_cast<float>(t.number);
    if (u == "deg") deg = n;
    else if (u == "rad") deg = n * 180.0f / 3.14159265f;
    else if (u == "grad") deg = n * 0.9f;
    else if (u == "turn") deg = n * 360.0f;
    else return false;
    return std::isfinite(deg);
}

// A url() at v[i], which moves past it.
bool urlAt(const Tokens& v, size_t& i, std::string& out) {
    if (i >= v.size()) return false;
    if (v[i].type == TokenType::Url) {
        out = v[i].text;
        ++i;
        return true;
    }
    if (v[i].type == TokenType::Function && lower(v[i].text) == "url") {
        size_t k = i + 1;
        skipWs(v, k);
        if (k >= v.size() || v[k].type != TokenType::String) return false;
        out = v[k].text;
        i = closingParen(v, i) + 1;
        return true;
    }
    return false;
}

// left/center/right/top/bottom as a share along their axis; which axis, in `vertical`.
bool positionKeyword(const std::string& k, float& percent, int& axis) {
    if (k == "left") { percent = 0; axis = 0; }
    else if (k == "right") { percent = 100; axis = 0; }
    else if (k == "top") { percent = 0; axis = 1; }
    else if (k == "bottom") { percent = 100; axis = 1; }
    else if (k == "center") { percent = 50; axis = -1; }
    else return false;
    return true;
}

// A <position> (background-position, "at" in gradients) from the items in `v`, all of
// which it must use.
bool positionFrom(const Tokens& v, const LengthContext& c, Length& x, Length& y) {
    struct Item { bool is_kw; std::string kw; Length len; };
    std::vector<Item> items;
    for (size_t start : valueStarts(v)) {
        size_t k = start;
        if (v[k].type == TokenType::Ident) {
            items.push_back({true, lower(v[k].text), {}});
            continue;
        }
        Length l;
        if (!lengthAt(v, k, c, l, false)) return false;
        items.push_back({false, {}, l});
    }
    if (items.empty() || items.size() > 4) return false;
    const auto pct = [](float p) { Length l; l.percent = p; return l; };
    if (items.size() <= 2) {
        Length out[2] = {pct(50), pct(50)};
        int axes[2] = {-1, -1};
        for (size_t n = 0; n < items.size(); ++n) {
            if (items[n].is_kw) {
                float p = 0;
                if (!positionKeyword(items[n].kw, p, axes[n])) return false;
                out[n] = pct(p);
            } else {
                out[n] = items[n].len;
                axes[n] = -2;   // a length: its place says which axis
            }
        }
        if (items.size() == 1) {
            if (axes[0] == 1) { x = pct(50); y = out[0]; } else { x = out[0]; y = pct(50); }
            return true;
        }
        const bool swap = axes[0] == 1 || axes[1] == 0;
        if (swap && (axes[0] == -2 || axes[1] == -2)) return false;   // "top 10px" isn't two values
        if (axes[0] == axes[1] && axes[0] >= 0) return false;
        x = swap ? out[1] : out[0];
        y = swap ? out[0] : out[1];
        return true;
    }
    // Three or four: keywords, each maybe with an offset from that edge.
    bool have_x = false, have_y = false;
    int centers = 0;   // placed once the others have taken their axes ("center right 10px")
    Length rx = pct(50), ry = pct(50);
    for (size_t n = 0; n < items.size(); ++n) {
        if (!items[n].is_kw) return false;
        float p = 0;
        int axis = 0;
        if (!positionKeyword(items[n].kw, p, axis)) return false;
        Length l = pct(p);
        if (n + 1 < items.size() && !items[n + 1].is_kw) {
            if (axis == -1) return false;   // center takes no offset
            const Length off = items[++n].len;
            if (p == 100) { l.px -= off.px; l.percent -= off.percent; }
            else { l.px += off.px; l.percent += off.percent; }
        }
        if (axis == -1) {
            ++centers;
            continue;
        }
        if (axis == 0) { if (have_x) return false; have_x = true; rx = l; }
        else { if (have_y) return false; have_y = true; ry = l; }
    }
    if (centers > (have_x ? 0 : 1) + (have_y ? 0 : 1)) return false;
    x = rx;
    y = ry;
    return true;
}

// A gradient function at v[i] (its Function token); moves past it.
std::shared_ptr<const Gradient> gradientAt(const Tokens& v, size_t& i, const LengthContext& c, const Color& current) {
    std::string name = lower(v[i].text);
    const bool legacy = name.starts_with("-webkit-") || name.starts_with("-moz-") || name.starts_with("-o-");
    if (legacy) name = name.substr(name.find('-', 1) + 1);
    auto g = std::make_shared<Gradient>();
    if (name.starts_with("repeating-")) {
        g->repeating = true;
        name = name.substr(10);
    }
    if (name == "linear-gradient") g->kind = Gradient::Kind::Linear;
    else if (name == "radial-gradient") g->kind = Gradient::Kind::Radial;
    else if (name == "conic-gradient") g->kind = Gradient::Kind::Conic;
    else return nullptr;
    const size_t close = closingParen(v, i);
    std::vector<Tokens> parts = commaParts(v, i + 1, close);
    i = close + 1;
    if (parts.empty()) return nullptr;
    // The colour space it's mixed in ("to bottom in srgb", "in oklch longer hue"): taken,
    // and mixed as ever (nextjs.org's hero fade named one and wasn't drawn).
    {
        Tokens& head = parts[0];
        const std::vector<size_t> starts = valueStarts(head);
        for (size_t n = 0; n < starts.size(); ++n) {
            if (head[starts[n]].type != TokenType::Ident || lower(head[starts[n]].text) != "in") continue;
            if (n + 1 >= starts.size() || head[starts[n + 1]].type != TokenType::Ident) return nullptr;
            size_t last = n + 1;
            if (n + 3 < starts.size() && head[starts[n + 3]].type == TokenType::Ident && lower(head[starts[n + 3]].text) == "hue") last = n + 3;
            const size_t from = starts[n], to = last + 1 < starts.size() ? starts[last + 1] : head.size();
            head.erase(head.begin() + static_cast<std::ptrdiff_t>(from), head.begin() + static_cast<std::ptrdiff_t>(to));
            if (valueStarts(head).empty()) parts.erase(parts.begin());
            if (parts.empty()) return nullptr;
            break;
        }
    }

    // The first part says how, unless it's already a stop.
    size_t first_stop = 0;
    {
        const Tokens& head = parts[0];
        const std::vector<size_t> starts = valueStarts(head);
        size_t k0 = starts.empty() ? 0 : starts[0];
        Color probe;
        const bool is_stop = !starts.empty() && colorFromTokens(head, k0, current, probe);
        if (!is_stop && !starts.empty()) {
            first_stop = 1;
            if (g->kind == Gradient::Kind::Linear) {
                float deg = 0;
                if (starts.size() == 1 && angleOf(head[starts[0]], deg)) {
                    // The old prefixed syntax counted from "to right", anticlockwise.
                    g->angle = legacy ? 90 - deg : deg;
                } else {
                    size_t n = 0;
                    if (!legacy) {
                        if (head[starts[0]].type != TokenType::Ident || lower(head[starts[0]].text) != "to") return nullptr;
                        n = 1;
                    }
                    if (n >= starts.size()) return nullptr;
                    for (; n < starts.size(); ++n) {
                        if (head[starts[n]].type != TokenType::Ident) return nullptr;
                        const std::string k = lower(head[starts[n]].text);
                        // The prefixed form names where it starts, not where it goes.
                        const int sign = legacy ? -1 : 1;
                        if (k == "left") g->to_x = -sign;
                        else if (k == "right") g->to_x = sign;
                        else if (k == "top") g->to_y = -sign;
                        else if (k == "bottom") g->to_y = sign;
                        else if (!(legacy && k == "center")) return nullptr;
                    }
                    if (g->to_x == 0 && g->to_y == 0) g->to_y = 1;
                    if (g->to_x == 0) g->angle = g->to_y < 0 ? 0 : 180;
                    else if (g->to_y == 0) g->angle = g->to_x < 0 ? 270 : 90;
                }
            } else {
                // Before "at": shape, extent or size (radial), "from <angle>" (conic).
                size_t n = 0;
                std::vector<Length> sizes;
                for (; n < starts.size(); ++n) {
                    const Token& t = head[starts[n]];
                    if (t.type == TokenType::Ident) {
                        const std::string k = lower(t.text);
                        if (k == "at") break;
                        if (g->kind == Gradient::Kind::Conic) {
                            if (k != "from" || n + 1 >= starts.size()) return nullptr;
                            float deg = 0;
                            if (!angleOf(head[starts[++n]], deg)) return nullptr;
                            g->from = deg;
                            continue;
                        }
                        if (k == "circle") g->circle = true;
                        else if (k == "ellipse") g->circle = false;
                        else if (k == "closest-side" || k == "contain") g->extent = Gradient::Extent::ClosestSide;
                        else if (k == "closest-corner") g->extent = Gradient::Extent::ClosestCorner;
                        else if (k == "farthest-side") g->extent = Gradient::Extent::FarthestSide;
                        else if (k == "farthest-corner" || k == "cover") g->extent = Gradient::Extent::FarthestCorner;
                        else return nullptr;
                        continue;
                    }
                    if (g->kind == Gradient::Kind::Conic) return nullptr;
                    size_t k = starts[n];
                    Length l;
                    if (!lengthAt(head, k, c, l, false)) return nullptr;
                    sizes.push_back(l);
                }
                if (sizes.size() == 1) {
                    g->circle = true;
                    g->explicit_size = true;
                    g->radius_x = g->radius_y = sizes[0];
                } else if (sizes.size() == 2) {
                    g->explicit_size = true;
                    g->radius_x = sizes[0];
                    g->radius_y = sizes[1];
                } else if (sizes.size() > 2) {
                    return nullptr;
                }
                if (n < starts.size()) {
                    Tokens where(head.begin() + static_cast<std::ptrdiff_t>(starts[n] + 1), head.end());
                    if (!positionFrom(where, c, g->center_x, g->center_y)) return nullptr;
                }
            }
        }
    }
    for (size_t p = first_stop; p < parts.size() && g->stops.size() < kMaxGradientStops; ++p) {
        const Tokens& part = parts[p];
        const std::vector<size_t> starts = valueStarts(part);
        if (starts.empty()) return nullptr;
        size_t k = starts[0];
        GradientStop stop;
        if (!colorFromTokens(part, k, current, stop.color)) {
            // A lone position between two colours: where halfway from one to the other falls.
            Length l;
            float deg = 0;
            k = starts[0];
            if (starts.size() != 1 || g->stops.empty() || g->stops.back().hint || p + 1 == parts.size()) return nullptr;
            if (g->kind == Gradient::Kind::Conic && angleOf(part[starts[0]], deg)) l.percent = deg / 3.6f;
            else if (!lengthAt(part, k, c, l, false)) return nullptr;
            stop.color = g->stops.back().color;
            stop.has_position = stop.hint = true;
            stop.position = l;
            g->stops.push_back(stop);
            continue;
        }
        std::vector<Length> at;
        for (size_t n = 1; n < starts.size(); ++n) {
            size_t q = starts[n];
            Length l;
            float deg = 0;
            if (g->kind == Gradient::Kind::Conic && angleOf(part[q], deg)) l.percent = deg / 3.6f;
            else if (!lengthAt(part, q, c, l, false)) return nullptr;
            at.push_back(l);
        }
        if (at.size() > 2) return nullptr;
        if (at.empty()) {
            g->stops.push_back(stop);
        } else {
            for (const Length& l : at) {
                stop.has_position = true;
                stop.position = l;
                g->stops.push_back(stop);
            }
        }
    }
    if (g->stops.empty()) return nullptr;
    if (g->stops.size() == 1) g->stops.push_back(g->stops[0]);
    return g;
}

// One layer's image at v[i]; moves past it.
bool backgroundImageAt(const Tokens& v, size_t& i, const LengthContext& c, const Color& current, BackgroundImage& out) {
    if (i >= v.size()) return false;
    if (v[i].type == TokenType::Ident && lower(v[i].text) == "none") {
        out = {};
        ++i;
        return true;
    }
    std::string url;
    if (urlAt(v, i, url)) {
        out = {};
        out.url = url;
        return true;
    }
    if (v[i].type == TokenType::Function && lower(v[i].text).find("gradient") != std::string::npos) {
        size_t k = i;
        auto g = gradientAt(v, k, c, current);
        i = k;
        out = {};
        out.gradient = std::move(g);
        return true;   // one we can't read is none
    }
    return false;
}

bool repeatKeyword(const std::string& k, bool& x, bool& y, bool second, bool& two_value) {
    two_value = false;
    if (k == "repeat-x") { x = true; y = false; return true; }
    if (k == "repeat-y") { x = false; y = true; return true; }
    const bool repeat = k == "repeat" || k == "space" || k == "round";
    if (!repeat && k != "no-repeat") return false;
    if (second) y = repeat;
    else x = y = repeat;
    two_value = true;
    return true;
}

bool boxKeyword(const std::string& k, BackgroundBox& out) {
    if (k == "border-box" || k == "text") out = BackgroundBox::Border;
    else if (k == "padding-box") out = BackgroundBox::Padding;
    else if (k == "content-box") out = BackgroundBox::Content;
    else return false;
    return true;
}

bool sizeFrom(const Tokens& v, const LengthContext& c, BackgroundSize& out) {
    const std::vector<size_t> starts = valueStarts(v);
    if (starts.empty() || starts.size() > 2) return false;
    if (starts.size() == 1 && v[starts[0]].type == TokenType::Ident) {
        const std::string k = lower(v[starts[0]].text);
        if (k == "cover") { out = {BackgroundSize::Kind::Cover}; return true; }
        if (k == "contain") { out = {BackgroundSize::Kind::Contain}; return true; }
    }
    BackgroundSize s;
    Length got[2] = {Length::autoLength(), Length::autoLength()};
    for (size_t n = 0; n < starts.size(); ++n) {
        size_t k = starts[n];
        if (!lengthAt(v, k, c, got[n], true)) return false;
        // A negative size is wrong, but calc(100% - 1rem) (100% and -16px) isn't one: only
        // a plain length or percentage is refused for its sign (svelte.dev's logo was such a
        // size, in the shorthand, and wasn't drawn).
        const Length& l = got[n];
        if (!l.is_auto && !l.expr && l.px <= 0 && l.percent <= 0 && (l.px < 0 || l.percent < 0)) return false;
    }
    s.width = got[0];
    s.height = got[1];
    out = s;
    return true;
}

// The background (or mask) shorthand. Its colour, background's only, goes in `color`.
bool layersFromShorthand(const Tokens& v, const LengthContext& c, const Color& current, bool mask, BackgroundLayers& out, Color* color) {
    out = BackgroundLayers{};
    out.sizes.clear();
    out.positions.clear();
    out.repeats.clear();
    out.origins.clear();
    out.clips.clear();
    std::vector<Tokens> parts = commaParts(v);
    if (parts.size() > kMaxBackgroundLayers) parts.resize(kMaxBackgroundLayers);
    for (size_t p = 0; p < parts.size(); ++p) {
        const Tokens& part = parts[p];
        BackgroundImage image;
        BackgroundSize size;
        Length px, py;
        bool rx = true, ry = true;
        BackgroundBox origin = mask ? BackgroundBox::Border : BackgroundBox::Padding, clip = BackgroundBox::Border;
        int boxes = 0, repeats = 0;
        Tokens position, size_tokens;
        bool in_size = false;
        const std::vector<size_t> starts = valueStarts(part);
        for (size_t n = 0; n < starts.size(); ++n) {
            size_t k = starts[n];
            const Token& t = part[k];
            if (t.type == TokenType::Delim && t.text == "/") {
                in_size = true;
                continue;
            }
            if (backgroundImageAt(part, k, c, current, image)) continue;
            if (t.type == TokenType::Ident) {
                const std::string kw = lower(t.text);
                bool two = false;
                if (repeatKeyword(kw, rx, ry, repeats == 1, two)) { ++repeats; continue; }
                BackgroundBox b;
                if (boxKeyword(kw, b)) {
                    if (boxes++ == 0) origin = clip = b;
                    else clip = b;
                    continue;
                }
                if (kw == "scroll" || kw == "fixed" || kw == "local") continue;
                if (mask && (kw == "alpha" || kw == "luminance" || kw == "match-source" || kw == "add" || kw == "subtract" ||
                             kw == "intersect" || kw == "exclude" || kw == "no-clip")) continue;
            }
            const bool positional = t.type == TokenType::Dimension || t.type == TokenType::Percentage || t.type == TokenType::Number ||
                                    (t.type == TokenType::Function && isMath(t.text)) ||
                                    (t.type == TokenType::Ident && (lower(t.text) == "auto" || lower(t.text) == "cover" || lower(t.text) == "contain"));
            float probe_pct = 0;
            int probe_axis = 0;
            const bool position_kw = t.type == TokenType::Ident && positionKeyword(lower(t.text), probe_pct, probe_axis);
            if (positional || position_kw) {
                const size_t end = n + 1 < starts.size() ? starts[n + 1] : part.size();
                Tokens& into = in_size ? size_tokens : position;
                into.insert(into.end(), part.begin() + static_cast<std::ptrdiff_t>(k), part.begin() + static_cast<std::ptrdiff_t>(end));
                into.push_back(Token{TokenType::Whitespace});
                continue;
            }
            Color col;
            size_t q = k;
            if (color && p + 1 == parts.size() && colorFromTokens(part, q, current, col)) {
                *color = col;
                continue;
            }
            return false;
        }
        if (!position.empty() && !positionFrom(position, c, px, py)) return false;
        if (!size_tokens.empty() && !sizeFrom(size_tokens, c, size)) return false;
        out.images.push_back(image);
        out.sizes.push_back(size);
        out.positions.emplace_back(px, py);
        out.repeats.emplace_back(rx, ry);
        out.origins.push_back(origin);
        out.clips.push_back(clip);
    }
    return true;
}

// One background-* (or mask-*) longhand into `layers`.
bool setLayerLonghand(const std::string& prop, const Tokens& v, const LengthContext& c, const Color& current, BackgroundLayers& layers) {
    std::vector<Tokens> parts = commaParts(v);
    if (parts.size() > kMaxBackgroundLayers) parts.resize(kMaxBackgroundLayers);
    if (prop == "image") {
        std::vector<BackgroundImage> images;
        for (const Tokens& part : parts) {
            size_t k = 0;
            skipWs(part, k);
            BackgroundImage image;
            if (!backgroundImageAt(part, k, c, current, image)) return false;
            images.push_back(image);
        }
        layers.images = std::move(images);
        return true;
    }
    if (prop == "size") {
        std::vector<BackgroundSize> sizes;
        for (const Tokens& part : parts) {
            BackgroundSize s;
            if (!sizeFrom(part, c, s)) return false;
            sizes.push_back(s);
        }
        layers.sizes = std::move(sizes);
        return true;
    }
    if (prop == "position" || prop == "position-x" || prop == "position-y") {
        std::vector<std::pair<Length, Length>> positions;
        for (size_t n = 0; n < parts.size(); ++n) {
            Length x, y;
            if (prop == "position") {
                if (!positionFrom(parts[n], c, x, y)) return false;
            } else {
                Length a, b;
                if (!positionFrom(parts[n], c, a, b)) return false;
                const auto old = n < layers.positions.size() ? layers.positions[n] : layers.positions.empty() ? std::pair<Length, Length>{} : layers.positions[n % layers.positions.size()];
                // One value: positionFrom put a vertical keyword in b.
                const Length one = prop == "position-x" ? a : (b.percent == 50 && b.px == 0 && !(a.percent == 50 && a.px == 0) ? a : b);
                x = prop == "position-x" ? one : old.first;
                y = prop == "position-y" ? one : old.second;
            }
            positions.emplace_back(x, y);
        }
        layers.positions = std::move(positions);
        return true;
    }
    if (prop == "repeat") {
        std::vector<std::pair<bool, bool>> repeats;
        for (const Tokens& part : parts) {
            bool x = true, y = true;
            int n = 0;
            for (size_t start : valueStarts(part)) {
                bool two = false;
                if (part[start].type != TokenType::Ident || !repeatKeyword(lower(part[start].text), x, y, n == 1, two)) return false;
                ++n;
            }
            if (n == 0) return false;
            repeats.emplace_back(x, y);
        }
        layers.repeats = std::move(repeats);
        return true;
    }
    if (prop == "origin" || prop == "clip") {
        std::vector<BackgroundBox> boxes;
        for (const Tokens& part : parts) {
            const std::vector<size_t> starts = valueStarts(part);
            BackgroundBox b;
            if (starts.size() != 1 || part[starts[0]].type != TokenType::Ident) return false;
            const std::string k = lower(part[starts[0]].text);
            if (!boxKeyword(k, b)) {
                if (k == "no-clip") b = BackgroundBox::Border;
                else return false;
            }
            boxes.push_back(b);
        }
        (prop == "origin" ? layers.origins : layers.clips) = std::move(boxes);
        return true;
    }
    return prop == "attachment" || prop == "mode" || prop == "composite" || prop == "type" || prop == "blend-mode";
}

// ── SVG paint ─────────────────────────────────────────────────────────────────

bool svgPaintFrom(const Tokens& v, const Color& current, SvgPaint& out) {
    const std::vector<size_t> starts = valueStarts(v);
    if (starts.empty()) return false;
    size_t k = starts[0];
    SvgPaint p;
    std::string url;
    if (urlAt(v, k, url)) {
        p.kind = SvgPaint::Kind::Url;
        const size_t hash = url.find('#');
        p.url = hash == std::string::npos ? std::string{} : url.substr(hash);
        skipWs(v, k);
        if (k < v.size()) {
            if (v[k].type == TokenType::Ident && lower(v[k].text) == "none") p.fallback = SvgPaint::Kind::None;
            else if (v[k].type == TokenType::Ident && lower(v[k].text) == "currentcolor") p.fallback = SvgPaint::Kind::CurrentColor;
            else if (colorFromTokens(v, k, current, p.fallback_color)) p.fallback = SvgPaint::Kind::Color;
        }
        out = p;
        return true;
    }
    if (v[k].type == TokenType::Ident) {
        const std::string kw = lower(v[k].text);
        if (kw == "none") { out = {}; return true; }
        if (kw == "currentcolor") { out = {SvgPaint::Kind::CurrentColor}; return true; }
        if (kw == "context-fill" || kw == "context-stroke") { out = {}; return true; }
    }
    Color c;
    if (!parseColor(v, current, c)) return false;
    p.kind = SvgPaint::Kind::Color;
    p.color = c;
    out = p;
    return true;
}

// An SVG number or length: unitless numbers are pixels there.
bool svgLengthFrom(const Tokens& v, const LengthContext& c, float& out) {
    size_t k = 0;
    skipWs(v, k);
    if (k >= v.size()) return false;
    if (v[k].type == TokenType::Number) {
        out = static_cast<float>(v[k].number);
        return std::isfinite(out);
    }
    Length l;
    if (!lengthAt(v, k, c, l, false)) return false;
    out = l.px + l.percent * 0.01f * 100;   // a percentage of an unknown viewport: of a 100px one
    return std::isfinite(out);
}

bool svgNumberFrom(const Tokens& v, float& out) {
    size_t k = 0;
    skipWs(v, k);
    if (k >= v.size()) return false;
    if (v[k].type == TokenType::Number) out = static_cast<float>(v[k].number);
    else if (v[k].type == TokenType::Percentage) out = static_cast<float>(v[k].number) / 100.0f;
    else return false;
    return std::isfinite(out);
}

// url() tokens in a sheet's declarations, made absolute against where the sheet came from.
void absolutizeUrls(std::vector<Declaration>& decls, const std::string& base) {
    for (Declaration& d : decls) {
        Tokens& v = d.value;
        for (size_t i = 0; i < v.size(); ++i) {
            if (v[i].type == TokenType::Url) {
                if (!v[i].text.starts_with('#') && !v[i].text.starts_with("data:")) v[i].text = resolveUrl(base, v[i].text);
            } else if (v[i].type == TokenType::Function && lower(v[i].text) == "url") {
                size_t k = i + 1;
                skipWs(v, k);
                if (k < v.size() && v[k].type == TokenType::String && !v[k].text.starts_with('#') && !v[k].text.starts_with("data:"))
                    v[k].text = resolveUrl(base, v[k].text);
            }
        }
    }
}

// The same for a style attribute's declarations (and presentational hints), and a
// media attribute's tokens: a restyle a script forced parsed every one of them again.
template <typename T, typename Make>
std::shared_ptr<const T> cachedParse(std::string_view text, Make make) {
    constexpr size_t kBudget = 8u << 20;
    static std::mutex mutex;
    // (Looked up by the text as it is, not a copy of it made for each element's.)
    struct TextHash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    };
    static std::unordered_map<std::string, std::shared_ptr<const T>, TextHash, std::equal_to<>> cache;
    static size_t bytes = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (const auto it = cache.find(text); it != cache.end()) return it->second;
    }
    auto made = std::make_shared<const T>(make(text));
    std::lock_guard<std::mutex> lock(mutex);
    if (bytes + text.size() + 64 > kBudget) {
        cache.clear();
        bytes = 0;
    }
    bytes += text.size() + 64;
    cache.emplace(std::string(text), made);
    return made;
}

std::shared_ptr<const std::vector<Declaration>> parsedDeclarations(std::string_view text) {
    return cachedParse<std::vector<Declaration>>(text, [](std::string_view t) { return css::parseDeclarations(t); });
}

std::shared_ptr<const std::vector<css::Token>> mediaTokens(std::string_view text) {
    return cachedParse<std::vector<css::Token>>(text, [](std::string_view t) { return css::tokenize(t); });
}

// Sheets parsed once: a page's script asking where something is lays it out again,
// and that took parsing every sheet again (daum.net: 7% of its load). By its text and
// the URL its url()s are against; dropped wholesale past a budget.
std::shared_ptr<const css::Stylesheet> parsedSheet(std::string_view text, const std::string& url) {
    constexpr size_t kBudget = 48u << 20;
    static std::mutex mutex;
    static std::unordered_map<std::string, std::shared_ptr<const css::Stylesheet>> cache;
    static size_t bytes = 0;
    std::string key;
    key.reserve(url.size() + 1 + text.size());
    key.append(url).push_back('\0');
    key.append(text);
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (const auto it = cache.find(key); it != cache.end()) return it->second;
    }
    css::Stylesheet sheet = css::parseStylesheet(text);
    if (!url.empty())
        for (css::Rule& rule : sheet.rules) absolutizeUrls(rule.declarations, url);
    auto shared = std::make_shared<const css::Stylesheet>(std::move(sheet));
    std::lock_guard<std::mutex> lock(mutex);
    if (bytes + key.size() > kBudget) {
        cache.clear();
        bytes = 0;
    }
    bytes += key.size();
    cache.emplace(std::move(key), shared);
    return shared;
}

// The sheet a <style> (who) or a linked sheet (by its url) last came to, if its text is
// still the same: compared, not hashed. Each styling gathers every sheet again, and
// copying and hashing the whole text of each (YouTube's are hundreds of KB) to find it in
// parsedSheet's cache was 3% of a load.
std::shared_ptr<const css::Stylesheet> sheetOf(const void* who, std::string_view text, const std::string& url) {
    struct Last {
        std::string text;
        std::shared_ptr<const css::Stylesheet> parsed;
    };
    constexpr size_t kBudget = 48u << 20;
    static std::mutex mutex;
    static std::map<std::pair<const void*, std::string>, Last> last;
    static size_t bytes = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (const auto it = last.find({who, url}); it != last.end() && it->second.text == text) return it->second.parsed;
    }
    std::shared_ptr<const css::Stylesheet> parsed = parsedSheet(text, url);
    std::lock_guard<std::mutex> lock(mutex);
    Last& l = last[{who, url}];
    if (bytes + text.size() > kBudget) {
        last.clear();
        bytes = 0;
        last[{who, url}] = {std::string(text), parsed};
    } else {
        bytes = bytes - std::min(bytes, l.text.size()) + text.size();
        l = {std::string(text), parsed};
    }
    return parsed;
}

// ── @font-face ────────────────────────────────────────────────────────────────

// (Fonts split by unicode-range come as hundreds of faces each: Pretendard's 9 weights of
// 92 subsets, after Noto Serif KR's 7 of 120, on hani.co.kr. Faces are only descriptions;
// a font is fetched when text needs one of its characters.)
constexpr size_t kMaxFontFaces = 4096;

std::vector<std::pair<uint32_t, uint32_t>> parseUnicodeRange(std::string_view in) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    size_t i = 0;
    const auto hex = [](char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : (ch | 0x20) >= 'a' && (ch | 0x20) <= 'f' ? (ch | 0x20) - 'a' + 10 : -1; };
    while (i < in.size() && out.size() < 4096) {
        while (i < in.size() && (in[i] == ' ' || in[i] == ',' || in[i] == '\n' || in[i] == '\t' || in[i] == '\r')) ++i;
        if (i + 1 >= in.size() || (in[i] | 0x20) != 'u' || in[i + 1] != '+') {
            // Not a range: on to the next comma.
            while (i < in.size() && in[i] != ',') ++i;
            continue;
        }
        i += 2;
        uint32_t lo = 0, hi = 0;
        int digits = 0, wild = 0;
        while (i < in.size() && digits + wild < 6) {
            if (in[i] == '?') {
                lo <<= 4;
                hi = (hi << 4) | 0xF;
                ++wild;
            } else if (hex(in[i]) >= 0 && wild == 0) {
                const auto d = static_cast<uint32_t>(hex(in[i]));
                lo = (lo << 4) | d;
                hi = (hi << 4) | d;
                ++digits;
            } else {
                break;
            }
            ++i;
        }
        if (digits + wild == 0) continue;
        if (wild == 0 && i < in.size() && in[i] == '-') {
            ++i;
            hi = 0;
            int n = 0;
            while (i < in.size() && hex(in[i]) >= 0 && n < 6) {
                hi = (hi << 4) | static_cast<uint32_t>(hex(in[i]));
                ++i;
                ++n;
            }
            if (n == 0) hi = lo;
        }
        if (lo <= hi && lo <= 0x10FFFF) out.emplace_back(lo, std::min(hi, 0x10FFFFu));
    }
    return out;
}

// The sources of a src: list that we could read.
std::vector<std::string> fontSources(const Tokens& v, const std::string& base) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < v.size() && out.size() < 16) {
        std::string url;
        bool usable = true, has_url = false;
        for (; i < v.size() && v[i].type != TokenType::Comma; ++i) {
            const Token& t = v[i];
            if (t.type == TokenType::Url) {
                url = t.text;
                has_url = true;
            } else if (t.type == TokenType::Function) {
                const std::string name = lower(t.text);
                size_t j = i + 1;
                skipWs(v, j);
                const bool has_arg = j < v.size() && (v[j].type == TokenType::String || v[j].type == TokenType::Ident);
                if (name == "url" && has_arg) {
                    url = v[j].text;
                    has_url = true;
                } else if (name == "format" && has_arg) {
                    const std::string f = lower(v[j].text);
                    usable = f == "woff" || f == "woff2" || f == "truetype" || f == "opentype" || f == "woff-variations" ||
                             f == "woff2-variations" || f == "truetype-variations" || f == "opentype-variations";
                }
                // Skip to the end of the function.
                int depth = 1;
                while (i + 1 < v.size() && depth > 0) {
                    ++i;
                    if (v[i].type == TokenType::Function || v[i].type == TokenType::LeftParen) ++depth;
                    else if (v[i].type == TokenType::RightParen) --depth;
                }
            }
        }
        if (i < v.size()) ++i;
        if (!has_url || !usable) continue;
        const std::string file = lower(url.substr(0, url.find_first_of("?#")));
        if (file.ends_with(".eot") || file.ends_with(".svg")) continue;
        out.push_back(resolveUrl(base, url));
    }
    return out;
}

// Only a rule that can really be used comes back.
std::optional<WebFontFace> webFontFrom(const css::FontFaceRule& rule, const std::string& base) {
    WebFontFace face;
    for (const css::Declaration& d : rule.declarations) {
        const Tokens& v = d.value;
        if (d.name == "font-family") {
            std::string name;
            for (const Token& t : v) {
                if (t.type == TokenType::String) {
                    name = t.text;
                } else if (t.type == TokenType::Ident) {
                    if (!name.empty()) name += ' ';
                    name += t.text;
                }
            }
            face.family = lower(name);
        } else if (d.name == "src") {
            face.sources = fontSources(v, base);
        } else if (d.name == "font-weight") {
            std::vector<int> weights;
            for (const Token& t : v) {
                if (t.type == TokenType::Number) weights.push_back(std::clamp(static_cast<int>(t.number), 1, 1000));
                else if (t.type == TokenType::Ident && lower(t.text) == "bold") weights.push_back(700);
                else if (t.type == TokenType::Ident && lower(t.text) == "normal") weights.push_back(400);
            }
            if (!weights.empty()) {
                face.weight_min = std::min(weights.front(), weights.back());
                face.weight_max = std::max(weights.front(), weights.back());
            }
        } else if (d.name == "font-style") {
            const std::string k = keyword(v);
            const bool oblique = !v.empty() && std::any_of(v.begin(), v.end(), [](const Token& t) { return t.type == TokenType::Ident && lower(t.text) == "oblique"; });
            face.italic = k == "italic" || oblique;
        }
    }
    if (!rule.unicode_range.empty()) face.ranges = parseUnicodeRange(rule.unicode_range);
    if (face.family.empty() || face.sources.empty()) return std::nullopt;
    return face;
}

float borderWidthFrom(const Token& t, const LengthContext& c, bool& ok) {
    ok = true;
    if (t.type == TokenType::Ident) {
        const std::string n = lower(t.text);
        if (n == "thin") return 1;
        if (n == "medium") return 3;
        if (n == "thick") return 5;
    }
    if (t.type == TokenType::Number && t.number == 0) return 0;
    float px = 0;
    if (t.type == TokenType::Dimension && dimensionPx(t, c, px)) return std::max(0.0f, px);
    ok = false;
    return 0;
}

bool isBorderStyle(std::string_view s) {
    static constexpr std::string_view v[] = {"none", "hidden", "dotted", "dashed", "solid", "double", "groove", "ridge", "inset", "outset"};
    return std::find(std::begin(v), std::end(v), s) != std::end(v);
}

BorderStyle borderStyleOf(std::string_view s) {
    if (s == "hidden") return BorderStyle::Hidden;
    if (s == "solid") return BorderStyle::Solid;
    if (s == "dashed") return BorderStyle::Dashed;
    if (s == "dotted") return BorderStyle::Dotted;
    if (s == "double") return BorderStyle::Double;
    if (s == "groove") return BorderStyle::Groove;
    if (s == "ridge") return BorderStyle::Ridge;
    if (s == "inset") return BorderStyle::Inset;
    if (s == "outset") return BorderStyle::Outset;
    return BorderStyle::None;
}

}  // namespace

bool parseColor(const Tokens& value, const Color& current, Color& out) {
    size_t i = 0;
    skipWs(value, i);
    if (i >= value.size() || !colorFromTokens(value, i, current, out)) return false;
    skipWs(value, i);
    return i == value.size();
}

// ── The resolver ──────────────────────────────────────────────────────────────

// Part: an outer tree's ::part() rules, over the shadow tree's own.
enum class Origin { UserAgent, Hint, Author, Part, Inline };

struct MatchedDecl {
    const Declaration* decl;
    bool important;
    Origin origin;
    uint64_t specificity;
    size_t order;
};

// What an element's ancestors must have for a selector to match it: their tags,
// IDs and classes, hashed, for the filter that turns most selectors down before
// walking up the tree (daum.net restyled 74 times while it loaded).
constexpr size_t kMaxAncestorHashes = 4;
constexpr uint32_t kBloomBits = 12;
constexpr uint32_t kBloomMask = (1u << kBloomBits) - 1;

uint32_t featureHash(char kind, std::string_view text) {
    uint32_t h = 2166136261u ^ static_cast<uint8_t>(kind);
    for (const char c : text) h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
    return h ? h : 1;
}

struct IndexedSelector {
    const ComplexSelector* selector;
    const css::Rule* rule;
    Origin origin;
    size_t order;
    std::array<uint32_t, kMaxAncestorHashes> ancestors{};
    uint8_t ancestor_count = 0;
    uint16_t layer = 0;   // its @layer's place in the document's layer order (0: none)
};

// A declaration's place in the cascade before its specificity: its layer's. What's in no
// layer comes after every layer; reversed for !important (hmall.com's reset, in @layer
// base with a long selector, beat the page's own unlayered rules).
inline uint64_t layerKey(uint16_t layer, bool important, uint64_t specificity) {
    constexpr uint64_t kNone = 4095;
    const uint64_t rank = layer == 0 ? kNone : std::min<uint64_t>(layer, kNone - 1);
    return ((important ? kNone - rank : rank) << 52) | (specificity & ((uint64_t{1} << 52) - 1));
}

// The hashes of what's in the compounds a selector's subject has to be inside of.
void setAncestorHashes(IndexedSelector& entry) {
    const auto& parts = entry.selector->parts;
    for (size_t i = parts.size(); i-- > 1 && entry.ancestor_count < kMaxAncestorHashes;) {
        const Combinator c = parts[i].combinator;
        if (c != Combinator::Descendant && c != Combinator::Child) continue;   // a sibling: its parents still count
        for (const SimpleSelector& x : parts[i - 1].simple) {
            if (entry.ancestor_count >= kMaxAncestorHashes) break;
            if (x.kind == SimpleKind::Type) entry.ancestors[entry.ancestor_count++] = featureHash('t', x.name);
            else if (x.kind == SimpleKind::Id) entry.ancestors[entry.ancestor_count++] = featureHash('i', x.name);
            else if (x.kind == SimpleKind::Class) entry.ancestors[entry.ancestor_count++] = featureHash('c', x.name);
        }
    }
}

// Looked up by a view of the name, without making a string of it first.
struct NameHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};
using SelectorTable = std::unordered_map<std::string, std::vector<IndexedSelector>, NameHash, std::equal_to<>>;

struct Buckets {
    SelectorTable by_id, by_class, by_type;
    std::vector<IndexedSelector> universal;
    [[nodiscard]] bool empty() const { return by_id.empty() && by_class.empty() && by_type.empty() && universal.empty(); }
};

// ::slotted(sel) rule: what the slot must match (the selector without ::slotted), and
// what the slotted element must (its argument).
struct SlottedRule {
    ComplexSelector slot_side;
    const SimpleSelector* slotted;
    const css::Rule* rule;
    Origin origin;
    size_t order;
};

// ::part(names) rule: what the host must match (the selector without ::part), and the
// names an element in its shadow tree must all have in its part attribute.
struct PartRule {
    ComplexSelector host_side;
    std::vector<std::string> names;
    const css::Rule* rule;
    Origin origin;
    size_t order;
};

// The rules of one tree: the user agent's, the document's, or a shadow root's. A shadow
// tree's rules only reach into it, and to its host through :host.
struct ScopeRules {
    Buckets normal, before, after, placeholder, backdrop, marker;
    std::vector<IndexedSelector> host;      // rules whose subject is :host(...)
    std::deque<SlottedRule> slotted;
    std::deque<PartRule> parts;             // aimed at shadow trees of this tree's elements
    // Rules made here of the page's own (barRule), which the tables point into.
    struct Made { ComplexSelector selector; css::Rule rule; };
    std::vector<std::shared_ptr<const Made>> made;
};

struct Scope {
    std::shared_ptr<const ScopeRules> rules;   // shadow roots of the same sheets have the same ones
    const Node* host_el = nullptr;          // a shadow scope's host
    // What it is, the same from one restyle to the next while its host and its sheets are
    // (its address isn't: shadow scopes are made afresh each time). See elementKey.
    uint64_t ident = 0;
};

// A set of feature hashes (tags, classes and ids, as anchorIn has them): an open-addressed
// table, not std::unordered_set. Asked of each element several times for its restyle key
// (and of each sibling before it, for the sibling prints), whose division and node chasing
// were a fifth of an element's key. Insertion order kept for going through it.
class AnchorSet {
public:
    using value_type = uint32_t;
    using key_type = uint32_t;
    using const_iterator = std::vector<uint32_t>::const_iterator;
    using iterator = const_iterator;
    [[nodiscard]] bool empty() const noexcept { return values_.empty(); }
    [[nodiscard]] size_t size() const noexcept { return values_.size(); }
    [[nodiscard]] const_iterator begin() const noexcept { return values_.begin(); }
    [[nodiscard]] const_iterator end() const noexcept { return values_.end(); }
    [[nodiscard]] size_t count(uint32_t v) const noexcept { return slotOf(v) != kNone ? 1 : 0; }
    [[nodiscard]] bool contains(uint32_t v) const noexcept { return count(v) != 0; }
    std::pair<const_iterator, bool> insert(uint32_t v) {
        if (const uint32_t at = slotOf(v); at != kNone) return {values_.begin() + slots_[at] - 1, false};
        if ((values_.size() + 1) * 2 > slots_.size()) grow();
        values_.push_back(v);
        place(v, static_cast<uint32_t>(values_.size()));
        return {values_.end() - 1, true};
    }
    template <class It>
    void insert(It first, It last) {
        for (; first != last; ++first) insert(static_cast<uint32_t>(*first));
    }
    void clear() noexcept {
        values_.clear();
        slots_.clear();
    }
    bool operator==(const AnchorSet& o) const {
        if (size() != o.size()) return false;
        for (const uint32_t v : values_)
            if (!o.count(v)) return false;
        return true;
    }

private:
    static constexpr uint32_t kNone = ~uint32_t{0};
    [[nodiscard]] size_t start(uint32_t v) const noexcept { return (v * 0x9E3779B1u) & (slots_.size() - 1); }
    [[nodiscard]] uint32_t slotOf(uint32_t v) const noexcept {
        if (slots_.empty()) return kNone;
        for (size_t i = start(v);; i = (i + 1) & (slots_.size() - 1)) {
            const uint32_t s = slots_[i];
            if (s == 0) return kNone;
            if (values_[s - 1] == v) return static_cast<uint32_t>(i);
        }
    }
    void place(uint32_t v, uint32_t index_plus_one) {
        size_t i = start(v);
        while (slots_[i] != 0) i = (i + 1) & (slots_.size() - 1);
        slots_[i] = index_plus_one;
    }
    void grow() {
        slots_.assign(std::max<size_t>(16, slots_.size() * 2), 0);
        for (uint32_t k = 0; k < values_.size(); ++k) place(values_[k], k + 1);
    }
    std::vector<uint32_t> values_;
    std::vector<uint32_t> slots_;   // power of two; 0 empty, else an index into values_ + 1
};

// A container shared by its copies until one is changed (then that one has its own):
// a restyle's resolver takes the index's notes as they are, each time, and changes none
// of them (youtube.com's, copied whole at each restyle in part, were 15% of one).
template <class C>
class Cow {
public:
    using value_type = typename C::value_type;
    using key_type = typename C::key_type;
    using const_iterator = typename C::const_iterator;
    using iterator = const_iterator;
    Cow() = default;
    const C& get() const { return p_ ? *p_ : none(); }
    operator const C&() const { return get(); }
    C& edit() {
        if (!p_) p_ = std::make_shared<C>();
        else if (p_.use_count() > 1) p_ = std::make_shared<C>(*p_);
        return *p_;
    }
    const_iterator begin() const { return get().begin(); }
    const_iterator end() const { return get().end(); }
    bool empty() const { return get().empty(); }
    size_t size() const { return get().size(); }
    template <class K> size_t count(const K& k) const { return get().count(k); }
    template <class K> const_iterator find(const K& k) const { return get().find(k); }
    template <class... A> auto insert(A&&... a) { return edit().insert(std::forward<A>(a)...); }
    template <class K> auto& operator[](const K& k) { return edit()[k]; }
    template <class K> size_t erase(const K& k) { return p_ ? edit().erase(k) : 0; }
    void clear() { p_.reset(); }

private:
    static const C& none() {
        static const C nothing;
        return nothing;
    }
    std::shared_ptr<C> p_;
};

// What's noted of sheets' rules as they're indexed, for the whole page.
struct Notes {
    bool uses_has_ = false;   // a rule with :has(): what an element matches can depend on its descendants
    bool has_any_anchor_ = false;
    bool style_selector_ = false;   // a selector asks about style attributes ([style])
    // One asks about them of another than the element it styles (`[style*=none] p`, inside
    // :not() or :has()): what's in or after an element sees its style attribute.
    bool style_in_context_ = false;
    // Of which elements their style attribute is asked so: those with these (a tag, ID,
    // class or attribute of the compound asking it: espn.com's `.strip-group[style="display:
    // none;"] li`), or of any (style_context_any_).
    bool style_context_any_ = false;
    Cow<AnchorSet> style_context_anchors_;
    // A selector that looks at an element's earlier siblings (a + b, a ~ b, :nth-child(of S)):
    // an attribute changed can change what those after it match.
    bool sibling_matters_ = false;
    // The attributes selectors ask about, or a rule's value reads (attr()), in lower case: a
    // data- or aria- attribute nothing asks about changes no style. attr_function_: an attr()
    // whose attribute can't be told by its name, so any might be.
    Cow<std::unordered_set<std::string>> attr_names_;
    bool attr_function_ = false;
    // What selectors ask of an element for others than itself (an ancestor's or a
    // sibling's compound, or anything in :has() or :host-context()): those attributes
    // (lower case) and classes, and what attribute selectors on class ask there
    // ([class^="x-"]: only whether each matches; too many of them, any class). The
    // rest of an element's attributes and classes are in its children's keys only by the
    // rules it matched (see childrenPrint).
    Cow<std::unordered_set<std::string>> context_attrs_, context_classes_;
    bool context_class_any_ = false;
    static constexpr size_t kMaxClassTests = 64;
    Cow<std::map<std::string, SimpleSelector>> context_class_tests_;   // by what each asks
    // Elements asked about siblings after them (:last-child, ...): any, or with these.
    Cow<std::map<std::string, const css::KeyframesRule*>> keyframes_;
    Cow<std::unordered_map<std::string, const css::PropertyRule*>> properties_;   // @property's
    bool state_any_ = false;   // an element's :hover, :focus or :active is asked: any's, or of these
    Cow<AnchorSet> state_anchors_;
    bool follow_any_ = false, follow_exact_any_ = false;
    Cow<AnchorSet> follow_anchors_, follow_exact_anchors_;   // (exact: :nth-last-*)
    // What's asked of the siblings before an element (precedingPrint): whether it's the
    // first (of its type); how many there are (:nth-child, :nth-of-type), of any element or
    // these; and which of them a `+` or `~` can match, of any or these.
    bool precede_first_ = false, precede_exact_any_ = false, sib_left_any_ = false;
    Cow<AnchorSet> precede_exact_anchors_, sib_left_anchors_;
    // Of the elements a rule asks that of, the ones it asks it of for what's in them
    // (`.a + .b .c`, `li:first-child > a`): of any, or these. In others' children's keys
    // their siblings are not (see elementKey).
    bool sib_context_any_ = false;
    Cow<AnchorSet> sib_context_anchors_;
    Cow<std::unordered_set<std::string>> inherit_used_;   // properties a rule gives `inherit`
    // Of those, the elements it may be given to: by their subjects' anchors (as has_anchors_),
    // or any (inherit_any_, for one with none: `* { x: inherit }`).
    Cow<std::unordered_map<std::string, AnchorSet>> inherit_anchors_;
    Cow<std::unordered_set<std::string>> inherit_any_;
    std::vector<const CompoundSelector*> has_args_;   // what the :has()s with no anchor look for
    bool has_args_siblings_ = false;                  // one among later siblings
    // A :has() looks at its element's later siblings (`:has(+ .x)`, `:has(~ .x)`): what
    // it sees is all under the element's parent, not only under the element.
    bool has_looks_aside_ = false;
    Cow<AnchorSet> has_host_anchors_;   // tags of hosts a :host:has() is asked of
    bool has_context_ = false;   // a :has() asked for another element, of any element
    Cow<AnchorSet> has_context_anchors_;   // of these (as has_anchors_)
    // Of those, the ones asked for the siblings after it (`a:has(.b) + c`): of any element, or these.
    bool has_aside_ = false;
    Cow<AnchorSet> has_aside_anchors_;
    Cow<AnchorSet> has_ends_;   // a class or tag of each :has() argument's last compound (see endOf)
    // The compounds with those (in the rules' sheets, kept by the index or sheets_).
    std::vector<const CompoundSelector*> has_context_compounds_;
    Cow<AnchorSet> has_anchors_;

    void add(const Notes& o) {
        const auto all = [](auto& into, const auto& from) { into.insert(from.begin(), from.end()); };
        uses_has_ |= o.uses_has_;
        has_any_anchor_ |= o.has_any_anchor_;
        style_selector_ |= o.style_selector_;
        style_in_context_ |= o.style_in_context_;
        style_context_any_ |= o.style_context_any_;
        all(style_context_anchors_, o.style_context_anchors_);
        sibling_matters_ |= o.sibling_matters_;
        all(attr_names_, o.attr_names_);
        attr_function_ |= o.attr_function_;
        all(context_attrs_, o.context_attrs_);
        all(context_classes_, o.context_classes_);
        context_class_any_ |= o.context_class_any_;
        all(context_class_tests_, o.context_class_tests_);
        if (context_class_tests_.size() > kMaxClassTests) context_class_any_ = true;
        for (const auto& [name, rule] : o.keyframes_) keyframes_[name] = rule;
        for (const auto& [name, rule] : o.properties_) properties_[name] = rule;
        state_any_ |= o.state_any_;
        all(state_anchors_, o.state_anchors_);
        follow_any_ |= o.follow_any_;
        follow_exact_any_ |= o.follow_exact_any_;
        all(follow_anchors_, o.follow_anchors_);
        all(follow_exact_anchors_, o.follow_exact_anchors_);
        precede_first_ |= o.precede_first_;
        precede_exact_any_ |= o.precede_exact_any_;
        sib_left_any_ |= o.sib_left_any_;
        all(precede_exact_anchors_, o.precede_exact_anchors_);
        all(sib_left_anchors_, o.sib_left_anchors_);
        sib_context_any_ |= o.sib_context_any_;
        all(sib_context_anchors_, o.sib_context_anchors_);
        all(inherit_used_, o.inherit_used_);
        for (const auto& [name, anchors] : o.inherit_anchors_) all(inherit_anchors_[name], anchors);
        all(inherit_any_, o.inherit_any_);
        has_args_.insert(has_args_.end(), o.has_args_.begin(), o.has_args_.end());
        has_args_siblings_ |= o.has_args_siblings_;
        has_looks_aside_ |= o.has_looks_aside_;
        all(has_host_anchors_, o.has_host_anchors_);
        has_context_ |= o.has_context_;
        all(has_context_anchors_, o.has_context_anchors_);
        has_aside_ |= o.has_aside_;
        all(has_aside_anchors_, o.has_aside_anchors_);
        all(has_ends_, o.has_ends_);
        has_context_compounds_.insert(has_context_compounds_.end(), o.has_context_compounds_.begin(), o.has_context_compounds_.end());
        all(has_anchors_, o.has_anchors_);
    }
};

class StyleResolver : Notes {
    friend class ::fbx::xweb::StyledDocument;   // (hasAnchorAbove: the index's notes)
    static constexpr size_t kMaxKeptGenerations = 32;
    // Which sheets apply, collected before their rules are indexed.
    struct SheetUse {
        std::shared_ptr<const css::Stylesheet> sheet;
        Origin origin;
        std::string url;
        bool to_ua;
    };
    struct ShadowRules;
    using ShadowScopes = std::unordered_map<const Node*, std::unique_ptr<Scope>>;
public:
    // `same_sheets`: no style sheet has changed since `previous` was styled, whatever else
    // has: the rules are its, not looked for in the page again.
    StyleResolver(const Document& doc, StyledDocument& out, const StyledDocument::SheetLoader& loader, const StyledDocument* previous,
                  bool same_sheets = false)
        : doc_(doc), out_(out), loader_(loader) {
        lengths_.ch_asked = &out.asks_fonts_;
        lengths_.viewport_w = out.media_.width;
        lengths_.viewport_h = out.media_.height;
        if (!same_sheets || !previous || !takeGathered(*previous)) gather(previous);
        out_.has_hosts_ = !hosts_.empty();
        out_.asks_style_ = style_selector_;
        // Styles kept from the last time only with the same rules (and not too many
        // generations of kept storage: then everything's styled afresh, and let go).
        out_.index_id_ = static_cast<const Cached*>(index_kept_.get())->lineage;
        out_.index_kept_ = index_kept_;
        // (Too many :has()s with nothing to tell their anchors by: every element one,
        // keyed by all that's under its parent. Any change restyles all of it anyway, the
        // keys costing a fifth more. So nothing kept for such a page.)
        out_.reusable_ = !has_any_anchor_;
        out_.uses_has_ = uses_has_;
        // XWEB_NO_STYLE_REUSE=1: everything styled afresh, for telling whether a wrong
        // style came from keeping one.
        static const bool no_reuse = std::getenv("XWEB_NO_STYLE_REUSE") != nullptr;
        dbg_why_ = !previous ? "; no previous" : !out_.reusable_ ? "; too many :has()s of anything" : !previous->reusable_ ? "; the previous wasn't reusable"
                   : previous->index_id_ != out_.index_id_ ? "; the rules changed"
                   : previous->media_.width != out_.media_.width || previous->media_.height != out_.media_.height ? "; the viewport changed"
                   : previous->forms_ != out_.forms_ ? "; the forms changed" : "";
        if (!no_reuse && previous && previous->reusable_ && out_.reusable_ && previous->index_id_ == out_.index_id_ &&
            previous->media_.width == out_.media_.width && previous->media_.height == out_.media_.height &&
            previous->forms_ == out_.forms_) {
            previous_ = previous;
            out_.asks_fonts_ = previous->asks_fonts_;
            keepGenerations(*previous);
        }
    }

    // Which sheets apply, in order, first; their rules indexed only if that's not the
    // same as last time (a script asking for layout again and again).
    void gather(const StyledDocument* previous) {
        recording_ = true;
        to_ua_ = true;
        addSheet(detail::kUserAgentStyle, Origin::UserAgent, 0);
        if (doc_.quirks) addSheet(detail::kQuirksStyle, Origin::UserAgent, 0);
        // What's for browsers without scripts isn't shown where they run.
        if (doc_.scripting) addSheet("noscript { display: none }", Origin::UserAgent, 0);
        addSheet("::placeholder { color: #757575 }", Origin::UserAgent, 0);
        // A modal dialog's backdrop: the viewport, just under it in the top layer.
        addSheet("::backdrop { display: block; position: fixed; inset: 0; z-index: 2147483647 } dialog::backdrop { background: rgba(0, 0, 0, 0.1) } :fullscreen::backdrop { background: black }", Origin::UserAgent, 0);
        to_ua_ = false;
        collectSheets(doc_.root());
        for (const auto& css : doc_.root()->rare().adopted_css) addSheet(css, Origin::Author);   // document.adoptedStyleSheets
        recording_ = false;
        useIndex(previous ? static_cast<const Cached*>(previous->index_kept_.get()) : nullptr, previous);
        collectShadowScopes();
        auto kept = std::make_shared<Gathered>();
        kept->index = index_kept_;
        kept->notes = *this;
        kept->fonts = out_.font_faces_;
        kept->order = order_;
        kept->hosts = hosts_;
        kept->scopes = shadow_scopes_;
        kept->shadow_rules = shadow_rules_;
        kept->print = out_.media_.print;
        out_.gathered_ = std::move(kept);
    }

    // What gather makes, kept with the styles made by it.
    struct Gathered {
        std::shared_ptr<const void> index;
        Notes notes;
        std::vector<WebFontFace> fonts;
        size_t order = 0;
        std::vector<const Node*> hosts;
        std::shared_ptr<ShadowScopes> scopes;   // (not changed any more)
        std::vector<std::shared_ptr<const ShadowRules>> shadow_rules;
        bool print = false;
    };
    // False: it was styled for another viewport (or by nothing gathered).
    bool takeGathered(const StyledDocument& previous) {
        const auto* g = static_cast<const Gathered*>(previous.gathered_.get());
        if (!g || previous.media_.width != out_.media_.width || previous.media_.height != out_.media_.height || g->print != out_.media_.print) return false;
        const auto* index = static_cast<const Cached*>(g->index.get());
        index_kept_ = g->index;
        ua_p_ = index->ua.get();
        doc_p_ = index->doc.get();
        order_ = g->order;
        static_cast<Notes&>(*this) = g->notes;
        out_.font_faces_ = g->fonts;
        hosts_ = g->hosts;
        shadow_scopes_ = g->scopes;
        shadow_rules_ = g->shadow_rules;
        out_.gathered_ = previous.gathered_;
        return true;
    }

    // What useIndex makes and keeps.
    struct Cached {
        std::vector<SheetUse> uses;
        float width = 0, height = 0;
        bool print = false;   // (@media print's rules in it, not screen's)
        std::shared_ptr<Scope> ua, doc;
        std::vector<WebFontFace> fonts;
        size_t order = 0;
        Notes notes;
        std::vector<std::shared_ptr<const css::Stylesheet>> sheets;   // (what those are in)
        // One made from another by some sheets put in or taken out (a script's insertRule,
        // again and again) is of its lineage: styles from one are good for the other, but
        // where a rule of those sheets could match. What an element must have for that (as
        // featureHash) is salted: in an element's key, so it's styled again.
        uint64_t lineage = 0;
        std::unordered_map<uint32_t, uint64_t> salts;
    };

    // What an element must have for a rule of the sheet to style it, into `out`; false if
    // that can't be told, or it's more than rules of elements that's in the sheet.
    bool subjectsOf(const SheetUse& use, std::vector<uint32_t>& out) const {
        const css::Stylesheet& sheet = *use.sheet;
        // (Its @keyframes are setLineage's to tell: it's the rules naming them that matter.)
        if (use.to_ua || !sheet.properties.empty() || !sheet.font_faces.empty() || !sheet.layer_names.empty()) return false;
        for (const css::Rule& rule : sheet.rules)
            if (!rule.declarations.empty() && !subjectsOf(rule, out)) return false;
        return true;
    }
    bool subjectsOf(const css::Rule& rule, std::vector<uint32_t>& out) const {
        if (!std::all_of(rule.media.begin(), rule.media.end(), [&](const Tokens& q) { return css::mediaMatches(q, out_.media_); })) return true;
        for (const ComplexSelector& sel : rule.selectors) {
            if (sel.parts.empty()) continue;
            for (const SimpleSelector& s : sel.parts.back().simple)
                if (s.kind == SimpleKind::PseudoElement && (s.name == "part" || s.name == "slotted")) return false;
            // A :has() above the element (`span:has(.d) > li`): its anchor's styled again too,
            // or what it keeps of which such compounds it matched (has_prints_, made before
            // the rule was there) would be its children's keys, and theirs kept wrongly.
            for (size_t i = 0; i + 1 < sel.parts.size(); ++i)
                if (asksHas(sel.parts[i])) {
                    const uint32_t a = compoundFeature(sel.parts[i]);
                    if (!a || out.size() >= kMaxSalts) return false;
                    out.push_back(a);
                }
            uint32_t f = compoundFeature(sel.parts.back());
            // Nothing to tell the element itself by (`.list > :first-child`): then one it's
            // in, whose key is in the keys of all that's in it.
            for (size_t i = sel.parts.size(); !f && i-- > 1;)
                if (sel.parts[i].combinator == Combinator::Descendant || sel.parts[i].combinator == Combinator::Child) f = compoundFeature(sel.parts[i - 1]);
            if (!f || out.size() >= kMaxSalts) return false;
            out.push_back(f);
        }
        return true;
    }
    // Whether a :has() is in it (in an :is() or a :not() too).
    static bool asksHas(const CompoundSelector& c) {
        for (const SimpleSelector& x : c.simple) {
            if (x.kind != SimpleKind::PseudoClass) continue;
            if (x.name == "has") return true;
            for (const ComplexSelector& a : x.args)
                for (const CompoundSelector& p : a.parts)
                    if (asksHas(p)) return true;
        }
        return false;
    }
    // What an element must have to be one of these (as featureHash); 0: can't be told.
    static uint32_t compoundFeature(const CompoundSelector& c) {
        uint32_t type = 0, cls = 0, id = 0, attr = 0;
        for (const SimpleSelector& s : c.simple) {
            if (s.kind == SimpleKind::Id) id = featureHash('i', s.name);
            else if (s.kind == SimpleKind::Class) cls = featureHash('c', s.name);
            else if (s.kind == SimpleKind::Type) type = featureHash('t', lower(s.name));
            else if (s.kind == SimpleKind::Attribute) attr = featureHash('a', lower(s.name));
        }
        return id ? id : cls ? cls : attr ? attr : type;
    }
    // Whether a rule's animations may be among those named (a var() may be of any).
    static bool animatesBy(const css::Rule& rule, const std::unordered_set<std::string>& names) {
        for (const Declaration& d : rule.declarations) {
            if (d.name != "animation" && d.name != "animation-name" && d.name != "-webkit-animation" && d.name != "-webkit-animation-name") continue;
            for (const Token& t : d.value)
                if (((t.type == TokenType::Ident || t.type == TokenType::String) && names.count(t.text)) || (t.type == TokenType::Function && lower(t.text) == "var"))
                    return true;
        }
        return false;
    }
    static constexpr size_t kMaxSalts = 4000;

    // Whose lineage a new index is of: the last one's if all that's changed between them
    // can be told by the elements it could be about; else its own.
    void setLineage(Cached& made, const Cached* before, bool hosts) const {
        static std::atomic<uint64_t> last{0};
        made.lineage = ++last;
        if (before && before->width == made.width && before->height == made.height) {
            const auto same = [](const SheetUse& a, const SheetUse& b) {
                return a.sheet == b.sheet && a.origin == b.origin && a.to_ua == b.to_ua && a.url == b.url;
            };
            const std::vector<SheetUse>&a = before->uses, &b = made.uses;
            size_t front = 0, back = 0;
            while (front < a.size() && front < b.size() && same(a[front], b[front])) ++front;
            while (front + back < a.size() && front + back < b.size() && same(a[a.size() - 1 - back], b[b.size() - 1 - back])) ++back;
            std::vector<uint32_t> subjects;
            bool told = true;
            for (size_t i = front; told && i + back < a.size(); ++i) told = subjectsOf(a[i], subjects);
            for (size_t i = front; told && i + back < b.size(); ++i) told = subjectsOf(b[i], subjects);
            // @keyframes put in or taken out: elements some rule, of any sheet, gives an
            // animation of that name; or whose style attribute gives one (daum.net's scripts'
            // sheets, each with a spinner's, had all its 1800 elements styled afresh).
            std::unordered_set<std::string> frames;
            for (size_t i = front; i + back < a.size(); ++i)
                for (const css::KeyframesRule& k : a[i].sheet->keyframes) frames.insert(k.name);
            for (size_t i = front; i + back < b.size(); ++i)
                for (const css::KeyframesRule& k : b[i].sheet->keyframes) frames.insert(k.name);
            if (!frames.empty()) {
                // A shadow tree's rules may name them too: its host told apart, and with it
                // (in their keys) all in its tree and all slotted in (daum.net's web
                // components had each of its scripts' spinners restyle all 1800 elements).
                if (hosts) {
                    std::unordered_set<uint32_t> tags;
                    for (const Node* host : hosts_)
                        if (tags.insert(featureHash('t', lower(host->name))).second && tags.size() > kMaxSalts) told = false;
                    subjects.insert(subjects.end(), tags.begin(), tags.end());
                }
                for (const SheetUse& use : b)
                    for (const css::Rule& rule : use.sheet->rules)
                        if (told && animatesBy(rule, frames)) told = subjectsOf(rule, subjects);
                subjects.push_back(featureHash('k', "animation"));
            }
            if (told && before->salts.size() + subjects.size() <= kMaxSalts) {
                made.salts = before->salts;
                for (const uint32_t f : subjects) made.salts[f] = made.lineage;   // (new to all before it)
                made.lineage = before->lineage;
            }
        }
        made.doc->ident = made.lineage * 0x9E3779B97F4A7C15ull + 1;
    }

    // The salts of what an element has.
    uint64_t salted(const Node* el, uint64_t h) const {
        const std::unordered_map<uint32_t, uint64_t>& salts = static_cast<const Cached*>(index_kept_.get())->salts;
        if (salts.empty()) return h;
        const auto add = [&](char kind, std::string_view text) {
            if (const auto it = salts.find(featureHash(kind, text)); it != salts.end()) h = mix(h, it->second);
        };
        add('t', lower(el->name));
        for (const Attribute& a : el->attrs) {
            add('a', lower(a.name));
            if (a.name == "id") add('i', a.value);
            if (a.name == "style" && a.value.find("animation") != std::string::npos) add('k', "animation");
            if (a.name != "class") continue;
            const std::string_view list = a.value;
            for (size_t i = 0; i < list.size();) {
                while (i < list.size() && isWsChar(list[i])) ++i;
                const size_t b = i;
                while (i < list.size() && !isWsChar(list[i])) ++i;
                if (i > b) add('c', list.substr(b, i - b));
            }
        }
        return h;
    }

    // The user agent's and the document's rules, indexed: those made last time if the
    // sheets and the viewport are the same, else made now (and kept for next time).
    void useIndex(const Cached* before, const StyledDocument* previous) {
        static std::mutex mutex;
        // The last few: a page and its iframes' documents styled in turn each made theirs
        // again, and with it, styled everything afresh (11st.co.kr's 9000 elements).
        static std::vector<std::shared_ptr<const Cached>> recent;
        constexpr size_t kRecent = 8;
        const auto same = [&](const Cached& c) {
            if (c.width != out_.media_.width || c.height != out_.media_.height || c.print != out_.media_.print || c.uses.size() != uses_.size()) return false;
            for (size_t i = 0; i < uses_.size(); ++i)
                if (c.uses[i].sheet != uses_[i].sheet || c.uses[i].origin != uses_[i].origin || c.uses[i].to_ua != uses_[i].to_ua ||
                    c.uses[i].url != uses_[i].url)
                    return false;
            return true;
        };
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::shared_ptr<const Cached> last;
            // The one this document was last styled by first, however many others have been
            // since (chosun.com's dozen frames of advertisements each put its out of the
            // few kept, and all its 3700 elements were styled afresh).
            if (before && same(*before)) last = std::static_pointer_cast<const Cached>(previous->index_kept_);
            for (size_t i = 0; !last && i < recent.size(); ++i)
                if (same(*recent[i])) {
                    last = recent[i];
                    recent.erase(recent.begin() + static_cast<ptrdiff_t>(i));
                    recent.insert(recent.begin(), last);   // most recent first
                    break;
                }
            if (last) {
                index_kept_ = last;
                ua_p_ = last->ua.get();
                doc_p_ = last->doc.get();
                out_.font_faces_ = last->fonts;
                order_ = last->order;
                static_cast<Notes&>(*this) = last->notes;
                uses_.clear();
                return;
            }
        }
        auto made = std::make_shared<Cached>();
        made->ua = std::make_shared<Scope>();
        made->doc = std::make_shared<Scope>();
        auto ua_rules = std::make_shared<ScopeRules>(), doc_rules = std::make_shared<ScopeRules>();
        made->ua->rules = ua_rules;
        made->doc->rules = doc_rules;
        rankLayers();
        for (const SheetUse& use : uses_) {
            target_ = use.to_ua ? ua_rules.get() : doc_rules.get();
            applySheet(use.sheet, use.origin, use.url);
        }
        target_ = nullptr;
        made->width = out_.media_.width;
        made->height = out_.media_.height;
        made->print = out_.media_.print;
        made->fonts = out_.font_faces_;
        made->order = order_;
        made->notes = *this;
        made->sheets = sheets_;
        made->uses = std::move(uses_);
        uses_.clear();
        setLineage(*made, before, previous && previous->has_hosts_);
        ua_p_ = made->ua.get();
        doc_p_ = made->doc.get();
        index_kept_ = made;
        std::lock_guard<std::mutex> lock(mutex);
        recent.insert(recent.begin(), std::move(made));
        if (recent.size() > kRecent) recent.pop_back();
    }

    // `out` made `previous` over again, but for what's inside the elements whose style
    // attributes have changed (restyle). Only with nothing else changed.
    struct Again {
        bool maps = true;   // the styles themselves too (a chain makes its own few)
    };
    StyleResolver(const Document& doc, StyledDocument& out, const StyledDocument::SheetLoader& loader, const StyledDocument& previous, Again again)
        : doc_(doc), out_(out), loader_(loader) {
        lengths_.ch_asked = &out.asks_fonts_;
        lengths_.viewport_w = out.media_.width;
        lengths_.viewport_h = out.media_.height;
        const auto* index = static_cast<const Cached*>(previous.index_kept_.get());
        index_kept_ = previous.index_kept_;
        ua_p_ = index->ua.get();
        doc_p_ = index->doc.get();
        order_ = index->order;
        static_cast<Notes&>(*this) = index->notes;
        out_.index_id_ = previous.index_id_;
        out_.index_kept_ = previous.index_kept_;
        out_.gathered_ = previous.gathered_;
        out_.reusable_ = true;
        out_.uses_has_ = uses_has_ || previous.uses_has_;
        out_.font_faces_ = previous.font_faces_;
        out_.states_matter_ = previous.states_matter_;
        out_.asks_style_ = false;
        out_.asks_fonts_ = previous.asks_fonts_;
        keepGenerations(previous);
        previous_ = &previous;
        // Shadow trees: still there, their scopes not made here (restyle styles nothing in
        // or around one, see shadowBar).
        out_.has_hosts_ = previous.has_hosts_;
        scopes_made_ = false;
        if (!again.maps) return;
        out_.styles_ = previous.styles_;
        out_.font_users_ = previous.font_users_;
        out_.before_ = previous.before_;
        out_.after_ = previous.after_;
        out_.placeholder_ = previous.placeholder_;
        out_.backdrop_ = previous.backdrop_;
        out_.marker_ = previous.marker_;
        moveKept();
        out_.keys_ = previous.keys_;
        out_.has_prints_ = previous.has_prints_;
        out_.uses_counters_ = previous.uses_counters_;
        out_.containers_ = previous.containers_;
    }
    // Whether that can be told of this one.
    // (XWEB_DEBUG_RESTYLE: why canStyleAgain or restyle said no.)
    static const char* whyNotAgain(const StyledDocument& previous, const StyledDocument& now, bool hosts_ok = false) {
        if (!previous.reusable_) return "the last styles can't be reused";
        if (previous.has_hosts_ && !hosts_ok) return "shadow trees";
        if (!previous.index_kept_) return "no rules kept";
        if (previous.media_.width != now.media_.width || previous.media_.height != now.media_.height) return "another size";
        if (previous.forms_ != now.forms_) return "other form state";
        return "a selector asks about style attributes";
    }
    const char* why_not_ = "";
    // Why restyle can't style `n` again by itself on a page with shadow trees (their
    // scopes are made only when the whole page is styled): it's in one, or it's slotted
    // into one (::slotted rules), or it's inside a host (styled from its slot). Null if
    // it can; a host in what's under it is found as it's walked (met_host_).
    static const char* shadowBar(const Node* n) {
        if (n->containingShadowRoot()) return "in a shadow tree";
        for (const Node* p = n; p; p = p->parent)
            if (p->shadow_root) return p == n ? "a shadow host to style" : "in a shadow host";
        return nullptr;
    }
    bool scopes_made_ = true;   // shadow_scopes_ made for this styling (not for restyle's)
    bool met_host_ = false;     // walk met a shadow host without them
    // `style_selectors`: whether one that asks about style attributes may be among the
    // rules (restyle then takes their changes as any other attribute's).
    // `hosts_ok`: a page with shadow trees too (restyle: it says no for what's in or
    // around one).
    static bool canStyleAgain(const StyledDocument& previous, const StyledDocument& now, bool style_selectors = false, bool hosts_ok = false) {
        if (!previous.reusable_ || (previous.has_hosts_ && !hosts_ok) || !previous.index_kept_ ||
            previous.media_.width != now.media_.width || previous.media_.height != now.media_.height || previous.forms_ != now.forms_)
            return false;
        // (A selector that asks for style attributes sees them from anywhere.)
        return style_selectors || !static_cast<const Cached*>(previous.index_kept_.get())->notes.style_selector_;
    }
    // False if it comes out that something else has changed.
    // No styles for n and what's in it (out of the page, or now in what isn't shown).
    void dropStyles(const Node* n) {
        std::vector<const Node*> todo{n};
        while (!todo.empty()) {
            const Node* e = todo.back();
            todo.pop_back();
            ++dbg_dropped_;
            out_.keys_.erase(e);
            out_.styles_.erase(e);
            out_.before_.erase(e);
            out_.after_.erase(e);
            out_.placeholder_.erase(e);
            out_.backdrop_.erase(e);
            out_.marker_.erase(e);
            out_.has_prints_.erase(e);
            todo.insert(todo.end(), e->children.begin(), e->children.end());
        }
    }
    // `attributes`: elements with other attributes changed, or the text in them: they and what's
    // in them too, and their later siblings (and what's in those) if a selector looks back.
    bool restyle(const std::vector<const Node*>& changed_in, const std::vector<const Node*>& attributes_in = {}) {
        // A selector asks about style attributes ([style*=none]): their changes are any
        // other attribute's (inven.co.kr's, restyled all of it twice a second).
        std::vector<const Node*> changed = changed_in, attributes = attributes_in;
        // What has something changed in it, or put in it (walk: what's hidden as before,
        // with nothing of these in it, has nothing styled in it either).
        for (const Node* n : attributes)
            for (const Node* p = n; p; p = p->parent)
                if (!changed_in_.insert(p).second) break;
        changes_known_ = true;
        if (style_selector_) {
            attributes.insert(attributes.end(), changed.begin(), changed.end());
            changed.clear();
        }
        if (out_.has_hosts_)
            for (const auto* list : {&changed, &attributes})
                for (const Node* n : *list)
                    if (const char* bar = shadowBar(n)) {
                        why_not_ = bar;
                        return false;
                    }
        std::unordered_set<const Node*> all(changed.begin(), changed.end());
        if (!attributes.empty()) {
            // A :has() whose anchors are told by their own tag, ID, class or attribute, or by
            // what it looks for being under them (now, or when they were last styled: those
            // have a print kept): those up from (or before) what changed are styled again,
            // and what's in them if they match otherwise. (youtube.com's `.x :has(>
            // .yt-icon-shape)` had the whole page styled again a dozen times a second.)
            // Any other :has() might match otherwise now anywhere.
            std::vector<const Node*> roots(attributes.begin(), attributes.end());
            if (uses_has_) {
                const bool by_args = !has_args_.empty();
                if (has_any_anchor_ || !has_host_anchors_.empty() ||
                    (by_args && (!previous_ || has_context_compounds_.size() > kMaxContextCompounds))) {
                    why_not_ = has_any_anchor_ ? ":has() with no anchor" : !has_host_anchors_.empty() ? ":host:has()" : ":has() told by what it looks for";
                    return false;
                }
                std::unordered_set<const Node*> looked;
                for (const Node* n : attributes)
                    for (const Node* x = n; x && x->isElement(); x = x->parent) {
                        if (!looked.insert(x).second) break;
                        const auto anchor = [&](const Node* e) {
                            return e->isElement() && (anchorIn(e, has_anchors_) || anchorIn(e, has_context_anchors_) ||
                                                      (by_args && (previous_->has_prints_.count(e) || argAnchor(e))));
                        };
                        if (anchor(x)) roots.push_back(x);
                        if (x->parent)
                            for (const Node* sib : x->parent->children) {
                                if (sib == x) break;
                                if (anchor(sib)) roots.push_back(sib);
                            }
                        if (roots.size() > 20000) { why_not_ = "too many"; return false; }
                    }
            }
            for (const Node* n : roots) {
                bool in_page = false;
                for (const Node* p = n; p; p = p->parent)
                    if (p == doc_.documentElement()) in_page = true;
                if (!in_page) {
                    dropStyles(n);   // taken out: no styles for it or what's in it
                    continue;
                }
                all.insert(n);
                if (!sibling_matters_ || !n->parent) continue;
                const auto& sibs = n->parent->children;
                for (auto it = std::find(sibs.begin(), sibs.end(), n); it != sibs.end(); ++it)
                    if ((*it)->isElement()) all.insert(*it);
                if (all.size() > 20000) { why_not_ = "too many"; return false; }
            }
        }
        // What's kept with nothing changed in it keeps what's in it too, unwalked (an element
        // put in daum.net's <body> had all its 3000 elements visited to find them kept, 10-30
        // ms): not where what's in it is keyed by more than it (fonts come, other rules, a
        // container's size), nor with styles copied over.
        static const bool no_skip = std::getenv("XWEB_NO_SKIP_KEPT") != nullptr;
        skip_kept_ = !no_skip && previous_ && index_kept_ == previous_->index_kept_ &&
                     previous_->media_.fonts == out_.media_.fonts;
        if (skip_kept_)
            for (const Node* n : all)
                for (const Node* p = n; p && p->isElement(); p = p->parent)
                    if (!on_path_.insert(p).second) break;
        bool same = true;
        for (const Node* n : all) {
            std::vector<const Node*> chain;
            bool inside = false, here = false;
            for (const Node* p = n; p; p = p->parent) {
                if (p != n && all.count(p)) inside = true;
                if (p == doc_.documentElement()) here = true;
                if (p->isElement()) chain.push_back(p);
            }
            // Done with the one it's inside of; or not in the page; or somewhere deep.
            if (inside || !here) continue;
            if (out_.has_hosts_)
                if (const char* bar = shadowBar(n)) {
                    why_not_ = bar;
                    return false;
                }
            if (chain.size() > kMaxStyledDepth) { why_not_ = "too deep"; return false; }
            std::reverse(chain.begin(), chain.end());
            ComputedStyle initial;
            const ComputedStyle* parent = &initial;
            uint64_t parent_key = 0, parent_full_key = 0;
            size_t pushed = 0;
            bool shown = true;
            for (size_t i = 0; i + 1 < chain.size(); ++i) {
                const size_t kept = dbg_kept_;
                const auto [style, key, children_key] = visit(chain[i], *parent, doc_p_, nullptr, parent_key, parent_full_key);
                if (dbg_kept_ == kept) {
                    while (pushed--) bloomPop();
                    why_not_ = "an ancestor's style changed";
                    return false;
                }
                if (style->display == Display::None && chain[i]->ns != Namespace::Svg) {
                    shown = false;
                    // (What's put in there, or was styled there before: not styled, as all
                    // of it styled afresh would have it.)
                    if (!attributes.empty()) dropStyles(n);
                    break;
                }
                if (!host_context_ && bloomCovers(chain[i])) {
                    bloomPush(chain[i]);
                    ++pushed;
                }
                parent = style;
                parent_key = children_key;
                parent_full_key = key;
            }
            if (shown && skip_kept_) {
                // Each out as it's walked, and in again as it's now (what's skipped stays).
                const size_t visited = dbg_visited_, erased = dbg_erased_, kept = dbg_kept_;
                erase_as_walked_ = true;
                walk(n, *parent, chain.size() - 1, doc_p_, nullptr, parent_key, parent_full_key);
                erase_as_walked_ = false;
                const size_t now = dbg_visited_ - visited;
                same = same && dbg_erased_ - erased == now && dbg_kept_ - kept == now;
            } else if (shown) {
                // All in it, out; and in again as it's now.
                size_t had = 0;
                std::vector<const Node*> todo{n};
                while (!todo.empty()) {
                    const Node* e = todo.back();
                    todo.pop_back();
                    if (out_.keys_.erase(e)) {
                        ++had;
                        out_.styles_.erase(e);
                        out_.before_.erase(e);
                        out_.after_.erase(e);
                        out_.placeholder_.erase(e);
                        out_.backdrop_.erase(e);
                        out_.marker_.erase(e);
                        out_.has_prints_.erase(e);
                    }
                    todo.insert(todo.end(), e->children.begin(), e->children.end());
                }
                const size_t keys = out_.keys_.size(), kept = dbg_kept_;
                walk(n, *parent, chain.size() - 1, doc_p_, nullptr, parent_key, parent_full_key);
                const size_t now = out_.keys_.size() - keys;
                same = same && now == had && dbg_kept_ - kept == now;
            }
            while (pushed--) bloomPop();
        }
        if (met_host_) {
            why_not_ = "a shadow host to style";
            return false;
        }
        // (Visited again, some of them more than once; or styled no more.)
        std::unordered_set<const Node*> seen;
        std::erase_if(out_.containers_, [&](const Node* c) {
            const auto st = out_.styles_.find(c);
            return st == out_.styles_.end() || !st->second->container_type || !seen.insert(c).second;
        });
        out_.all_kept_ = same;
        return true;
    }

    // The sheets changed (with `changed` and `attributes`, as restyle's): if only by ones
    // whose rules' subjects can be told (setLineage's salts), just the elements those rules
    // could be about styled again as well, the rest kept as they were, without walking the
    // whole page to find that out (a script putting in a <style> had all of daum.net's 3000
    // elements visited, 14 ms). False if that can't be done.
    bool restyleForSheets(const std::vector<const Node*>& changed, const std::vector<const Node*>& attributes) {
        static const bool off = std::getenv("XWEB_NO_SHEET_RESTYLE") != nullptr;
        if (off || !previous_ || out_.has_hosts_ || previous_->has_hosts_ || !previous_->index_kept_) return false;
        const auto& now = static_cast<const Cached*>(index_kept_.get())->salts;
        const auto& before = static_cast<const Cached*>(previous_->index_kept_.get())->salts;
        std::unordered_set<uint32_t> fresh;
        // (Both ways: the index may be one made before the last, its sheets back again.)
        for (const auto& [f, salt] : now)
            if (const auto it = before.find(f); it == before.end() || it->second != salt) fresh.insert(f);
        for (const auto& [f, salt] : before)
            if (!now.contains(f)) fresh.insert(f);
        // The rules of the sheets put in or taken out, to tell which of the elements with
        // what they ask for they really match (`.list li` salts every <li>: daum.net's
        // ticker had all 155 styled again, and all in them, 1700 elements). Not where a
        // rule's element can't be told by itself, nor for keyframes, a pseudo-element or a
        // @container: then every element with what they ask for.
        std::vector<const ComplexSelector*> rules;
        std::deque<ComplexSelector> heads;   // (rules' heads, where their element can't be told)
        bool precise = true;
        const bool frames_changed = fresh.count(featureHash('k', "animation")) != 0;
        {
            // The sheets between those the same at the start and at the end, as setLineage
            // has them (by where they are: two alike are one parsed sheet, and one of them
            // taken out is a change all the same).
            const std::vector<SheetUse>& a = static_cast<const Cached*>(previous_->index_kept_.get())->uses;
            const std::vector<SheetUse>& b = static_cast<const Cached*>(index_kept_.get())->uses;
            const auto same = [](const SheetUse& x, const SheetUse& y) {
                return x.sheet == y.sheet && x.origin == y.origin && x.to_ua == y.to_ua && x.url == y.url;
            };
            size_t front = 0, back = 0;
            while (front < a.size() && front < b.size() && same(a[front], b[front])) ++front;
            while (front + back < a.size() && front + back < b.size() && same(a[a.size() - 1 - back], b[b.size() - 1 - back])) ++back;
            const auto changed_in = [&](const std::vector<SheetUse>& uses, size_t i) { return i >= front && i + back < uses.size(); };
            // @keyframes put in or taken out: the rules, of any sheet, naming them too.
            std::unordered_set<std::string> frames;
            for (size_t i = front; i + back < b.size(); ++i)
                for (const css::KeyframesRule& k : b[i].sheet->keyframes) frames.insert(k.name);
            for (size_t i = front; i + back < a.size(); ++i)
                for (const css::KeyframesRule& k : a[i].sheet->keyframes) frames.insert(k.name);
            if (frames_changed && frames.empty()) precise = false;   // (can't be told what salted them)
            const auto take = [&](const SheetUse& u, bool naming) {
                for (const css::Rule& rule : u.sheet->rules) {
                    if (rule.declarations.empty() || (naming && !animatesBy(rule, frames))) continue;
                    if (!std::all_of(rule.media.begin(), rule.media.end(), [&](const Tokens& q) { return css::mediaMatches(q, out_.media_); })) continue;
                    if (!rule.containers.empty()) precise = false;
                    for (const ComplexSelector& sel : rule.selectors) {
                        if (sel.parts.empty()) continue;
                        // (A pseudo-element's, or a :has() above the element: its anchor's
                        // salted, and styled again with all in it.)
                        for (size_t i = 0; i < sel.parts.size(); ++i) {
                            if (i + 1 < sel.parts.size() && asksHas(sel.parts[i])) precise = false;
                            for (const SimpleSelector& x : sel.parts[i].simple)
                                if (x.kind == SimpleKind::PseudoElement) precise = false;
                        }
                        if (compoundFeature(sel.parts.back())) {
                            rules.push_back(&sel);
                            continue;
                        }
                        // Nothing to tell its element by (`.list > :first-child`): salted is
                        // one it's in (subjectsOf), which must then match up to there, and all
                        // in that is styled again.
                        size_t head = 0;
                        for (size_t i = sel.parts.size(); !head && i-- > 1;)
                            if ((sel.parts[i].combinator == Combinator::Descendant || sel.parts[i].combinator == Combinator::Child) &&
                                compoundFeature(sel.parts[i - 1]))
                                head = i;
                        if (!head) {
                            precise = false;
                            continue;
                        }
                        ComplexSelector& made = heads.emplace_back(sel);
                        made.parts.resize(head);
                        rules.push_back(&made);
                    }
                }
            };
            for (size_t i = 0; i < b.size(); ++i)
                if (changed_in(b, i)) take(b[i], false);
                else if (!frames.empty()) take(b[i], true);
            for (size_t i = front; i + back < a.size(); ++i) take(a[i], false);
            if (rules.size() > 2000) precise = false;
        }
        const auto matched = [&](const Node* el) {
            if (!precise) return true;
            if (frames_changed)   // (its style attribute may name them)
                if (const std::string* st = el->attr("style"); st && st->find("animation") != std::string::npos) return true;
            for (const ComplexSelector* sel : rules) {
                fuel_ = kSelectorFuel;
                if (matchComplex(el, *sel)) return true;
            }
            return false;
        };
        size_t candidates = 0;
        std::vector<const Node*> seeds;
        if (!fresh.empty()) {
            const auto has = [&](char kind, std::string_view text) { return fresh.count(featureHash(kind, text)) != 0; };
            const auto about = [&](const Node* el) {
                if (has('t', lower(el->name))) return true;
                for (const Attribute& a : el->attrs) {
                    if (has('a', lower(a.name))) return true;
                    if (a.name == "id" && has('i', a.value)) return true;
                    if (a.name == "style" && a.value.find("animation") != std::string::npos && has('k', "animation")) return true;
                    if (a.name != "class") continue;
                    const std::string_view list = a.value;
                    for (size_t i = 0; i < list.size();) {
                        while (i < list.size() && isWsChar(list[i])) ++i;
                        const size_t b = i;
                        while (i < list.size() && !isWsChar(list[i])) ++i;
                        if (i > b && has('c', list.substr(b, i - b))) return true;
                    }
                }
                return false;
            };
            const Node* root = doc_.documentElement();
            if (!root) return false;
            std::vector<const Node*> todo{root};
            while (!todo.empty()) {
                const Node* e = todo.back();
                todo.pop_back();
                if (about(e)) {
                    ++candidates;
                    if (matched(e)) {
                        seeds.push_back(e);
                        if (seeds.size() > 20000) return false;
                        continue;   // (what's in it is styled again with it)
                    }
                }
                for (const Node* c : e->children)
                    if (c->isElement()) todo.push_back(c);
            }
        }
        const StyledDocument& previous = *previous_;
        out_.styles_ = previous.styles_;
        out_.font_users_ = previous.font_users_;
        out_.before_ = previous.before_;
        out_.after_ = previous.after_;
        out_.placeholder_ = previous.placeholder_;
        out_.backdrop_ = previous.backdrop_;
        out_.marker_ = previous.marker_;
        out_.keys_ = previous.keys_;
        out_.has_prints_ = previous.has_prints_;
        out_.uses_counters_ = previous.uses_counters_;
        out_.containers_ = previous.containers_;
        moveKept();
        const auto t0 = std::chrono::steady_clock::now();
        const size_t matches = seeds.size();
        seeds.insert(seeds.end(), attributes.begin(), attributes.end());
        if (!restyle(changed, seeds)) {
            static const bool dbg = std::getenv("XWEB_DEBUG_RESTYLE") != nullptr;
            if (dbg) std::fprintf(stderr, "[restyle] sheets not in part: %s\n", why_not_);
            return false;
        }
        out_.states_matter_ = previous.states_matter_ || state_any_ || !state_anchors_.empty();
        static const bool dbg = std::getenv("XWEB_DEBUG_RESTYLE") != nullptr;
        if (dbg)
            std::fprintf(stderr, "[restyle] sheets in part: %zu features, %zu of %zu matched%s, %zu styled, %zu kept, %.1f ms\n", fresh.size(), matches, candidates, precise ? "" : " (all)", dbg_visited_,
                         dbg_kept_, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
    }

    // Only `target` and its ancestors, as run() would style them (for a script's question
    // about one element's style, not the whole page's 9000). False if it isn't shown
    // takes more (a shadow tree or a slot) or isn't styled (too deep, or in display: none):
    // a full run then.
    bool runChain(const Node* target, const std::vector<const Node*>* changed = nullptr) {
        // Up the composed tree: from a shadow tree to its host, from what's slotted to its slot.
        struct Link {
            const Node* el;
            const Node* slot;   // it's in
        };
        std::vector<Link> chain;
        std::vector<const Node*> assigned;
        for (const Node* n = target; n && n->type != NodeType::Document;) {
            if (!n->isElement() || chain.size() > kMaxStyledDepth || !n->parent) return false;
            const Node* up = n->parent;
            const Node* slot = nullptr;
            if (up->shadow_host) {
                up = up->shadow_host;
            } else if (up->shadow_root) {
                slot = slotOf(n, up->shadow_root);
                if (!slot) return false;   // not shown
                up = slot;
            } else if (up->isHtml("slot") && up->containingShadowRoot()) {
                assigned.clear();
                assignedNodes(up, assigned);
                if (!assigned.empty()) return false;   // what it'd show if nothing were
            }
            chain.push_back({n, slot});
            n = up;
        }
        if (chain.empty() || chain.back().el != doc_.documentElement()) return false;
        std::reverse(chain.begin(), chain.end());
        ComputedStyle initial;
        const ComputedStyle* parent = &initial;
        uint64_t parent_key = 0, parent_full_key = 0;
        size_t pushed = 0;
        bool ok = true;
        // Only style attributes changed, of these: the ancestors above the first of them
        // styled as they were (a script setting a slide's width then asking the next slide's
        // margin, Swiper's way, had the whole chain matched again each time: 20 ms a question
        // on gsshop.com, its page all but frozen).
        size_t reuse_until = 0;
        // A selector asking about a style attribute where it isn't the subject may change
        // others with it: what's in it ([style] .x: below, as matched here anyway), what
        // follows it (~, +: its later siblings), and what :has() it (the anchors above it,
        // as restyle finds them). Those aren't taken either.
        if (changed && previous_) {
            const bool context = previous_->asks_style_ && style_in_context_;
            const bool unanchored = uses_has_ && (has_any_anchor_ || !has_args_.empty() || !has_host_anchors_.empty());
            if (!(context && unanchored)) {
                std::unordered_set<const Node*> affected(changed->begin(), changed->end());
                if (context) {
                    const auto anchor = [&](const Node* e) { return e->isElement() && (anchorIn(e, has_anchors_) || anchorIn(e, has_context_anchors_)); };
                    for (const Node* x0 : *changed) {
                        if (sibling_matters_ && x0->parent) {
                            bool after = false;
                            for (const Node* sib : x0->parent->children) {
                                if (after) affected.insert(sib);
                                if (sib == x0) after = true;
                            }
                        }
                        if (!uses_has_) continue;
                        for (const Node* x = x0; x && x->isElement(); x = x->parent) {
                            if (anchor(x)) affected.insert(x);
                            if (x->parent)
                                for (const Node* sib : x->parent->children) {
                                    if (sib == x) break;
                                    if (anchor(sib)) affected.insert(sib);
                                }
                        }
                    }
                }
                reuse_until = chain.size() - 1;   // (never the target itself)
                for (size_t i = 0; i < chain.size(); ++i)
                    if (affected.count(chain[i].el)) {
                        reuse_until = std::min(reuse_until, i);
                        break;
                    }
            }
        }
        for (size_t i = 0; i < chain.size(); ++i) {
            const Node* el = chain[i].el;
            const Scope* scope = scopeFor(el);
            if (i < reuse_until && scope == doc_p_ && !chain[i].slot && !chain[i + 1].slot) {
                const auto st = previous_->styles_.find(el);
                if (st != previous_->styles_.end() && st->second) {
                    const ComputedStyle* style = st->second;
                    style = moved(style);
                    out_.styles_[el] = style;
                    if (style->display == Display::None && el->ns != Namespace::Svg) {
                        ok = false;
                        break;
                    }
                    if (chain[i + 1].el->parent == el && !host_context_ && bloomCovers(el)) {
                        bloomPush(el);
                        ++pushed;
                    }
                    parent = style;
                    parent_key = 0;   // (no sharing keyed by it)
                    const auto k = previous_->keys_.find(el);
                    parent_full_key = k != previous_->keys_.end() ? k->second : 0;
                    continue;
                }
                reuse_until = 0;   // (not there: matched from here on)
            }
            const auto [style, key, children_key] = visit(el, *parent, scope, chain[i].slot, parent_key, parent_full_key);
            if (el != target && style->display == Display::None && el->ns != Namespace::Svg) {
                ok = false;
                break;
            }
            if (el != target && scope == doc_p_ && !chain[i].slot && !chain[i + 1].slot && chain[i + 1].el->parent == el && !host_context_ && bloomCovers(el)) {
                bloomPush(el);
                ++pushed;
            }
            parent = style;
            parent_key = children_key;
            parent_full_key = key;
        }
        while (pushed--) bloomPop();
        return ok;
    }

    static const Node* slotOf(const Node* n, const Node* shadow_root) {
        std::vector<const Node*> todo{shadow_root}, assigned;
        while (!todo.empty()) {
            const Node* s = todo.back();
            todo.pop_back();
            if (s->isHtml("slot")) {
                assigned.clear();
                assignedNodes(s, assigned);
                if (std::find(assigned.begin(), assigned.end(), n) != assigned.end()) return s;
            }
            todo.insert(todo.end(), s->children.rbegin(), s->children.rend());
        }
        return nullptr;
    }

    void run() {
        const Node* root = doc_.documentElement();
        if (!root) return;
        ComputedStyle initial;
        std::vector<const Node*> stack;
        const auto t0 = std::chrono::steady_clock::now();
        walk(root, initial, 0, doc_p_, nullptr);
        out_.states_matter_ = state_any_ || !state_anchors_.empty();
        out_.all_kept_ = previous_ && dbg_kept_ == out_.keys_.size() && previous_->keys_.size() == out_.keys_.size();
        static const bool dbg = std::getenv("XWEB_DEBUG_RESTYLE") != nullptr;
        if (dbg)
            std::fprintf(stderr, "[restyle] %zu elements, %zu kept, %zu shared, %.0f ms; previous %d context %d%s\n", out_.keys_.size(), dbg_kept_, dbg_shared_,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), previous_ != nullptr,
                         has_context_, dbg_why_);
    }
    const char* dbg_why_ = "";   // why nothing could be kept (XWEB_DEBUG_RESTYLE)
    size_t dbg_kept_ = 0, dbg_roots_ = 0, dbg_shared_ = 0, dbg_visited_ = 0, dbg_erased_ = 0, dbg_skipped_ = 0;
    std::map<std::string, int> dbg_names_;
    size_t dbg_under_ = 0, dbg_forgot_ = 0, dbg_dropped_ = 0;
    bool under_cleared_ = false;   // the summaries were all forgotten for this restyle (withStyleAttributes)
    // restyle(): kept elements with nothing changed in them left unwalked (on_path_: those
    // with something that changed in them, or that changed).
    bool skip_kept_ = false, erase_as_walked_ = false;
    std::unordered_set<const Node*> on_path_;
    std::unordered_set<const Node*> changed_in_;   // restyle: each element with an attribute changed, or put in, and what it's in
    bool changes_known_ = false;

private:
    // A script's sheet: its text's looked up by where it is, not by what it is.
    void addSheet(const SheetText& text, Origin origin, const std::string& url = {}) {
        static std::mutex mutex;
        static std::unordered_map<const std::string*, std::tuple<SheetText, std::string, std::shared_ptr<const css::Stylesheet>>> cache;
        std::shared_ptr<const css::Stylesheet> parsed;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (const auto it = cache.find(text.get()); it != cache.end() && std::get<1>(it->second) == url) parsed = std::get<2>(it->second);
        }
        if (!parsed) {
            parsed = parsedSheet(*text, url);
            std::lock_guard<std::mutex> lock(mutex);
            if (cache.size() >= 20'000) cache.clear();
            cache[text.get()] = {text, url, parsed};   // (kept, so that its address stays its own)
        }
        addParsed(std::move(parsed), origin, 0, url);
    }

    // `url` is where the sheet came from: its @imports are relative to that. `who`: the
    // <style> it's the text of (null: a linked sheet's, known by its url).
    void addSheet(std::string_view text, Origin origin, int depth, const std::string& url = {}, const void* who = nullptr) {
        // (The browser's own, with neither: by where their text is, which stays put.)
        if (!who && url.empty()) who = text.data();
        addParsed(depth == 0 ? sheetOf(who, text, url) : parsedSheet(text, url), origin, depth, url);
    }
    void addParsed(std::shared_ptr<const css::Stylesheet> parsed, Origin origin, int depth, const std::string& url) {
        const css::Stylesheet& sheet = *parsed;
        if (loader_ && depth < kMaxImportDepth) {
            for (size_t n = 0; n < sheet.imports.size(); ++n) {
                const std::string& ref = sheet.imports[n];
                // Only those whose media query list matches.
                if (n < sheet.import_media.size() && !sheet.import_media[n].empty() && !css::mediaMatches(sheet.import_media[n], out_.media_)) continue;
                if (++import_count_ > kMaxImports) break;
                const std::string target = resolveUrl(url, ref);
                addSheet(loader_(target), origin, depth + 1, target);
            }
        }
        if (recording_) uses_.push_back({std::move(parsed), origin, url, to_ua_});
        else applySheet(std::move(parsed), origin, url);
    }

    // Every @layer's place, all the sheets' names first: in the order they're first
    // named, each layer's sublayers before its own rules (rescript-lang.org's
    // utilities.components under the utilities layer's own .text-gray-60).
    void rankLayers() {
        layer_ranks_.clear();
        std::vector<std::string> roots;
        std::unordered_map<std::string, std::vector<std::string>> kids;
        std::unordered_set<std::string> seen;
        const std::function<void(const std::string&)> name = [&](const std::string& full) {
            if (seen.count(full) || seen.size() >= 4000) return;
            const size_t dot = full.rfind('.');
            if (dot != std::string::npos) name(full.substr(0, dot));   // (its parent first)
            if (!seen.insert(full).second) return;
            if (dot == std::string::npos) roots.push_back(full);
            else kids[full.substr(0, dot)].push_back(full);
        };
        for (const SheetUse& use : uses_)
            for (const std::string& n : use.sheet->layer_names) name(n);
        uint16_t next = 0;
        const std::function<void(const std::string&, int)> place = [&](const std::string& n, int depth) {
            if (depth < 64)
                if (const auto it = kids.find(n); it != kids.end())
                    for (const std::string& k : it->second) place(k, depth + 1);
            layer_ranks_.emplace(n, static_cast<uint16_t>(std::min<int>(++next, 4000)));
        };
        for (const std::string& r : roots) place(r, 0);
    }

    // A sheet's font faces taken, and its rules indexed into target_.
    void applySheet(std::shared_ptr<const css::Stylesheet> parsed, Origin origin, const std::string& url) {
        const css::Stylesheet& sheet = *parsed;
        for (const css::FontFaceRule& rule : sheet.font_faces) {
            if (out_.font_faces_.size() >= kMaxFontFaces) break;
            if (!std::all_of(rule.media.begin(), rule.media.end(), [&](const Tokens& q) { return css::mediaMatches(q, out_.media_); })) continue;
            if (auto face = webFontFrom(rule, url)) out_.font_faces_.push_back(std::move(*face));
        }
        for (const css::PropertyRule& k : sheet.properties) properties_[k.name] = &k;
        for (const css::KeyframesRule& k : sheet.keyframes)
            if (std::all_of(k.media.begin(), k.media.end(), [&](const Tokens& q) { return css::mediaMatches(q, out_.media_); })) keyframes_[k.name] = &k;
        const css::Stylesheet& kept = sheet;
        // Its layers' places in the document's order (by when each is first named).
        sheet_layer_ranks_.clear();
        for (const std::string& name : sheet.layer_names) {
            const auto [it, fresh] = layer_ranks_.try_emplace(name, static_cast<uint16_t>(std::min<size_t>(layer_ranks_.size() + 1, 4000)));
            sheet_layer_ranks_.push_back(it->second);
        }
        sheets_.push_back(std::move(parsed));
        for (const css::Rule& rule : kept.rules) {
            const bool applies = std::all_of(rule.media.begin(), rule.media.end(), [&](const Tokens& q) {
                return css::mediaMatches(q, out_.media_);
            });
            if (!applies) continue;
            for (const ComplexSelector& sel : rule.selectors) {
                if (sel.parts.empty()) continue;
                noteHasAnchors(sel);
                if (!style_selector_) style_selector_ = asksForStyleAttribute(sel);
                if (style_selector_ && asksStyleInContext(sel)) {
                    style_in_context_ = true;
                    noteStyleContext(sel);
                }
                if (!sibling_matters_) sibling_matters_ = looksAtSiblings(sel);
                noteAttributes(sel);
                noteContext(sel);
                noteFollowing(sel);
                notePreceding(sel);
                noteSiblingContext(sel);
                noteStates(sel);
                index(sel, rule, origin);
            }
            for (const Declaration& d : rule.declarations) {
                if (keyword(d.value) == "inherit") {
                    inherit_used_.insert(d.name);
                    // Which elements: by the subjects' first tag, ID, class or attribute.
                    for (const ComplexSelector& sel : rule.selectors) {
                        const std::optional<uint32_t> a = sel.parts.empty() ? std::nullopt : compoundAnchor(sel.parts.back());
                        if (a) inherit_anchors_[d.name].insert(*a);
                        else inherit_any_.insert(d.name);
                    }
                }
                if (!attr_function_) noteAttrFunctions(d.value);
            }
        }
    }

    // The attributes a value's attr()s read: an element's own, and its children's by what
    // they inherit of it. (11st.co.kr's sheet has one, `#debug:target .x:before { content:
    // attr(data-type) }`: with every attribute taken to matter for it, each class its
    // carousels put on theirs restyled all 1000-1500 elements in them.)
    void noteAttrFunctions(const std::vector<Token>& value) {
        for (size_t i = 0; i < value.size(); ++i) {
            if (value[i].type != TokenType::Function || lower(value[i].text) != "attr") continue;
            size_t j = i + 1;
            while (j < value.size() && value[j].type == TokenType::Whitespace) ++j;
            // (attr(ns|name), attr(var(--x)): not told.)
            if (j >= value.size() || value[j].type != TokenType::Ident ||
                (j + 1 < value.size() && value[j + 1].type == TokenType::Delim)) {
                attr_function_ = true;
                return;
            }
            const std::string name = lower(value[j].text);
            if (name == "class") context_class_any_ = true;
            attr_names_.insert(name);
            context_attrs_.insert(name);
        }
    }

    // A rule for ::-webkit-scrollbar, as one for the box itself that says which of its bars
    // are to be seen. None if it says nothing of that (its colours aren't used).
    static std::shared_ptr<const ScopeRules::Made> barRule(const ComplexSelector& sel, const css::Rule& rule) {
        auto made = std::make_shared<ScopeRules::Made>();
        const auto add = [&](const char* text, bool important) {
            for (Declaration& d : css::parseDeclarations(text)) {
                d.important = important;
                made->rule.declarations.push_back(std::move(d));
            }
        };
        for (const Declaration& d : rule.declarations) {
            size_t i = 0;
            while (i < d.value.size() && d.value[i].type == TokenType::Whitespace) ++i;
            if (i >= d.value.size()) continue;
            const Token& t = d.value[i];
            if (d.name == "display") add(keyword(d.value) == "none" ? "-fbx-bars: none" : "-fbx-bars: both", d.important);
            else if (d.name == "width" || d.name == "height") {
                if (t.type != TokenType::Number && t.type != TokenType::Dimension && t.type != TokenType::Percentage) continue;
                const bool none = t.number == 0;
                add(d.name == "width" ? (none ? "-fbx-bar-down: none" : "-fbx-bar-down: seen") : (none ? "-fbx-bar-across: none" : "-fbx-bar-across: seen"), d.important);
            }
        }
        if (made->rule.declarations.empty()) return nullptr;
        made->rule.media = rule.media;
        made->rule.containers = rule.containers;
        made->rule.layer = rule.layer;
        made->selector = sel;
        std::erase_if(made->selector.parts.back().simple, [](const SimpleSelector& x) { return x.kind == SimpleKind::PseudoElement; });
        return made;
    }

    void index(const ComplexSelector& sel, const css::Rule& rule, Origin origin) {
        const CompoundSelector& last = sel.parts.back();
        Buckets* buckets = &target_->normal;
        for (const SimpleSelector& s : last.simple) {
            if (s.kind != SimpleKind::PseudoElement) continue;
            if (s.name == "before") buckets = &target_->before;
            else if (s.name == "after") buckets = &target_->after;
            else if (s.name == "placeholder") buckets = &target_->placeholder;
            else if (s.name == "backdrop") buckets = &target_->backdrop;
            else if (s.name == "marker") buckets = &target_->marker;
            else if (s.name == "-webkit-scrollbar") {
                if (std::ranges::count(last.simple, SimpleKind::PseudoElement, &SimpleSelector::kind) != 1) return;
                if (auto made = barRule(sel, rule)) {
                    target_->made.push_back(std::move(made));
                    index(target_->made.back()->selector, target_->made.back()->rule, origin);
                }
                return;
            }
            else if (s.name == "slotted" && target_host_) {
                SlottedRule r{sel, &s, &rule, origin, ++order_};
                auto& simple = r.slot_side.parts.back().simple;
                simple.erase(std::remove_if(simple.begin(), simple.end(), [](const SimpleSelector& x) {
                    return x.kind == SimpleKind::PseudoElement && x.name == "slotted";
                }), simple.end());
                target_->slotted.push_back(std::move(r));
                target_->slotted.back().slotted = nullptr;
                for (const SimpleSelector& x : last.simple)
                    if (x.kind == SimpleKind::PseudoElement && x.name == "slotted") target_->slotted.back().slotted = &x;
                return;
            } else if (s.name == "part") {
                PartRule r{sel, {}, &rule, origin, ++order_};
                std::string_view names = s.value;
                while (!names.empty()) {
                    const size_t sp = names.find(' ');
                    r.names.emplace_back(names.substr(0, sp));
                    names = sp == std::string_view::npos ? std::string_view{} : names.substr(sp + 1);
                }
                auto& simple = r.host_side.parts.back().simple;
                simple.erase(std::remove_if(simple.begin(), simple.end(), [](const SimpleSelector& x) {
                    return x.kind == SimpleKind::PseudoElement;
                }), simple.end());
                target_->parts.push_back(std::move(r));
                return;
            } else {
                return;   // ::selection, ::first-line and so on: nothing to style yet
            }
        }
        IndexedSelector entry{&sel, &rule, origin, ++order_};
        if (rule.layer && rule.layer <= sheet_layer_ranks_.size()) entry.layer = sheet_layer_ranks_[rule.layer - 1];
        setAncestorHashes(entry);
        if (target_host_ && buckets == &target_->normal)
            for (const SimpleSelector& s : last.simple)
                if (s.kind == SimpleKind::PseudoClass && (s.name == "host" || s.name == "host-context")) {
                    target_->host.push_back(entry);
                    return;
                }
        for (const SimpleSelector& s : last.simple) {
            if (s.kind == SimpleKind::Id) { buckets->by_id[s.name].push_back(entry); return; }
        }
        // By the class fewest rules are under yet: `.dir.x` with all the `.dir`s would be
        // tried on every element that has one.
        std::vector<IndexedSelector>* least = nullptr;
        for (const SimpleSelector& s : last.simple)
            if (s.kind == SimpleKind::Class) {
                std::vector<IndexedSelector>& b = buckets->by_class[s.name];
                if (!least || b.size() < least->size()) least = &b;
            }
        if (least) { least->push_back(entry); return; }
        for (const SimpleSelector& s : last.simple) {
            if (s.kind == SimpleKind::Type) { buckets->by_type[s.name].push_back(entry); return; }
        }
        buckets->universal.push_back(entry);
    }

    // A tree's <style> and <link rel=stylesheet>, into target_ (not into shadow trees:
    // they aren't children).
    void collectSheets(const Node* root) {
        std::vector<const Node*> todo{root};
        while (!todo.empty()) {
            const Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("style") || (n->ns == Namespace::Svg && n->name == "style")) {
                const std::string* media = n->attr("media");
                if (!media || css::mediaMatches(*mediaTokens(*media), out_.media_)) {
                    // (Its one text node's, as it is, when it has one: not copied.)
                    if (n->own_rules) {}   // (all in adopted_css)
                    else if (n->children.size() == 1 && n->children[0]->type == NodeType::Text) addSheet(n->children[0]->data, Origin::Author, 0, {}, n);
                    else addSheet(n->textContent(), Origin::Author, 0, {}, n);
                    // Rules a script put in its sheet (CSS-in-JS libraries do it this way).
                    for (const auto& css : n->rare().adopted_css) addSheet(css, Origin::Author);
                }
            } else if (n->isHtml("link") && loader_) {
                const std::string* rel = n->attr("rel");
                const std::string* href = n->attr("href");
                if (rel && href && hasWord(lower(*rel), "stylesheet") && !hasWord(lower(*rel), "alternate")) {
                    const std::string* media = n->attr("media");
                    if (!media || css::mediaMatches(*mediaTokens(*media), out_.media_)) {
                        if (!n->own_rules) addSheet(loader_(*href), Origin::Author, 0, *href);
                        for (const auto& css : n->rare().adopted_css) addSheet(css, Origin::Author, *href);
                    }
                } else if (rel && href && hasWord(lower(*rel), "preload")) {
                    // A style preloaded, not yet applied: fetched all the same, for its
                    // "load" (React waits on a script's preload before it shows a part
                    // that needs it: toss.im).
                    const std::string* as = n->attr("as");
                    if (as && lower(*as) == "style") (void)loader_(*href);
                }
            }
            if (n->shadow_root) hosts_.push_back(n);   // its scope made next (collectShadowScopes)
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
    }

    // Every shadow root's scope, its sheets and its adopted ones: the hosts the walk for
    // sheets found, and those inside their shadow trees as theirs are walked.
    void collectShadowScopes() {
        for (size_t i = 0; i < hosts_.size() && i < 10'000; ++i) {
            const Node* n = hosts_[i];
            auto scope = std::make_unique<Scope>();
            scope->host_el = n;
            scope->ident = reinterpret_cast<uintptr_t>(n) * 0x9E3779B97F4A7C15ull + 1;
            recording_ = true;
            uses_.clear();
            collectSheets(n->shadow_root);
            for (const auto& css : n->shadow_root->rare().adopted_css) addSheet(css, Origin::Author);
            recording_ = false;
            for (const SheetUse& use : uses_) scope->ident = (scope->ident ^ reinterpret_cast<uintptr_t>(use.sheet.get())) * 0x100000001B3ull + 0x9E37;
            const ShadowRules* made = shadowRules(n);
            if (notes_added_.insert(made).second) {
                add(made->notes);
                for (const WebFontFace& f : made->fonts)
                    if (out_.font_faces_.size() < kMaxFontFaces) out_.font_faces_.push_back(f);
            }
            scope->rules = made->rules;
            (*shadow_scopes_)[n->shadow_root] = std::move(scope);
        }
        uses_.clear();
    }

    // A shadow tree's rules (uses_, of a host of that tag), indexed: those made before for
    // the same sheets, this time or an earlier one. (microsoft.com's 150 shadow roots adopt
    // a few dozen sheets, again at each of its scripts' questions about a style.)
    struct ShadowRules {
        std::vector<SheetUse> uses;
        std::string tag;
        float width = 0, height = 0;
        std::shared_ptr<const ScopeRules> rules;
        Notes notes;
        std::vector<WebFontFace> fonts;
    };
    const ShadowRules* shadowRules(const Node* host) {
        static std::mutex mutex;
        static std::unordered_map<uint64_t, std::shared_ptr<const ShadowRules>> cache;
        const std::string tag = lower(host->name);
        uint64_t key = std::hash<std::string>{}(tag);
        for (const SheetUse& use : uses_) key = (key ^ reinterpret_cast<uintptr_t>(use.sheet.get())) * 0x9E3779B97F4A7C15ull + (key >> 29);
        const float w = out_.media_.width, h = out_.media_.height;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (const auto it = cache.find(key); it != cache.end()) {
                const ShadowRules& c = *it->second;
                bool same = c.tag == tag && c.width == w && c.height == h && c.uses.size() == uses_.size();
                for (size_t i = 0; same && i < uses_.size(); ++i) same = c.uses[i].sheet == uses_[i].sheet && c.uses[i].url == uses_[i].url;
                if (same) {
                    shadow_rules_.push_back(it->second);
                    return it->second.get();
                }
            }
        }
        auto made = std::make_shared<ShadowRules>();
        auto rules = std::make_shared<ScopeRules>();
        // (Noted apart from the rest of the page's, to be noted again without the work.)
        Notes page;
        std::swap(page, static_cast<Notes&>(*this));
        std::vector<WebFontFace> fonts;
        fonts.swap(out_.font_faces_);
        target_ = rules.get();
        target_host_ = host;
        for (const SheetUse& use : uses_) applySheet(use.sheet, use.origin, use.url);
        target_ = nullptr;
        target_host_ = nullptr;
        fonts.swap(out_.font_faces_);
        std::swap(page, static_cast<Notes&>(*this));
        made->uses = uses_;
        made->tag = tag;
        made->width = w;
        made->height = h;
        made->rules = std::move(rules);
        made->notes = std::move(page);
        made->fonts = std::move(fonts);
        shadow_rules_.push_back(made);
        std::lock_guard<std::mutex> lock(mutex);
        if (cache.size() >= 1024) cache.clear();
        cache[key] = made;
        return made.get();
    }

    const Scope* scopeFor(const Node* el) const {
        if (const Node* root = el->containingShadowRoot()) {
            const auto it = shadow_scopes_->find(root);
            if (it != shadow_scopes_->end()) return it->second.get();
        }
        return doc_p_;
    }

    struct SiblingInfo {
        const Node* prev = nullptr;
        const Node* next = nullptr;
        int index = 0;      // 1-based among element siblings
        int count = 0;
    };

    // An element's place among its element siblings, worked out for all its parent's
    // children the first time one is asked about: most elements never are (only
    // sibling combinators and :nth-child and the like ask), and doing every element
    // each restyle cost more than matching.
    // (In the element's cache, not a hash table by node: matching asked it of every
    // element for each pseudo-class, a tenth of matching.)
    SiblingInfo sib(const Node* el) {
        const auto of = [](const ElementCache& c) { return SiblingInfo{c.prev_sibling, c.next_sibling, c.sibling_index, c.sibling_count}; };
        if (const ElementCache& c = cache(el); c.have & kHaveSiblings) return of(c);
        const Node* n = el->parent;
        if (!n) return {};
        const Node* prev = nullptr;
        int index = 0;
        for (const Node* c : n->children) {
            if (!c->isElement()) continue;
            if (prev) cache(prev).next_sibling = c;
            ElementCache& e = cache(c);   // (after cache(prev): a reference good until the next made)
            e.prev_sibling = prev;
            e.next_sibling = nullptr;
            e.sibling_index = ++index;
            e.have |= kHaveSiblings;
            prev = c;
        }
        for (const Node* c : n->children)
            if (c->isElement()) cache(c).sibling_count = index;
        const ElementCache& c = cache(el);
        return c.have & kHaveSiblings ? of(c) : SiblingInfo{};
    }

    // ── Matching ──────────────────────────────────────────────────────────────

    // An element's classes, hashed, and a filter of them: it's asked about each of them by
    // many rules (airbnb.com's have forty each, and looking through the attribute's text
    // each time was three quarters of styling it).
    struct ClassList {
        const Node* node = nullptr;
        const std::string* text = nullptr;
        uint64_t filter = 0;
        std::vector<std::pair<uint32_t, std::string_view>> words;
    };
    std::array<ClassList, 256> class_lists_;
    bool hasClass(const Node* el, const SimpleSelector& s) {
        ClassList& l = class_lists_[(reinterpret_cast<uintptr_t>(el) >> 5) * 0x9E3779B97F4A7C15ull >> 56];
        if (l.node != el) {
            l.node = el;
            l.text = el->attr("class");
            l.filter = 0;
            l.words.clear();
            if (l.text) {
                const std::string_view list = *l.text;
                for (size_t i = 0; i < list.size();) {
                    while (i < list.size() && isWsChar(list[i])) ++i;
                    const size_t b = i;
                    while (i < list.size() && !isWsChar(list[i])) ++i;
                    if (i == b) continue;
                    const uint32_t h = featureHash('c', list.substr(b, i - b));
                    l.words.emplace_back(h, list.substr(b, i - b));
                    l.filter |= 1ull << (h >> 26);
                }
            }
        }
        if (!l.text) return false;
        if (!s.name_hash) s.name_hash = featureHash('c', s.name);
        if (!(l.filter >> (s.name_hash >> 26) & 1)) return false;
        for (const auto& [h, word] : l.words)
            if (h == s.name_hash && word == s.name) return true;
        return false;
    }

    bool matchSimple(const Node* el, const SimpleSelector& s) {
        switch (s.kind) {
            case SimpleKind::Universal: return true;
            case SimpleKind::Type: return el->name == s.name || (el->ns != Namespace::Html && lower(el->name) == s.name);
            case SimpleKind::Id: {
                const std::string* v = el->attr("id");
                return v && *v == s.name;
            }
            case SimpleKind::Class: return hasClass(el, s);
            case SimpleKind::Attribute: return matchAttribute(el, s);
            case SimpleKind::PseudoClass: return matchPseudo(el, s);
            case SimpleKind::PseudoElement: return true;   // the bucket it's in decides
        }
        return false;
    }

    static bool matchAttribute(const Node* el, const SimpleSelector& s) {
        const std::string* found = el->attr(s.name);
        if (!found) return false;
        if (s.op == AttrOp::Exists) return true;
        // (Copied only to fold case.)
        std::string have_folded, want_folded;
        std::string_view have = *found, want = s.value;
        if (s.case_insensitive || s.name == "type") {
            have_folded = lower(have);
            want_folded = lower(want);
            have = have_folded;
            want = want_folded;
        }
        switch (s.op) {
            case AttrOp::Equals: return have == want;
            case AttrOp::Includes: return !want.empty() && hasWord(have, want);
            case AttrOp::DashMatch: return have == want || (have.size() > want.size() && have.starts_with(want) && have[want.size()] == '-');
            case AttrOp::Prefix: return !want.empty() && have.starts_with(want);
            case AttrOp::Suffix: return !want.empty() && have.ends_with(want);
            case AttrOp::Substring: return !want.empty() && have.find(want) != std::string_view::npos;
            case AttrOp::Exists: return true;
        }
        return false;
    }

    static bool nthMatches(int a, int b, int index) {
        if (a == 0) return index == b;
        const int diff = index - b;
        return diff % a == 0 && diff / a >= 0;
    }

    bool matchPseudo(const Node* el, const SimpleSelector& s) {
        const Word n = s.name;   // (compared by length first: Word)
        // Its place among its siblings only for what asks (sib(): from the element's cache).
        if (n == "not") {
            for (const ComplexSelector& a : s.args)
                if (matchComplex(el, a)) return false;
            return true;
        }
        if (n == "is" || n == "where") {
            for (const ComplexSelector& a : s.args)
                if (matchComplex(el, a)) return true;
            return false;
        }
        if (n == css::kHasAnchor) return el == has_anchor_;
        if (n == "has") {
            if (in_host_arg_) return false;   // :host(:has(...)) never matches, as in Chromium
            // :host:has(...) is of what's in the host's shadow tree.
            const bool of_host = el == host_context_ && el->shadow_root;
            // Each selector relative to this element: looked for among its descendants, or
            // (led by + or ~) its later siblings and theirs.
            const Node* saved = has_anchor_;
            has_anchor_ = el;
            bool hit = false;
            for (const ComplexSelector& a : s.args) {
                if (a.parts.size() < 2 || hit) continue;
                const bool siblings = a.parts[1].combinator == Combinator::NextSibling || a.parts[1].combinator == Combinator::SubsequentSibling;
                // Ending in an ID (`:has(#cart)`, `:has(.x > #cart)`): the elements with it,
                // from the document's index, those under this one — not every element under
                // it walked for every anchor (GS Shop's body:has(#...) rules were each a walk
                // of the page).
                if (!siblings && !of_host) {
                    if (const std::string* id = lastId(a)) {
                        for (const Node* c : elementsWithId(*id)) {
                            if (fuel_-- <= 0) break;
                            bool under = false;
                            for (const Node* p = c->parent; p && !under; p = p->parent) under = p == el;
                            if (under && matchComplex(c, a)) {
                                hit = true;
                                break;
                            }
                        }
                        continue;
                    }
                    // `:has(> .x)`: its children only.
                    if (a.parts.size() == 2 && a.parts[1].combinator == Combinator::Child) {
                        for (const Node* c : el->children) {
                            if (hit || fuel_-- <= 0) break;
                            hit = c->isElement() && matchComplex(c, a);
                        }
                        continue;
                    }
                    // Ending in a class or a tag: only where there's one with it (youtube.com's
                    // 22 :has()s asked of each ancestor of what changed walked its page 1200
                    // times a restyle, 18 ms).
                    if (const uint32_t end = endOf(a); end && has_ends_.count(end)) {
                        const uint64_t bit = endBit(end);
                        std::vector<const Node*> into{el};
                        while (!into.empty() && !hit && fuel_-- > 0) {
                            const Node* n = into.back();
                            into.pop_back();
                            if (!(under(n).ends & bit)) continue;
                            for (const Node* c : n->children) {
                                if (hit || !c->isElement()) continue;
                                hit = matchComplex(c, a);
                                into.push_back(c);
                            }
                        }
                        continue;
                    }
                }
                std::vector<const Node*> todo;
                if (of_host) {
                    if (!siblings) todo.assign(el->shadow_root->children.begin(), el->shadow_root->children.end());
                } else if (siblings) {
                    for (const Node* p = sib(el).next; p && fuel_-- > 0; p = sib(p).next) todo.push_back(p);
                } else {
                    todo.assign(el->children.begin(), el->children.end());
                }
                while (!todo.empty() && !hit && fuel_-- > 0) {
                    const Node* c = todo.back();
                    todo.pop_back();
                    if (c->isElement() && matchComplex(c, a)) hit = true;
                    todo.insert(todo.end(), c->children.begin(), c->children.end());
                }
            }
            has_anchor_ = saved;
            return hit;
        }
        if (n == "root" || n == "scope") return el->parent && el->parent->type == NodeType::Document;
        if (n == "host" || n == "host-context") {
            if (el != host_context_) return false;
            if (s.args.empty()) return true;
            // The argument is matched against the host in its own tree.
            const Node* saved = host_context_;
            host_context_ = nullptr;
            const bool saved_arg = in_host_arg_;
            in_host_arg_ = true;
            bool hit = false;
            for (const Node* p = el; p && !hit; p = n == "host" ? nullptr : p->parent)
                for (const ComplexSelector& a : s.args)
                    if (p->isElement() && matchComplex(p, a)) hit = true;
            host_context_ = saved;
            in_host_arg_ = saved_arg;
            return hit;
        }
        if (n == "popover-open") return el->popover_open;
        if (n == "modal") return el->dialog_modal;
        if (n == "target") return el->targeted;
        if (n == "fullscreen" || n == "-webkit-full-screen") return el->full_screen == 1;
        if (n == "-webkit-full-screen-ancestor") return el->full_screen == 2;
        if (n == "defined") {
            // Custom element names aren't defined until upgraded.
            return !(el->ns == Namespace::Html && el->name.find('-') != std::string::npos && el->custom_state != 2);
        }
        if (n == "first-child") return sib(el).index == 1;
        if (n == "last-child") return sib(el).index == sib(el).count;
        if (n == "only-child") return sib(el).count == 1;
        // :nth-child(An+B of S): it matches S, and it's that place among its siblings that do.
        if ((n == "nth-child" || n == "nth-last-child") && !s.args.empty()) {
            const auto inS = [&](const Node* x) {
                for (const ComplexSelector& a : s.args)
                    if (matchComplex(x, a)) return true;
                return false;
            };
            if (!inS(el)) return false;
            int place = 1;
            if (n == "nth-child") {
                for (const Node* p = sib(el).prev; p && fuel_-- > 0; p = sib(p).prev)
                    if (inS(p)) ++place;
            } else {
                for (const Node* p = sib(el).next; p && fuel_-- > 0; p = sib(p).next)
                    if (inS(p)) ++place;
            }
            return nthMatches(s.a, s.b, place);
        }
        if (n == "nth-child") return nthMatches(s.a, s.b, sib(el).index);
        if (n == "nth-last-child") return nthMatches(s.a, s.b, sib(el).count - sib(el).index + 1);
        if (n == "first-of-type" || n == "last-of-type" || n == "only-of-type" || n == "nth-of-type" || n == "nth-last-of-type") {
            int before = 0, after = 0;
            for (const Node* p = sib(el).prev; p && fuel_-- > 0; p = sib(p).prev)
                if (p->name == el->name) ++before;
            for (const Node* p = sib(el).next; p && fuel_-- > 0; p = sib(p).next)
                if (p->name == el->name) ++after;
            if (n == "first-of-type") return before == 0;
            if (n == "last-of-type") return after == 0;
            if (n == "only-of-type") return before == 0 && after == 0;
            if (n == "nth-of-type") return nthMatches(s.a, s.b, before + 1);
            return nthMatches(s.a, s.b, after + 1);
        }
        if (n == "empty") {
            return std::none_of(el->children.begin(), el->children.end(), [](const Node* c) {
                return c->isElement() || (c->type == NodeType::Text && !c->data.empty());
            });
        }
        if (n == "link" || n == "any-link" || n == "-webkit-any-link")
            return (el->isHtml("a") || el->isHtml("area")) && el->attr("href");
        if (n == "checked") {
            // As the controls are now: what the user ticked or a script set.
            if (const FormState* f = out_.forms_) {
                const ControlKind k = controlKind(el);
                if (k == ControlKind::Checkbox || k == ControlKind::Radio) return f->checked(el);
                if (el->isHtml("option")) {
                    const Node* sel = el->parent;
                    if (sel && sel->isHtml("optgroup")) sel = sel->parent;
                    if (sel && sel->isHtml("select")) {
                        const auto opts = optionsOf(sel);
                        const int at = f->selected(sel);
                        return at >= 0 && static_cast<size_t>(at) < opts.size() && opts[static_cast<size_t>(at)] == el;
                    }
                }
            }
            return el->attr("checked") != nullptr || el->attr("selected") != nullptr;
        }
        if (n == "placeholder-shown") return placeholderShown(el, out_.forms_);   // (htmx.org's search box, narrow till typed in)
        if (const auto state = controlState(n, el, out_.forms_)) return *state;
        if (n == "lang") {
            for (const Node* p = el; p; p = p->parent)
                if (const std::string* v = p->attr("lang")) return css::langIs(*v, s.value);
            return false;
        }
        if (n == "dir") {
            for (const Node* p = el; p; p = p->parent)
                if (const std::string* v = p->attr("dir"); v && (lower(*v) == "rtl" || lower(*v) == "ltr")) return lower(*v) == lower(s.value);
            return lower(s.value) == "ltr";
        }
        if (stateOf(s.name)) {
            const FormState* f = out_.forms_;
            if (!f) return false;
            if (n == "focus" || n == "focus-visible") return f->focused == el;
            return isOrHolds(el, n == "hover" ? f->hovered : n == "active" ? f->pressed : f->focused);
        }
        // :visited, and other states of a page nobody has touched yet.
        return false;
    }

    bool matchCompound(const Node* el, const CompoundSelector& c) {
        // Seen from inside its shadow tree, the host is featureless: only :host matches it.
        // (With it, :has(); and it's the anchor of its own :has()'s argument.)
        if (el == host_context_) {
            bool named = false;
            for (const SimpleSelector& s : c.simple) {
                if (s.kind != SimpleKind::PseudoClass) return false;
                if (s.name == "host" || s.name == "host-context" || s.name == css::kHasAnchor) named = true;
                else if (s.name != "has") return false;
            }
            if (!named) return false;
        }
        for (const SimpleSelector& s : c.simple) {
            if (--fuel_ < 0) return false;
            if (!matchSimple(el, s)) return false;
        }
        return true;
    }

    bool matchFrom(const Node* el, const ComplexSelector& sel, size_t part) {
        if (fuel_ < 0 || !matchCompound(el, sel.parts[part])) return false;
        if (part == 0) return true;
        const size_t before = part - 1;
        switch (sel.parts[part].combinator) {
            case Combinator::Descendant:
                for (const Node* p = matchParent(el); p; p = matchParent(p))
                    if (matchFrom(p, sel, before)) return true;
                return false;
            case Combinator::Child: {
                const Node* p = matchParent(el);
                return p && matchFrom(p, sel, before);
            }
            case Combinator::NextSibling: {
                const Node* prev = sib(el).prev;
                return prev && matchFrom(prev, sel, before);
            }
            case Combinator::SubsequentSibling: {
                for (const Node* p = sib(el).prev; p; p = sib(p).prev)
                    if (matchFrom(p, sel, before)) return true;
                return false;
            }
        }
        return false;
    }

    // An element's parent for selector matching: within its tree, and from a shadow
    // tree's top to its host (which only :host can match).
    const Node* matchParent(const Node* el) const {
        if (el == host_context_) return nullptr;
        const Node* p = el->parent;
        if (p && p->isElement()) return p;
        if (p && p->type == NodeType::Fragment && p->shadow_host && p->shadow_host == host_context_) return p->shadow_host;
        return nullptr;
    }

    bool matchComplex(const Node* el, const ComplexSelector& sel) {
        return !sel.parts.empty() && matchFrom(el, sel, sel.parts.size() - 1);
    }

    // The filter has exactly an element's ancestors in it when it's in the document's
    // own tree, not a shadow tree's, and its parent is the last one pushed.
    bool bloomCovers(const Node* el) const {
        if (host_context_) return false;
        if (bloom_nodes_.empty()) return !(el->parent && el->parent->isElement());
        return el->parent == bloom_nodes_.back();
    }
    bool mayMatch(const IndexedSelector& e) const {
        for (uint8_t i = 0; i < e.ancestor_count; ++i) {
            const uint32_t h = e.ancestors[i];
            if (!bloom_[h & kBloomMask] || !bloom_[(h >> kBloomBits) & kBloomMask]) return false;
        }
        return true;
    }
    void bloomPush(const Node* el) {
        bloom_nodes_.push_back(el);
        bloom_marks_.push_back(bloom_hashes_.size());
        bloom_hashes_.push_back(featureHash('t', lower(el->name)));
        if (const std::string* id = el->attr("id")) bloom_hashes_.push_back(featureHash('i', *id));
        if (const std::string* cls = el->attr("class")) {
            const std::string_view list = *cls;
            size_t i = 0;
            while (i < list.size()) {
                while (i < list.size() && isWsChar(list[i])) ++i;
                const size_t b = i;
                while (i < list.size() && !isWsChar(list[i])) ++i;
                if (i > b) bloom_hashes_.push_back(featureHash('c', list.substr(b, i - b)));
            }
        }
        for (size_t i = bloom_marks_.back(); i < bloom_hashes_.size(); ++i) {
            ++bloom_[bloom_hashes_[i] & kBloomMask];
            ++bloom_[(bloom_hashes_[i] >> kBloomBits) & kBloomMask];
        }
    }
    void bloomPop() {
        for (size_t i = bloom_marks_.back(); i < bloom_hashes_.size(); ++i) {
            --bloom_[bloom_hashes_[i] & kBloomMask];
            --bloom_[(bloom_hashes_[i] >> kBloomBits) & kBloomMask];
        }
        bloom_hashes_.resize(bloom_marks_.back());
        bloom_marks_.pop_back();
        bloom_nodes_.pop_back();
    }

    // The size of the nearest container (of that name) an element's in, if there is one
    // and it's been laid out. (Its ancestors are styled by now.)
    static const Node* upward(const Node* n) { return n->parent && n->parent->shadow_host ? n->parent->shadow_host : n->parent; }
    // The nearest container at or above n, remembered for all on the way (each container
    // query asked the styles of every ancestor: cnn.com's, a twentieth of styling it).
    const Node* nearestContainer(const Node* n) const {
        const Node* found = nullptr;
        std::vector<const Node*> path;
        for (; n && n->isElement(); n = upward(n)) {
            if (const auto it = nearest_container_.find(n); it != nearest_container_.end()) {
                found = it->second;
                break;
            }
            path.push_back(n);
            const auto st = out_.styles_.find(n);
            if (st != out_.styles_.end() && st->second->container_type) {
                found = n;
                break;
            }
        }
        for (const Node* p : path) nearest_container_[p] = found;
        return found;
    }
    std::optional<std::pair<float, float>> containerSize(const Node* el, const std::string& name) const {
        if (!out_.media_.containers) return std::nullopt;
        for (const Node* n = nearestContainer(upward(el)); n; n = nearestContainer(upward(n))) {
            if (!name.empty()) {
                const auto st = out_.styles_.find(n);
                const auto& names = st->second->container_names;
                if (!names || std::find(names->begin(), names->end(), name) == names->end()) continue;
            }
            const auto size = out_.media_.containers->find(n);
            if (size == out_.media_.containers->end()) return std::nullopt;
            return size->second;
        }
        return std::nullopt;
    }
    bool containersMatch(const Node* el, const css::Rule& rule) const {
        return std::all_of(rule.containers.begin(), rule.containers.end(), [&](const css::Rule::Container& c) {
            const auto size = containerSize(el, c.name);
            return size && css::mediaMatches(c.condition, css::MediaContext{size->first, size->second});
        });
    }

    void gather(const Node* el, const std::vector<IndexedSelector>& list, std::vector<MatchedDecl>& out) {
        const bool filtered = bloomCovers(el);
        for (const IndexedSelector& e : list) {
            if (filtered && !mayMatch(e)) continue;
            // Each selector its own budget: one that runs out (a :has() over a whole page's
            // section on cnn.com) fails alone, not every rule after it (there, `*` with
            // box-sizing: inherit, so the page's wrapper came out 64px too wide).
            // (and every one at least a little, the element's own budget gone: cnn.com's
            // thousands of :has() selectors at each of thousands of elements otherwise
            // matched for minutes)
            fuel_ = std::min(kSelectorFuel, std::max(kLeastSelectorFuel, element_fuel_));
            const int before = fuel_;
            const bool hit = matchComplex(el, *e.selector);
            element_fuel_ -= before - std::max(0, fuel_);
            if (!hit) continue;
            if (!e.rule->containers.empty() && !containersMatch(el, *e.rule)) continue;
            for (const Declaration& d : e.rule->declarations)
                out.push_back({&d, d.important, e.origin, layerKey(e.layer, d.important, e.selector->specificity.key()), e.order});
        }
    }

    // ── Presentational hints ──────────────────────────────────────────────────

    static void hints(const Node* el, std::string& css_text) {
        if (el->ns == Namespace::Svg) {
            // Presentation attributes: author rules of no specificity.
            static constexpr const char* kPresentation[] = {
                "fill", "stroke", "stroke-width", "fill-opacity", "stroke-opacity", "fill-rule", "stroke-linecap",
                "stroke-linejoin", "stroke-miterlimit", "stroke-dasharray", "stroke-dashoffset", "stop-color",
                "stop-opacity", "opacity", "color", "display", "visibility", "clip-path", "vector-effect", "paint-order"};
            for (const char* name : kPresentation) {
                const std::string* v = el->attr(name);
                if (!v || v->find_first_of(";{}") != std::string::npos) continue;
                css_text += std::string(name) + ":" + *v + ";";
            }
            // An <svg>'s width and height are presentation attributes too.
            if (el->name == "svg") {
                for (const char* name : {"width", "height"}) {
                    const std::string* v = el->attr(name);
                    // A custom property's value, as browsers take it (ohou.se's search icon,
                    // width="var(--ds-searchField-icon-size)", was 300 px across).
                    if (v && v->starts_with("var(") && v->size() <= 200 && v->find_first_of(";{}") == std::string::npos) {
                        css_text += std::string(name) + ":" + *v + ";";
                        continue;
                    }
                    if (!v || v->empty() || v->size() > 32) continue;
                    char* end = nullptr;
                    const double n = std::strtod(v->c_str(), &end);
                    if (end == v->c_str() || n < 0) continue;
                    const std::string unit(end);
                    if (unit.empty()) css_text += std::string(name) + ":" + *v + "px;";
                    else if (unit == "px" || unit == "%" || unit == "em" || unit == "rem" || unit == "pt") css_text += std::string(name) + ":" + *v + ";";
                }
            }
            return;
        }
        if (el->ns != Namespace::Html) return;
        const auto dimension = [&](std::string_view attr_name, std::string_view prop) {
            // HTML's rules for dimension values: its leading number (a fraction too), a
            // percentage if a % follows, what else follows ignored (kde.org's banner picture,
            // height=72px, was its full size).
            const std::string* v = el->attr(attr_name);
            if (!v || v->empty() || v->size() > 64) return;
            size_t i = 0;
            while (i < v->size() && ((*v)[i] == ' ' || (*v)[i] == '\t' || (*v)[i] == '\n' || (*v)[i] == '\f' || (*v)[i] == '\r')) ++i;
            const size_t from = i;
            while (i < v->size() && (*v)[i] >= '0' && (*v)[i] <= '9') ++i;
            if (i == from) return;
            size_t end = i;
            if (i + 1 < v->size() && (*v)[i] == '.' && (*v)[i + 1] >= '0' && (*v)[i + 1] <= '9') {
                ++i;
                while (i < v->size() && (*v)[i] >= '0' && (*v)[i] <= '9') ++i;
                end = i;
            } else if (i < v->size() && (*v)[i] == '.') {
                ++i;
            }
            const std::string number = v->substr(from, end - from);
            css_text += std::string(prop) + ":" + number + (i < v->size() && (*v)[i] == '%' ? "%;" : "px;");
        };
        const std::string& n = el->name;
        if (n == "img" || n == "table" || n == "td" || n == "th" || n == "video" || n == "canvas" || n == "iframe" ||
            n == "embed" || n == "object" || n == "hr") {
            dimension("width", "width");
            dimension("height", "height");
        }
        if (const std::string* v = el->attr("bgcolor")) css_text += "background-color:" + *v + ";";
        if (n == "body") {
            if (const std::string* v = el->attr("text")) css_text += "color:" + *v + ";";
            if (const std::string* v = el->attr("link")) (void)v;
        }
        if (n == "font") {
            if (const std::string* v = el->attr("color")) css_text += "color:" + *v + ";";
            if (const std::string* v = el->attr("face")) css_text += "font-family:" + *v + ";";
            if (const std::string* v = el->attr("size")) {
                static constexpr const char* kSizes[] = {"x-small", "small", "medium", "large", "x-large", "xx-large", "48px"};
                if (v->size() == 1 && (*v)[0] >= '1' && (*v)[0] <= '7')
                    css_text += std::string("font-size:") + kSizes[(*v)[0] - '1'] + ";";
            }
        }
        if (n == "img" || n == "object" || n == "embed" || n == "iframe") {
            if (const std::string* v = el->attr("align")) {
                const std::string a = lower(*v);
                if (a == "left" || a == "right") css_text += "float:" + a + ";";
                else if (a == "middle" || a == "absmiddle" || a == "center") css_text += "vertical-align:middle;";
                else if (a == "top" || a == "texttop") css_text += "vertical-align:top;";
            }
            const auto spacing = [&](const char* attr_name, const char* a, const char* b) {
                if (const std::string* v = el->attr(attr_name))
                    css_text += std::string(a) + ":" + *v + "px;" + b + ":" + *v + "px;";
            };
            spacing("hspace", "margin-left", "margin-right");
            spacing("vspace", "margin-top", "margin-bottom");
        }
        if (n == "table") {
            if (const std::string* v = el->attr("cellspacing")) css_text += "border-spacing:" + *v + "px;";
            if (const std::string* v = el->attr("align")) {
                const std::string a = lower(*v);
                if (a == "center") css_text += "margin-left:auto;margin-right:auto;";
                else if (a == "left" || a == "right") css_text += "float:" + a + ";";
            }
        }
        if (n == "td" || n == "th" || n == "tr" || n == "tbody" || n == "thead" || n == "tfoot") {
            if (const std::string* v = el->attr("valign")) {
                const std::string a = lower(*v);
                if (a == "top" || a == "middle" || a == "bottom" || a == "baseline") css_text += "vertical-align:" + a + ";";
            }
            if (n != "tr" && el->attr("nowrap")) css_text += "white-space:nowrap;";
        }
        if (n == "td" || n == "th") {
            // Set on the table, meant for its cells.
            const Node* table = el->parent;
            while (table && !table->isHtml("table")) table = table->parent;
            if (table) {
                if (const std::string* v = table->attr("cellpadding")) css_text += "padding:" + *v + "px;";
                if (const std::string* v = table->attr("border"); v && *v != "0") css_text += "border:1px inset gray;";
            }
        }
        if (n == "hr") {
            if (const std::string* v = el->attr("size")) css_text += "height:" + *v + "px;";
            if (el->attr("noshade")) css_text += "border-style:solid;";
        }
        if (n == "body") {
            if (const std::string* v = el->attr("leftmargin")) css_text += "margin-left:" + *v + "px;";
            if (const std::string* v = el->attr("topmargin")) css_text += "margin-top:" + *v + "px;";
            if (const std::string* v = el->attr("marginwidth")) css_text += "margin-left:" + *v + "px;margin-right:" + *v + "px;";
            if (const std::string* v = el->attr("marginheight")) css_text += "margin-top:" + *v + "px;margin-bottom:" + *v + "px;";
        }
        if (const std::string* v = el->attr("align")) {
            const std::string a = lower(*v);
            if ((n == "div" || n == "p" || n == "h1" || n == "h2" || n == "h3" || n == "h4" || n == "h5" || n == "h6" ||
                 n == "td" || n == "th" || n == "tr") &&
                (a == "center" || a == "left" || a == "right")) {
                // A div's or a cell's aligns its blocks too.
                const bool blocks = n == "div" || n == "td" || n == "th" || n == "tr";
                css_text += "text-align:" + (blocks && a != "left" ? "-webkit-" + a : a) + ";";
            }
        }
        if (n == "img" || n == "table") {
            if (const std::string* v = el->attr("border")) {
                const bool plain = !v->empty() && std::all_of(v->begin(), v->end(), [](char c) { return c >= '0' && c <= '9'; });
                if (plain) css_text += "border:" + *v + "px solid gray;";
            }
        }
    }

    // ── Values ────────────────────────────────────────────────────────────────

    // Replaces var() in a value. False: the declaration is invalid at computed time.
    // Each variable's expansion within one value, null if invalid: worked out once, so
    // fallbacks after failures can't multiply the work.
    using VarMemo = std::unordered_map<std::string, std::optional<Tokens>>;

    bool substitute(const Tokens& in, const ComputedStyle& s, Tokens& out, int depth, size_t& budget, VarMemo* memo = nullptr) {
        VarMemo own;
        if (!memo) memo = &own;
        if (depth > kMaxVarDepth) return false;
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i].type != TokenType::Function || in[i].text != "var") {
                if (budget == 0) return false;
                --budget;
                out.push_back(in[i]);
                continue;
            }
            size_t j = i + 1, nesting = 1;
            while (j < in.size() && nesting > 0) {
                if (in[j].type == TokenType::Function || in[j].type == TokenType::LeftParen) ++nesting;
                else if (in[j].type == TokenType::RightParen) --nesting;
                ++j;
            }
            size_t k = i + 1;
            skipWs(in, k);
            if (k >= j || in[k].type != TokenType::Ident) return false;
            const std::string& name = in[k].text;
            // The fallback, if any, is what follows the first comma.
            size_t comma = k + 1;
            while (comma < j && in[comma].type != TokenType::Comma) ++comma;
            bool done = false;
            if (s.custom) {
                const Tokens* found = s.custom->find(name);
                if (found) {
                    // A variable whose own references fail is invalid: the fallback applies.
                    // (Too deep, or a cycle, is invalid too.)
                    auto known = memo->find(name);
                    if (known == memo->end()) {
                        Tokens value;
                        const bool ok = substitute(*found, s, value, depth + 1, budget, memo);
                        known = memo->emplace(name, ok ? std::optional<Tokens>(std::move(value)) : std::nullopt).first;
                    } else if (known->second) {
                        // Used again: its tokens count again.
                        if (known->second->size() > budget) return false;
                        budget -= known->second->size();
                    }
                    if (known->second) {
                        out.insert(out.end(), known->second->begin(), known->second->end());
                        done = true;
                    }
                }
            }
            // A registered one always has a value: its initial one.
            if (!done && !properties_.empty())
                if (const auto reg = properties_.find(name); reg != properties_.end() && reg->second->initial) {
                    const Tokens& initial = *reg->second->initial;
                    if (initial.size() > budget) return false;
                    budget -= initial.size();
                    out.insert(out.end(), initial.begin(), initial.end());
                    done = true;
                }
            if (!done) {
                if (comma + 1 >= j) return false;
                const Tokens fallback(in.begin() + static_cast<std::ptrdiff_t>(comma + 1),
                                      in.begin() + static_cast<std::ptrdiff_t>(j - 1));
                if (!substitute(fallback, s, out, depth + 1, budget, memo)) return false;
            }
            i = j - 1;
        }
        return true;
    }

    // light-dark(a, b) as `a`, or `b` where the colour scheme is dark, wherever it is: in a
    // colour it's understood already, but namu.wiki's bar is
    // light-dark(linear-gradient(...), ...), and no background was drawn.
    static bool hasLightDark(const Tokens& v) {
        return std::any_of(v.begin(), v.end(), [](const Token& t) { return t.type == TokenType::Function && lower(t.text) == "light-dark"; });
    }
    static Tokens schemeOf(const Tokens& in, bool dark) {
        Tokens out;
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i].type != TokenType::Function || lower(in[i].text) != "light-dark") {
                out.push_back(in[i]);
                continue;
            }
            // Its first or second argument: either side of the comma straight inside it.
            size_t j = i + 1;
            int nesting = 1;
            Tokens first, second;
            bool past_comma = false;
            for (; j < in.size(); ++j) {
                const Token& t = in[j];
                if (t.type == TokenType::Function || t.type == TokenType::LeftParen) ++nesting;
                else if (t.type == TokenType::RightParen && --nesting == 0) break;
                if (nesting == 1 && t.type == TokenType::Comma && !past_comma) past_comma = true;
                else (past_comma ? second : first).push_back(t);
            }
            Tokens& part = dark && past_comma ? second : first;
            while (!part.empty() && part.back().type == TokenType::Whitespace) part.pop_back();
            size_t k = 0;
            while (k < part.size() && part[k].type == TokenType::Whitespace) ++k;
            const Tokens picked = schemeOf(Tokens(part.begin() + static_cast<std::ptrdiff_t>(k), part.end()), dark);
            out.insert(out.end(), picked.begin(), picked.end());
            i = j;   // its ")"
        }
        return out;
    }

    static bool hasVar(const Tokens& v) {
        return std::any_of(v.begin(), v.end(), [](const Token& t) { return t.type == TokenType::Function && t.text == "var"; });
    }

    [[nodiscard]] LengthContext lengthContext(const ComputedStyle& s) const {
        LengthContext c = lengths_;
        c.font_size = s.font_size;
        c.line_height = s.usedLineHeight();
        if (!out_.containers_.empty() && current_element_)
            if (const auto size = containerSize(current_element_, {})) {
                c.cq_w = size->first;
                if (size->second > 0) c.cq_h = size->second;
            }
        if (out_.measure_ch_) {
            c.measure_ch = &out_.measure_ch_;
            c.ch_style = &s;
        }
        return c;
    }

    void setBoxSides(Length* sides, const Tokens& v, const LengthContext& c, bool allow_auto) {
        Length got[4];
        int n = 0;
        size_t i = 0;
        while (n < 4) {
            skipWs(v, i);
            if (i >= v.size()) break;
            if (!lengthAt(v, i, c, got[n], allow_auto)) return;
            ++n;
        }
        skipWs(v, i);
        if (n == 0 || i < v.size()) return;
        sides[Top] = got[0];
        sides[Right] = n > 1 ? got[1] : got[0];
        sides[Bottom] = n > 2 ? got[2] : got[0];
        sides[Left] = n > 3 ? got[3] : sides[Right];
    }

    static void noNegative(Length& l) {
        // A mix like calc(100% - 40px) is only known once resolved.
        if (l.hasPercent()) return;
        l.px = std::max(l.px, 0.0f);
    }

    void setBorder(ComputedStyle& s, const Tokens& v, std::initializer_list<int> sides) {
        const LengthContext c = lengthContext(s);
        float width = 3;
        bool none = true;
        BorderStyle style = BorderStyle::None;
        Color color = s.color;
        for (size_t start : valueStarts(v)) {
            const Token& t = v[start];
            bool ok = false;
            const float w = borderWidthFrom(t, c, ok);
            if (ok) {
                width = w;
                continue;
            }
            if (t.type == TokenType::Ident && isBorderStyle(lower(t.text))) {
                const std::string n = lower(t.text);
                none = n == "none" || n == "hidden";
                style = borderStyleOf(n);
                continue;
            }
            size_t i = start;
            Color parsed;
            if (colorFromTokens(v, i, s.color, parsed)) color = parsed;
        }
        for (int side : sides) {
            s.border_width[side] = width;
            border_none_[side] = none;
            s.border_style[side] = style;
            s.border_color[side] = color;
        }
    }

    // A keyword size, as a share of "medium".
    static float keywordScale(const std::string& k) {
        if (k == "xx-small") return 9.0f / 16;
        if (k == "x-small") return 10.0f / 16;
        if (k == "small") return 13.0f / 16;
        if (k == "medium") return 1;
        if (k == "large") return 18.0f / 16;
        if (k == "x-large") return 1.5f;
        if (k == "xx-large") return 2;
        if (k == "xxx-large") return 3;
        return 0;
    }

    static bool isFontSizeKeyword(const std::string& k) {
        return keywordScale(k) > 0 || k == "smaller" || k == "larger";
    }

    // "medium" is 16px, but 13px in the monospace generic family: every browser does
    // this, and pages' <pre> and <code> sizes depend on it. So a size that came from a
    // keyword stays a keyword until the family is known (finishFontSize).
    void setFontSize(ComputedStyle& s, const Tokens& v, size_t& i, float parent, float parent_keyword) {
        if (i < v.size() && v[i].type == TokenType::Ident) {
            const std::string k = lower(v[i].text);
            if (!isFontSizeKeyword(k)) return;
            ++i;
            if (k == "smaller" || k == "larger") {
                const float factor = k == "larger" ? 1.2f : 1 / 1.2f;
                if (parent_keyword > 0) {
                    s.font_keyword = parent_keyword * factor;
                } else {
                    s.font_keyword = 0;
                    s.font_size = parent * factor;
                }
            } else {
                s.font_keyword = keywordScale(k);
            }
            return;
        }
        LengthContext c = lengths_;
        c.font_size = parent;   // em in font-size means the parent's
        // cqw and the like: the container's, as for any other length (bun.sh's headline,
        // min(14.2cqw, 6rem), took the viewport's and ran off the page).
        if (!out_.containers_.empty() && current_element_)
            if (const auto size = containerSize(current_element_, {})) {
                c.cq_w = size->first;
                if (size->second > 0) c.cq_h = size->second;
            }
        Length l;
        if (lengthAt(v, i, c, l, false)) {
            s.font_keyword = 0;
            s.font_size = std::clamp(l.resolve(parent), 0.0f, 2000.0f);
        }
    }

    static void finishFontSize(ComputedStyle& s) {
        if (s.font_keyword > 0) s.font_size = s.font_keyword * (lower(s.font_family) == "monospace" ? 13.0f : 16.0f);
    }

    static void setFontWeight(ComputedStyle& s, const Token& t, int parent) {
        if (t.type == TokenType::Number) {
            s.font_weight = std::clamp(static_cast<int>(t.number), 1, 1000);
            return;
        }
        const std::string k = lower(t.text);
        if (k == "normal") s.font_weight = 400;
        else if (k == "bold") s.font_weight = 700;
        else if (k == "bolder") s.font_weight = parent >= 600 ? 900 : (parent >= 350 ? 700 : 400);
        else if (k == "lighter") s.font_weight = parent >= 800 ? 700 : (parent >= 550 ? 400 : 100);
    }

    // The whole list: which of them is installed is for whoever measures text to say.
    static void setFontFamily(ComputedStyle& s, const Tokens& v, size_t i) {
        std::string list, name;
        const auto finish = [&] {
            while (!name.empty() && name.back() == ' ') name.pop_back();
            if (name.empty()) return;
            if (!list.empty()) list += ',';
            list += name;
            name.clear();
        };
        for (; i < v.size(); ++i) {
            const Token& t = v[i];
            if (t.type == TokenType::Comma) finish();
            else if (t.type == TokenType::Whitespace) {
                if (!name.empty()) name += ' ';
            } else if (t.type == TokenType::Ident || t.type == TokenType::String) {
                name += t.text;
            }
        }
        finish();
        if (!list.empty()) s.font_family = list;
    }

    static void setLineHeight(ComputedStyle& s, const Token& t, const LengthContext& c, const Tokens& v, size_t i) {
        if (t.type == TokenType::Number) {
            s.line_height_factor = std::max(0.0f, static_cast<float>(t.number));
            s.line_height = 0;
            return;
        }
        if (t.type == TokenType::Ident && lower(t.text) == "normal") {
            s.line_height_factor = 0;
            s.line_height = 0;
            return;
        }
        // A calc() that comes to a number is one: so many times the font size, inherited as
        // the number (Tailwind 4's `--text-base--line-height: calc(1.5)` was taken as 1.5px,
        // and nodejs.org's lines were drawn over each other).
        if (t.type == TokenType::Function && isMath(lower(t.text))) {
            CalcParser calc(v, i, c);
            Length l;
            bool unitless = false;
            if (calc.sum(l, 0, &unitless) && unitless) {
                s.line_height_factor = std::max(0.0f, l.px);
                s.line_height = 0;
                return;
            }
        }
        Length l;
        size_t k = i;
        if (lengthAt(v, k, c, l, false)) {
            s.line_height_factor = 0;
            s.line_height = std::max(0.0f, l.resolve(s.font_size));
        }
    }

    void setFontShorthand(ComputedStyle& s, const Tokens& v, const ComputedStyle& parent) {
        // [style || weight || variant]? size[/line-height]? family
        size_t i = 0;
        ComputedStyle next = s;
        next.italic = false;
        next.font_weight = 400;
        next.line_height = 0;
        next.line_height_factor = 0;
        bool have_size = false;
        while (i < v.size()) {
            skipWs(v, i);
            if (i >= v.size()) break;
            const Token& t = v[i];
            if (t.type == TokenType::Ident) {
                const std::string k = lower(t.text);
                if (k == "italic" || k == "oblique") { next.italic = true; ++i; continue; }
                if (k == "normal" || k == "small-caps") { ++i; continue; }
                if (k == "bold" || k == "bolder" || k == "lighter") { setFontWeight(next, t, parent.font_weight); ++i; continue; }
                if (!isFontSizeKeyword(k)) break;
                setFontSize(next, v, i, parent.font_size, parent.font_keyword);
                have_size = true;
                break;
            }
            if (t.type == TokenType::Number && t.number >= 1) {
                setFontWeight(next, t, parent.font_weight);
                ++i;
                continue;
            }
            setFontSize(next, v, i, parent.font_size, parent.font_keyword);
            have_size = true;
            break;
        }
        if (!have_size) return;   // a system font keyword, or nonsense: leave things alone
        if (i < v.size() && v[i].type == TokenType::Delim && v[i].text == "/") {
            ++i;
            skipWs(v, i);
            if (i < v.size()) {
                setLineHeight(next, v[i], lengthContext(next), v, i);
                ++i;
                while (i < v.size() && v[i].type != TokenType::Whitespace) ++i;
            }
        }
        skipWs(v, i);
        if (i < v.size()) setFontFamily(next, v, i);
        s = std::move(next);
    }

    static void setDisplay(ComputedStyle& s, const std::string& k) {
        static const std::map<std::string, Display> kDisplays = {
            {"none", Display::None}, {"inline", Display::Inline}, {"contents", Display::Contents}, {"ruby", Display::Inline},
            {"ruby-text", Display::Inline}, {"inline-block", Display::InlineBlock}, {"inline-grid", Display::InlineGrid},
            {"inline-table", Display::InlineTable}, {"inline-flex", Display::InlineFlex}, {"list-item", Display::ListItem},
            {"block", Display::Block}, {"grid", Display::Grid}, {"flow", Display::Block}, {"flow-root", Display::FlowRoot},
            {"table", Display::Table}, {"table-caption", Display::TableCaption}, {"table-row-group", Display::TableRowGroup},
            {"table-header-group", Display::TableRowGroup}, {"table-footer-group", Display::TableRowGroup},
            {"table-row", Display::TableRow}, {"table-cell", Display::TableCell}, {"table-column", Display::TableColumn},
            {"table-column-group", Display::TableColumn}, {"flex", Display::Flex},
        };
        // The old flexbox's -webkit-box: a block here (line-clamped titles are what it's
        // still used for; a row of them is usually display: flex after it).
        if (k == "-webkit-box" || k == "-webkit-inline-box") {
            s.display = k == "-webkit-box" ? Display::Block : Display::InlineBlock;
            s.webkit_box = true;
            return;
        }
        const auto it = kDisplays.find(k);
        if (it != kDisplays.end()) {
            s.display = it->second;
            s.webkit_box = false;
        }
    }

    static FlexAlign flexAlign(const std::string& k, FlexAlign keep) {
        if (k == "flex-start" || k == "start" || k == "self-start" || k == "left" || k == "normal") return k == "normal" ? keep : FlexAlign::Start;
        if (k == "flex-end" || k == "end" || k == "self-end" || k == "right") return FlexAlign::End;
        if (k == "center") return FlexAlign::Center;
        if (k == "stretch") return FlexAlign::Stretch;
        if (k == "baseline") return FlexAlign::Baseline;
        if (k == "space-between") return FlexAlign::SpaceBetween;
        if (k == "space-around") return FlexAlign::SpaceAround;
        if (k == "space-evenly") return FlexAlign::SpaceEvenly;
        if (k == "auto") return FlexAlign::Auto;
        return keep;
    }

    // The keyword at each side of a slash or space, for place-*.
    static std::pair<std::string, std::string> twoKeywords(const Tokens& v) {
        std::vector<std::string> words;
        for (const Token& t : v)
            if (t.type == TokenType::Ident) words.push_back(lower(t.text));
        if (words.empty()) return {};
        return {words.front(), words.back()};
    }

    static void clearGridTemplate(ComputedStyle& s) {
        s.grid_rows.reset();
        s.grid_columns.reset();
        s.grid_areas.reset();
    }

    static std::shared_ptr<const GridTrackList> trackList(const Tokens& v, size_t& i, const LengthContext& c, bool& ok) {
        auto list = std::make_shared<GridTrackList>();
        ok = trackListAt(v, i, c, *list);
        return list;
    }

    // grid-template: rows / columns, or the form with strings of area names in it.
    static bool setGridTemplate(ComputedStyle& s, const Tokens& v, const LengthContext& c) {
        size_t i = 0;
        const bool has_strings = std::any_of(v.begin(), v.end(), [](const Token& t) { return t.type == TokenType::String; });
        if (!has_strings) {
            bool ok = false;
            auto rows = trackList(v, i, c, ok);
            if (!ok) return false;
            skipWs(v, i);
            std::shared_ptr<const GridTrackList> columns;
            if (i < v.size() && isSlash(v[i])) {
                ++i;
                columns = trackList(v, i, c, ok);
                if (!ok) return false;
            }
            clearGridTemplate(s);
            s.grid_rows = std::move(rows);
            s.grid_columns = std::move(columns);
            return true;
        }
        auto areas = std::make_shared<GridAreas>();
        std::map<std::string, int> cells;
        auto rows = std::make_shared<GridTrackList>();
        rows->names.assign(1, {});
        while (true) {
            skipWs(v, i);
            if (i >= v.size() || isSlash(v[i])) break;
            if (lineNamesAt(v, i, rows->names.back())) continue;
            if (v[i].type != TokenType::String || !addAreaRow(v[i].text, *areas, cells)) return false;
            ++i;
            skipWs(v, i);
            GridTrack track;
            if (i < v.size() && v[i].type != TokenType::String && v[i].type != TokenType::LeftBracket && !isSlash(v[i])) {
                if (!gridTrackAt(v, i, c, track)) return false;
            }
            rows->tracks.push_back(std::move(track));
            rows->names.emplace_back();
        }
        if (!areasAreRectangles(*areas, cells)) return false;
        std::shared_ptr<const GridTrackList> columns;
        if (i < v.size() && isSlash(v[i])) {
            ++i;
            bool ok = false;
            columns = trackList(v, i, c, ok);
            if (!ok) return false;
        }
        clearGridTemplate(s);
        s.grid_areas = std::move(areas);
        s.grid_rows = std::move(rows);
        s.grid_columns = std::move(columns);
        return true;
    }

    static bool autoTracksAt(const Tokens& v, size_t& i, const LengthContext& c, std::shared_ptr<const std::vector<GridTrack>>& into) {
        auto tracks = std::make_shared<std::vector<GridTrack>>();
        while (true) {
            skipWs(v, i);
            if (i >= v.size() || isSlash(v[i])) break;
            GridTrack t;
            if (!gridTrackAt(v, i, c, t)) return false;
            tracks->push_back(std::move(t));
            if (tracks->size() > kMaxGridListTracks) return false;
        }
        if (!tracks->empty()) into = std::move(tracks);
        return true;
    }

    // [ dense ] after auto-flow, in the grid shorthand or on its own.
    static bool setAutoFlow(ComputedStyle& s, const Tokens& v, size_t& i, bool column) {
        s.grid_flow_column = column;
        s.grid_dense = false;
        skipWs(v, i);
        if (i < v.size() && v[i].type == TokenType::Ident && lower(v[i].text) == "dense") {
            s.grid_dense = true;
            ++i;
        }
        return true;
    }

    // Grid's properties, and the alignment ones only it has. False if it isn't one.
    static bool applyGrid(ComputedStyle& s, const std::string& p, const Tokens& v, const std::string& kw, const LengthContext& c) {
        size_t i = 0;
        bool ok = false;
        if (p == "grid-template-columns" || p == "grid-template-rows") {
            auto& into = p == "grid-template-rows" ? s.grid_rows : s.grid_columns;
            size_t first = 0;
            skipWs(v, first);
            if (p == "grid-template-columns" && first < v.size() && v[first].type == TokenType::Ident && lower(v[first].text) == "subgrid") {
                // (Its own line names after it aren't kept.)
                auto list = std::make_shared<GridTrackList>();
                list->subgrid = true;
                into = std::move(list);
                return true;
            }
            if (kw == "none" || kw == "subgrid" || kw == "masonry") {
                into.reset();
                return true;
            }
            auto list = trackList(v, i, c, ok);
            if (ok) into = std::move(list);
            return true;
        }
        if (p == "grid-template-areas") {
            if (kw == "none") {
                s.grid_areas.reset();
                return true;
            }
            auto areas = std::make_shared<GridAreas>();
            std::map<std::string, int> cells;
            for (const Token& t : v) {
                if (t.type == TokenType::Whitespace) continue;
                if (t.type != TokenType::String || !addAreaRow(t.text, *areas, cells)) return true;
            }
            if (areas->rows > 0 && areasAreRectangles(*areas, cells)) s.grid_areas = std::move(areas);
            return true;
        }
        if (p == "grid-template") {
            if (kw == "none") clearGridTemplate(s);
            else (void)setGridTemplate(s, v, c);
            return true;
        }
        if (p == "grid") {
            // Everything it doesn't mention goes back to its initial value.
            const auto reset = [&s] {
                clearGridTemplate(s);
                s.grid_auto_rows.reset();
                s.grid_auto_columns.reset();
                s.grid_flow_column = false;
                s.grid_dense = false;
            };
            if (kw == "none") {
                reset();
                return true;
            }
            const auto auto_flow = std::find_if(v.begin(), v.end(), [](const Token& t) { return t.type == TokenType::Ident && lower(t.text) == "auto-flow"; });
            if (auto_flow == v.end()) {
                ComputedStyle trial = s;
                if (setGridTemplate(trial, v, c)) {
                    reset();
                    s.grid_rows = trial.grid_rows;
                    s.grid_columns = trial.grid_columns;
                    s.grid_areas = trial.grid_areas;
                }
                return true;
            }
            ComputedStyle trial = s;
            clearGridTemplate(trial);
            trial.grid_auto_rows.reset();
            trial.grid_auto_columns.reset();
            const auto slash = std::find_if(v.begin(), v.end(), isSlash);
            if (auto_flow < slash) {
                // auto-flow [dense] [auto rows] / columns
                i = static_cast<size_t>(auto_flow - v.begin()) + 1;
                (void)setAutoFlow(trial, v, i, false);
                if (!autoTracksAt(v, i, c, trial.grid_auto_rows)) return true;
                if (i < v.size() && isSlash(v[i])) {
                    ++i;
                    trial.grid_columns = trackList(v, i, c, ok);
                    if (!ok) return true;
                }
            } else {
                // rows / auto-flow [dense] [auto columns]
                trial.grid_rows = trackList(v, i, c, ok);
                if (!ok) return true;
                i = static_cast<size_t>(auto_flow - v.begin()) + 1;
                (void)setAutoFlow(trial, v, i, true);
                if (!autoTracksAt(v, i, c, trial.grid_auto_columns)) return true;
            }
            s = std::move(trial);
            return true;
        }
        if (p == "grid-auto-columns" || p == "grid-auto-rows") {
            std::shared_ptr<const std::vector<GridTrack>> tracks;
            if (autoTracksAt(v, i, c, tracks)) (p == "grid-auto-rows" ? s.grid_auto_rows : s.grid_auto_columns) = std::move(tracks);
            return true;
        }
        if (p == "grid-auto-flow") {
            bool column = false, dense = false;
            for (const Token& t : v) {
                if (t.type != TokenType::Ident) continue;
                const std::string k = lower(t.text);
                column = column || k == "column";
                dense = dense || k == "dense";
            }
            s.grid_flow_column = column;
            s.grid_dense = dense;
            return true;
        }
        if (p == "grid-row-start" || p == "grid-row-end" || p == "grid-column-start" || p == "grid-column-end") {
            GridLine line;
            if (gridLineAt(v, i, line)) {
                (p == "grid-row-start" ? s.grid_row_start : p == "grid-row-end" ? s.grid_row_end : p == "grid-column-start" ? s.grid_column_start : s.grid_column_end) = line;
            }
            return true;
        }
        if (p == "grid-row" || p == "grid-column") {
            GridLine start, end;
            if (!gridLineAt(v, i, start)) return true;
            if (i < v.size() && isSlash(v[i])) {
                ++i;
                if (!gridLineAt(v, i, end)) return true;
            } else if (!start.name.empty() && start.span == 0 && start.line == 0) {
                end = start;   // a lone name is both ends
            }
            (p == "grid-row" ? s.grid_row_start : s.grid_column_start) = start;
            (p == "grid-row" ? s.grid_row_end : s.grid_column_end) = end;
            return true;
        }
        if (p == "grid-area") {
            GridLine parts[4];
            int n = 0;
            while (n < 4) {
                if (!gridLineAt(v, i, parts[n])) return true;
                ++n;
                if (i >= v.size()) break;
                ++i;   // the slash
            }
            const auto is_name = [](const GridLine& l) { return !l.name.empty() && l.span == 0 && l.line == 0; };
            if (n < 2 && is_name(parts[0])) parts[1] = parts[0];
            if (n < 3 && is_name(parts[0])) parts[2] = parts[0];
            if (n < 4 && is_name(parts[1])) parts[3] = parts[1];
            s.grid_row_start = parts[0];
            s.grid_column_start = parts[1];
            s.grid_row_end = parts[2];
            s.grid_column_end = parts[3];
            return true;
        }
        if (p == "justify-content") { s.justify_content = kw == "normal" ? FlexAlign::Auto : flexAlign(kw, s.justify_content); return true; }
        if (p == "justify-items") { s.justify_items = kw == "normal" || kw == "legacy" ? FlexAlign::Auto : flexAlign(kw, s.justify_items); return true; }
        if (p == "justify-self") { s.justify_self = kw == "normal" ? FlexAlign::Auto : flexAlign(kw, s.justify_self); return true; }
        if (p == "place-items") {
            const auto [a, b] = twoKeywords(v);
            s.align_items = a == "normal" ? FlexAlign::Stretch : flexAlign(a, s.align_items);
            s.justify_items = b == "normal" ? FlexAlign::Auto : flexAlign(b, s.justify_items);
            return true;
        }
        if (p == "place-self") {
            const auto [a, b] = twoKeywords(v);
            s.align_self = a == "normal" ? FlexAlign::Auto : flexAlign(a, s.align_self);
            s.justify_self = b == "normal" ? FlexAlign::Auto : flexAlign(b, s.justify_self);
            return true;
        }
        if (p == "place-content") {
            const auto [a, b] = twoKeywords(v);
            s.align_content = a == "normal" ? FlexAlign::Stretch : flexAlign(a, s.align_content);
            s.justify_content = b == "normal" ? FlexAlign::Auto : flexAlign(b, s.justify_content);
            return true;
        }
        return false;
    }

    void setFlexShorthand(ComputedStyle& s, const Tokens& v, const LengthContext& c) {
        const std::string kw = keyword(v);
        if (kw == "none") {
            s.flex_grow = 0;
            s.flex_shrink = 0;
            s.flex_basis = Length::autoLength();
            return;
        }
        if (kw == "auto") {
            s.flex_grow = 1;
            s.flex_shrink = 1;
            s.flex_basis = Length::autoLength();
            return;
        }
        float grow = -1, shrink = -1;
        Length basis = Length::pixels(0);
        for (size_t start : valueStarts(v)) {
            const Token& t = v[start];
            if (t.type == TokenType::Number && t.number != 0 && grow >= 0 && shrink >= 0) continue;
            if (t.type == TokenType::Number && (grow < 0 || shrink < 0)) {
                (grow < 0 ? grow : shrink) = std::max(0.0f, static_cast<float>(t.number));
                continue;
            }
            size_t k = start;
            Length l;
            if (lengthAt(v, k, c, l, true)) basis = l;
            else if (t.type == TokenType::Ident && lower(t.text) == "content") basis = Length::autoLength();
        }
        s.flex_grow = grow < 0 ? 1 : grow;   // (left out, it's 1 here: flex: 300px grows from there)
        s.flex_shrink = shrink < 0 ? 1 : shrink;
        s.flex_basis = basis;
    }

    void setContent(ComputedStyle& s, const Tokens& v) {
        const std::string kw = keyword(v);
        s.content.clear();
        s.content_image.clear();
        s.content_parts = nullptr;
        s.has_content = kw != "none" && kw != "normal" && !v.empty();
        if (!s.has_content) return;
        std::vector<ContentPart> parts;
        size_t parts_text_at = 0;
        bool counters = false;
        for (size_t i = 0; i < v.size(); ++i) {
            const Token& t = v[i];
            // content: "\200b" / " (external)": what follows the slash is alternative
            // text for assistive technology, not shown.
            if (t.type == TokenType::Delim && t.text == "/") break;
            if (t.type == TokenType::String) {
                s.content += t.text;
            } else if (t.type == TokenType::Url) {
                if (s.content_image.empty()) s.content_image = t.text;   // an icon, usually
            } else if (t.type == TokenType::Function && lower(t.text) == "url") {
                for (++i; i < v.size() && v[i].type != TokenType::RightParen; ++i)
                    if (v[i].type == TokenType::String && s.content_image.empty()) s.content_image = v[i].text;
            } else if (t.type == TokenType::Ident) {
                const std::string k = lower(t.text);
                if (k == "open-quote" || k == "close-quote") {
                    // As deep as the <q>s it's in (a <q>'s own marks are around it).
                    const size_t in = s.quoted > 0 && current_element_ && current_element_->isHtml("q") ? s.quoted - 1u : s.quoted;
                    static const std::vector<std::pair<std::string, std::string>> kUsual{{"\xE2\x80\x9C", "\xE2\x80\x9D"}, {"\xE2\x80\x98", "\xE2\x80\x99"}};
                    const auto& pairs = s.quotes ? *s.quotes : kUsual;
                    if (!pairs.empty()) {
                        const auto& pair = pairs[std::min(in, pairs.size() - 1)];
                        s.content += k == "open-quote" ? pair.first : pair.second;
                    }
                }
            } else if (t.type == TokenType::Function) {
                const std::string fn = lower(t.text);
                if (fn == "attr" && i + 1 < v.size() && current_element_) {
                    if (const std::string* value = current_element_->attr(lower(v[i + 1].text))) s.content += *value;
                } else if (fn == "counter" || fn == "counters") {
                    // counter(name[, style]), counters(name, "between"[, style])
                    ContentPart part;
                    part.kind = fn == "counter" ? ContentPart::Counter : ContentPart::Counters;
                    part.style = "decimal";
                    int arg = 0;
                    for (size_t k = i + 1; k < v.size() && v[k].type != TokenType::RightParen; ++k) {
                        if (v[k].type == TokenType::Comma) { ++arg; continue; }
                        if (v[k].type == TokenType::Whitespace) continue;
                        if (arg == 0 && v[k].type == TokenType::Ident) part.name = v[k].text;
                        else if (part.kind == ContentPart::Counters && arg == 1 && v[k].type == TokenType::String) part.text = v[k].text;
                        else if (v[k].type == TokenType::Ident) part.style = lower(v[k].text);
                    }
                    if (!part.name.empty()) {
                        if (s.content.size() > parts_text_at) parts.push_back({ContentPart::Text, s.content.substr(parts_text_at), {}, {}});
                        parts_text_at = s.content.size();
                        parts.push_back(std::move(part));
                        counters = true;
                    }
                }
                while (i < v.size() && v[i].type != TokenType::RightParen) ++i;
            }
        }
        if (counters) {
            // The text after the last counter, and the parts kept; the plain content is then
            // only what comes before (worked out again in order by layout).
            if (s.content.size() > parts_text_at) parts.push_back({ContentPart::Text, s.content.substr(parts_text_at), {}, {}});
            s.content_parts = std::make_shared<const std::vector<ContentPart>>(std::move(parts));
            out_.uses_counters_ = true;
        }
    }

    // counter-reset, counter-set, counter-increment: names, each with a number (or the default).
    void setCounters(ComputedStyle& s, const std::string& p, const Tokens& v) {
        const int fallback = p == "counter-increment" ? 1 : 0;
        auto list = std::make_shared<CounterList>();
        for (size_t i = 0; i < v.size(); ++i) {
            if (v[i].type != TokenType::Ident) continue;
            const std::string name = v[i].text;
            if (lower(name) == "none" || lower(name) == "inherit" || lower(name) == "initial") continue;
            int value = fallback;
            size_t k = i + 1;
            while (k < v.size() && v[k].type == TokenType::Whitespace) ++k;
            if (k < v.size() && v[k].type == TokenType::Number) {
                value = static_cast<int>(v[k].number);
                i = k;
            }
            list->emplace_back(name, value);
        }
        auto& slot = p == "counter-reset" ? s.counter_reset : p == "counter-set" ? s.counter_set : s.counter_increment;
        slot = list->empty() ? nullptr : std::shared_ptr<const CounterList>(std::move(list));
        if (slot) out_.uses_counters_ = true;
    }

    static bool copyInherited(ComputedStyle& to, const ComputedStyle& from, std::string_view p) {
        if (p == "color") to.color = from.color;
        else if (p == "font-size") to.font_size = from.font_size;
        else if (p == "font-weight") to.font_weight = from.font_weight;
        else if (p == "font-style") to.italic = from.italic;
        else if (p == "font-family") to.font_family = from.font_family;
        else if (p == "font") {
            to.font_size = from.font_size;
            to.font_weight = from.font_weight;
            to.italic = from.italic;
            to.font_family = from.font_family;
            to.line_height = from.line_height;
            to.line_height_factor = from.line_height_factor;
        } else if (p == "line-height") {
            to.line_height = from.line_height;
            to.line_height_factor = from.line_height_factor;
        } else if (p == "text-align") {
            to.text_align = from.text_align;
            to.justify = from.justify;
            to.text_align_logical = from.text_align_logical;
            to.block_align = from.block_align;
        } else if (p == "direction") {
            to.rtl = from.rtl;
        }
        else if (p == "text-transform") to.text_transform = from.text_transform;
        else if (p == "word-break") to.word_break = from.word_break, to.break_word = from.break_word;
        else if (p == "overflow-wrap" || p == "word-wrap") to.overflow_wrap = from.overflow_wrap;
        else if (p == "white-space" || p == "white-space-collapse" || p == "text-wrap-mode") to.white_space = from.white_space;
        else if (p == "text-overflow") to.text_overflow_ellipsis = from.text_overflow_ellipsis;
        else if (p == "pointer-events") to.pointer_events_none = from.pointer_events_none;
        else if (p == "cursor") to.cursor = from.cursor;
        else if (p == "-webkit-line-clamp" || p == "line-clamp") to.line_clamp = from.line_clamp;
        else if (p == "-webkit-box-orient" || p == "box-orient") to.box_orient_vertical = from.box_orient_vertical;
        else if (p == "list-style-type") to.list_style = from.list_style;
        else if (p == "list-style") to.list_style = from.list_style, to.list_inside = from.list_inside, to.list_image = from.list_image;
        else if (p == "list-style-image") to.list_image = from.list_image;
        else if (p == "list-style-position") to.list_inside = from.list_inside;
        else if (p == "text-indent") to.text_indent = from.text_indent;
        else if (p == "text-wrap" || p == "text-wrap-style") to.balance = from.balance;
        else if (p == "letter-spacing") to.letter_spacing = from.letter_spacing;
        else if (p == "word-spacing") to.word_spacing = from.word_spacing;
        else if (p == "tab-size" || p == "-moz-tab-size") to.tab_size = from.tab_size, to.tab_px = from.tab_px;
        else if (p == "caption-side") to.caption_bottom = from.caption_bottom;
        else if (p == "scrollbar-width") to.scrollbar_none = from.scrollbar_none;
        else if (p == "user-select" || p == "-webkit-user-select") to.unselectable = from.unselectable;
        else if (p == "text-align-last") to.last_line = from.last_line;
        else if (p == "hyphens" || p == "-webkit-hyphens") to.hyphens_none = from.hyphens_none;
        else if (p == "image-rendering") to.pixelated = from.pixelated;
        else if (p == "quotes") to.quotes = from.quotes;
        else if (p == "empty-cells") to.hides_empty_cells = from.hides_empty_cells;
        else if (p == "accent-color") to.accent_set = from.accent_set, to.accent = from.accent;
        else if (p == "text-underline-offset") to.underline_offset = from.underline_offset;
        else if (p == "text-decoration-thickness") to.line_thickness = from.line_thickness;
        else if (p == "text-decoration-color") to.line_color_set = from.line_color_set, to.line_color = from.line_color;
        else if (p == "-webkit-text-fill-color") { to.has_text_fill = from.has_text_fill; to.text_fill = from.text_fill; }
        else if (p == "visibility") to.hidden = from.hidden;
        else if (p == "border-spacing") to.border_spacing = from.border_spacing;
        else if (p == "border-collapse") to.border_collapse = from.border_collapse;
        else if (p == "fill") to.fill = from.fill;
        else if (p == "stroke") to.stroke = from.stroke;
        else if (p == "stroke-width") to.stroke_width = from.stroke_width;
        else if (p == "stroke-miterlimit") to.stroke_miterlimit = from.stroke_miterlimit;
        else if (p == "stroke-dashoffset") to.stroke_dashoffset = from.stroke_dashoffset;
        else if (p == "stroke-dasharray") to.stroke_dasharray = from.stroke_dasharray;
        else if (p == "fill-opacity") to.fill_opacity = from.fill_opacity;
        else if (p == "stroke-opacity") to.stroke_opacity = from.stroke_opacity;
        else if (p == "fill-rule") to.fill_evenodd = from.fill_evenodd;
        else if (p == "stroke-linecap") to.stroke_linecap = from.stroke_linecap;
        else if (p == "stroke-linejoin") to.stroke_linejoin = from.stroke_linejoin;
        else if (p == "paint-order") to.stroke_first = from.stroke_first;
        else if (p == "vector-effect") to.non_scaling_stroke = from.non_scaling_stroke;
        else return false;
        return true;
    }

    static void copyAny(ComputedStyle& to, const ComputedStyle& from, std::string_view p) {
        // (Tailwind's a { text-decoration: inherit }: without it a link kept the user agent's
        // underline, weather.go.kr's menu all underlined.)
        if (p == "text-decoration" || p == "text-decoration-line") {
            to.underline = from.underline;
            to.line_through = from.line_through;
            if (p == "text-decoration") {
                to.line_color_set = from.line_color_set;
                to.line_color = from.line_color;
                to.line_thickness = from.line_thickness;
            }
            return;
        }
        if (p == "grid-template-columns") { to.grid_columns = from.grid_columns; return; }
        if (p == "grid-template-rows") { to.grid_rows = from.grid_rows; return; }
        if (p == "grid-template-areas") { to.grid_areas = from.grid_areas; return; }
        if (p == "grid-auto-columns") { to.grid_auto_columns = from.grid_auto_columns; return; }
        if (p == "grid-auto-rows") { to.grid_auto_rows = from.grid_auto_rows; return; }
        if (p == "grid-auto-flow") { to.grid_flow_column = from.grid_flow_column; to.grid_dense = from.grid_dense; return; }
        if (p == "grid-row-start" || p == "grid-row") to.grid_row_start = from.grid_row_start;
        if (p == "grid-row-end" || p == "grid-row") to.grid_row_end = from.grid_row_end;
        if (p == "grid-column-start" || p == "grid-column") to.grid_column_start = from.grid_column_start;
        if (p == "grid-column-end" || p == "grid-column") to.grid_column_end = from.grid_column_end;
        if (p.starts_with("grid-row") || p.starts_with("grid-column")) return;
        if (p == "justify-items") { to.justify_items = from.justify_items; return; }
        if (p == "justify-self") { to.justify_self = from.justify_self; return; }
        // Flexbox's, under initial, inherit and unset (nationalgeographic.com's `order: unset`
        // at wide widths put its stories list back first; kept at 2, it went to the right).
        if (p == "order") { to.order = from.order; return; }
        if (p == "flex-grow" || p == "flex") to.flex_grow = from.flex_grow;
        if (p == "flex-shrink" || p == "flex") to.flex_shrink = from.flex_shrink;
        if (p == "flex-basis" || p == "flex") to.flex_basis = from.flex_basis;
        if (p == "flex" || p == "flex-grow" || p == "flex-shrink" || p == "flex-basis") return;
        if (p == "flex-direction" || p == "flex-flow") { to.flex_column = from.flex_column; to.flex_reverse = from.flex_reverse; }
        if (p == "flex-wrap" || p == "flex-flow") to.flex_wrap = from.flex_wrap;
        if (p == "flex-direction" || p == "flex-wrap" || p == "flex-flow") return;
        if (p == "justify-content") { to.justify_content = from.justify_content; return; }
        if (p == "align-items") { to.align_items = from.align_items; return; }
        if (p == "align-self") { to.align_self = from.align_self; return; }
        if (p == "align-content") { to.align_content = from.align_content; return; }
        // gap: inherit (WordPress's navigation lists take their nav's: techcrunch.com's menu)
        if (p == "gap" || p == "grid-gap" || p == "row-gap" || p == "grid-row-gap") { to.row_gap = from.row_gap; to.row_gap_pct = from.row_gap_pct; to.row_gap_expr = from.row_gap_expr; }
        if (p == "gap" || p == "grid-gap" || p == "column-gap" || p == "grid-column-gap") { to.column_gap = from.column_gap; to.column_gap_pct = from.column_gap_pct; to.column_gap_expr = from.column_gap_expr; }
        if (p == "gap" || p == "grid-gap" || p == "row-gap" || p == "column-gap" || p == "grid-row-gap" || p == "grid-column-gap") return;
        if (copyInherited(to, from, p)) return;
        const auto sides = [&](auto& dst, const auto& src, std::string_view base) {
            if (p == base) std::copy(std::begin(src), std::end(src), std::begin(dst));
            else if (p == std::string(base) + "-top") dst[Top] = src[Top];
            else if (p == std::string(base) + "-right") dst[Right] = src[Right];
            else if (p == std::string(base) + "-bottom") dst[Bottom] = src[Bottom];
            else if (p == std::string(base) + "-left") dst[Left] = src[Left];
        };
        sides(to.margin, from.margin, "margin");
        sides(to.padding, from.padding, "padding");
        if (p == "display") {
            to.display = from.display;
            to.webkit_box = from.webkit_box;
        }
        else if (p == "vertical-align") to.vertical_align = from.vertical_align;
        else if (p == "float") to.float_side = from.float_side;
        else if (p == "clear") to.clear = from.clear;
        else if (p == "position") { to.position = from.position; to.sticky = from.sticky; }
        else if (p == "overflow" || p == "overflow-x" || p == "overflow-y") {
            to.overflow_clip = from.overflow_clip;
            if (p != "overflow-y") to.scrolls_x = from.scrolls_x, to.hides_x = from.hides_x;
            if (p != "overflow-x") to.scrolls_y = from.scrolls_y, to.hides_y = from.hides_y;
        }
        else if (p == "scroll-behavior") to.scroll_smooth = from.scroll_smooth;
        else if (p == "scroll-snap-type") std::copy(std::begin(from.snap_type), std::end(from.snap_type), to.snap_type);
        else if (p == "scroll-snap-align") std::copy(std::begin(from.snap_align), std::end(from.snap_align), to.snap_align);
        else if (p.starts_with("scroll-padding")) std::copy(std::begin(from.scroll_padding), std::end(from.scroll_padding), to.scroll_padding);
        else if (p.starts_with("scroll-margin")) std::copy(std::begin(from.scroll_margin), std::end(from.scroll_margin), to.scroll_margin);
        else if (p == "container-type") to.container_type = from.container_type;
        else if (p == "container-name") to.container_names = from.container_names;
        else if (p == "container") to.container_type = from.container_type, to.container_names = from.container_names;
        else if (p == "width") { to.width = from.width; to.width_keyword = from.width_keyword; }
        else if (p == "height") {
            to.height = from.height;
            to.height_fit = from.height_fit;
        }
        else if (p == "min-width") {
            to.min_width = from.min_width;
            to.min_width_keyword = from.min_width_keyword;
        }
        else if (p == "min-height") to.min_height = from.min_height;
        else if (p == "max-width") to.max_width = from.max_width;
        else if (p == "max-height") to.max_height = from.max_height;
        else if (p == "background-color") to.background = from.background;
        else if (p == "background") { to.background = from.background; to.background_layers = from.background_layers; to.background_clip_text = from.background_clip_text; }
        else if (p == "background-clip" || p == "-webkit-background-clip") { to.background_layers = from.background_layers; to.background_clip_text = from.background_clip_text; }
        else if (p.starts_with("background-")) to.background_layers = from.background_layers;
        else if (p == "mask" || p == "-webkit-mask" || p.starts_with("mask-") || p.starts_with("-webkit-mask-")) { to.mask_layers = from.mask_layers; to.masked = from.masked; to.mask_composite = from.mask_composite; }
        else if (p == "stop-color") to.stop_color = from.stop_color;
        else if (p == "stop-opacity") to.stop_opacity = from.stop_opacity;
        else if (p == "clip-path") to.clip_path = from.clip_path;
        else if (p == "opacity") to.opacity = from.opacity;
        else if (p == "mix-blend-mode") to.blend = from.blend;
        else if (p == "box-sizing") to.border_box = from.border_box;
        else if (p == "object-fit") to.object_fit = from.object_fit;
        else if (p == "aspect-ratio") { to.aspect_ratio = from.aspect_ratio; to.aspect_auto = from.aspect_auto; }
        else if (p == "object-position") { to.object_x = from.object_x; to.object_y = from.object_y; }
        else if (p == "box-shadow") to.box_shadow = from.box_shadow;
        else if (p == "z-index") to.z_index = from.z_index, to.z_set = from.z_set;
        else if (p == "filter") to.filter = from.filter;
        else if (p == "backdrop-filter") to.backdrop_filter = from.backdrop_filter;
        else if (p == "transform") {
            to.transform_shift[0] = from.transform_shift[0];
            to.transform_shift[1] = from.transform_shift[1];
            std::copy(std::begin(from.transform_linear), std::end(from.transform_linear), to.transform_linear);
            to.transform_list = from.transform_list;
        }
        else if (p == "rotate") to.rotate_deg = from.rotate_deg;
        else if (p == "scale") { to.scale_prop[0] = from.scale_prop[0]; to.scale_prop[1] = from.scale_prop[1]; }
        else if (p == "transform-origin") { to.transform_origin[0] = from.transform_origin[0]; to.transform_origin[1] = from.transform_origin[1]; }
        else if (p == "translate") { to.translate_shift[0] = from.translate_shift[0]; to.translate_shift[1] = from.translate_shift[1]; }
        else if (p.ends_with("radius")) {
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 2; ++j) to.radius[i][j] = from.radius[i][j];
        }
        else if (p.starts_with("border") && p != "border-collapse" && p != "border-spacing" && !p.starts_with("border-image")) {
            // Only the sides and the parts it names: "border-color: inherit" after a width
            // and a style isn't the parent's whole border (lotteon.com's search box lost its
            // outline to its parent's none).
            std::string_view rest = std::string_view(p).substr(6);
            int only = -1;
            constexpr std::string_view kSides[4] = {"-top", "-right", "-bottom", "-left"};
            for (int i = 0; i < 4; ++i)
                if (rest.starts_with(kSides[i])) {
                    only = i;
                    rest.remove_prefix(kSides[i].size());
                    break;
                }
            const bool width = rest.empty() || rest == "-width", style = rest.empty() || rest == "-style", color = rest.empty() || rest == "-color";
            for (int i = 0; i < 4; ++i) {
                if (only >= 0 && i != only) continue;
                if (width) to.border_width[i] = from.border_width[i];
                if (style) to.border_style[i] = from.border_style[i];
                if (color) to.border_color[i] = from.border_color[i];
            }
        }
        else if (p == "top") to.offset[Top] = from.offset[Top];
        else if (p == "right") to.offset[Right] = from.offset[Right];
        else if (p == "bottom") to.offset[Bottom] = from.offset[Bottom];
        else if (p == "left") to.offset[Left] = from.offset[Left];
    }

    // A logical property's physical one, for horizontal left-to-right text; others as they are.
    // A declaration's physical name, by its number (not a hash of its name each time).
    const std::string& physicalOf(const Declaration& d) {
        static const std::string kItself;
        if (!d.id) return physical(d.name);
        if (d.id >= physical_by_id_.size()) physical_by_id_.resize(d.id + 1u, nullptr);
        const std::string*& known = physical_by_id_[d.id];
        if (!known) {
            const std::string& p = physical(d.name);
            known = &p == &d.name ? &kItself : &p;
        }
        return known == &kItself ? d.name : *known;
    }
    static const std::string& physical(const std::string& p) {
        static const std::unordered_map<std::string, std::string> map = [] {
            std::unordered_map<std::string, std::string> m;
            const std::pair<const char*, const char*> sides[] = {
                {"inline-start", "left"}, {"inline-end", "right"}, {"block-start", "top"}, {"block-end", "bottom"}};
            for (const auto& [logical, phys] : sides) {
                m[std::string("margin-") + logical] = std::string("margin-") + phys;
                m[std::string("padding-") + logical] = std::string("padding-") + phys;
                m[std::string("inset-") + logical] = phys;
                m[std::string("border-") + logical] = std::string("border-") + phys;
                for (const char* part : {"-width", "-style", "-color"})
                    m[std::string("border-") + logical + part] = std::string("border-") + phys + part;
            }
            m["inline-size"] = "width";
            m["block-size"] = "height";
            m["min-inline-size"] = "min-width";
            m["max-inline-size"] = "max-width";
            m["min-block-size"] = "min-height";
            m["max-block-size"] = "max-height";
            m["border-start-start-radius"] = "border-top-left-radius";
            m["border-start-end-radius"] = "border-top-right-radius";
            m["border-end-start-radius"] = "border-bottom-left-radius";
            m["border-end-end-radius"] = "border-bottom-right-radius";
            return m;
        }();
        const auto it = map.find(p);
        return it == map.end() ? p : it->second;
    }

    static bool timeOf(const Token& t, float& out) {
        if (t.type == TokenType::Dimension) {
            const std::string u = lower(t.text);
            if (u == "s") { out = static_cast<float>(t.number); return true; }
            if (u == "ms") { out = static_cast<float>(t.number / 1000); return true; }
            return false;
        }
        if (t.type == TokenType::Number && t.number == 0) { out = 0; return true; }
        return false;
    }

    // transition, animation and their longhands (kept apart until all are known).
    void setMotion(ComputedStyle& s, const std::string& p, const Tokens& v) {
        auto m = s.motion ? std::make_shared<MotionDecls>(*s.motion) : std::make_shared<MotionDecls>();
        const std::vector<Tokens> parts = commaParts(v);
        const auto words = [](const Tokens& part) {
            std::vector<std::string> out;
            for (const Token& t : part)
                if (t.type == TokenType::Ident || t.type == TokenType::String) out.push_back(t.type == TokenType::String ? t.text : t.text);
            return out;
        };
        const auto times = [&](std::vector<float>& into) {
            into.clear();
            for (const Tokens& part : parts)
                for (const Token& t : part)
                    if (float f; timeOf(t, f)) { into.push_back(f); break; }
        };
        const auto easings = [&](std::vector<Easing>& into) {
            into.clear();
            for (const Tokens& part : parts) {
                size_t k = 0;
                skipWs(part, k);
                if (Easing e; easingAt(part, k, e)) into.push_back(e);
            }
        };
        using D = AnimationSpec::Direction;
        const auto directionOf = [](const std::string& w, D& d) {
            if (w == "normal") d = D::Normal;
            else if (w == "reverse") d = D::Reverse;
            else if (w == "alternate") d = D::Alternate;
            else if (w == "alternate-reverse") d = D::AlternateReverse;
            else return false;
            return true;
        };
        const auto fillOf = [](const std::string& w, int& f) {
            if (w == "none") f = 0;
            else if (w == "forwards") f = 1;
            else if (w == "backwards") f = 2;
            else if (w == "both") f = 3;
            else return false;
            return true;
        };
        if (p == "transition-property") {
            m->t_props.clear();
            for (const Tokens& part : parts)
                for (const std::string& w : words(part)) { m->t_props.push_back(lower(w)); break; }
        } else if (p == "transition-duration") times(m->t_durations);
        else if (p == "transition-delay") times(m->t_delays);
        else if (p == "transition-timing-function") easings(m->t_easings);
        else if (p == "transition") {
            m->t_props.clear(), m->t_durations.clear(), m->t_delays.clear(), m->t_easings.clear();
            for (const Tokens& part : parts) {
                std::string prop = "all";
                float duration = 0, delay = 0;
                int seen = 0;
                Easing e;
                for (size_t k = 0; k < part.size();) {
                    const size_t at = k;
                    if (float f; timeOf(part[k], f)) { (seen++ ? delay : duration) = f; ++k; continue; }
                    if (Easing x; easingAt(part, k, x)) { e = x; continue; }
                    k = at;
                    if (part[k].type == TokenType::Ident && lower(part[k].text) != "allow-discrete" && lower(part[k].text) != "normal") prop = lower(part[k].text);
                    ++k;
                }
                m->t_props.push_back(prop), m->t_durations.push_back(duration), m->t_delays.push_back(delay), m->t_easings.push_back(e);
            }
        } else if (p == "animation-name") {
            m->a_names.clear();
            for (const Tokens& part : parts)
                for (const std::string& w : words(part)) { m->a_names.push_back(w); break; }
        } else if (p == "animation-duration") times(m->a_durations);
        else if (p == "animation-delay") times(m->a_delays);
        else if (p == "animation-timing-function") easings(m->a_easings);
        else if (p == "animation-iteration-count") {
            m->a_counts.clear();
            for (const Tokens& part : parts)
                for (const Token& t : part) {
                    if (t.type == TokenType::Number && t.number >= 0) m->a_counts.push_back(static_cast<float>(t.number));
                    else if (t.type == TokenType::Ident && lower(t.text) == "infinite") m->a_counts.push_back(INFINITY);
                }
        } else if (p == "animation-direction") {
            m->a_directions.clear();
            for (const Tokens& part : parts)
                for (const std::string& w : words(part))
                    if (D d; directionOf(lower(w), d)) m->a_directions.push_back(d);
        } else if (p == "animation-fill-mode") {
            m->a_fills.clear();
            for (const Tokens& part : parts)
                for (const std::string& w : words(part))
                    if (int f; fillOf(lower(w), f)) m->a_fills.push_back(f);
        } else if (p == "animation-play-state") {
            m->a_paused.clear();
            for (const Tokens& part : parts)
                for (const std::string& w : words(part)) m->a_paused.push_back(lower(w) == "paused");
        } else if (p == "animation") {
            m->a_names.clear(), m->a_durations.clear(), m->a_delays.clear(), m->a_easings.clear(), m->a_counts.clear(), m->a_directions.clear(), m->a_fills.clear(), m->a_paused.clear();
            for (const Tokens& part : parts) {
                std::string name = "none";
                float duration = 0, delay = 0, count = 1;
                int seen = 0, fill = 0;
                bool paused = false, has_easing = false, has_dir = false, has_fill = false, has_state = false, has_count = false;
                D dir = D::Normal;
                Easing e;
                for (size_t k = 0; k < part.size();) {
                    const size_t at = k;
                    const Token& t = part[k];
                    if (t.type == TokenType::Number && !has_count && t.number >= 0) { count = static_cast<float>(t.number), has_count = true; ++k; continue; }
                    if (float f; timeOf(t, f)) { (seen++ ? delay : duration) = f; ++k; continue; }
                    if (Easing x; !has_easing && easingAt(part, k, x)) { e = x, has_easing = true; continue; }
                    k = at + 1;
                    if (t.type == TokenType::String) { name = t.text; continue; }
                    if (t.type != TokenType::Ident) continue;
                    const std::string w = lower(t.text);
                    if (!has_count && w == "infinite") count = INFINITY, has_count = true;
                    else if (!has_dir && directionOf(w, dir)) has_dir = true;
                    else if (!has_fill && fillOf(w, fill)) has_fill = true;
                    else if (!has_state && (w == "running" || w == "paused")) paused = w == "paused", has_state = true;
                    else name = t.text;
                }
                m->a_names.push_back(name), m->a_durations.push_back(duration), m->a_delays.push_back(delay), m->a_easings.push_back(e);
                m->a_counts.push_back(count), m->a_directions.push_back(dir), m->a_fills.push_back(fill), m->a_paused.push_back(paused);
            }
        } else {
            return;
        }
        s.motion = std::move(m);
    }

    // Keyframes' declarations made styles: the element's own, with each frame's.
    std::shared_ptr<const std::vector<AnimationSpec::Frame>> framesOf(const std::vector<css::KeyframesRule::Frame>& rule, const ComputedStyle& s,
                                                                      const ComputedStyle& parent) {
        auto frames = std::make_shared<std::vector<AnimationSpec::Frame>>();
        for (const css::KeyframesRule::Frame& k : rule) {
            AnimationSpec::Frame f;
            auto style = std::make_shared<ComputedStyle>(s);
            style->transitions.reset();
            style->animations.reset();
            for (const Declaration& d : k.declarations) {
                std::string name = d.name;
                if (name.starts_with("-webkit-")) name = name.substr(8);
                if (name == "animation-timing-function") {
                    size_t w = 0;
                    skipWs(d.value, w);
                    if (easingAt(d.value, w, f.easing)) f.has_easing = true;
                    continue;
                }
                const uint32_t bits = movingBits(name);
                if (!bits || name == "border" || name == "all") continue;
                if (name == "color" || name == "font-size") {
                    Tokens sub;
                    size_t budget = kMaxVarTokens;
                    const Tokens* v = &d.value;
                    if (hasVar(*v)) {
                        if (!substitute(*v, *style, sub, 0, budget)) continue;
                        v = &sub;
                    }
                    if (name == "color") {
                        Color col;
                        if (!parseColor(*v, parent.color, col)) continue;
                        style->color = col;
                    } else {
                        size_t w = 0;
                        skipWs(*v, w);
                        setFontSize(*style, *v, w, parent.font_size, parent.font_keyword);
                    }
                } else {
                    apply(*style, parent, name, d.value);
                }
                f.bits |= bits;
            }
            f.style = std::move(style);
            for (const float at : k.offsets) {
                f.offset = at;
                frames->push_back(f);
            }
        }
        std::stable_sort(frames->begin(), frames->end(), [](const auto& x, const auto& y) { return x.offset < y.offset; });
        return frames;
    }

    // Those properties put together, the keyframes' styles with them.
    void finishMotion(ComputedStyle& s, const ComputedStyle& parent) {
        if (!s.motion) return;
        const MotionDecls m = *s.motion;
        s.motion.reset();
        const auto pick = [](const auto& list, size_t i, auto fallback) -> decltype(fallback) { return list.empty() ? fallback : list[i % list.size()]; };
        const bool timed = std::any_of(m.t_durations.begin(), m.t_durations.end(), [](float d) { return d > 0; }) ||
                           std::any_of(m.t_delays.begin(), m.t_delays.end(), [](float d) { return d > 0; });
        if (timed) {
            auto list = std::make_shared<TransitionList>();
            const size_t n = m.t_props.empty() ? 1 : m.t_props.size();
            for (size_t i = 0; i < n && i < 100; ++i) {
                TransitionSpec t;
                t.property = pick(m.t_props, i, std::string("all"));
                if (t.property == "none") continue;
                t.bits = movingBits(t.property);
                t.duration = std::max(0.0f, pick(m.t_durations, i, 0.0f));
                t.delay = pick(m.t_delays, i, 0.0f);
                t.easing = pick(m.t_easings, i, Easing{});
                list->push_back(std::move(t));
            }
            if (!list->empty()) s.transitions = std::move(list);
        }
        auto list = std::make_shared<AnimationList>();
        for (size_t i = 0; i < m.a_names.size() && i < 32; ++i) {
            if (m.a_names[i] == "none") continue;
            const auto it = keyframes_.find(m.a_names[i]);
            if (it == keyframes_.end()) continue;
            AnimationSpec a;
            a.name = m.a_names[i];
            a.duration = std::max(0.0f, pick(m.a_durations, i, 0.0f));
            a.delay = pick(m.a_delays, i, 0.0f);
            a.easing = pick(m.a_easings, i, Easing{});
            a.iterations = pick(m.a_counts, i, 1.0f);
            a.direction = pick(m.a_directions, i, AnimationSpec::Direction::Normal);
            const int fill = pick(m.a_fills, i, 0);
            a.fill_forwards = fill & 1;
            a.fill_backwards = fill & 2;
            a.paused = !m.a_paused.empty() && m.a_paused[i % m.a_paused.size()];
            a.frames = framesOf(it->second->frames, s, parent);
            list->push_back(std::move(a));
        }
        if (!list->empty()) s.animations = std::move(list);
    }

    // (`known_physical`: the name's physical one, if already looked up: physicalOf.)
    void apply(ComputedStyle& s, const ComputedStyle& parent, const std::string& logical, const Tokens& raw,
               const std::string* known_physical = nullptr) {
        // A view of the name: a comparison with a literal of another length fails at once,
        // not in libc (half of apply()'s own time went to comparing names).
        const Word p = known_physical ? *known_physical : physical(logical);
        Tokens substituted;
        const Tokens* vp = &raw;
        if (hasVar(raw)) {
            size_t budget = kMaxVarTokens;
            if (!substitute(raw, s, substituted, 0, budget)) {
                // Invalid at computed time: as if "unset".
                ComputedStyle initial;
                if (copyInherited(s, parent, p)) return;
                copyAny(s, initial, p);
                return;
            }
            vp = &substituted;
        }
        Tokens lightened;
        if (hasLightDark(*vp)) {
            lightened = schemeOf(*vp, s.dark_scheme);
            vp = &lightened;
        }
        const Tokens& v = *vp;
        const std::string kw_text = keyword(v);
        const Word kw = kw_text;
        // border-block, border-inline and their -width, -style and -color: the two sides of an
        // axis (Tailwind v4's border-y-4 is border-block-width: hankookilbo.com's ▸ bullets, a
        // border triangle). Two values for -width/-style/-color are start and end.
        if (p.starts_with("border-block") || p.starts_with("border-inline")) {
            const bool block = p.starts_with("border-block");
            const std::string part = std::string(p.substr(block ? 12 : 13));   // "", "-width", "-style", "-color"
            if (part.empty() || part == "-width" || part == "-style" || part == "-color") {
                const char* first = block ? "border-top" : "border-left";
                const char* second = block ? "border-bottom" : "border-right";
                Tokens a = v, b = v;
                if (!part.empty()) {
                    // Split at the top-level whitespace between two values, if there are two.
                    std::vector<Tokens> values(1);
                    int depth = 0;
                    for (const Token& t : v) {
                        if (t.type == TokenType::Function || t.type == TokenType::LeftParen) ++depth;
                        if (t.type == TokenType::RightParen) --depth;
                        if (t.type == TokenType::Whitespace && depth == 0) {
                            if (!values.back().empty()) values.emplace_back();
                            continue;
                        }
                        values.back().push_back(t);
                    }
                    if (values.back().empty()) values.pop_back();
                    if (values.size() == 2) {
                        a = values[0];
                        b = values[1];
                    }
                }
                apply(s, parent, std::string(first) + part, a);
                apply(s, parent, std::string(second) + part, b);
                return;
            }
        }
        {
            const std::string_view bare = std::string_view(p).starts_with("-webkit-") ? std::string_view(p).substr(8) : std::string_view(p);
            if (bare.starts_with("transition") || bare.starts_with("animation")) {
                if (kw != "inherit") setMotion(s, std::string(bare), kw == "initial" || kw == "unset" || kw == "revert" ? Tokens{} : v);
                return;
            }
        }
        if (p.starts_with("border") && !p.ends_with("radius") && p != "border-spacing" && p != "border-collapse" &&
            (kw == "inherit" || kw == "initial" || kw == "unset" || kw == "revert")) {
            const bool from_parent = kw == "inherit";
            // Only the sides and the parts it names: "border-color: inherit" after a width and
            // a style is the parent's colour, not its whole border (lotteon.com's search box
            // lost its outline to its parent's none).
            std::string_view rest = std::string_view(p).substr(6);
            int only = -1;
            constexpr std::string_view kSides[4] = {"-top", "-right", "-bottom", "-left"};
            for (int i = 0; i < 4; ++i)
                if (rest.starts_with(kSides[i])) {
                    only = i;
                    rest.remove_prefix(kSides[i].size());
                    break;
                }
            const bool width = rest.empty() || rest == "-width", style = rest.empty() || rest == "-style", color = rest.empty() || rest == "-color";
            for (int side = 0; side < 4; ++side) {
                if (only >= 0 && side != only) continue;
                if (width) s.border_width[side] = from_parent ? parent.border_width[side] : 3.0f;
                if (color) s.border_color[side] = from_parent ? parent.border_color[side] : s.color;
                if (style) {
                    border_none_[side] = from_parent ? parent.border_width[side] == 0 : true;
                    s.border_style[side] = from_parent ? parent.border_style[side] : BorderStyle::None;
                }
            }
            return;
        }
        if (kw == "inherit") {
            copyAny(s, parent, p);
            return;
        }
        if (kw == "initial") {
            ComputedStyle initial;
            copyAny(s, initial, p);
            return;
        }
        if (kw == "unset" || kw == "revert" || kw == "revert-layer") {
            if (!copyInherited(s, parent, p)) {
                ComputedStyle initial;
                copyAny(s, initial, p);
            }
            return;
        }
        size_t i = 0;
        skipWs(v, i);
        const LengthContext c = lengthContext(s);
        const auto oneLength = [&](Length& into, bool allow_auto) {
            size_t k = i;
            Length l;
            if (lengthAt(v, k, c, l, allow_auto)) into = l;
        };
        const auto oneColor = [&](Color& into) {
            Color parsed;
            if (parseColor(v, s.color, parsed)) into = parsed;
        };

        if (p == "display") { if (!kw.empty()) setDisplay(s, kw_text); return; }
        if (p == "float") {
            s.float_side = kw == "left" || kw == "inline-start" ? Float::Left : kw == "right" || kw == "inline-end" ? Float::Right : Float::None;
            return;
        }
        if (p == "clear") {
            s.clear = kw == "left" ? Clear::Left : kw == "right" ? Clear::Right : kw == "both" ? Clear::Both : Clear::None;
            return;
        }
        if (p == "scroll-behavior") {
            s.scroll_smooth = kw == "inherit" ? parent.scroll_smooth : kw == "smooth";
            return;
        }
        if (p == "scroll-snap-type" || p == "scroll-snap-align") {
            if (kw == "inherit") {
                if (p == "scroll-snap-type") std::copy(std::begin(parent.snap_type), std::end(parent.snap_type), s.snap_type);
                else std::copy(std::begin(parent.snap_align), std::end(parent.snap_align), s.snap_align);
                return;
            }
            std::vector<std::string> words;
            for (size_t start : valueStarts(v))
                if (v[start].type == TokenType::Ident) words.push_back(lower(v[start].text));
            if (words.empty()) return;
            if (p == "scroll-snap-type") {
                // x, y or both; then how strictly (only if near, unless it says).
                const std::string& way = words[0];
                const auto how = words.size() > 1 && words[1] == "mandatory" ? ComputedStyle::Snap::Always : ComputedStyle::Snap::Near;
                s.snap_type[0] = way == "x" || way == "inline" || way == "both" ? how : ComputedStyle::Snap::None;
                s.snap_type[1] = way == "y" || way == "block" || way == "both" ? how : ComputedStyle::Snap::None;
            } else {
                // Down, then across; one is both's.
                const auto at = [](const std::string& w) {
                    return w == "start" ? ComputedStyle::SnapTo::Start : w == "center" ? ComputedStyle::SnapTo::Center : w == "end" ? ComputedStyle::SnapTo::End : ComputedStyle::SnapTo::None;
                };
                s.snap_align[1] = at(words[0]);
                s.snap_align[0] = at(words.size() > 1 ? words[1] : words[0]);
            }
            return;
        }
        if (p.starts_with("scroll-padding") || p.starts_with("scroll-margin")) {
            const bool inside = p.starts_with("scroll-padding");
            float* const to = inside ? s.scroll_padding : s.scroll_margin;
            const std::string_view side = std::string_view(p).substr(inside ? 14 : 13);
            Length sides[4];
            setBoxSides(sides, v, c, inside);
            const auto put = [&](size_t which, const Length& l) { to[which] = inside ? std::max(0.0f, l.resolve(0)) : l.resolve(0); };
            if (side.empty()) for (size_t i = 0; i < 4; ++i) put(i, sides[i]);
            else if (side == "-inline") put(Left, sides[Top]), put(Right, sides[Right]);
            else if (side == "-block") put(Top, sides[Top]), put(Bottom, sides[Right]);
            else if (side == "-top" || side == "-block-start") put(Top, sides[Top]);
            else if (side == "-right" || side == "-inline-end") put(Right, sides[Top]);
            else if (side == "-bottom" || side == "-block-end") put(Bottom, sides[Top]);
            else if (side == "-left" || side == "-inline-start") put(Left, sides[Top]);
            return;
        }
        if (p == "overflow" || p == "overflow-x" || p == "overflow-y") {
            // initial, unset and revert are its initial value, visible (megabox.co.kr's popup,
            // overflow: unset over an earlier hidden, cut its close button in four).
            if (kw == "inherit") {
                s.overflow_clip = parent.overflow_clip;
                if (p != "overflow-y") s.scrolls_x = parent.scrolls_x, s.hides_x = parent.hides_x;
                if (p != "overflow-x") s.scrolls_y = parent.scrolls_y, s.hides_y = parent.hides_y;
                return;
            }
            const auto starts = valueStarts(v);
            bool clip = false;
            bool scrolls[2] = {false, false}, hides[2] = {false, false};   // across, down: one value is both's
            size_t values = 0;
            for (size_t start : starts)
                if (v[start].type == TokenType::Ident) {
                    const std::string k = lower(v[start].text);
                    const bool scroll = k == "auto" || k == "scroll" || k == "overlay";
                    const bool hide = k == "hidden" || k == "clip";
                    if (values == 0) scrolls[0] = scrolls[1] = scroll, hides[0] = hides[1] = hide;
                    else if (values == 1) scrolls[1] = scroll, hides[1] = hide;
                    ++values;
                    if (k != "visible" && k != "initial" && k != "unset" && k != "revert" && k != "revert-layer") clip = true;
                }
            if (p == "overflow" || clip) s.overflow_clip = clip;
            if (values && p != "overflow-y") s.scrolls_x = scrolls[0], s.hides_x = hides[0];
            if (values && p != "overflow-x") s.scrolls_y = scrolls[1], s.hides_y = hides[1];
            return;
        }
        if (p == "border-radius") {
            // Up to four horizontal radii, then maybe "/" and up to four vertical ones.
            std::vector<Length> lists[2];
            int which = 0;
            for (size_t start : valueStarts(v)) {
                if (v[start].type == TokenType::Delim && v[start].text == "/") {
                    if (which == 1) return;
                    which = 1;
                    continue;
                }
                size_t k = start;
                Length l;
                if (!lengthAt(v, k, c, l, false) || l.px < 0 || l.percent < 0 || lists[which].size() == 4) return;
                lists[which].push_back(l);
            }
            if (lists[0].empty() || (which == 1 && lists[1].empty())) return;
            if (which == 0) lists[1] = lists[0];
            for (int axis = 0; axis < 2; ++axis) {
                const std::vector<Length>& l = lists[axis];
                const Length tl = l[0], tr = l.size() > 1 ? l[1] : l[0], br = l.size() > 2 ? l[2] : l[0], bl = l.size() > 3 ? l[3] : tr;
                s.radius[0][axis] = tl;
                s.radius[1][axis] = tr;
                s.radius[2][axis] = br;
                s.radius[3][axis] = bl;
            }
            return;
        }
        if (p == "border-top-left-radius" || p == "border-top-right-radius" || p == "border-bottom-right-radius" || p == "border-bottom-left-radius") {
            const int corner = p == "border-top-left-radius" ? 0 : p == "border-top-right-radius" ? 1 : p == "border-bottom-right-radius" ? 2 : 3;
            std::vector<Length> got;
            for (size_t start : valueStarts(v)) {
                size_t k = start;
                Length l;
                if (!lengthAt(v, k, c, l, false) || l.px < 0 || l.percent < 0 || got.size() == 2) return;
                got.push_back(l);
            }
            if (got.empty()) return;
            s.radius[corner][0] = got[0];
            s.radius[corner][1] = got.size() > 1 ? got[1] : got[0];
            return;
        }
        if (p == "box-shadow" || p == "-webkit-box-shadow") {
            if (kw == "none") { s.box_shadow = nullptr; return; }
            auto shadows = std::make_shared<std::vector<BoxShadow>>();
            for (const Tokens& part : commaParts(v)) {
                BoxShadow sh;
                sh.color = s.color;
                std::vector<float> lengths;
                for (size_t start : valueStarts(part)) {
                    size_t k = start;
                    if (part[k].type == TokenType::Ident && lower(part[k].text) == "inset") { sh.inset = true; continue; }
                    Length l;
                    if (lengthAt(part, k, c, l, false)) {
                        if (lengths.size() == 4) return;
                        lengths.push_back(l.px);
                        continue;
                    }
                    k = start;
                    Color col;
                    if (!colorFromTokens(part, k, s.color, col)) return;
                    sh.color = col;
                }
                if (lengths.size() < 2) return;
                sh.x = lengths[0];
                sh.y = lengths[1];
                sh.blur = lengths.size() > 2 ? std::max(0.0f, lengths[2]) : 0;
                sh.spread = lengths.size() > 3 ? lengths[3] : 0;
                if (shadows->size() < 16) shadows->push_back(sh);
            }
            s.box_shadow = shadows->empty() ? nullptr : std::move(shadows);
            return;
        }
        if (p == "vertical-align") {
            if (kw == "top") s.vertical_align = VerticalAlign::Top;
            else if (kw == "text-top") s.vertical_align = VerticalAlign::TextTop;
            else if (kw == "middle") s.vertical_align = VerticalAlign::Middle;
            else if (kw == "bottom") s.vertical_align = VerticalAlign::Bottom;
            else if (kw == "text-bottom") s.vertical_align = VerticalAlign::TextBottom;
            else if (kw == "sub") s.vertical_align = VerticalAlign::Sub;
            else if (kw == "super") s.vertical_align = VerticalAlign::Super;
            else s.vertical_align = VerticalAlign::Baseline;
            return;
        }
        if (p == "table-layout") { s.table_fixed = kw == "fixed"; return; }
        if (p == "border-collapse") { s.border_collapse = kw == "collapse"; return; }
        if (p == "border-spacing") {
            Length l;
            size_t k = i;
            if (lengthAt(v, k, c, l, false)) s.border_spacing = std::max(0.0f, l.px);
            return;
        }
        if (p == "content") { setContent(s, v); return; }
        if (p == "counter-reset" || p == "counter-set" || p == "counter-increment") { setCounters(s, std::string(p), v); return; }
        if (p == "mask" || p == "-webkit-mask" || p.starts_with("mask-") || p.starts_with("-webkit-mask-")) {
            const std::string longhand = p == "mask" || p == "-webkit-mask" ? std::string{} : std::string(p.substr(p.find("mask-") + 5));
            if (longhand == "composite") {
                // The first layer's; -webkit- spells them as Porter-Duff operators.
                const std::string first = kw_text.substr(0, kw_text.find_first_of(", "));
                if (first == "add" || first == "source-over") s.mask_composite = 0;
                else if (first == "subtract" || first == "source-out") s.mask_composite = 1;
                else if (first == "intersect" || first == "source-in") s.mask_composite = 2;
                else if (first == "exclude" || first == "xor") s.mask_composite = 3;
                return;
            }
            if (longhand.empty()) s.mask_composite = 0;
            if (longhand.empty()) {
                BackgroundLayers layers;
                if (layersFromShorthand(v, c, s.color, true, layers, nullptr)) s.mask_layers = std::make_shared<BackgroundLayers>(std::move(layers));
                return;
            }
            BackgroundLayers layers = s.mask_layers ? *s.mask_layers : BackgroundLayers{};
            if (!s.mask_layers) layers.origins = {BackgroundBox::Border};
            if (setLayerLonghand(longhand, v, c, s.color, layers)) s.mask_layers = std::make_shared<BackgroundLayers>(std::move(layers));
            return;
        }
        if (p == "fill" || p == "stroke") {
            SvgPaint paint;
            if (!svgPaintFrom(v, s.color, paint)) return;
            (p == "fill" ? s.fill : s.stroke) = paint;
            s.svg_set |= p == "fill" ? kSetFill : kSetStroke;
            return;
        }
        if (p == "stroke-width") { float w = 0; if (svgLengthFrom(v, c, w) && w >= 0) { s.stroke_width = w; s.svg_set |= kSetStrokeWidth; } return; }
        if (p == "stroke-miterlimit") { float m = 0; if (svgNumberFrom(v, m) && m >= 1) { s.stroke_miterlimit = m; s.svg_set |= kSetMiter; } return; }
        if (p == "stroke-dashoffset") { float d = 0; if (svgLengthFrom(v, c, d)) { s.stroke_dashoffset = d; s.svg_set |= kSetDashOffset; } return; }
        if (p == "fill-opacity" || p == "stroke-opacity" || p == "stop-opacity") {
            float o = 0;
            if (!svgNumberFrom(v, o)) return;
            o = std::clamp(o, 0.0f, 1.0f);
            if (p == "fill-opacity") { s.fill_opacity = o; s.svg_set |= kSetFillOpacity; }
            else if (p == "stroke-opacity") { s.stroke_opacity = o; s.svg_set |= kSetStrokeOpacity; }
            else s.stop_opacity = o;
            return;
        }
        if (p == "fill-rule") { s.fill_evenodd = kw == "evenodd"; s.svg_set |= kSetFillRule; return; }
        if (p == "stroke-linecap") { s.stroke_linecap = kw == "round" ? 1 : kw == "square" ? 2 : 0; s.svg_set |= kSetLinecap; return; }
        if (p == "stroke-linejoin") { s.stroke_linejoin = kw == "round" ? 1 : kw == "bevel" ? 2 : 0; s.svg_set |= kSetLinejoin; return; }
        if (p == "vector-effect") { s.non_scaling_stroke = kw == "non-scaling-stroke"; return; }
        if (p == "paint-order") {
            // (Those not named come after, in their usual order: under the fill only when it's said first.)
            for (const css::Token& t : v)
                if (t.type == TokenType::Ident && t.text != "markers") {
                    s.stroke_first = lower(t.text) == "stroke";
                    s.svg_set |= kSetPaintOrder;
                    break;
                }
            return;
        }
        if (p == "stroke-dasharray") {
            s.svg_set |= kSetDash;
            if (kw == "none") { s.stroke_dasharray = nullptr; return; }
            auto dashes = std::make_shared<std::vector<float>>();
            for (size_t start : valueStarts(v)) {
                if (v[start].type == TokenType::Comma) continue;
                Tokens one{v[start]};
                float d = 0;
                if (!svgLengthFrom(one, c, d) || d < 0) return;
                if (dashes->size() < 64) dashes->push_back(d);
            }
            if (dashes->size() % 2) dashes->insert(dashes->end(), dashes->begin(), dashes->end());
            float total = 0;
            for (float d : *dashes) total += d;
            s.stroke_dasharray = total > 0 ? std::move(dashes) : nullptr;
            return;
        }
        if (p == "clip") {
            // rect(t, r, b, l) (commas optional), each a length or auto; auto: no clip.
            size_t k = i;
            if (s.clip_kind == 2) s.clip_kind = 0;
            if (k < v.size() && v[k].type == TokenType::Function && lower(v[k].text) == "rect") {
                std::vector<Length> parts;
                size_t j = k + 1;
                while (j < v.size() && v[j].type != TokenType::RightParen && parts.size() < 4) {
                    if (v[j].type == TokenType::Whitespace || v[j].type == TokenType::Comma) { ++j; continue; }
                    Length l;
                    const size_t before = j;
                    if (!lengthAt(v, j, c, l, true) || j == before) break;
                    parts.push_back(l);
                }
                if (parts.size() == 4 && s.clip_kind != 1) {
                    for (int side = 0; side < 4; ++side) s.clip_box[side] = parts[static_cast<size_t>(side)];
                    s.clip_kind = 2;
                }
            }
            return;
        }
        if (p == "stop-color") { oneColor(s.stop_color); return; }
        if (p == "clip-path") {
            size_t k = i;
            std::string url;
            s.clip_path.clear();
            s.clip_kind = 0;
            s.clip_shape.reset();
            // Any clip-path makes a stacking context, painted in turn with positioned boxes,
            // even one not drawn yet (polygon()): opensuse.org's screenshot went under its
            // frame's positioned ::before.
            if (k < v.size() && !(v[k].type == TokenType::Ident && kw == "none")) s.makes_stacking_context = true;
            // inset(t [r [b [l]]] [round ...]): a rectangle in from the border box's edges.
            if (k < v.size() && v[k].type == TokenType::Function && lower(v[k].text) == "inset") {
                std::vector<Length> ins;
                size_t j = k + 1;
                while (j < v.size() && v[j].type != TokenType::RightParen && ins.size() < 4) {
                    if (v[j].type == TokenType::Whitespace) { ++j; continue; }
                    if (v[j].type == TokenType::Ident && lower(v[j].text) == "round") break;
                    Length l;
                    const size_t before = j;
                    if (!lengthAt(v, j, c, l, false) || j == before) break;
                    ins.push_back(l);
                }
                if (!ins.empty()) {
                    if (ins.size() == 1) ins.push_back(ins[0]);
                    if (ins.size() == 2) ins.push_back(ins[0]);
                    if (ins.size() == 3) ins.push_back(ins[1]);
                    for (int side = 0; side < 4; ++side) s.clip_box[side] = ins[static_cast<size_t>(side)];
                    s.clip_kind = 1;
                }
                return;
            }
            if (k < v.size() && v[k].type == TokenType::Function) {
                if (auto shape = clipShapeAt(v, k, c)) s.clip_shape = std::make_shared<const ClipShape>(std::move(*shape));
                if (s.clip_shape) return;
            }
            if (urlAt(v, k, url) && url.find('#') != std::string::npos) s.clip_path = url.substr(url.find('#'));
            return;
        }
        if (p.starts_with("grid") || p.starts_with("justify-") || p.starts_with("place-")) {
            if (applyGrid(s, std::string(p), v, kw_text, c)) return;
        }
        if (p == "flex") { setFlexShorthand(s, v, c); return; }
        if (p == "aspect-ratio") {
            // auto | <ratio> | auto <ratio>; a ratio is <number> [/ <number>].
            s.aspect_ratio = 0;
            s.aspect_auto = false;
            std::vector<double> nums;
            bool slash = false;
            for (size_t k = i; k < v.size(); ++k) {
                const Token& t = v[k];
                if (t.type == TokenType::Whitespace) continue;
                if (t.type == TokenType::Ident && lower(t.text) == "auto") s.aspect_auto = true;
                else if (t.type == TokenType::Number) nums.push_back(t.number);
                else if (t.type == TokenType::Delim && t.text == "/") slash = true;
            }
            if (nums.size() == 1 && !slash && nums[0] > 0) s.aspect_ratio = static_cast<float>(nums[0]);
            else if (nums.size() == 2 && nums[0] > 0 && nums[1] > 0) s.aspect_ratio = static_cast<float>(nums[0] / nums[1]);
            return;
        }
        if (p == "flex-grow") { if (i < v.size() && v[i].type == TokenType::Number) s.flex_grow = std::max(0.0f, static_cast<float>(v[i].number)); return; }
        if (p == "flex-shrink") { if (i < v.size() && v[i].type == TokenType::Number) s.flex_shrink = std::max(0.0f, static_cast<float>(v[i].number)); return; }
        if (p == "flex-basis") { oneLength(s.flex_basis, true); return; }
        if (p == "flex-direction" || p == "flex-wrap" || p == "flex-flow") {
            for (size_t start : valueStarts(v)) {
                if (v[start].type != TokenType::Ident) continue;
                const std::string k = lower(v[start].text);
                if (k == "row") { s.flex_column = false; s.flex_reverse = false; }
                else if (k == "row-reverse") { s.flex_column = false; s.flex_reverse = true; }
                else if (k == "column") { s.flex_column = true; s.flex_reverse = false; }
                else if (k == "column-reverse") { s.flex_column = true; s.flex_reverse = true; }
                else if (k == "wrap" || k == "wrap-reverse") s.flex_wrap = true;
                else if (k == "nowrap") s.flex_wrap = false;
            }
            return;
        }
        if (p == "align-items") { s.align_items = kw == "normal" ? FlexAlign::Stretch : flexAlign(kw_text, s.align_items); return; }
        if (p == "align-self") { s.align_self = kw == "normal" ? FlexAlign::Auto : flexAlign(kw_text, s.align_self); return; }
        if (p == "align-content") { s.align_content = kw == "normal" ? FlexAlign::Stretch : flexAlign(kw_text, s.align_content); return; }
        if (p == "order") { if (i < v.size() && v[i].type == TokenType::Number) s.order = static_cast<int>(std::clamp(v[i].number, -1e6, 1e6)); return; }
        if (p == "grid-row-gap" || p == "grid-column-gap") {
            Length l;
            size_t k = i;
            if (lengthAt(v, k, c, l, false)) (p == "grid-row-gap" ? s.row_gap : s.column_gap) = std::max(0.0f, l.px);
            return;
        }
        if (p == "gap" || p == "row-gap" || p == "column-gap" || p == "grid-gap") {
            Length first, second;
            size_t k = i;
            if (!lengthAt(v, k, c, first, false)) return;
            skipWs(v, k);
            second = first;
            if (k < v.size()) (void)lengthAt(v, k, c, second, false);
            // A percentage is of the container (hyundai.com's header: gap 0 12.8%, its menu
            // against its logo).
            if (p != "column-gap") {
                s.row_gap = std::max(0.0f, first.px);
                s.row_gap_pct = std::max(0.0f, first.percent);
                s.row_gap_expr = first.expr;   // (clamp(1rem, 3%, 1.5rem): crystal-lang.org's menu)
            }
            if (p != "row-gap") {
                const Length& col = p == "column-gap" ? first : second;
                s.column_gap = std::max(0.0f, col.px);
                s.column_gap_pct = std::max(0.0f, col.percent);
                s.column_gap_expr = col.expr;
            }
            return;
        }
        if (p == "container-type" || p == "container-name" || p == "container") {
            auto names = std::make_shared<std::vector<std::string>>();
            uint8_t type = 0;
            bool in_type = p == "container-type";
            for (const Token& t : v) {
                if (t.type == TokenType::Delim && t.text == "/" && p == "container") in_type = true;
                if (t.type != TokenType::Ident) continue;
                const std::string n = lower(t.text);
                if (!in_type) { if (n != "none") names->push_back(t.text); }
                else if (n == "inline-size") type = 1;
                else if (n == "size") type = 2;
            }
            if (p != "container-name") s.container_type = type;
            if (p != "container-type") s.container_names = names->empty() ? nullptr : std::move(names);
            return;
        }
        if (p == "position") {
            if (kw == "static") s.position = Position::Static;
            else if (kw == "relative" || kw == "sticky") s.position = Position::Relative;
            else if (kw == "absolute") s.position = Position::Absolute;
            else if (kw == "fixed") s.position = Position::Fixed;
            else return;
            s.sticky = kw == "sticky";
            return;
        }
        if (p == "top") { oneLength(s.offset[Top], true); return; }
        if (p == "right") { oneLength(s.offset[Right], true); return; }
        if (p == "bottom") { oneLength(s.offset[Bottom], true); return; }
        if (p == "left") { oneLength(s.offset[Left], true); return; }
        if (p == "transform") {
            std::vector<TransformFn> list;
            if (transformShift(v, i, c, list)) {
                s.makes_stacking_context = kw != "none";
                evaluateTransform(list, s.transform_shift, s.transform_linear);
                s.transform_list = list.empty() ? nullptr : std::make_shared<const std::vector<TransformFn>>(std::move(list));
            }
            return;
        }
        if (p == "will-change") {
            for (const Token& t : v)
                if (t.type == TokenType::Ident && (lower(t.text) == "transform" || lower(t.text) == "opacity" || lower(t.text) == "filter"))
                    s.makes_stacking_context = true;
            return;
        }
        if (p == "isolation") {
            if (kw == "isolate") s.makes_stacking_context = true;
            return;
        }
        if (p == "mix-blend-mode") {
            if (const auto b = blendModeNamed(kw)) {
                s.blend = *b;
                if (*b != BlendMode::Normal) s.makes_stacking_context = true;
            }
            return;
        }
        if (p == "filter") {
            std::vector<Filter> fs;
            if (filterFrom(v, i, c, fs, s.color)) s.filter = fs.empty() ? nullptr : std::make_shared<const std::vector<Filter>>(std::move(fs));
            return;
        }
        if (p == "backdrop-filter") {
            std::vector<Filter> fs;
            if (!filterFrom(v, i, c, fs, s.color)) return;
            s.backdrop_filter = fs.empty() ? nullptr : std::make_shared<const std::vector<Filter>>(std::move(fs));
            if (s.backdrop_filter) s.makes_stacking_context = true;
            return;
        }
        if (p == "rotate") {
            size_t k = i;
            skipWs(v, k);
            float deg = 0;
            if (k < v.size() && v[k].type == TokenType::Ident && lower(v[k].text) == "none") s.rotate_deg = 0;
            else if (k < v.size() && angleDegrees(v[k], deg)) s.rotate_deg = deg;
            return;
        }
        if (p == "scale") {
            size_t k = i;
            skipWs(v, k);
            if (k < v.size() && v[k].type == TokenType::Ident && lower(v[k].text) == "none") { s.scale_prop[0] = s.scale_prop[1] = 1; return; }
            float got[2];
            int n = 0;
            for (; k < v.size() && n < 2; ++k) {
                if (v[k].type == TokenType::Number) got[n++] = static_cast<float>(v[k].number);
                else if (v[k].type == TokenType::Percentage) got[n++] = static_cast<float>(v[k].number / 100);
                else if (v[k].type != TokenType::Whitespace) return;
            }
            if (n == 0) return;
            s.scale_prop[0] = got[0];
            s.scale_prop[1] = n > 1 ? got[1] : got[0];
            return;
        }
        if (p == "transform-origin") {
            // A position's one or two values, keywords in either order ("top left": toss.com's
            // hero scaled about its middle and sat 300 px over), then maybe a z length (unused).
            const std::vector<size_t> starts = valueStarts(v);
            if (starts.empty() || starts.size() > 3) return;
            Tokens xy(v.begin() + static_cast<std::ptrdiff_t>(starts[0]),
                      starts.size() > 2 ? v.begin() + static_cast<std::ptrdiff_t>(starts[2]) : v.end());
            if (starts.size() == 3) {
                size_t k = starts[2];
                Length z;
                if (!lengthAt(v, k, c, z, false)) return;
            }
            Length x, y;
            if (!positionFrom(xy, c, x, y)) return;
            s.transform_origin[0] = x;
            s.transform_origin[1] = y;
            return;
        }
        if (p == "translate") {
            size_t k = i;
            skipWs(v, k);
            if (k < v.size() && v[k].type == TokenType::Ident && lower(v[k].text) == "none") { s.translate_shift[0] = s.translate_shift[1] = Length{}; return; }
            s.makes_stacking_context = true;
            Length tx, ty;
            if (!lengthAt(v, k, c, tx, false)) return;
            skipWs(v, k);
            if (k < v.size()) (void)lengthAt(v, k, c, ty, false);
            s.translate_shift[0] = tx;
            s.translate_shift[1] = ty;
            return;
        }
        if (p == "z-index") {
            if (i < v.size() && v[i].type == TokenType::Number)
                s.z_index = static_cast<int>(std::clamp(v[i].number, -1e6, 1e6)), s.z_set = true;
            else if (i < v.size() && v[i].type == TokenType::Function && isMath(lower(v[i].text))) {
                // A calc() of numbers, rounded (nodejs.org's glow, at calc(-10), came up over
                // the code tabs at auto).
                CalcParser calc(v, i, lengthContext(s));
                Length l;
                bool unitless = false;
                if (calc.sum(l, 0, &unitless) && unitless && std::isfinite(l.px))
                    s.z_index = static_cast<int>(std::round(std::clamp(l.px, -1e6f, 1e6f))), s.z_set = true;
            } else if (kw == "auto")
                s.z_index = 0, s.z_set = false;
            return;
        }
        if (p == "visibility") { s.hidden = kw == "hidden" || kw == "collapse"; s.svg_set |= kSetVisibility; return; }
        if (p == "opacity") {
            if (i < v.size() && v[i].type == TokenType::Number) s.opacity = std::clamp(static_cast<float>(v[i].number), 0.0f, 1.0f);
            else if (i < v.size() && v[i].type == TokenType::Percentage) s.opacity = std::clamp(static_cast<float>(v[i].number) / 100.0f, 0.0f, 1.0f);
            return;
        }
        if (p == "box-sizing") { s.border_box = kw == "border-box"; return; }
        if (p == "object-fit") {
            using F = ComputedStyle::Fit;
            if (kw == "fill") s.object_fit = F::Fill;
            else if (kw == "contain") s.object_fit = F::Contain;
            else if (kw == "cover") s.object_fit = F::Cover;
            else if (kw == "none") s.object_fit = F::None;
            else if (kw == "scale-down") s.object_fit = F::ScaleDown;
            return;
        }
        if (p == "object-position") {
            Length x, y;
            if (positionFrom(v, c, x, y)) { s.object_x = x; s.object_y = y; }
            return;
        }
        if (p == "background-color") { oneColor(s.background); return; }
        if (p == "background") {
            BackgroundLayers layers;
            Color color{0, 0, 0, 0};
            if (!layersFromShorthand(v, c, s.color, false, layers, &color)) return;
            s.background = color;
            s.background_layers = layers.empty() ? nullptr : std::make_shared<BackgroundLayers>(std::move(layers));
            s.background_clip_text = anyIdent(v, "text");
            return;
        }
        if (p == "background-clip" || p == "-webkit-background-clip") s.background_clip_text = anyIdent(v, "text");
        if (p == "-webkit-text-fill-color") {
            Color parsed;
            if (kw == "currentcolor") s.has_text_fill = false;
            else if (parseColor(v, s.color, parsed)) {
                s.has_text_fill = true;
                s.text_fill = parsed;
            }
            return;
        }
        if (p == "-webkit-background-clip") {
            BackgroundLayers layers = s.background_layers ? *s.background_layers : BackgroundLayers{};
            if (setLayerLonghand("clip", v, c, s.color, layers)) s.background_layers = std::make_shared<BackgroundLayers>(std::move(layers));
            return;
        }
        if (p.starts_with("background-")) {
            BackgroundLayers layers = s.background_layers ? *s.background_layers : BackgroundLayers{};
            if (setLayerLonghand(std::string(p.substr(11)), v, c, s.color, layers)) s.background_layers = std::make_shared<BackgroundLayers>(std::move(layers));
            return;
        }
        if (p == "margin") { setBoxSides(s.margin, v, c, true); return; }
        if (p == "padding") {
            setBoxSides(s.padding, v, c, false);
            for (Length& l : s.padding) noNegative(l);
            return;
        }
        if (p == "margin-top") { oneLength(s.margin[Top], true); return; }
        if (p == "margin-right") { oneLength(s.margin[Right], true); return; }
        if (p == "margin-bottom") { oneLength(s.margin[Bottom], true); return; }
        if (p == "margin-left") { oneLength(s.margin[Left], true); return; }
        if (p == "padding-top") { oneLength(s.padding[Top], false); noNegative(s.padding[Top]); return; }
        if (p == "padding-right") { oneLength(s.padding[Right], false); noNegative(s.padding[Right]); return; }
        if (p == "padding-bottom") { oneLength(s.padding[Bottom], false); noNegative(s.padding[Bottom]); return; }
        if (p == "padding-left") { oneLength(s.padding[Left], false); noNegative(s.padding[Left]); return; }
        if (p == "margin-inline") {
            Length pair[4];
            setBoxSides(pair, v, c, true);
            s.margin[Left] = pair[Top];
            s.margin[Right] = pair[Right];
            return;
        }
        if (p == "inset" || p == "inset-inline" || p == "inset-block") {
            Length sides[4];
            setBoxSides(sides, v, c, true);
            if (p == "inset") std::copy(std::begin(sides), std::end(sides), s.offset);
            if (p == "inset-inline") { s.offset[Left] = sides[Top]; s.offset[Right] = sides[Right]; }
            if (p == "inset-block") { s.offset[Top] = sides[Top]; s.offset[Bottom] = sides[Right]; }
            return;
        }
        if (p == "margin-block") {
            Length pair[4];
            setBoxSides(pair, v, c, true);
            s.margin[Top] = pair[Top];
            s.margin[Bottom] = pair[Right];
            return;
        }
        if (p == "padding-inline") {
            Length pair[4];
            setBoxSides(pair, v, c, false);
            s.padding[Left] = pair[Top];
            s.padding[Right] = pair[Right];
            return;
        }
        if (p == "padding-block") {
            Length pair[4];
            setBoxSides(pair, v, c, false);
            s.padding[Top] = pair[Top];
            s.padding[Bottom] = pair[Right];
            return;
        }
        if (p == "width") {
            using Keyword = ComputedStyle::WidthKeyword;
            const Keyword keyword_width = kw == "max-content" ? Keyword::MaxContent : kw == "min-content" ? Keyword::MinContent : kw == "fit-content" ? Keyword::FitContent : Keyword::None;
            if (keyword_width != Keyword::None) {
                s.width = Length::autoLength();
                s.width_keyword = keyword_width;
                return;
            }
            size_t k = i;
            Length l;
            if (lengthAt(v, k, c, l, true)) {
                s.width = l;
                s.width_keyword = Keyword::None;
            }
            noNegative(s.width);
            return;
        }
        if (p == "height") {
            s.height_fit = kw == "fit-content" || kw == "max-content" || kw == "min-content";
            if (s.height_fit) {
                s.height = Length::autoLength();
                return;
            }
            oneLength(s.height, true);
            noNegative(s.height);
            return;
        }
        if (p == "min-width") {
            using Keyword = ComputedStyle::WidthKeyword;
            s.min_width_keyword = kw == "max-content" ? Keyword::MaxContent : kw == "min-content" ? Keyword::MinContent : kw == "fit-content" ? Keyword::FitContent : Keyword::None;
            if (s.min_width_keyword != Keyword::None) {
                s.min_width = Length::autoLength();
                return;
            }
            oneLength(s.min_width, true);
            noNegative(s.min_width);
            return;
        }
        if (p == "min-height") { oneLength(s.min_height, true); noNegative(s.min_height); return; }
        if (p == "max-width") { if (kw == "none") s.max_width = Length::autoLength(); else { oneLength(s.max_width, false); noNegative(s.max_width); } return; }
        if (p == "max-height") { if (kw == "none") s.max_height = Length::autoLength(); else { oneLength(s.max_height, false); noNegative(s.max_height); } return; }
        if (p == "outline" || p == "outline-width" || p == "outline-style" || p == "outline-color") {
            const LengthContext c = lengthContext(s);
            const std::string kw = keyword(v);
            if (kw == "inherit") {
                s.outline = parent.outline;
                s.outline_width = parent.outline_width;
                s.outline_color = parent.outline_color;
                s.outline_color_set = parent.outline_color_set;
                return;
            }
            if (p == "outline") {
                s.outline = false;
                s.outline_width = 3;
                s.outline_color_set = false;
            }
            for (size_t start : valueStarts(v)) {
                const Token& t = v[start];
                bool ok = false;
                const float w = borderWidthFrom(t, c, ok);
                if (ok && p != "outline-color" && p != "outline-style") {
                    s.outline_width = w;
                    continue;
                }
                if (t.type == TokenType::Ident && p != "outline-width" && p != "outline-color") {
                    const std::string n = lower(t.text);
                    if (n == "auto" || isBorderStyle(n)) {
                        s.outline = n != "none" && n != "hidden";
                        continue;
                    }
                }
                if (p == "outline-width" || p == "outline-style") continue;
                size_t i = start;
                Color parsed;
                if (t.type == TokenType::Ident && lower(t.text) == "invert") continue;
                if (colorFromTokens(v, i, s.color, parsed)) {
                    s.outline_color = parsed;
                    s.outline_color_set = !(t.type == TokenType::Ident && lower(t.text) == "currentcolor");
                }
            }
            return;
        }
        if (p == "outline-offset") {
            float px = 0;
            if (!v.empty()) {
                if (v[0].type == TokenType::Dimension && dimensionPx(v[0], lengthContext(s), px)) s.outline_offset = px;
                else if (v[0].type == TokenType::Number && v[0].number == 0) s.outline_offset = 0;
            }
            return;
        }
        if (p == "border") { setBorder(s, v, {Top, Right, Bottom, Left}); return; }
        if (p == "border-top") { setBorder(s, v, {Top}); return; }
        if (p == "border-right") { setBorder(s, v, {Right}); return; }
        if (p == "border-bottom") { setBorder(s, v, {Bottom}); return; }
        if (p == "border-left") { setBorder(s, v, {Left}); return; }
        if (p == "border-width" || p == "border-top-width" || p == "border-right-width" || p == "border-bottom-width" || p == "border-left-width") {
            std::vector<float> widths;
            for (size_t start : valueStarts(v)) {
                bool ok = false;
                const float w = borderWidthFrom(v[start], c, ok);
                if (!ok) return;
                widths.push_back(w);
            }
            if (widths.empty()) return;
            if (p == "border-top-width") s.border_width[Top] = widths[0];
            else if (p == "border-right-width") s.border_width[Right] = widths[0];
            else if (p == "border-bottom-width") s.border_width[Bottom] = widths[0];
            else if (p == "border-left-width") s.border_width[Left] = widths[0];
            else {
                s.border_width[Top] = widths[0];
                s.border_width[Right] = widths.size() > 1 ? widths[1] : widths[0];
                s.border_width[Bottom] = widths.size() > 2 ? widths[2] : widths[0];
                s.border_width[Left] = widths.size() > 3 ? widths[3] : s.border_width[Right];
            }
            return;
        }
        if (p == "border-style" || p == "border-top-style" || p == "border-right-style" || p == "border-bottom-style" || p == "border-left-style") {
            const auto starts = valueStarts(v);
            const auto noneAt = [&](size_t idx) {
                if (idx >= starts.size()) return false;
                const std::string n = lower(v[starts[idx]].text);
                return n == "none" || n == "hidden";
            };
            const auto setSide = [&](int side, size_t idx) {
                border_none_[side] = noneAt(idx);
                s.border_style[side] = idx < starts.size() ? borderStyleOf(lower(v[starts[idx]].text)) : BorderStyle::None;
            };
            if (p == "border-top-style") setSide(Top, 0);
            else if (p == "border-right-style") setSide(Right, 0);
            else if (p == "border-bottom-style") setSide(Bottom, 0);
            else if (p == "border-left-style") setSide(Left, 0);
            else {
                const size_t n = starts.size();
                setSide(Top, 0);
                setSide(Right, n > 1 ? 1 : 0);
                setSide(Bottom, n > 2 ? 2 : 0);
                setSide(Left, n > 3 ? 3 : (n > 1 ? 1 : 0));
            }
            return;
        }
        if (p == "border-color" || p == "border-top-color" || p == "border-right-color" || p == "border-bottom-color" || p == "border-left-color") {
            std::vector<Color> colors;
            for (size_t start : valueStarts(v)) {
                size_t k = start;
                Color parsed;
                if (!colorFromTokens(v, k, s.color, parsed)) return;
                colors.push_back(parsed);
            }
            if (colors.empty()) return;
            if (p == "border-top-color") s.border_color[Top] = colors[0];
            else if (p == "border-right-color") s.border_color[Right] = colors[0];
            else if (p == "border-bottom-color") s.border_color[Bottom] = colors[0];
            else if (p == "border-left-color") s.border_color[Left] = colors[0];
            else {
                s.border_color[Top] = colors[0];
                s.border_color[Right] = colors.size() > 1 ? colors[1] : colors[0];
                s.border_color[Bottom] = colors.size() > 2 ? colors[2] : colors[0];
                s.border_color[Left] = colors.size() > 3 ? colors[3] : s.border_color[Right];
            }
            return;
        }
        if (p == "font-weight") { if (i < v.size()) setFontWeight(s, v[i], parent.font_weight); return; }
        if (p == "font-style") { s.italic = kw == "italic" || kw == "oblique" || (i < v.size() && lower(v[i].text) == "oblique"); return; }
        if (p == "line-height") { if (i < v.size()) setLineHeight(s, v[i], c, v, i); return; }
        if (p == "text-align") {
            if (kw == "left" || kw == "start" || kw == "justify" || kw == "-webkit-auto") s.text_align = TextAlign::Left;
            else if (kw == "right" || kw == "end" || kw == "-webkit-right") s.text_align = TextAlign::Right;
            else if (kw == "center" || kw == "-webkit-center") s.text_align = TextAlign::Center;
            if (kw == "left" || kw == "right" || kw == "center" || kw == "-webkit-center" || kw == "-webkit-right" || kw == "-webkit-left") s.text_align_logical = 0;
            else if (kw == "start" || kw == "justify" || kw == "-webkit-auto" || kw == "initial") s.text_align_logical = 1;
            else if (kw == "end") s.text_align_logical = 2;
            s.justify = kw == "justify";
            s.block_align = kw == "-webkit-center" ? 1 : kw == "-webkit-right" ? 2 : 0;
            return;
        }
        if (p == "direction") {
            if (kw == "rtl") s.rtl = true;
            else if (kw == "ltr") s.rtl = false;
            return;
        }
        if (p == "word-break") {
            if (kw == "normal" || kw == "break-word" || kw == "break-all" || kw == "keep-all" || kw == "initial") s.break_word = kw == "break-word";
            if (kw == "normal" || kw == "break-word") s.word_break = ComputedStyle::WordBreak::Normal;
            else if (kw == "break-all") s.word_break = ComputedStyle::WordBreak::BreakAll;
            else if (kw == "keep-all") s.word_break = ComputedStyle::WordBreak::KeepAll;
            return;
        }
        if (p == "overflow-wrap" || p == "word-wrap") {
            if (kw == "normal" || kw == "initial") s.overflow_wrap = ComputedStyle::OverflowWrap::Normal;
            else if (kw == "break-word") s.overflow_wrap = ComputedStyle::OverflowWrap::BreakWord;
            else if (kw == "anywhere") s.overflow_wrap = ComputedStyle::OverflowWrap::Anywhere;
            return;
        }
        if (p == "text-transform") {
            if (kw == "none") s.text_transform = TextTransform::None;
            else if (kw == "uppercase") s.text_transform = TextTransform::Uppercase;
            else if (kw == "lowercase") s.text_transform = TextTransform::Lowercase;
            else if (kw == "capitalize") s.text_transform = TextTransform::Capitalize;
            return;
        }
        if (p == "cursor") {
            // Pictures (url(...) 4 12, ...) aren't shown: the shape named last, for want of them.
            std::string shape;
            for (const auto& t : v)
                if (t.type == TokenType::Ident) shape = lower(t.text);
            if (shape == "-webkit-grab" || shape == "-moz-grab") shape = "grab";
            else if (shape == "-webkit-grabbing" || shape == "-moz-grabbing") shape = "grabbing";
            else if (shape == "hand") shape = "pointer";
            for (size_t i = 0; i < std::size(kCursorNames); ++i)
                if (shape == kCursorNames[i]) s.cursor = static_cast<uint8_t>(i);
            return;
        }
        if (p == "pointer-events") {
            if (!kw.empty()) s.pointer_events_none = kw == "none";
            return;
        }
        if (p == "-webkit-line-clamp" || p == "line-clamp") {
            size_t k = 0;
            skipWs(v, k);
            if (kw == "none") s.line_clamp = 0;
            else if (k < v.size() && v[k].type == TokenType::Number && v[k].is_integer && v[k].number >= 1)
                s.line_clamp = static_cast<uint16_t>(std::min(v[k].number, 1000.0));
            return;
        }
        if (p == "-webkit-box-orient" || p == "box-orient") {
            if (kw == "vertical" || kw == "block-axis") s.box_orient_vertical = true;
            else if (kw == "horizontal" || kw == "inline-axis") s.box_orient_vertical = false;
            return;
        }
        if (p == "text-overflow") {
            // ellipsis or clip; a string or two values (one per end) count by their first.
            if (kw == "ellipsis") s.text_overflow_ellipsis = true;
            else if (kw == "clip") s.text_overflow_ellipsis = false;
            return;
        }
        if (p == "white-space" || p == "white-space-collapse" || p == "text-wrap-mode") {
            // What's kept of spaces and line breaks, and whether lines wrap: apart, or both
            // together in the old words. (Line breaks kept and no wrapping: wraps, here.)
            enum { Collapse, Breaks, Keep } keep = Collapse;
            bool wrap = true;
            if (p != "white-space") {
                keep = s.white_space == WhiteSpace::Pre || s.white_space == WhiteSpace::PreWrap ? Keep : s.white_space == WhiteSpace::PreLine ? Breaks : Collapse;
                wrap = s.white_space != WhiteSpace::Pre && s.white_space != WhiteSpace::NoWrap;
            }
            for (const Token& t : v) {
                if (t.type == TokenType::Whitespace) continue;
                const std::string n = lower(t.text);
                if (n == "initial") keep = p == "text-wrap-mode" ? keep : Collapse, wrap = p == "white-space-collapse" ? wrap : true;
                else if (p != "text-wrap-mode" && n == "collapse") keep = Collapse;
                else if (p != "text-wrap-mode" && (n == "preserve" || n == "break-spaces")) keep = Keep;
                else if (p != "text-wrap-mode" && n == "preserve-breaks") keep = Breaks;
                else if (p != "white-space-collapse" && n == "nowrap") wrap = false;
                else if (p != "white-space-collapse" && n == "wrap") wrap = true;
                else if (p == "white-space" && n == "normal") {}
                else if (p == "white-space" && n == "pre") keep = Keep, wrap = false;
                else if (p == "white-space" && n == "pre-wrap") keep = Keep;
                else if (p == "white-space" && n == "pre-line") keep = Breaks;
                else return;   // (a word it doesn't have: as if it weren't there)
            }
            s.white_space = keep == Breaks ? WhiteSpace::PreLine : keep == Keep ? (wrap ? WhiteSpace::PreWrap : WhiteSpace::Pre) : wrap ? WhiteSpace::Normal : WhiteSpace::NoWrap;
            return;
        }
        if (p == "text-indent") { oneLength(s.text_indent, false); return; }
        if (p == "text-wrap" || p == "text-wrap-style") {
            bool balance = false;
            for (const Token& t : v) {
                const std::string n = lower(t.text);
                balance = balance || n == "balance";
                if (p == "text-wrap" && n == "nowrap") s.white_space = s.white_space == WhiteSpace::Normal ? WhiteSpace::NoWrap : s.white_space == WhiteSpace::PreWrap ? WhiteSpace::Pre : s.white_space;
                if (p == "text-wrap" && n != "nowrap" && t.type == TokenType::Ident) s.white_space = s.white_space == WhiteSpace::NoWrap ? WhiteSpace::Normal : s.white_space == WhiteSpace::Pre ? WhiteSpace::PreWrap : s.white_space;
            }
            s.balance = balance;
            return;
        }
        if (p == "word-spacing") {
            if (kw == "normal" || kw == "initial") { s.word_spacing = 0; return; }
            Length l;
            size_t k = i;
            if (lengthAt(v, k, lengthContext(s), l, false)) s.word_spacing = std::clamp(l.resolve(s.font_size / 4), -1000.0f, 1000.0f);
            return;
        }
        if (p == "letter-spacing") {
            if (kw == "normal") { s.letter_spacing = 0; return; }
            Length l;
            l.is_auto = true;
            oneLength(l, false);
            // (A percentage is of the font's size.)
            if (!l.is_auto) s.letter_spacing = std::clamp(l.resolve(s.font_size), -1000.0f, 1000.0f);
            return;
        }
        if (p == "tab-size" || p == "-moz-tab-size") {
            float px = 0;
            if (v.empty() || v[0].number < 0) return;
            if (v[0].type == TokenType::Number) s.tab_size = std::min(static_cast<float>(v[0].number), 1000.0f), s.tab_px = false;
            else if (v[0].type == TokenType::Dimension && dimensionPx(v[0], lengthContext(s), px)) s.tab_size = std::clamp(px, 0.0f, 10000.0f), s.tab_px = true;
            return;
        }
        if (p == "scrollbar-width") {
            if (kw == "none" || kw == "thin" || kw == "auto" || kw == "initial" || kw == "unset") s.scrollbar_none = kw == "none";
            return;
        }
        if (p.starts_with("-fbx-bar")) {   // (from ::-webkit-scrollbar: barRule)
            if (p != "-fbx-bar-down") s.no_bar_x = kw == "none";
            if (p != "-fbx-bar-across") s.no_bar_y = kw == "none";
            return;
        }
        if (p == "user-select" || p == "-webkit-user-select") {
            if (kw == "none") s.unselectable = true;
            else if (kw == "text" || kw == "all" || kw == "contain") s.unselectable = false;
            else if (kw == "auto" || kw == "initial") s.unselectable = kw == "auto" && parent.unselectable;
            return;
        }
        if (p == "text-align-last") {
            using L = ComputedStyle::LastLine;
            if (kw == "auto" || kw == "initial") s.last_line = L::Auto;
            else if (kw == "start") s.last_line = L::Start;
            else if (kw == "end") s.last_line = L::End;
            else if (kw == "left") s.last_line = L::Left;
            else if (kw == "right") s.last_line = L::Right;
            else if (kw == "center") s.last_line = L::Center;
            else if (kw == "justify") s.last_line = L::Justify;
            return;
        }
        if (p == "hyphens" || p == "-webkit-hyphens") {
            if (kw == "none") s.hyphens_none = true;
            else if (kw == "manual" || kw == "auto" || kw == "initial") s.hyphens_none = false;
            return;
        }
        if (p == "image-rendering") {
            s.pixelated = kw == "pixelated" || kw == "crisp-edges" || kw == "-moz-crisp-edges";
            return;
        }
        if (p == "-fbx-quoted") {   // (ua_stylesheet.h's, of a <q>)
            s.quoted = static_cast<uint8_t>(std::min(parent.quoted + 1, 255));
            return;
        }
        if (p == "quotes") {
            if (kw == "auto" || kw == "initial" || kw == "none") {
                s.quotes = kw == "none" ? std::make_shared<const std::vector<std::pair<std::string, std::string>>>() : nullptr;
                return;
            }
            std::vector<std::string> marks;
            for (const Token& t : v) {
                if (t.type == TokenType::Whitespace) continue;
                if (t.type != TokenType::String) return;
                marks.push_back(t.text);
            }
            if (marks.empty() || marks.size() % 2) return;
            std::vector<std::pair<std::string, std::string>> pairs;
            for (size_t k = 0; k < marks.size(); k += 2) pairs.emplace_back(marks[k], marks[k + 1]);
            s.quotes = std::make_shared<const std::vector<std::pair<std::string, std::string>>>(std::move(pairs));
            return;
        }
        if (p == "empty-cells") {
            if (kw == "show" || kw == "hide" || kw == "initial") s.hides_empty_cells = kw == "hide";
            return;
        }
        if (p == "accent-color") {
            if (kw == "auto" || kw == "initial") {
                s.accent_set = false;
                return;
            }
            Color c2;
            if (parseColor(v, s.color, c2)) s.accent_set = true, s.accent = c2;
            return;
        }
        if (p == "caption-side") {
            if (kw == "top" || kw == "bottom") s.caption_bottom = kw == "bottom";
            return;
        }
        if (p == "text-underline-offset" || p == "text-decoration-thickness") {
            const bool thick = p == "text-decoration-thickness";
            Length l;
            l.is_auto = true;
            if (kw != "auto" && kw != "from-font") oneLength(l, false);
            const float px = l.is_auto ? ComputedStyle::kAutoLine : std::clamp(l.resolve(s.font_size), thick ? 0.0f : -1000.0f, 1000.0f);
            (thick ? s.line_thickness : s.underline_offset) = px;
            return;
        }
        if (p == "text-decoration-color") {
            size_t i = 0;
            while (i < v.size() && v[i].type == TokenType::Whitespace) ++i;
            if (Color c; i < v.size() && colorFromTokens(v, i, s.color, c)) {
                s.line_color = c;
                s.line_color_set = kw != "currentcolor";
            }
            return;
        }
        if (p == "text-decoration") {   // (its line below; its colour and thickness here)
            s.line_color_set = false;
            s.line_thickness = ComputedStyle::kAutoLine;
            for (size_t start : valueStarts(v)) {
                const Token& t = v[start];
                float px = 0;
                size_t i = start;
                Color c;
                if (t.type == TokenType::Dimension) {
                    if (dimensionPx(t, lengthContext(s), px)) s.line_thickness = std::clamp(px, 0.0f, 1000.0f);
                } else if (colorFromTokens(v, i, s.color, c)) {
                    s.line_color = c;
                    s.line_color_set = !(t.type == TokenType::Ident && lower(t.text) == "currentcolor");
                }
            }
        }
        if (p == "text-decoration" || p == "text-decoration-line") {
            for (size_t start : valueStarts(v)) {
                if (v[start].type != TokenType::Ident) continue;
                const std::string k = lower(v[start].text);
                if (k == "underline") s.underline = true;
                else if (k == "line-through") s.line_through = true;
                else if (k == "none") {
                    // Only stops this element's own; an ancestor's line still crosses it,
                    // which the walk restores after the cascade.
                    s.underline = false;
                    s.line_through = false;
                }
            }
            return;
        }
        if (p == "list-style-position") {
            if (kw == "inside" || kw == "outside") s.list_inside = kw == "inside";
            return;
        }
        if (p == "list-style-image" || p == "list-style") {
            if (!v.empty()) s.list_image.reset();
            for (size_t start : valueStarts(v)) {
                std::string src;
                if (v[start].type == TokenType::Url) src = v[start].text;
                else if (v[start].type == TokenType::Function && lower(v[start].text) == "url" && start + 1 < v.size() && v[start + 1].type == TokenType::String) src = v[start + 1].text;
                if (!src.empty()) s.list_image = std::make_shared<const std::string>(std::move(src));
            }
            if (p == "list-style-image") return;
            if (!v.empty()) s.list_style = ListStyle::Disc;   // (what the shorthand doesn't say is as at first)
        }
        if (p == "list-style-type" || p == "list-style") {
            if (p == "list-style") s.list_inside = std::ranges::any_of(v, [](const Token& t) { return t.type == TokenType::Ident && lower(t.text) == "inside"; });
            for (size_t start : valueStarts(v)) {
                if (v[start].type != TokenType::Ident) continue;
                const std::string k = lower(v[start].text);
                if (k == "none") s.list_style = ListStyle::None;
                else if (k == "disc") s.list_style = ListStyle::Disc;
                else if (k == "circle") s.list_style = ListStyle::Circle;
                else if (k == "square") s.list_style = ListStyle::Square;
                else if (k == "decimal" || k == "decimal-leading-zero") s.list_style = ListStyle::Decimal;
                else if (k == "lower-alpha" || k == "lower-latin") s.list_style = ListStyle::LowerAlpha;
                else if (k == "upper-alpha" || k == "upper-latin") s.list_style = ListStyle::UpperAlpha;
                else if (k == "lower-roman") s.list_style = ListStyle::LowerRoman;
                else if (k == "upper-roman") s.list_style = ListStyle::UpperRoman;
                else if (k == "disclosure-closed") s.list_style = ListStyle::DisclosureClosed;
                else if (k == "disclosure-open") s.list_style = ListStyle::DisclosureOpen;
            }
            return;
        }
    }

    static void inherit(const ComputedStyle& parent, ComputedStyle& s) {
        s.color = parent.color;
        s.has_text_fill = parent.has_text_fill;
        s.text_fill = parent.text_fill;
        s.font_size = parent.font_size;
        s.font_keyword = parent.font_keyword;
        s.font_weight = parent.font_weight;
        s.italic = parent.italic;
        s.font_family = parent.font_family;
        s.line_height = parent.line_height;
        s.line_height_factor = parent.line_height_factor;
        s.text_align = parent.text_align;
        s.justify = parent.justify;
        s.text_align_logical = parent.text_align_logical;
        s.rtl = parent.rtl;
        s.dark_scheme = parent.dark_scheme;
        s.block_align = parent.block_align;
        s.parent_block_align = parent.block_align;
        s.text_transform = parent.text_transform;
        s.word_break = parent.word_break;
        s.overflow_wrap = parent.overflow_wrap;
        s.break_word = parent.break_word;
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
        s.text_indent = parent.text_indent;
        s.letter_spacing = parent.letter_spacing;
        s.word_spacing = parent.word_spacing;
        s.tab_size = parent.tab_size;
        s.tab_px = parent.tab_px;
        s.caption_bottom = parent.caption_bottom;
        s.underline_offset = parent.underline_offset;
        s.balance = parent.balance;
        s.hidden = parent.hidden;
        s.pointer_events_none = parent.pointer_events_none;
        s.cursor = parent.cursor;
        s.custom = parent.custom;
        s.border_spacing = parent.border_spacing;
        s.border_collapse = parent.border_collapse;
        s.fill = parent.fill;
        s.stroke = parent.stroke;
        s.stroke_width = parent.stroke_width;
        s.stroke_miterlimit = parent.stroke_miterlimit;
        s.stroke_dashoffset = parent.stroke_dashoffset;
        s.fill_opacity = parent.fill_opacity;
        s.stroke_opacity = parent.stroke_opacity;
        s.fill_evenodd = parent.fill_evenodd;
        s.stroke_linecap = parent.stroke_linecap;
        s.stroke_linejoin = parent.stroke_linejoin;
        s.stroke_first = parent.stroke_first;
        s.stroke_dasharray = parent.stroke_dasharray;
    }

    void resolveInto(const Node* el, const ComputedStyle& parent, ComputedStyle& s, const Scope* scope, const Node* slot,
                     uint64_t* match_print = nullptr, uint64_t* children_print = nullptr) {
        inherit(parent, s);
        std::vector<MatchedDecl> matched;
        host_context_ = nullptr;
        collect(el, ua_p_->rules->normal, matched);
        host_context_ = scope->host_el;
        collect(el, scope->rules->normal, matched);
        // A host's own :host rules, below the rules of the tree it's in.
        if (el->shadow_root) {
            const auto it = shadow_scopes_->find(el->shadow_root);
            if (it != shadow_scopes_->end()) {
                host_context_ = el;
                fuel_ = kSelectorFuel;
                std::vector<MatchedDecl> host_matched;
                gather(el, it->second->rules->host, host_matched);
                for (MatchedDecl& m : host_matched) {
                    if (!m.important) m.origin = Origin::Hint;
                    matched.push_back(m);
                }
            }
        }
        // ::slotted() rules of the shadow tree whose slot this element went into.
        if (slot) {
            const Scope* slot_scope = scopeFor(slot);
            for (const SlottedRule& r : slot_scope->rules->slotted) {
                if (!r.slotted) continue;
                host_context_ = nullptr;
                fuel_ = kSelectorFuel;
                bool hit = false;
                for (const ComplexSelector& a : r.slotted->args)
                    if (matchComplex(el, a)) hit = true;
                if (!hit) continue;
                host_context_ = slot_scope->host_el;
                if (!matchComplex(slot, r.slot_side) || !containersMatch(el, *r.rule)) continue;
                for (const Declaration& d : r.rule->declarations)
                    matched.push_back({&d, d.important, d.important ? r.origin : Origin::Hint, r.slot_side.specificity.key(), r.order});
            }
        }
        // ::part() rules of the tree the host is in, for an element its shadow tree exposes.
        if (scope->host_el) {
            if (const std::string* part = el->attr("part")) {
                const Scope* outer = scopeFor(scope->host_el);
                for (const PartRule& r : outer->rules->parts) {
                    if (!std::all_of(r.names.begin(), r.names.end(), [&](const std::string& n) { return hasWord(*part, n); })) continue;
                    host_context_ = outer->host_el;
                    fuel_ = kSelectorFuel;
                    if (!matchComplex(scope->host_el, r.host_side) || !containersMatch(el, *r.rule)) continue;
                    for (const Declaration& d : r.rule->declarations)
                        matched.push_back({&d, d.important, d.important ? r.origin : Origin::Part, r.host_side.specificity.key(), r.order});
                }
            }
        }
        host_context_ = scope->host_el;

        const size_t from_rules = matched.size();   // (:host and ::slotted ones are ranked as hints, but they're rules)
        std::string hint_text;
        hints(el, hint_text);
        std::shared_ptr<const std::vector<Declaration>> hint_decls;
        if (!hint_text.empty()) {
            hint_decls = parsedDeclarations(hint_text);
            for (const Declaration& d : *hint_decls) matched.push_back({&d, false, Origin::Hint, 0, 0});
        }

        std::shared_ptr<const std::vector<Declaration>> inline_decls;
        if (const std::string* style_attr = el->attr("style")) {
            inline_decls = parsedDeclarations(*style_attr);
            for (const Declaration& d : *inline_decls) matched.push_back({&d, d.important, Origin::Inline, 0, 0});
        }
        // The rules' declarations (the hints' and the style attribute's are its own print's).
        uint64_t rules = 0x4A5, for_children = 0xC4A5;
        // XWEB_NO_STYLE_SHARING=1: each element's style worked out on its own (for telling
        // whether a wrong style came from sharing one).
        static const bool no_sharing = std::getenv("XWEB_NO_STYLE_SHARING") != nullptr;
        bool shareable = !no_sharing && !resolving_pseudo_ && !el->motions() && el->parent && el->parent->type != NodeType::Document;
        for (size_t i = 0; i < matched.size(); ++i) {
            const MatchedDecl& m = matched[i];
            if (i < from_rules) {
                const uint64_t how = (m.important ? 2u : 1u) + 4u * static_cast<unsigned>(m.origin);
                rules = mix(mix(rules, reinterpret_cast<uintptr_t>(m.decl)), how);
                if (children_print && seenByChildrenAtAll(*m.decl)) for_children = mix(mix(for_children, reinterpret_cast<uintptr_t>(m.decl)), how);
            }
            if (m.decl->name == "content") shareable = false;   // attr() is the element's
        }
        if (match_print) *match_print = rules;
        if (children_print) *children_print = for_children;

        // The same declarations from the same parent's style come to the same style: a
        // list's items, a grid's cards, styled once (by the hints' and style attribute's
        // text, as their parsed declarations' places can be reused).
        uint64_t share_key = 0;
        if (shareable) {
            // The parent's style by what it was made from, when that's known: cousins too
            // (each card of a grid's same parts), not only siblings.
            const auto pid = style_ids_.find(&parent);
            const uint64_t parent_id = pid != style_ids_.end() ? pid->second : reinterpret_cast<uintptr_t>(&parent);
            share_key = mix(mix(rules, parent_id), mixText(0x51A, hint_text));
            share_key = mixText(share_key, inline_decls ? *el->attr("style") : std::string_view("\x01"));
            style_ids_[&s] = share_key;
            if (const auto it = shared_styles_.find(share_key); it != shared_styles_.end()) {
                static const bool check = std::getenv("XWEB_CHECK_SHARING") != nullptr;
                if (check) {
                    ComputedStyle own = s;
                    applyMatched(el, parent, own, matched);
                    const ComputedStyle& o = *it->second;
                    const bool same = own.color == o.color && own.background == o.background && own.display == o.display &&
                                      own.font_size == o.font_size && own.font_weight == o.font_weight && own.font_family == o.font_family &&
                                      own.position == o.position && own.width.px == o.width.px && own.height.px == o.height.px &&
                                      own.margin[0].px == o.margin[0].px && own.margin[3].px == o.margin[3].px &&
                                      own.padding[0].px == o.padding[0].px && own.opacity == o.opacity && own.z_index == o.z_index && own.z_set == o.z_set &&
                                      own.hidden == o.hidden && own.line_height == o.line_height && own.float_side == o.float_side &&
                                      own.border_width[0] == o.border_width[0] && own.border_color[0] == o.border_color[0];
                    if (!same) std::fprintf(stderr, "[sharing] differs at <%s class=%s>\n", el->name.c_str(), el->attr("class") ? el->attr("class")->c_str() : "");
                }
                s = *it->second;
                ++dbg_shared_;
                return;
            }
        }
        applyMatched(el, parent, s, matched);
        // The top layer is over everything, whatever z-index says (nature.com's cookie
        // dialog has 99999, under its own ::backdrop otherwise).
        if (el->dialog_modal || el->full_screen) {
            s.z_index = std::numeric_limits<int>::max();
            s.z_set = true;
        }
        // text-align: start and end, by its own direction (dir="rtl" paragraphs to the right).
        if (s.text_align_logical == 1) s.text_align = s.rtl ? TextAlign::Right : TextAlign::Left;
        else if (s.text_align_logical == 2) s.text_align = s.rtl ? TextAlign::Left : TextAlign::Right;
        if (shareable) shared_styles_.emplace(share_key, &s);
    }

    void collect(const Node* el, const Buckets& buckets, std::vector<MatchedDecl>& matched) {
        fuel_ = kSelectorFuel;
        element_fuel_ = kElementFuel;
        const auto lookup = [&](const SelectorTable& table, std::string_view key) {
            const auto it = table.find(key);
            if (it != table.end()) gather(el, it->second, matched);
        };
        if (const std::string* id = el->attr("id")) lookup(buckets.by_id, *id);
        if (const std::string* cls = el->attr("class")) {
            std::string_view list = *cls;
            // Each word once (a list is short: a scan, not a set of strings).
            std::vector<std::string_view> seen;
            size_t i = 0;
            while (i < list.size()) {
                while (i < list.size() && isWsChar(list[i])) ++i;
                const size_t b = i;
                while (i < list.size() && !isWsChar(list[i])) ++i;
                if (i > b) {
                    const std::string_view word = list.substr(b, i - b);
                    if (std::find(seen.begin(), seen.end(), word) == seen.end()) {
                        seen.push_back(word);
                        lookup(buckets.by_class, word);
                    }
                }
            }
        }
        lookup(buckets.by_type, el->ns == Namespace::Html ? el->name : lower(el->name));
        gather(el, buckets.universal, matched);
    }

    void applyMatched(const Node* el, const ComputedStyle& parent, ComputedStyle& s, std::vector<MatchedDecl>& matched) {
        current_element_ = el;
        const auto rank = [](const MatchedDecl& m) {
            // Normal: UA < hints < author < inline. Important reverses UA vs author.
            if (m.important) return m.origin == Origin::UserAgent ? 6 : 5;
            return static_cast<int>(m.origin);
        };
        std::stable_sort(matched.begin(), matched.end(), [&](const MatchedDecl& a, const MatchedDecl& b) {
            const int ra = rank(a), rb = rank(b);
            if (ra != rb) return ra < rb;
            if (a.specificity != b.specificity) return a.specificity < b.specificity;
            return a.order < b.order;
        });

        // all: the declarations before the last one go (but custom properties); unset
        // leaves what's inherited, initial not even that, revert the user agent's sheet's.
        // (A reset's `all: unset` then its own declarations: toss.im's buttons and links.)
        // What the user agent's sheet says, for a revert after an all: (all of them).
        bool all_reset = false;   // its appearance too: not drawn as the native control
        std::vector<MatchedDecl> ua_decls;
        for (const MatchedDecl& m : matched)
            if (m.origin == Origin::UserAgent && !m.important) ua_decls.push_back(m);
        for (size_t i = matched.size(); i-- > 0;) {
            const MatchedDecl& m = matched[i];
            if (m.decl->name != "all" || m.origin == Origin::UserAgent) continue;
            const std::string kw = keyword(m.decl->value);
            if (kw != "unset" && kw != "initial" && kw != "inherit" && kw != "revert" && kw != "revert-layer") break;
            std::vector<MatchedDecl> kept;
            for (size_t j = 0; j < matched.size(); ++j) {
                if (j == i) continue;
                const bool custom = matched[j].decl->name.starts_with("--");
                const bool ua = matched[j].origin == Origin::UserAgent && (kw == "revert" || kw == "revert-layer");
                if (j > i || custom || ua) kept.push_back(matched[j]);
            }
            if (kw == "initial") {
                const auto custom = s.custom;
                s = ComputedStyle{};
                s.custom = custom;
            }
            matched = std::move(kept);
            all_reset = kw != "revert" && kw != "revert-layer";
            break;
        }

        // Old pages' <p> at the top of the body has no top margin: the quirk applies only
        // to margins the page didn't ask for itself.
        const auto setByPage = [&](const char* longhand) {
            return std::any_of(matched.begin(), matched.end(), [&](const MatchedDecl& m) {
                return m.origin != Origin::UserAgent && (m.decl->name == longhand || m.decl->name == "margin");
            });
        };
        s.native_look = !std::any_of(matched.begin(), matched.end(), [](const MatchedDecl& m) {
            if (m.origin == Origin::UserAgent) return false;
            const std::string& n = m.decl->name;
            if (n.starts_with("border") || n.starts_with("background")) return true;
            if (n == "appearance" || n == "-webkit-appearance") {
                const std::string k = keyword(m.decl->value);
                return k == "none" || k == "textfield";
            }
            return false;
        });
        if (all_reset) s.native_look = false;
        s.appearance_none = all_reset;
        for (const MatchedDecl& m : matched)   // (in cascade order: the last one counts)
            if (m.decl->name == "appearance" || m.decl->name == "-webkit-appearance") s.appearance_none = keyword(m.decl->value) == "none";
        s.ua_margin_top = !setByPage("margin-top");
        s.ua_margin_bottom = !setByPage("margin-bottom");

        // Custom properties first, everything can refer to them.
        // Most declare what the element has from its parent already: Tailwind's
        // `*, ::before, ::after { --tw-…: … }` sets the same forty on every element, and
        // copying the whole inherited map for each (hundreds of names on theverge.com's
        // :root) was nearly all of styling that page. Shared, then, unless one differs.
        const auto sameTokens = [](const Tokens& a, const Tokens& b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
                if (a[i].type != b[i].type || a[i].text != b[i].text || a[i].number != b[i].number || a[i].is_integer != b[i].is_integer ||
                    a[i].is_id != b[i].is_id)
                    return false;
            return true;
        };
        // Those registered as not inherited start afresh.
        std::vector<const std::string*> afresh;
        if (parent.custom)
            for (const auto& [name, rule] : properties_)
                if (!rule->inherits && parent.custom->find(name)) afresh.push_back(&name);
        bool custom_changes = !afresh.empty();
        for (const MatchedDecl& m : matched) {
            if (!m.decl->name.starts_with("--")) continue;
            const Tokens* now = s.custom ? s.custom->find(m.decl->name) : nullptr;
            const std::string kw = keyword(m.decl->value);
            const Tokens* want = nullptr;
            if (kw == "initial") want = nullptr;
            else if (kw == "inherit" || kw == "unset") want = parent.custom ? parent.custom->find(m.decl->name) : nullptr;
            else want = &m.decl->value;
            if ((now == nullptr) != (want == nullptr) || (now && !sameTokens(*now, *want))) {
                custom_changes = true;
                break;
            }
        }
        if (custom_changes) {
            // A layer over what it has, or, past a few layers, all of them in one again
            // (lookups walk the layers).
            constexpr uint32_t kMaxLayers = 8;
            auto layer = std::make_shared<CustomProperties>();
            if (s.custom && s.custom->depth + 1 < kMaxLayers) {
                layer->base = s.custom;
                layer->depth = s.custom->depth + 1;
            } else if (s.custom) {
                std::vector<const CustomProperties*> chain;
                for (const CustomProperties* p = s.custom.get(); p; p = p->base.get()) chain.push_back(p);
                for (auto it = chain.rbegin(); it != chain.rend(); ++it)
                    for (const auto& [name, value] : (*it)->own) {
                        if (value) layer->own[name] = value;
                        else layer->own.erase(name);
                    }
            }
            for (const std::string* name : afresh) layer->own[*name] = std::nullopt;
            for (const MatchedDecl& m : matched) {
                if (!m.decl->name.starts_with("--")) continue;
                // initial is the guaranteed-invalid value, as if never set; inherit and
                // unset take the parent's.
                const std::string kw = keyword(m.decl->value);
                if (kw == "initial") {
                    layer->own[m.decl->name] = std::nullopt;
                } else if (kw == "inherit" || kw == "unset") {
                    const Tokens* p = parent.custom ? parent.custom->find(m.decl->name) : nullptr;
                    if (p) layer->own[m.decl->name] = *p;
                    else layer->own[m.decl->name] = std::nullopt;
                } else {
                    layer->own[m.decl->name] = m.decl->value;
                }
            }
            s.custom = std::move(layer);
        }

        // Its colour scheme, which light-dark() in the rest picks by: dark where it's
        // dark only (the page is shown light where it may be either). MDN's hero is
        // color-scheme: dark, its colours light-dark(...): it was light.
        for (const MatchedDecl& m : matched) {
            if (m.decl->name != "color-scheme") continue;
            const std::string kw = keyword(m.decl->value);
            if (kw == "inherit" || kw == "unset" || kw == "revert") { s.dark_scheme = parent.dark_scheme; continue; }
            bool light = false, dark = false;
            for (const Token& t : m.decl->value)
                if (t.type == TokenType::Ident) {
                    const std::string w = lower(t.text);
                    light = light || w == "light";
                    dark = dark || w == "dark";
                }
            s.dark_scheme = dark && !light;
        }

        // Then what other values are computed from: the font size and the colour.
        const auto first = [](const std::string& p) {
            return p == "font-size" || p == "font" || p == "font-family" || p == "color" || p == "color-scheme";
        };
        for (const MatchedDecl& m : matched) {
            const std::string& p = m.decl->name;
            if (p == "font") {
                Tokens sub;
                size_t budget = kMaxVarTokens;
                const Tokens* v = &m.decl->value;
                if (hasVar(*v)) {
                    if (!substitute(*v, s, sub, 0, budget)) continue;
                    v = &sub;
                }
                const std::string kw = keyword(*v);
                if (kw == "inherit" || kw == "unset" || kw == "revert") {
                    s.font_size = parent.font_size;
                    s.font_keyword = parent.font_keyword;
                    s.font_weight = parent.font_weight;
                    s.italic = parent.italic;
                    s.font_family = parent.font_family;
                    s.line_height = parent.line_height;
                    s.line_height_factor = parent.line_height_factor;
                    continue;
                }
                setFontShorthand(s, *v, parent);
            } else if (p == "font-size") {
                Tokens sub;
                size_t budget = kMaxVarTokens;
                const Tokens* v = &m.decl->value;
                if (hasVar(*v)) {
                    if (!substitute(*v, s, sub, 0, budget)) continue;
                    v = &sub;
                }
                const std::string kw = keyword(*v);
                if (kw == "inherit" || kw == "unset" || kw == "revert") {
                    s.font_size = parent.font_size;
                    s.font_keyword = parent.font_keyword;
                    continue;
                }
                if (kw == "initial") {
                    s.font_keyword = 1;
                    continue;
                }
                size_t i = 0;
                skipWs(*v, i);
                setFontSize(s, *v, i, parent.font_size, parent.font_keyword);
            } else if (p == "font-family") {
                Tokens sub;
                size_t budget = kMaxVarTokens;
                const Tokens* v = &m.decl->value;
                if (hasVar(*v)) {
                    if (!substitute(*v, s, sub, 0, budget)) continue;
                    v = &sub;
                }
                const std::string kw = keyword(*v);
                if (kw == "inherit" || kw == "unset" || kw == "revert") {
                    s.font_family = parent.font_family;
                    continue;
                }
                if (kw == "initial") {
                    s.font_family.clear();
                    continue;
                }
                size_t i = 0;
                skipWs(*v, i);
                setFontFamily(s, *v, i);
            } else if (p == "color") {
                s.svg_set |= kSetColor;
                Tokens sub;
                size_t budget = kMaxVarTokens;
                const Tokens* v = &m.decl->value;
                if (hasVar(*v)) {
                    if (!substitute(*v, s, sub, 0, budget)) continue;
                    v = &sub;
                }
                const std::string kw = keyword(*v);
                if (kw == "inherit" || kw == "unset" || kw == "revert" || kw == "currentcolor") { s.color = parent.color; continue; }
                if (kw == "initial") { s.color = {0, 0, 0, 255}; continue; }
                Tokens picked;
                if (hasLightDark(*v)) {
                    picked = schemeOf(*v, s.dark_scheme);
                    v = &picked;
                }
                Color c;
                if (parseColor(*v, parent.color, c)) s.color = c;
            }
        }
        finishFontSize(s);
        // The line height too, before what's computed from it: `height: 1lh` with
        // a line-height later in the same rule (nixos.org's sliding words).
        for (const MatchedDecl& m : matched)
            if (m.decl->name == "line-height") apply(s, parent, "line-height", m.decl->value);
        if (!resolving_pseudo_ && el->parent && el->parent->type == NodeType::Document) {
            lengths_.root_font_size = s.font_size;
            lengths_.root_line_height = s.usedLineHeight();
        }

        // Borders default to the text's colour, medium, and no style: a width only
        // shows once there's a style, and setting one doesn't change the other.
        for (Color& c : s.border_color) c = s.color;
        std::fill(std::begin(s.border_width), std::end(s.border_width), 3.0f);
        std::fill(std::begin(border_none_), std::end(border_none_), true);

        for (const MatchedDecl& m : matched) {
            const std::string& p = m.decl->name;
            if (first(p) || p.starts_with("--")) continue;
            // revert: as the user agent's sheet has it. A reset's `all: unset; display:
            // revert` (toss.im's) made every element inline and showed its scripts' text.
            if (m.origin != Origin::UserAgent) {
                const std::string kw = keyword(m.decl->value);
                if (kw == "revert" || kw == "revert-layer") {
                    const Declaration* ua = nullptr;
                    for (const MatchedDecl& u : ua_decls)
                        if (u.decl->name == p) ua = u.decl;
                    if (ua) {
                        apply(s, parent, p, ua->value);
                        continue;
                    }
                }
            }
            apply(s, parent, p, m.decl->value, &physicalOf(*m.decl));
        }
        finishMotion(s, parent);
        // What a script animates of it, over its rules' animations.
        if (el->motions() && !resolving_pseudo_) {
            auto list = s.animations ? std::make_shared<AnimationList>(*s.animations) : std::make_shared<AnimationList>();
            const ComputedStyle plain = s;
            for (const ScriptMotions::One& o : el->motions()->list) {
                AnimationSpec a = o.spec;
                a.frames = framesOf(o.frames.frames, plain, parent);
                list->push_back(std::move(a));
            }
            if (!list->empty()) s.animations = std::move(list);
        }

        for (int side = 0; side < 4; ++side)
            if (border_none_[side]) s.border_width[side] = 0;
        // Its colour only shows through the mask: layout draws it that way, or not at all.
        s.masked = s.mask_layers && std::any_of(s.mask_layers->images.begin(), s.mask_layers->images.end(),
                                                [](const BackgroundImage& i) { return !i.url.empty(); });
        s.mask_ring = 0;
        if (s.mask_layers && s.mask_composite == 3 && s.mask_layers->images.size() == 2 && !s.masked) {
            // What each layer covers: an opaque gradient fills its clip box when it repeats,
            // else the smaller of its origin and clip boxes (they nest).
            const BackgroundLayers& L = *s.mask_layers;
            int box[2] = {-1, -1};
            for (size_t i = 0; i < 2; ++i) {
                const BackgroundImage& im = L.images[i];
                if (!im.gradient || im.gradient->stops.empty()) break;
                bool opaque = true;
                for (const GradientStop& st : im.gradient->stops) opaque = opaque && st.color.a == 255;
                const BackgroundSize& sz = L.sizes[i % L.sizes.size()];
                if (!opaque || sz.kind != BackgroundSize::Kind::Explicit || !sz.width.is_auto || !sz.height.is_auto) break;
                const auto [rx, ry] = L.repeats[i % L.repeats.size()];
                const int clip = static_cast<int>(L.clips[i % L.clips.size()]), origin = static_cast<int>(L.origins[i % L.origins.size()]);
                box[i] = rx && ry ? clip : std::max(clip, origin);
            }
            if (box[0] >= 0 && box[1] >= 0 && box[0] != box[1] && std::min(box[0], box[1]) == static_cast<int>(BackgroundBox::Border))
                s.mask_ring = static_cast<uint8_t>(1 + std::max(box[0], box[1]));
        }

        // Absolute, fixed and floated boxes are blocks, whatever they said.
        const bool out_of_flow = s.position == Position::Absolute || s.position == Position::Fixed;
        if (out_of_flow) s.float_side = Float::None;
        if (out_of_flow)
            s.inline_level_origin = s.display == Display::Inline || s.display == Display::InlineBlock || s.display == Display::InlineFlex ||
                                    s.display == Display::InlineGrid || s.display == Display::InlineTable;
        if (out_of_flow || s.float_side != Float::None) {
            switch (s.display) {
                case Display::Inline:
                case Display::InlineBlock:
                case Display::TableCaption:
                case Display::TableRowGroup:
                case Display::TableRow:
                case Display::TableCell: s.display = Display::Block; break;
                case Display::InlineTable: s.display = Display::Table; break;
                case Display::InlineFlex: s.display = Display::Flex; break;
                case Display::InlineGrid: s.display = Display::Grid; break;
                default: break;
            }
        }

        // A button is an inline-block even when it says inline (HTML's rendering of
        // buttons): wikipedia.org's "Read Wikipedia in your language" sets display:inline
        // and its box, background and outline went missing.
        if (s.display == Display::Inline && el && el->isHtml("button")) s.display = Display::InlineBlock;

        // Lines drawn by an ancestor run through its descendants' text regardless, but not
        // into inline-blocks and the like, floats or positioned boxes (CSS Text Decoration
        // 2.1; numpy.org's button in a link).
        const bool apart = s.display == Display::InlineBlock || s.display == Display::InlineFlex || s.display == Display::InlineGrid ||
                           s.display == Display::InlineTable || s.float_side != Float::None || s.position == Position::Absolute ||
                           s.position == Position::Fixed;
        if ((parent.underline || parent.line_through) && !apart && !s.underline && !s.line_through) {   // (an ancestor's, as it has it)
            s.line_color_set = parent.line_color_set;
            s.line_color = parent.line_color;
            s.line_thickness = parent.line_thickness;
            s.underline_offset = parent.underline_offset;
        }
        s.underline = s.underline || (parent.underline && !apart);
        s.line_through = s.line_through || (parent.line_through && !apart);
    }

    void resolvePseudo(const Node* el, const ComputedStyle& s, const Buckets& ua, const Buckets& buckets, const Node* host,
                       NodeMap<const ComputedStyle*>& into, bool needs_content = true) {
        if (ua.empty() && buckets.empty()) return;
        std::vector<MatchedDecl> matched;
        host_context_ = nullptr;
        collect(el, ua, matched);
        host_context_ = host;
        collect(el, buckets, matched);
        if (matched.empty()) return;
        ComputedStyle pseudo;
        inherit(s, pseudo);
        resolving_pseudo_ = true;
        applyMatched(el, s, pseudo, matched);
        resolving_pseudo_ = false;
        if (&into == &out_.backdrop_) {
            pseudo.z_index = std::numeric_limits<int>::max();   // the top layer: just under its dialog
            pseudo.z_set = true;
        }
        if (needs_content && (!pseudo.has_content || pseudo.display == Display::None)) return;
        out_.storage_->push_back(std::move(pseudo));
        into[el] = &out_.storage_->back();
    }

    // Down the composed tree: a host's shadow tree (in its scope), a slot's assigned
    // nodes (in the host's tree's scope), everyone else's children.
    // ── Keeping styles from the last time ──
    // An element's style comes from what its selectors can see (itself, its siblings,
    // its ancestors and theirs), its parent's style, and the rules. Those, hashed: the
    // same key as last time (same rules, no :has() anywhere) means the same style.

    static uint64_t mix(uint64_t h, uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return h * 0x100000001B3ull;
    }
    // Eight bytes a step (a byte a step was the most of styling cnn.com again: its class
    // lists and URLs, in every element's print).
    static uint64_t mixText(uint64_t h, std::string_view t) {
        const char* p = t.data();
        size_t n = t.size();
        for (; n >= 8; p += 8, n -= 8) {
            uint64_t w;
            std::memcpy(&w, p, 8);
            h = (h ^ w) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 29;
        }
        if (n) {
            uint64_t w = 0;
            std::memcpy(&w, p, n);
            h = (h ^ w) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 29;
        }
        return mix(h, t.size());
    }

    // Everything about the element itself a selector can ask.
    uint64_t ownPrint(const Node* el) {
        if (const ElementCache& c = cache(el); c.have & kHaveOwn) return c.own;
        const uint64_t h = mix(mix(1469598103934665603ull, reinterpret_cast<uintptr_t>(el)), traitsPrint(el));
        ElementCache& c = cache(el);
        c.own = h;
        c.have |= kHaveOwn;
        return h;
    }
    // That, but not which element it is: what a selector sees of one (two alike are alike to
    // it but for where they are, which precedingPrint has).
    uint64_t traitsPrint(const Node* el) {
        if (const ElementCache& c = cache(el); c.have & kHaveTraits) return c.traits;
        uint64_t h = 1469598103934665603ull;
        h = mixText(h, el->name);
        h = mix(h, static_cast<uint64_t>(el->ns));
        h = mix(h, el->state());
        // (Not its style attribute, which no selector sees unless one asks for [style]: that's
        // in its key, by styleAttrPrint.)
        // (Nor what no selector asks about and has no look of its own: github.com's
        // data-turbo-loaded, put on <html>, restyled all of it.)
        for (const Attribute& a : el->attrs)
            if ((a.name != "style" || styleAskedInContext(el)) && attributeMatters(a.name)) h = mixText(mixText(h, a.name), a.value);
        h = mix(h, traitsPrintStates(el));
        ElementCache& c = cache(el);
        c.traits = h;
        c.have |= kHaveTraits;
        return h;
    }
    // traitsPrint's :empty and form state.
    uint64_t traitsPrintStates(const Node* el) {
        uint64_t h = 0x57A7E5;
        const bool empty = std::none_of(el->children.begin(), el->children.end(), [](const Node* c) {
            return c->isElement() || (c->type == NodeType::Text && !c->data.empty());
        });
        h = mix(h, empty);
        if (const FormState* f = out_.forms_) {
            if ((f->hovered || f->pressed || f->focused) && (state_any_ || anchorIn(el, state_anchors_))) {
                const unsigned bits = (isOrHolds(el, f->hovered) ? 1u : 0u) | (isOrHolds(el, f->pressed) ? 2u : 0u) |
                                      (f->focused == el ? 4u : 0u) | (isOrHolds(el, f->focused) ? 8u : 0u);
                if (bits) h = mix(h, 0x5A7E + bits);
            }
            const ControlKind k = controlKind(el);
            if (k == ControlKind::Checkbox || k == ControlKind::Radio) h = mix(h, f->checked(el) ? 2 : 3);
            if (isTypedInto(k) && el->attr("placeholder")) h = mix(h, placeholderShown(el, f) ? 5 : 6);   // (:placeholder-shown)
            if (k != ControlKind::None && k != ControlKind::Hidden)   // (:invalid, :out-of-range, :disabled)
                h = mix(h, 0xF0 + (controlState("invalid", el, f).value_or(false) ? 1u : 0u) + (controlState("out-of-range", el, f).value_or(false) ? 2u : 0u) + (isDisabled(el) ? 4u : 0u));
            if (el->isHtml("option")) {
                const Node* sel = el->parent;
                if (sel && sel->isHtml("optgroup")) sel = sel->parent;
                if (sel && sel->isHtml("select")) h = mix(h, static_cast<uint64_t>(f->selected(sel) + 7));
            }
        }
        return h;
    }

    // What an element's children's keys have of it: which it is, and of what traitsPrint has,
    // only what a selector asks of it for others (an attribute or class of
    // context_attrs_/context_classes_), what a hint makes of it (its own look's attributes,
    // a table's for its cells: kHintAttributes) or a state pseudo-class may ask; the rest
    // changes its children's styles only through its own, by the rules it matched
    // (visit mixes those in). youtube.com's is-watch-page, put on ytd-app, and its
    // watch page's flags restyled all 900-1600 elements in them, 25-50 ms each, a few
    // dozen a load. All of traitsPrint for an SVG element, a shadow host or a slot.
    uint64_t childrenPrint(const Node* el) {
        if (el->ns != Namespace::Html || el->shadow_root || el->isHtml("slot") || attr_function_) return ownPrint(el);
        if (const ElementCache& c = cache(el); c.have & kHaveChildren) return c.children;
        static const std::unordered_set<std::string_view> kHintAttributes = {
            "align", "bgcolor", "border", "cellpadding", "cellspacing", "color", "face", "size", "text", "link", "vlink",
            "alink", "valign", "nowrap", "noshade", "leftmargin", "topmargin", "marginwidth", "marginheight", "width",
            "height", "dir", "lang", "xml:lang", "href", "disabled", "checked", "selected", "open", "readonly", "required",
            "multiple", "type", "value", "placeholder", "contenteditable", "popover", "inert", "id"};
        uint64_t h = mix(mix(0x0C41D, reinterpret_cast<uintptr_t>(el)), 0);
        h = mixText(h, el->name);
        h = mix(h, el->state());
        for (const Attribute& a : el->attrs) {
            if (a.name == "style" ? !styleAskedInContext(el) : !attributeMatters(a.name)) continue;
            if (a.name == "class" && !context_class_any_) {
                for (const auto& [asks, test] : context_class_tests_)
                    if (matchAttribute(el, test)) h = mixText(mix(h, 0xC1A55), asks);
                if (context_classes_.empty()) continue;
                size_t i = 0;
                const std::string& v = a.value;
                while (i < v.size()) {
                    while (i < v.size() && std::isspace(static_cast<unsigned char>(v[i]))) ++i;
                    size_t j = i;
                    while (j < v.size() && !std::isspace(static_cast<unsigned char>(v[j]))) ++j;
                    if (j > i && context_classes_.count(v.substr(i, j - i))) h = mixText(h, std::string_view(v).substr(i, j - i));
                    i = j;
                }
                continue;
            }
            if (a.name == "class" || a.name == "style" || kHintAttributes.count(a.name) || context_attrs_.count(a.name))
                h = mixText(mixText(h, a.name), a.value);
        }
        // (Its :empty, and its form state's, as traitsPrint has them: rarely changing.)
        h = mix(h, traitsPrintStates(el));
        ElementCache& c = cache(el);
        c.children = h;
        c.have |= kHaveChildren;
        return h;
    }

    // What selectors can see of the element siblings before one (with no :last-child and
    // the like, a sibling added after it changes nothing of it: a script adding to the end
    // of the body restyled all of a 9000-element page): whether it's the first (of its
    // type); how many there are, where :nth-child is asked of it; and of those a `+` or `~`
    // can match, what they are, in order, a run of others between them as one. (With every
    // one of them, and which element each was, a script putting an <iframe> at the start of
    // daum.net's body restyled all 3000 elements after it, 40-55 ms a time.)
    uint64_t precedingPrint(const Node* el) {
        if (const ElementCache& c = cache(el); c.have & kHavePreceding) return c.preceding;
        const Node* parent = el->parent;
        if (!parent) return 0;
        const bool sequence = sib_left_any_ || !sib_left_anchors_.empty() || (uses_has_ && (has_aside_ || !has_aside_anchors_.empty()));
        const bool counts = precede_exact_any_ || !precede_exact_anchors_.empty();
        const bool types = precede_first_ || counts;
        TypeCounts of_type;
        uint32_t count = 0;
        uint64_t h = 0xC0FFEE;
        bool gap = false;
        for (const Node* c : parent->children) {
            if (!c->isElement()) continue;
            uint64_t p = h;
            const uint32_t typed = types ? of_type[c->name] : 0;
            if (precede_first_) p = mix(p, (count == 0 ? 1u : 0u) | (typed == 0 ? 2u : 0u));
            if (precede_exact_any_ || anchorIn(c, precede_exact_anchors_)) p = mix(mix(p, count + 0x100u), typed + 0x200u);
            {
                ElementCache& r = cache(c);
                r.preceding = p;
                r.have |= kHavePreceding;
            }
            ++count;
            if (types) ++of_type[c->name];
            if (!sequence) continue;
            // One a :has() is asked of for those after it (`a:has(~ .b) + c`, `a:has(.b) ~ c`):
            // all that :has() could see, too. (Not one asked for what's in it, `a:has(.b) c`:
            // with those, a change anywhere in youtube.com's player restyled all after it.)
            const bool context = uses_has_ && ((has_aside_ && (has_any_anchor_ || argAnchor(c))) || anchorIn(c, has_aside_anchors_));
            if (sib_left_any_ || context || anchorIn(c, sib_left_anchors_)) {
                // (And where it is: `p:nth-child(2n) + .c`, `:last-child ~ .c`.)
                h = mix(p, traitsPrint(c));
                if (follow_exact_any_ || anchorIn(c, follow_exact_anchors_)) h = mix(h, followingPrint(c, true));
                else if (follow_any_ || anchorIn(c, follow_anchors_)) h = mix(h, followingPrint(c, false));
                if (context) h = mix(h, anchorPrint(c));
                gap = false;
            } else if (!gap) {
                h = mix(h, 0x6A9);
                gap = true;
            }
        }
        const ElementCache& r = cache(el);
        return r.have & kHavePreceding ? r.preceding : 0;
    }

    // What :nth-last-child and the like see of the siblings after one (`exact`): how many,
    // and how many of its type; or what :last-child and :only-child do: whether any.
    // (Exact counts for those too changed every child's key, a whole page's, when a
    // script added to the end of the body.)
    uint64_t followingPrint(const Node* el, bool exact) {
        const uint16_t have = exact ? kHaveFollowingExact : kHaveFollowingAny;
        if (const ElementCache& r = cache(el); r.have & have) return exact ? r.following_exact : r.following_any;
        const Node* parent = el->parent;
        if (!parent) return 0;
        TypeCounts of_type;
        uint32_t after = 0;
        uint64_t whats_after = 0xAF7E;   // (exact: what they are too, for :nth-last-child(... of S))
        for (auto it = parent->children.rbegin(); it != parent->children.rend(); ++it) {
            const Node* c = *it;
            if (!c->isElement()) continue;
            uint32_t& typed = of_type[c->name];
            uint32_t same = typed;
            const uint32_t all = exact ? after : std::min<uint32_t>(after, 1);
            if (!exact) same = std::min<uint32_t>(same, 1);
            {
                ElementCache& r = cache(c);
                (exact ? r.following_exact : r.following_any) = mix(exact ? whats_after : 0xF0110, (static_cast<uint64_t>(all) << 32) | same);
                r.have |= have;
            }
            ++after;
            ++typed;
            if (exact) whats_after = mix(whats_after, ownPrint(c));
        }
        const ElementCache& r = cache(el);
        return r.have & have ? (exact ? r.following_exact : r.following_any) : 0;
    }

    // `exact`: counts them (:nth-last-*), not just whether there are any.
    // Which of the states that come and go with the pointer and the keyboard this is.
    static int stateOf(const std::string& n) {
        return n == "hover" ? 1 : n == "active" ? 2 : n == "focus" || n == "focus-visible" || n == "focus-within" ? 4 : 0;
    }
    static bool asksForState(const SimpleSelector& x) {
        if (x.kind == SimpleKind::PseudoClass && stateOf(x.name)) return true;
        for (const ComplexSelector& a : x.args)
            for (const CompoundSelector& c : a.parts)
                for (const SimpleSelector& y : c.simple)
                    if (asksForState(y)) return true;
        return false;
    }
    // The elements a rule asks the state of, as noteFollowing: only theirs is in their keys.
    // (`told`: it's asked of an element whose own compound has told it already, as :not()'s is.)
    void noteStates(const ComplexSelector& sel, bool told = false) {
        for (size_t i = 0; i < sel.parts.size(); ++i) {
            const CompoundSelector& c = sel.parts[i];
            if (std::none_of(c.simple.begin(), c.simple.end(), asksForState)) continue;
            bool noted = told && i + 1 == sel.parts.size();
            for (const SimpleSelector& y : c.simple) {
                if (noted) break;
                if (y.kind == SimpleKind::Type) state_anchors_.insert(featureHash('t', y.name));
                else if (y.kind == SimpleKind::Id) state_anchors_.insert(featureHash('i', y.name));
                else if (y.kind == SimpleKind::Class) state_anchors_.insert(featureHash('c', y.name));
                else continue;
                noted = true;
                break;
            }
            if (!noted) state_any_ = true;
            // In :has(), :is() and the like, others' too.
            for (const SimpleSelector& y : c.simple)
                for (const ComplexSelector& a : y.args) noteStates(a, noted && y.name != "has");
        }
    }

    static bool asksForFollowing(const SimpleSelector& x, bool exact) {
        if (x.kind == SimpleKind::PseudoClass &&
            (exact ? x.name == "nth-last-child" || x.name == "nth-last-of-type"
                   : x.name == "last-child" || x.name == "only-child" || x.name == "nth-last-child" || x.name == "last-of-type" ||
                         x.name == "only-of-type" || x.name == "nth-last-of-type"))
            return true;
        for (const ComplexSelector& a : x.args)
            for (const CompoundSelector& c : a.parts)
                for (const SimpleSelector& y : c.simple)
                    if (asksForFollowing(y, exact)) return true;
        return false;
    }

    // What an element must have to be one of a compound, as anchorIn tells (0: nothing).
    static uint32_t anchorOf(const CompoundSelector& c) {
        for (const SimpleSelector& y : c.simple) {
            if (y.kind == SimpleKind::Type) return featureHash('t', y.name);
            if (y.kind == SimpleKind::Id) return featureHash('i', y.name);
            if (y.kind == SimpleKind::Class) return featureHash('c', y.name);
            if (y.kind == SimpleKind::Attribute && y.op == AttrOp::Equals && !y.case_insensitive) return featureHash('v', lower(y.name) + '=' + y.value);
            if (y.kind == SimpleKind::Attribute) return featureHash('a', lower(y.name));
        }
        return 0;
    }
    // What's asked of earlier siblings (see precede_first_): the compounds before a `+` or
    // `~`, and those with :nth-child and the like (in :is(), :not() and :has() too).
    void notePreceding(const ComplexSelector& sel) {
        for (size_t i = 0; i < sel.parts.size(); ++i) {
            const CompoundSelector& c = sel.parts[i];
            if (i + 1 < sel.parts.size() && (sel.parts[i + 1].combinator == Combinator::NextSibling || sel.parts[i + 1].combinator == Combinator::SubsequentSibling)) {
                if (const uint32_t f = anchorOf(c)) sib_left_anchors_.insert(f);
                else sib_left_any_ = true;
            }
            for (const SimpleSelector& x : c.simple) {
                if (x.kind == SimpleKind::PseudoClass) {
                    if (x.name == "first-child" || x.name == "only-child" || x.name == "first-of-type" || x.name == "only-of-type") precede_first_ = true;
                    if (x.name == "nth-child" || x.name == "nth-of-type") {
                        // (`of S`: which of them are S, of any of them.)
                        if (!x.args.empty()) precede_exact_any_ = sib_left_any_ = true;
                        else if (const uint32_t f = anchorOf(c)) precede_exact_anchors_.insert(f);
                        else precede_exact_any_ = true;
                    }
                }
                for (const ComplexSelector& a : x.args) notePreceding(a);
            }
        }
    }

    // Whether a compound asks about where its element is among its siblings, or what's
    // before or after it (:first-child, :nth-last-of-type(2), :is(.a + .b)).
    static bool asksPosition(const CompoundSelector& c) {
        for (const SimpleSelector& x : c.simple) {
            if (x.kind == SimpleKind::PseudoClass &&
                (x.name.ends_with("-child") || x.name.ends_with("-of-type")))
                return true;
            for (const ComplexSelector& a : x.args)
                for (size_t i = 0; i < a.parts.size(); ++i)
                    if ((i > 0 && (a.parts[i].combinator == Combinator::NextSibling || a.parts[i].combinator == Combinator::SubsequentSibling)) ||
                        asksPosition(a.parts[i]))
                        return true;
        }
        return false;
    }
    // The compounds asking that which can be of an ancestor of what's styled (a descendant
    // or child combinator after them): into sib_context_anchors_ (as noteFollowing), or with
    // nothing to tell, sib_context_any_. And so in :is(), :not() and the like.
    void noteSiblingContext(const ComplexSelector& sel) {
        for (size_t i = 0; i < sel.parts.size(); ++i) {
            const CompoundSelector& c = sel.parts[i];
            for (const SimpleSelector& x : c.simple)
                for (const ComplexSelector& a : x.args) noteSiblingContext(a);
            bool ancestor = false;
            for (size_t j = i + 1; j < sel.parts.size(); ++j)
                if (sel.parts[j].combinator == Combinator::Descendant || sel.parts[j].combinator == Combinator::Child) ancestor = true;
            if (!ancestor) continue;
            const bool aside = i > 0 && (c.combinator == Combinator::NextSibling || c.combinator == Combinator::SubsequentSibling);
            if (!aside && !asksPosition(c)) continue;
            if (const uint32_t f = anchorOf(c)) sib_context_anchors_.insert(f);
            else sib_context_any_ = true;
        }
    }

    // The compounds asking about siblings after: what an element must have to be asked
    // (into follow_anchors_, as noteHasAnchors), or, with nothing to tell, follow_any_.
    void noteFollowing(const ComplexSelector& sel) {
        for (const CompoundSelector& c : sel.parts) {
            if (std::none_of(c.simple.begin(), c.simple.end(), [](const SimpleSelector& x) { return asksForFollowing(x, false); })) continue;
            const bool exact = std::any_of(c.simple.begin(), c.simple.end(), [](const SimpleSelector& x) { return asksForFollowing(x, true); });
            auto& anchors = exact ? follow_exact_anchors_ : follow_anchors_;
            bool noted = false;
            for (const SimpleSelector& y : c.simple) {
                if (y.kind == SimpleKind::Type) anchors.insert(featureHash('t', y.name));
                else if (y.kind == SimpleKind::Id) anchors.insert(featureHash('i', y.name));
                else if (y.kind == SimpleKind::Class) anchors.insert(featureHash('c', y.name));
                else if (y.kind == SimpleKind::Attribute && y.op == AttrOp::Equals && !y.case_insensitive)
                    anchors.insert(featureHash('v', lower(y.name) + '=' + y.value));
                else if (y.kind == SimpleKind::Attribute) anchors.insert(featureHash('a', lower(y.name)));
                else continue;
                noted = true;
                break;
            }
            if (!noted) (exact ? follow_exact_any_ : follow_any_) = true;
        }
    }


    // `parent_key`: what its parent's children's keys start from (`parent_full_key`: the
    // parent's own). `children_base`: what its children's start from, but for a :has()
    // anchor (`anchored`), which adds to it (see walk).
    uint64_t elementKey(const Node* el, uint64_t parent_key, uint64_t parent_full_key, const Scope* scope, const Node* slot,
                        uint64_t* children_base = nullptr, bool* anchored = nullptr, bool* children_rules = nullptr) {
        const std::string* style_attr = el->attr("style");
        // Its own style attribute's `inherit`s are of anything in the parent's.
        if (style_attr && style_attr->find("inherit") != std::string::npos) parent_key = parent_full_key;
        uint64_t h = mix(parent_key, ownPrint(el));
        uint64_t c = mix(parent_key, childrenPrint(el));
        // Its siblings: in its own key, and in its children's only if a rule asks them of it
        // for those (else youtube.com's script putting a hidden <iframe> before the page in
        // its body restyled all 1700-2300 elements of it, 45-55 ms each, some 6 a load).
        // Those others' children have the rules it matched instead (see visit).
        h = mix(h, precedingPrint(el));
        if (follow_exact_any_ || anchorIn(el, follow_exact_anchors_)) h = mix(h, followingPrint(el, true));
        else if (follow_any_ || anchorIn(el, follow_anchors_)) h = mix(h, followingPrint(el, false));
        const bool for_children = sib_context_any_ || anchorIn(el, sib_context_anchors_);
        if (for_children) c = h;
        if (children_rules) *children_rules = !for_children;
        const uint64_t place = scope->ident ? scope->ident : reinterpret_cast<uintptr_t>(scope);
        h = mix(salted(el, mix(h, place)), reinterpret_cast<uintptr_t>(slot));
        c = mix(salted(el, mix(c, place)), reinterpret_cast<uintptr_t>(slot));
        if (children_base) *children_base = mix(c, style_attr ? styleAttrPrint(*style_attr, el) : 0);
        if (style_attr) h = mix(h, styleAttrPrint(*style_attr));
        const bool anchor = hasAnchor(el);
        if (anchored) *anchored = anchor;
        if (anchor) h = mix(h, anchorPrint(el));
        return h;
    }

    // A style attribute, for the element's key; or (`for_children`) only what its children
    // can see of it: nothing, when all it sets is an element's own box (a carousel's
    // width or transform, set and cleared around each question of 11st.co.kr's Swiper,
    // restyled all of every slide each time), and nothing has those `inherit`.
    // Each property on its own: a sheet's `width: inherit` makes a width seen, not a margin;
    // and more than the box itself: its overflow, background, border and the like, which
    // nothing in it takes either (espn.com's scoreboard set a margin beside `overflow:
    // hidden` on its leagues list some 900 times while fitting it, and with the sheets'
    // `width: inherit`s each restyled all 450-650 elements in it, 13-20 ms). And by the rules
    // giving it `inherit`, of the children those could be about only (its `.tabs.has-dropdown
    // { overflow: inherit }` made every overflow seen).
    // `for_children`: the element whose children (null: for its own key, all of it).
    uint64_t styleAttrPrint(const std::string& text, const Node* for_children = nullptr) {
        const uint64_t all = mixText(0x57A1E, text);
        if (!for_children) return all;
        const std::shared_ptr<const std::vector<Declaration>> decls = parsedDeclarations(text);
        for (const Declaration& d : *decls) {
            const SeenByChildren& seen = seenByChildren(d);
            if (seen.always) return all;
            if (seen.anchors.empty()) continue;
            // (A shadow tree's or a slot's children: told apart no further.)
            if (for_children->shadow_root || for_children->isHtml("slot")) return all;
            for (const Node* c : for_children->children)
                if (c->isElement() && anchorIn(c, seen.anchors)) return all;
        }
        return 0;   // as for none
    }
    // Whether an element's own value for the property can be in its children's styles:
    // always if it's inherited, or does something to them (display: their blockifying), or a
    // rule giving it `inherit` (a longhand or shorthand of it, or `all`) can be about any
    // element; else in those the rules giving it `inherit` can be about (by their anchors).
    struct SeenByChildren {
        bool always = false;
        AnchorSet anchors;
    };
    // Whether its children can see it anywhere (as seenByChildren, by any anchor). By the
    // declaration, for each of an element's matched ones (by name, a tenth of restyling
    // youtube.com's in part).
    bool seenByChildrenAtAll(const Declaration& d) {
        if (d.id) {   // (by its number: a pointer's hash table was a twentieth of resolving)
            if (d.id >= seen_by_id_.size()) seen_by_id_.resize(d.id + 1u, -1);
            int8_t& seen = seen_by_id_[d.id];
            if (seen < 0) {
                const SeenByChildren& by_name = seenByChildren(d.name);
                seen = by_name.always || !by_name.anchors.empty() ? 1 : 0;
            }
            return seen == 1;
        }
        const auto [it, fresh] = seen_at_all_.try_emplace(&d, false);
        if (fresh) {
            const SeenByChildren& seen = seenByChildren(d);
            it->second = seen.always || !seen.anchors.empty();
        }
        return it->second;
    }
    // By a declaration's number, when it has one (each style attribute's declarations
    // asked by name, a hash of it each time). (The map's entries stay where they are.)
    const SeenByChildren& seenByChildren(const Declaration& d) {
        if (!d.id) return seenByChildren(d.name);
        if (d.id >= seen_by_children_id_.size()) seen_by_children_id_.resize(d.id + 1u, nullptr);
        const SeenByChildren*& known = seen_by_children_id_[d.id];
        if (!known) known = &seenByChildren(d.name);
        return *known;
    }
    const SeenByChildren& seenByChildren(const std::string& name) {
        if (const auto it = seen_by_children_.find(name); it != seen_by_children_.end()) return it->second;
        SeenByChildren& seen = seen_by_children_[name];
        const std::string_view family = ownFamily(name);
        seen.always = family.empty() && !kOwnBoxProperties.count(name);
        static const std::pair<std::string_view, std::string_view> kAlso[] = {
            {"inset", "top"}, {"inset", "right"}, {"inset", "bottom"}, {"inset", "left"},
            {"inline-size", "width"}, {"block-size", "height"}};
        for (const std::string& n : inherit_used_) {
            if (seen.always) break;
            bool related = n == "all" || n.starts_with(name) || name.starts_with(n) || (!family.empty() && ownFamily(n) == family);
            for (const auto& [a, b] : kAlso)
                if ((n.starts_with(a) && name.starts_with(b)) || (n.starts_with(b) && name.starts_with(a))) related = true;
            if (!related) continue;
            if (inherit_any_.count(n)) seen.always = true;
            else if (const auto it = inherit_anchors_.find(n); it != inherit_anchors_.end())
                seen.anchors.insert(it->second.begin(), it->second.end());
            else seen.always = true;   // (noted with no rule: not told)
        }
        return seen;
    }
    // The families of properties of an element's own look, longhands and shorthands, none
    // inherited: their names' start ("" for others).
    static std::string_view ownFamily(std::string_view name) {
        if (name == "border-collapse" || name == "border-spacing") return {};   // (inherited)
        for (const std::string_view f : {"background", "border", "outline", "overflow", "box-shadow", "scroll-margin",
                                         "scroll-padding", "overscroll-behavior", "mask", "clip-path", "filter",
                                         "backdrop-filter", "mix-blend-mode", "isolation", "position", "float", "clear",
                                         "box-sizing", "vertical-align", "object-fit", "object-position", "resize"})
            if (name.starts_with(f)) return f;
        return {};
    }
    static inline const std::unordered_set<std::string> kOwnBoxProperties = {
        "width", "height", "min-width", "min-height", "max-width", "max-height", "inline-size", "block-size",
        "margin", "margin-top", "margin-right", "margin-bottom", "margin-left", "padding", "padding-top", "padding-right",
        "padding-bottom", "padding-left", "top", "right", "bottom", "left", "inset", "transform", "transform-origin",
        "translate", "rotate", "scale", "transition", "transition-duration", "transition-delay", "transition-property",
        "transition-timing-function", "will-change", "z-index", "opacity", "flex", "flex-basis", "flex-grow", "flex-shrink",
        "order", "aspect-ratio"};

    // What an element a :has() is asked of must have (a tag, ID or class of the compound
    // the :has() is in), into has_anchors_; or, with nothing to tell, has_any_anchor_.
    // `subject`: the selector is (in) what a rule's subject must match, so a :has() in its
    // last compound is asked of the element being styled only. One anywhere else (`.a:has(.b)
    // .c`) is asked of an ancestor or a sibling for it: has_context_.
    // `outer`: the anchors of the compound this selector is an argument of, for one of
    // :is(), :not() and the like, which are asked of that same element: a :has() whose own
    // compound has nothing to tell it by has those (cnn.com's `.header__right:not(:has(…))`
    // turned keeping styles off for the page, and each of its scripts' questions restyled
    // all 3400 elements).
    // `aside`: what this selector must match can be asked of for a sibling after it.
    void noteHasAnchors(const ComplexSelector& sel, bool subject = true, const std::vector<uint64_t>* outer = nullptr, bool aside = false) {
        for (size_t i = 0; i < sel.parts.size(); ++i) {
            const CompoundSelector& c = sel.parts[i];
            const bool is_subject = subject && i + 1 == sel.parts.size();
            // This compound's own anchors (what any :has() in it, or in an :is() of it, can use).
            std::vector<uint64_t> own;
            for (const SimpleSelector& y : c.simple) {
                if (y.kind == SimpleKind::Type) own.push_back(featureHash('t', y.name));
                else if (y.kind == SimpleKind::Id) own.push_back(featureHash('i', y.name));
                else if (y.kind == SimpleKind::Class) own.push_back(featureHash('c', y.name));
                else if (y.kind == SimpleKind::Attribute && y.op == AttrOp::Equals && !y.case_insensitive)
                    own.push_back(featureHash('v', lower(y.name) + '=' + y.value));
                else if (y.kind == SimpleKind::Attribute) own.push_back(featureHash('a', lower(y.name)));
                else continue;
                break;
            }
            const bool last = i + 1 == sel.parts.size();
            const bool for_later = last ? aside : sel.parts[i + 1].combinator == Combinator::NextSibling || sel.parts[i + 1].combinator == Combinator::SubsequentSibling;
            if (own.empty() && last && outer && !outer->empty()) own = *outer;
            // In a shadow tree's sheet, a :host compound is that host: its tag tells it
            // (microsoft.com's `:host:has([hide-controls])` turned keeping styles off for
            // the whole page). Its children, in either tree, go by all that's under it.
            const bool of_host = target_host_ && std::any_of(c.simple.begin(), c.simple.end(), [](const SimpleSelector& y) {
                return y.kind == SimpleKind::PseudoClass && y.name == "host";
            });
            // ::part and ::slotted style another element than the one the compound is asked of.
            const bool of_another = std::any_of(c.simple.begin(), c.simple.end(), [](const SimpleSelector& y) {
                return y.kind == SimpleKind::PseudoElement && (y.name == "part" || y.name == "slotted");
            });
            if (own.empty() && of_host) own.push_back(featureHash('t', lower(target_host_->name)));
            for (const SimpleSelector& x : c.simple) {
                if (x.kind == SimpleKind::PseudoClass && x.name == "has") {
                    uses_has_ = true;
                    for (const ComplexSelector& a : x.args)
                        if (const uint32_t end = endOf(a)) has_ends_.insert(end);
                    for (const ComplexSelector& a : x.args)
                        if (a.parts.size() >= 2 && (a.parts[1].combinator == Combinator::NextSibling || a.parts[1].combinator == Combinator::SubsequentSibling))
                            has_looks_aside_ = true;
                    if (of_host) has_host_anchors_.insert(featureHash('t', lower(target_host_->name)));
                    const bool asked_of_subject = is_subject && !of_another;
                    // Those asked for another element are noted twice: as anchors, and as
                    // anchors whose children's keys must have what's under them.
                    if (!asked_of_subject && !of_host && (has_context_compounds_.empty() || has_context_compounds_.back() != &c))
                        has_context_compounds_.push_back(&c);
                    for (const bool context : {false, true}) {
                        if (context && asked_of_subject) break;
                        auto& anchors = context ? has_context_anchors_ : has_anchors_;
                        // A tag, ID, class or attribute it must have ([data-type=X]:has(...),
                        // 11st.co.kr's: with nothing to tell its subject by, keeping styles
                        // was off for the page, and each of its scripts' questions restyled
                        // all 8800 elements), its own or its :is()'s compound's.
                        bool noted = false;
                        if (!own.empty()) {
                            anchors.insert(own.front());
                            if (context && for_later) has_aside_anchors_.insert(own.front());
                            noted = true;
                        }
                        // With nothing to tell it by, by what it looks for (`:has(.x)` is
                        // of what has an .x under it): see hasArgUnder.
                        if (!noted) {
                            for (const ComplexSelector& a : x.args) noteHasArgument(a);
                            if (context) has_context_ = true;
                            if (context && for_later) has_aside_ = true;
                        }
                    }
                }
                // :has()'s own argument is asked of what's under the anchor (in its print);
                // :is() and the like are of the element itself; anything else, unknown.
                const bool same = x.kind == SimpleKind::PseudoClass &&
                                  (x.name == "has" || x.name == "is" || x.name == "where" || x.name == "not" || x.name == "matches" ||
                                   x.name == "-webkit-any" || x.name == "-moz-any");
                const bool same_element = same && x.name != "has";
                // (A :has() in :host()'s argument never matches.)
                if (x.kind == SimpleKind::PseudoClass && (x.name == "host" || x.name == "host-context")) continue;
                for (const ComplexSelector& a : x.args) noteHasAnchors(a, is_subject && same, same_element ? &own : nullptr, for_later || !same_element);
            }
        }
    }

    // What a :has() looks for, when its anchor could be anything: the last compound of its
    // argument. (ohou.se's `:has([class*=ErrorMessage]) input`, youtube.com's, github.com's:
    // with every element an anchor, keeping styles was off, and each of github's layouts
    // styled all 1900 elements, 250 ms.)
    void noteHasArgument(const ComplexSelector& a) {
        if (a.parts.size() < 2) return;   // (never matches)
        const Combinator first = a.parts[1].combinator;
        if (first == Combinator::NextSibling || first == Combinator::SubsequentSibling) has_args_siblings_ = true;
        const CompoundSelector& c = a.parts.back();
        const auto same = [](const CompoundSelector& p, const CompoundSelector& q) {
            if (&p == &q) return true;
            return p.simple.size() == q.simple.size() &&
                   std::equal(p.simple.begin(), p.simple.end(), q.simple.begin(), [](const SimpleSelector& m, const SimpleSelector& n) {
                       return m.kind == n.kind && m.name == n.name && m.value == n.value && m.op == n.op &&
                              m.case_insensitive == n.case_insensitive && m.a == n.a && m.b == n.b && m.args.empty() && n.args.empty();
                   });
        };
        for (const CompoundSelector* k : has_args_)
            if (same(*k, c)) return;
        constexpr size_t kMaxHasArgs = 64;   // each asked of each element, once a restyle
        if (has_args_.size() >= kMaxHasArgs) has_any_anchor_ = true;
        else has_args_.push_back(&c);
    }

    // Whether anything under `n` is what one of those looks for.
    // (In the node's cache record, not a hash table by node: a twentieth of keeping
    // YouTube's elements.)
    bool hasArgUnder(const Node* n) {
        if (const ElementCache& r = cache(n); r.have & kHaveArgUnder) return r.arg_under;
        bool hit = false;
        for (const Node* c : n->children) {
            if (hit || !c->isElement()) continue;
            for (const CompoundSelector* k : has_args_) {
                fuel_ = kSelectorFuel;
                if (matchCompound(c, *k)) { hit = true; break; }
            }
            hit = hit || hasArgUnder(c);
        }
        ElementCache& r = cache(n);   // (after the calls for its children: they make records)
        r.arg_under = hit;
        r.have |= kHaveArgUnder;
        return hit;
    }
    // Whether a :has() with no anchor of its own could match this element.
    bool argAnchor(const Node* el) {
        if (has_args_.empty()) return false;
        const Node* saved = host_context_;
        host_context_ = nullptr;
        const bool hit = hasArgUnder(has_args_siblings_ && el->parent ? el->parent : el);
        host_context_ = saved;
        return hit;
    }

    void noteAttributes(const ComplexSelector& sel) {
        for (const CompoundSelector& c : sel.parts)
            for (const SimpleSelector& x : c.simple) {
                if (x.kind == SimpleKind::Attribute) attr_names_.insert(lower(x.name));
                for (const ComplexSelector& a : x.args) noteAttributes(a);
            }
    }
    // What sel asks of others than its subject: into context_attrs_ and context_classes_.
    void noteContext(const ComplexSelector& sel) {
        for (size_t i = 0; i < sel.parts.size(); ++i) {
            const bool context = i + 1 < sel.parts.size();
            for (const SimpleSelector& x : sel.parts[i].simple) {
                if (context) noteContextSimple(x);
                else
                    for (const ComplexSelector& a : x.args) {
                        // (:has() and :host-context() ask of others; :is(), :not() and the
                        // like of the subject, but their own context of others.)
                        if (x.kind == SimpleKind::PseudoClass && (x.name == "has" || x.name == "host-context" || x.name.starts_with("nth-")))
                            for (const CompoundSelector& c : a.parts)
                                for (const SimpleSelector& y : c.simple) noteContextSimple(y);
                        else noteContext(a);
                    }
            }
        }
    }
    void noteContextSimple(const SimpleSelector& x) {
        if (x.kind == SimpleKind::Attribute) {
            const std::string n = lower(x.name);
            if (n != "class") {
                context_attrs_.insert(n);
            } else if (!context_class_any_) {
                context_class_tests_[std::to_string(static_cast<int>(x.op)) + (x.case_insensitive ? "i" : "s") + x.value] = x;
                if (context_class_tests_.size() > kMaxClassTests) context_class_any_ = true;
            }
        } else if (x.kind == SimpleKind::Class) {
            context_classes_.insert(x.name);
        }
        for (const ComplexSelector& a : x.args)
            for (const CompoundSelector& c : a.parts)
                for (const SimpleSelector& y : c.simple) noteContextSimple(y);
    }
    // Whether an attribute can change a style: not a data- or aria- one nothing asks about.
    [[nodiscard]] bool attributeMatters(const std::string& name) const {
        if (attr_function_) return true;
        if (!(name.starts_with("data-") || name.starts_with("aria-"))) return true;
        return attr_names_.count(name) != 0;
    }
    static bool looksAtSiblings(const ComplexSelector& sel) {
        for (size_t i = 0; i < sel.parts.size(); ++i) {
            const CompoundSelector& c = sel.parts[i];
            if (i > 0 && (c.combinator == Combinator::NextSibling || c.combinator == Combinator::SubsequentSibling)) return true;
            for (const SimpleSelector& x : c.simple) {
                if (x.kind == SimpleKind::PseudoClass && x.name.starts_with("nth-") && !x.args.empty()) return true;
                for (const ComplexSelector& a : x.args)
                    if (looksAtSiblings(a)) return true;
            }
        }
        return false;
    }
    static bool asksStyleInContext(const ComplexSelector& sel) {
        for (size_t i = 0; i < sel.parts.size(); ++i)
            for (const SimpleSelector& x : sel.parts[i].simple) {
                const bool context = i + 1 < sel.parts.size();
                if (context && x.kind == SimpleKind::Attribute && lower(x.name) == "style") return true;
                // (:not([style*=none]) on the subject asks only of it; :has() asks of what's
                // in it, and a selector of its own of what's round it.)
                for (const ComplexSelector& a : x.args)
                    if (asksForStyleAttribute(a) && (context || lower(x.name) == "has" || a.parts.size() > 1)) return true;
            }
        return false;
    }
    // The elements a selector asking about style attributes in context asks it of: by the
    // compound asking it (one not the subject), its first tag, ID, class or attribute; any
    // element when it has none, or asks it inside :is(), :not(), :has() and the like.
    void noteStyleContext(const ComplexSelector& sel) {
        for (size_t i = 0; i < sel.parts.size(); ++i) {
            const CompoundSelector& c = sel.parts[i];
            const bool context = i + 1 < sel.parts.size();
            bool asks = false;
            for (const SimpleSelector& x : c.simple) {
                if (context && x.kind == SimpleKind::Attribute && lower(x.name) == "style") asks = true;
                for (const ComplexSelector& a : x.args)
                    if (asksForStyleAttribute(a)) style_context_any_ = true;
            }
            if (!asks) continue;
            if (const auto a = compoundAnchor(c, "style")) style_context_anchors_.insert(*a);
            else style_context_any_ = true;
        }
    }
    // What an element a compound matches must have: its first tag, ID, class or attribute
    // (but `except`), as featureHash has them (and anchorIn tells); none if it has none.
    static std::optional<uint32_t> compoundAnchor(const CompoundSelector& c, std::string_view except = {}) {
        for (const SimpleSelector& y : c.simple) {
            if (y.kind == SimpleKind::Type && y.name != "*") return featureHash('t', lower(y.name));
            if (y.kind == SimpleKind::Id) return featureHash('i', y.name);
            if (y.kind == SimpleKind::Class) return featureHash('c', y.name);
            if (y.kind == SimpleKind::Attribute && lower(y.name) != except) {
                if (y.op == AttrOp::Equals && !y.case_insensitive) return featureHash('v', lower(y.name) + '=' + y.value);
                return featureHash('a', lower(y.name));
            }
        }
        return std::nullopt;
    }
    // Whether something else's style can depend on this element's style attribute.
    bool styleAskedInContext(const Node* el) const {
        return style_in_context_ && (style_context_any_ || anchorIn(el, style_context_anchors_));
    }
    static bool asksForStyleAttribute(const ComplexSelector& sel) {
        for (const CompoundSelector& c : sel.parts)
            for (const SimpleSelector& x : c.simple) {
                if (x.kind == SimpleKind::Attribute && lower(x.name) == "style") return true;
                for (const ComplexSelector& a : x.args)
                    if (asksForStyleAttribute(a)) return true;
            }
        return false;
    }

    // Whether a :has() might be asked of this element.
    bool hasAnchor(const Node* el) {
        if (!uses_has_) return false;
        return has_any_anchor_ || anchorIn(el, has_anchors_) || argAnchor(el);
    }
    // Whether one might be asked of it for another element (its descendant or sibling).
    bool contextAnchor(const Node* el) {
        return (has_context_ && (has_any_anchor_ || argAnchor(el))) || anchorIn(el, has_context_anchors_);
    }

    // Whether el has any of `anchors` (as compoundAnchor tells them): by its features, worked
    // out once a styling (an element kept had them worked out a dozen times, for each set
    // asked: four tenths of keeping youtube.com's elements).
    bool anchorIn(const Node* el, const AnchorSet& anchors) const {
        if (anchors.empty()) return false;
        ElementCache& c = cache(el);
        if (!(c.have & kHaveFeatures)) {
            c.features_from = static_cast<uint32_t>(features_.size());
            featuresOf(el, features_);
            c.features_count = static_cast<uint32_t>(features_.size() - c.features_from);
            c.have |= kHaveFeatures;
        }
        const uint32_t* f = features_.data() + c.features_from;
        for (uint32_t i = 0; i < c.features_count; ++i)
            if (anchors.count(f[i])) return true;
        return false;
    }
    // Its features: as anchorInSlow looks for them, into `out`.
    static void featuresOf(const Node* el, std::vector<uint32_t>& out) {
        out.push_back(featureHash('t', lower(el->name)));
        const auto step = [](uint32_t h, char c) { return (h ^ static_cast<uint8_t>(c)) * 16777619u; };
        for (const Attribute& a : el->attrs) {
            uint32_t ha = 2166136261u ^ static_cast<uint8_t>('a'), hv = 2166136261u ^ static_cast<uint8_t>('v');
            for (const char c : a.name) {
                const char l = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
                ha = step(ha, l);
                hv = step(hv, l);
            }
            hv = step(hv, '=');
            for (const char c : a.value) hv = step(hv, c);
            out.push_back(ha ? ha : 1);
            out.push_back(hv ? hv : 1);
        }
        if (const std::string* id = el->attr("id")) out.push_back(featureHash('i', *id));
        if (const std::string* cls = el->attr("class")) {
            const std::string_view list = *cls;
            size_t i = 0;
            while (i < list.size()) {
                while (i < list.size() && isWsChar(list[i])) ++i;
                const size_t b = i;
                while (i < list.size() && !isWsChar(list[i])) ++i;
                if (i > b) out.push_back(featureHash('c', list.substr(b, i - b)));
            }
        }
    }
    static bool anchorInSlow(const Node* el, const AnchorSet& anchors) {
        if (anchors.empty()) return false;
        if (anchors.count(featureHash('t', lower(el->name)))) return true;
        // (As featureHash of the lowered name, and of name=value, without making either.)
        const auto step = [](uint32_t h, char c) { return (h ^ static_cast<uint8_t>(c)) * 16777619u; };
        for (const Attribute& a : el->attrs) {
            uint32_t ha = 2166136261u ^ static_cast<uint8_t>('a'), hv = 2166136261u ^ static_cast<uint8_t>('v');
            for (const char c : a.name) {
                const char l = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
                ha = step(ha, l);
                hv = step(hv, l);
            }
            hv = step(hv, '=');
            for (const char c : a.value) hv = step(hv, c);
            if (anchors.count(ha ? ha : 1) || anchors.count(hv ? hv : 1)) return true;
        }
        if (const std::string* id = el->attr("id"); id && anchors.count(featureHash('i', *id))) return true;
        if (const std::string* cls = el->attr("class")) {
            const std::string_view list = *cls;
            size_t i = 0;
            while (i < list.size()) {
                while (i < list.size() && isWsChar(list[i])) ++i;
                const size_t b = i;
                while (i < list.size() && !isWsChar(list[i])) ++i;
                if (i > b && anchors.count(featureHash('c', list.substr(b, i - b)))) return true;
            }
        }
        return false;
    }

    // Everything under a node a :has() could look at (descendants, and through the
    // parent, later siblings and theirs); and which of what :has()s look for (endBit) is there.
    struct Under {
        uint64_t print = 0x5EED, ends = 0;
    };
    // By node. Kept from one restyle to the next (Again), but for what's around and in what
    // changed (forget): youtube.com's 4000 elements gone through each time were 10 of a
    // restyle's 13 ms.
    using UnderMap = std::unordered_map<const Node*, Under>;
    std::shared_ptr<UnderMap> under_ = std::make_shared<UnderMap>();
    Under under(const Node* n) {
        if (const auto it = under_->find(n); it != under_->end()) return it->second;
        Under u;
        ++dbg_under_;
        for (const Node* c : n->children) {
            if (!c->isElement()) continue;
            const Under in = under(c);
            u.print = mix(mix(u.print, ownPrint(c)), in.print);
            u.ends |= in.ends | endsOf(c);
        }
        (*under_)[n] = u;
        return u;
    }
    uint64_t subtreePrint(const Node* n) { return under(n).print; }
    // Of `n`, changed: what's in it too (`all`: a child put in may have been changed while
    // out of the page, which nobody's told of), and in each it's in.
    void forget(const Node* n, bool all) {
        for (const Node* p = n->parent; p; p = p->parent) under_->erase(p);
        if (!all) return;
        std::vector<const Node*> todo{n};
        while (!todo.empty()) {
            const Node* e = todo.back();
            todo.pop_back();
            ++dbg_forgot_;
            under_->erase(e);
            if (e->shadow_root) todo.push_back(e->shadow_root);
            todo.insert(todo.end(), e->children.begin(), e->children.end());
        }
    }
    // One of 64 for each of has_ends_ (more share them: then it's only looked for in vain).
    std::unordered_map<uint32_t, uint64_t> end_bits_;
    uint64_t endBit(uint32_t end) {
        if (end_bits_.empty()) {
            std::vector<uint32_t> all(has_ends_.begin(), has_ends_.end());
            std::sort(all.begin(), all.end());
            for (size_t i = 0; i < all.size(); ++i) end_bits_[all[i]] = 1ull << (i % 64);
        }
        const auto it = end_bits_.find(end);
        return it == end_bits_.end() ? 0 : it->second;
    }
    uint64_t endsOf(const Node* el) {
        if (has_ends_.empty()) return 0;
        uint64_t ends = endBit(featureHash('t', lower(el->name)));
        if (const std::string* cls = el->attr("class")) {
            const std::string_view list = *cls;
            for (size_t i = 0; i < list.size();) {
                while (i < list.size() && isWsChar(list[i])) ++i;
                const size_t b = i;
                while (i < list.size() && !isWsChar(list[i])) ++i;
                if (i > b) ends |= endBit(featureHash('c', list.substr(b, i - b)));
            }
        }
        return ends;
    }

    // What a :has() asked of this element could see; of a host, its shadow tree too.
    uint64_t anchorPrint(const Node* el) {
        // (Only what's under it, when no :has() looks aside: inven.co.kr's 750 anchors were
        // each styled again whenever anything beside them changed.)
        uint64_t h = subtreePrint(has_looks_aside_ && el->parent ? el->parent : el);
        if (el->shadow_root && anchorIn(el, has_host_anchors_)) h = mix(h, subtreePrint(el->shadow_root));
        return h;
    }

    // Down the composed tree: a host's shadow tree (in its scope), a slot's assigned
    // nodes (in the host's tree's scope), everyone else's children.
    // One element styled (kept, or resolved), its pseudo-elements too unless it's display:
    // none: its style, its key, and what its children's start from.
    struct Visited {
        const ComputedStyle* style;
        uint64_t key, children_key;
    };
    Visited visit(const Node* el, const ComputedStyle& parent, const Scope* scope, const Node* slot, uint64_t parent_key,
                  uint64_t parent_full_key) {
        ++dbg_visited_;
        // Measured from a font before, and fonts have come since: styled again (it and,
        // through its key, what's in it).
        if (previous_ && previous_->media_.fonts != out_.media_.fonts && previous_->font_users_.count(el))
            parent_key = mix(parent_key, 0xF047F047ull + out_.media_.fonts);
        bool font_asked = false;
        bool* const outer_asked = lengths_.ch_asked;
        lengths_.ch_asked = &font_asked;
        uint64_t base = 0;
        bool anchored = false, children_rules = false;
        const uint64_t key = elementKey(el, parent_key, parent_full_key, scope, slot, &base, &anchored, &children_rules);
        out_.keys_[el] = key;
        // A :has() anchor's children: keyed by the rules it matched, not by everything under
        // it (with that, each change under one restyled all of it: 11st.co.kr's script
        // building its page restyled 1400 elements a time, 60-100 ms each). And if a :has()
        // can be asked of it for them (`[data-type=X]:has(...) .item`), by which of those
        // compounds it matches.
        const bool context_anchor = anchored && contextAnchor(el);
        const bool print_matches = anchored && !(el->shadow_root && anchorIn(el, has_host_anchors_)) && (!context_anchor || has_context_compounds_.size() <= kMaxContextCompounds);
        uint64_t match_print = 0;
        bool have_print = false;
        const ComputedStyle* kept = nullptr;
        if (previous_) {
            const auto k = previous_->keys_.find(el);
            if (k != previous_->keys_.end() && k->second == key) {
                const auto st = previous_->styles_.find(el);
                if (st != previous_->styles_.end()) kept = st->second;
            }
        }
        // XWEB_DEBUG_RESTYLE=2: which elements weren't kept, by name and class.
        static const bool dbg_which = std::getenv("XWEB_DEBUG_RESTYLE") && std::getenv("XWEB_DEBUG_RESTYLE")[0] == '2';
        if (dbg_which && !kept) {
            const std::string* cls = el->attr("class");
            ++dbg_names_[el->name + "." + (cls ? cls->substr(0, 40) : std::string()) + (el->parent ? " in " + el->parent->name : std::string())];
        }
        if (kept) {
            const auto keep = [&](const ComputedStyle* style) { return moved(style); };
            out_.styles_[el] = keep(kept);
            ++dbg_kept_;
            if (print_matches)
                if (const auto it = previous_->has_prints_.find(el); it != previous_->has_prints_.end()) {
                    match_print = it->second;
                    have_print = true;
                }
            // What resolving the root would have set: rem and rlh below are of it.
            if (el->parent && el->parent->type == NodeType::Document) {
                lengths_.root_font_size = kept->font_size;
                lengths_.root_line_height = kept->usedLineHeight();
            }
            for (auto [from, to] : {std::pair{&previous_->before_, &out_.before_}, std::pair{&previous_->after_, &out_.after_},
                                    std::pair{&previous_->placeholder_, &out_.placeholder_}, std::pair{&previous_->backdrop_, &out_.backdrop_}, std::pair{&previous_->marker_, &out_.marker_}})
                if (const auto it = from->find(el); it != from->end()) (*to)[el] = keep(it->second);
        }
        static const bool dbg = std::getenv("XWEB_DEBUG_RESTYLE") != nullptr;
        if (dbg && !kept && previous_ && el->parent && dbg_roots_ < 6) {
            const auto pk = out_.keys_.find(el->parent);
            const auto pp = previous_->keys_.find(el->parent);
            if (pk != out_.keys_.end() && pp != previous_->keys_.end() && pk->second == pp->second) {
                ++dbg_roots_;
                std::string attrs;
                for (const Attribute& a : el->attrs) attrs += a.name + "=" + a.value.substr(0, 60) + " ";
                std::fprintf(stderr, "[restyle]   at <%s %s> anchored %d had-key %d\n", el->name.c_str(), attrs.c_str(), anchored,
                             previous_->keys_.count(el) ? 1 : 0);
            }
        }
        if (!kept) {
            out_.storage_->emplace_back();
            ComputedStyle& made = out_.storage_->back();
            uint64_t rules_print = 0, children_print = 0;
            resolveInto(el, parent, made, scope, slot, &rules_print, &children_print);
            made.rules_print.value = rules_print;
            made.rules_print.children = children_print;
            if (print_matches) match_print = rules_print;
            if (print_matches && context_anchor) {
                for (const CompoundSelector* c : has_context_compounds_) {
                    fuel_ = kSelectorFuel;
                    match_print = mix(match_print, matchCompound(el, *c) ? 0x1F : 0x2F);
                }
            }
            have_print = print_matches;
            out_.styles_[el] = &made;
            out_.anew_.push_back(el);
        }
        if (have_print) out_.has_prints_[el] = match_print;
        const ComputedStyle& s = *out_.styles_[el];
        // (With its siblings not in it: what was made of them, by the rules it matched.)
        if (children_rules) base = mix(base, s.rules_print.children);
        uint64_t children_key =
            have_print ? mix(base, match_print) : anchored ? mix(base, anchorPrint(el)) : base;
        // A container's size is in the keys of all that's in it.
        if (s.container_type) {
            out_.containers_.push_back(el);
            if (out_.media_.containers)
                if (const auto it = out_.media_.containers->find(el); it != out_.media_.containers->end())
                    children_key = mix(mix(children_key, static_cast<uint64_t>(std::lround(it->second.first * 16))), static_cast<uint64_t>(std::lround(it->second.second * 16)));
        }
        if (!kept && !(s.display == Display::None && el->ns != Namespace::Svg)) {
            resolvePseudo(el, s, ua_p_->rules->before, scope->rules->before, scope->host_el, out_.before_);
            resolvePseudo(el, s, ua_p_->rules->after, scope->rules->after, scope->host_el, out_.after_);
            if ((el->isHtml("input") || el->isHtml("textarea")) && el->attr("placeholder"))
                resolvePseudo(el, s, ua_p_->rules->placeholder, scope->rules->placeholder, scope->host_el, out_.placeholder_, false);
            if (el->dialog_modal || el->full_screen == 1)
                resolvePseudo(el, s, ua_p_->rules->backdrop, scope->rules->backdrop, scope->host_el, out_.backdrop_, false);
            // A list item's ::marker, if a rule styles it (its colour, its content).
            if (s.display == Display::ListItem)
                resolvePseudo(el, s, ua_p_->rules->marker, scope->rules->marker, scope->host_el, out_.marker_, false);
        }
        lengths_.ch_asked = outer_asked;
        if (kept && previous_->font_users_.count(el)) font_asked = true;
        if (font_asked) {
            out_.font_users_.insert(el);
            if (outer_asked) *outer_asked = true;
        }
        return {&s, key, children_key};
    }

    void walk(const Node* el, const ComputedStyle& parent, size_t depth, const Scope* scope, const Node* slot, uint64_t parent_key = 0,
              uint64_t parent_full_key = 0) {
        if (depth > kMaxStyledDepth) return;
        if (erase_as_walked_ && out_.keys_.erase(el)) {
            ++dbg_erased_;
            out_.styles_.erase(el);
            out_.before_.erase(el);
            out_.after_.erase(el);
            out_.placeholder_.erase(el);
            out_.backdrop_.erase(el);
            out_.marker_.erase(el);
            out_.has_prints_.erase(el);
        }
        const size_t kept_before = dbg_kept_;
        const auto [style, key, children_key] = visit(el, parent, scope, slot, parent_key, parent_full_key);
        const ComputedStyle& s = *style;
        // Nothing below gets a box; but an SVG's hidden parts can still be drawn by <use>.
        if (s.display == Display::None && el->ns != Namespace::Svg) {
            // (Styled before, maybe. Not in one hidden before too with nothing put in it since:
            // a YouTube page left behind, hidden, had its 18,000 elements gone through at each
            // restyle.)
            if (erase_as_walked_) {
                bool as_before = false;
                if (changes_known_ && previous_ && !changed_in_.count(el))
                    if (const auto was = previous_->styles_.find(el); was != previous_->styles_.end()) as_before = was->second->display == Display::None;
                if (!as_before)
                    for (const Node* c : el->children) dropStyles(c);
            }
            return;
        }
        // Kept, and nothing changed in it: nor anything in it.
        if (skip_kept_ && dbg_kept_ != kept_before && !s.container_type && !el->shadow_root && !el->isHtml("slot") &&
            !on_path_.count(el)) {
            ++dbg_skipped_;
            return;
        }
        if (el->shadow_root) {
            if (!scopes_made_) {
                met_host_ = true;   // (restyle says no: what's in it is the whole page's to style)
                return;
            }
            const auto it = shadow_scopes_->find(el->shadow_root);
            const Scope* inner = it == shadow_scopes_->end() ? scope : it->second.get();
            for (const Node* c : el->shadow_root->children)
                if (c->isElement()) walk(c, s, depth + 1, inner, nullptr, children_key, key);
            return;
        }
        if (el->isHtml("slot") && scope->host_el) {
            std::vector<const Node*> assigned;
            assignedNodes(el, assigned);
            if (!assigned.empty()) {
                const Scope* outer = scopeFor(scope->host_el);
                for (const Node* c : assigned)
                    if (c->isElement()) walk(c, s, depth + 1, outer, el, children_key, key);
                return;
            }
        }
        const bool pushed = scope == doc_p_ && !slot && !host_context_ && bloomCovers(el);
        if (pushed) bloomPush(el);
        for (const Node* c : el->children)
            if (c->isElement()) walk(c, s, depth + 1, scope, nullptr, children_key, key);
        if (pushed) bloomPop();
    }

    const Document& doc_;
    StyledDocument& out_;
    const StyledDocument::SheetLoader& loader_;
    std::vector<std::shared_ptr<const css::Stylesheet>> sheets_;
    std::unordered_map<std::string, uint16_t> layer_ranks_;   // each @layer's place, by its full name
    std::vector<uint16_t> sheet_layer_ranks_;                  // the sheet being indexed's, by its own index
    bool recording_ = false, to_ua_ = false;
    std::unordered_map<std::string, SeenByChildren> seen_by_children_;   // seenByChildren's, by property
    std::vector<const SeenByChildren*> seen_by_children_id_;   // into that, by Declaration::id
    // The per-element maps below, from one pool let go at once: freeing them node by node
    // was a quarter of a restyle of 11st.co.kr's 8800 elements.
    std::pmr::monotonic_buffer_resource pool_{size_t{1} << 20};
    const StyledDocument* previous_ = nullptr;
    // What's worked out of an element in this styling, by its mark (Node::style_mark): in
    // one array, not a map each (their lookups were a fifth of keeping an element).
    struct ElementCache {
        uint64_t own = 0, traits = 0, children = 0, preceding = 0;
        uint32_t features_from = 0, features_count = 0;   // into features_ (anchorIn)
        const Node* prev_sibling = nullptr;   // (sib)
        const Node* next_sibling = nullptr;
        int sibling_index = 0, sibling_count = 0;
        uint16_t have = 0;
        bool arg_under = false;   // (hasArgUnder)
        uint64_t following_exact = 0, following_any = 0;   // (followingPrint)
    };
    static constexpr uint16_t kHaveOwn = 1, kHaveTraits = 2, kHaveChildren = 4, kHavePreceding = 8, kHaveFeatures = 16, kHaveSiblings = 32,
                              kHaveArgUnder = 64, kHaveFollowingExact = 128, kHaveFollowingAny = 256;
    // (Its record; one made if this styling hasn't one. A reference good until the next made.)
    ElementCache& cache(const Node* el) const {
        if (el->style_mark != mark_) {
            el->style_mark = mark_;
            el->style_slot = static_cast<uint32_t>(element_cache_.size());
            element_cache_.emplace_back();
        }
        return element_cache_[el->style_slot];
    }
    static uint32_t newMark() {
        static std::atomic<uint32_t> next{0};
        uint32_t m;
        do m = ++next; while (m == 0);
        return m;
    }
    const uint32_t mark_ = newMark();
    mutable std::vector<ElementCache> element_cache_;
    std::pmr::unordered_map<const Declaration*, bool> seen_at_all_{&pool_};   // (seenByChildrenAtAll)
    std::vector<int8_t> seen_by_id_;   // by Declaration::id (-1: not worked out yet)
    std::vector<const std::string*> physical_by_id_;   // (physicalOf)
    mutable std::vector<uint32_t> features_;
    // The styles in the earlier documents' storage let go (keepGenerations): each copied
    // into this one's the first time it's kept, by where it was.
    std::unordered_map<const ComputedStyle*, const ComputedStyle*> moving_;
    const ComputedStyle* moved(const ComputedStyle* style) {
        if (moving_.empty()) return style;
        const auto it = moving_.find(style);
        if (it == moving_.end()) return style;
        if (!it->second) {
            out_.storage_->push_back(*style);
            it->second = &out_.storage_->back();
        }
        return it->second;
    }
    // The styles as copied from the earlier document, where they're let go.
    void moveKept() {
        if (moving_.empty()) return;
        for (auto* map : {&out_.styles_, &out_.before_, &out_.after_, &out_.placeholder_, &out_.backdrop_, &out_.marker_})
            for (auto& [el, style] : *map) style = moved(style);
    }
    // Holds the storage of those it keeps styles from; past kKeptGenerations of them, the
    // oldest half let go, what's kept from them copied (every element visited afresh to copy
    // all of it had daum.net styled whole each 32 restyles, 10 ms).
    void keepGenerations(const StyledDocument& previous) {
        std::vector<std::shared_ptr<const std::deque<ComputedStyle>>> all = previous.kept_;
        if (!previous.storage_->empty()) all.push_back(previous.storage_);   // (nothing's in it: nothing was styled anew)
        if (all.size() >= kMaxKeptGenerations) {
            const size_t drop = all.size() / 2;
            for (size_t i = 0; i < drop; ++i)
                for (const ComputedStyle& st : *all[i]) moving_.emplace(&st, nullptr);
            all.erase(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(drop));
        }
        out_.kept_ = std::move(all);
    }
    std::vector<const Node*> hosts_;   // elements with a shadow root, as the walk for sheets met them
    std::vector<SheetUse> uses_;
    std::shared_ptr<const void> index_kept_;   // what ua_p_ and doc_p_ point into
    const Scope* ua_p_ = nullptr;
    const Scope* doc_p_ = nullptr;
    ScopeRules* target_ = nullptr;   // where applySheet puts rules
    const Node* target_host_ = nullptr;   // the host, of a shadow tree's
    std::shared_ptr<ShadowScopes> shadow_scopes_ = std::make_shared<ShadowScopes>();   // by shadow root
    std::vector<std::shared_ptr<const ShadowRules>> shadow_rules_;   // those those have
    std::unordered_set<const ShadowRules*> notes_added_;
    bool in_host_arg_ = false;   // matching what's in :host(...)
    const Node* host_context_ = nullptr;   // the host of the shadow tree being matched in
    // The ancestor filter: counts of the hashes of the elements walk() is inside of.
    std::vector<uint32_t> bloom_ = std::vector<uint32_t>(size_t{1} << kBloomBits);
    std::vector<const Node*> bloom_nodes_;
    std::vector<size_t> bloom_marks_;
    std::vector<uint32_t> bloom_hashes_;
    const Node* current_element_ = nullptr;
    // Styles worked out this run, by what they came from (see resolveInto).
    std::pmr::unordered_map<uint64_t, const ComputedStyle*> shared_styles_{&pool_};
    std::pmr::unordered_map<const ComputedStyle*, uint64_t> style_ids_{&pool_};   // by what each was made from
    bool resolving_pseudo_ = false;
    LengthContext lengths_;
    size_t order_ = 0;
    size_t import_count_ = 0;
    int fuel_ = 0;
    mutable std::unordered_map<const Node*, const Node*> nearest_container_;   // (nearestContainer)
    int element_fuel_ = kElementFuel;
    const Node* has_anchor_ = nullptr;   // the element a :has() is being asked about
    bool border_none_[4] = {true, true, true, true};

    // The ID a selector's last compound asks for, if it does.
    static const std::string* lastId(const ComplexSelector& a) {
        for (const SimpleSelector& x : a.parts.back().simple)
            if (x.kind == SimpleKind::Id) return &x.name;
        return nullptr;
    }
    // Elements by ID, the document's and its shadow trees', in tree order: made the
    // first time it's asked for this run (the document doesn't change during one).
    const std::vector<const Node*>& elementsWithId(const std::string& id) {
        if (!ids_indexed_) {
            ids_indexed_ = true;
            std::vector<const Node*> todo{doc_.root()};
            while (!todo.empty()) {
                const Node* n = todo.back();
                todo.pop_back();
                if (n->isElement())
                    if (const std::string* v = n->attr("id"); v && !v->empty()) by_id_[*v].push_back(n);
                if (n->shadow_root) todo.push_back(n->shadow_root);
                todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
            }
        }
        static const std::vector<const Node*> none;
        const auto it = by_id_.find(id);
        return it == by_id_.end() ? none : it->second;
    }
    bool ids_indexed_ = false;
    // A class, or else a tag, an argument's last compound asks for; 0 for neither.
    static uint32_t endOf(const ComplexSelector& a) {
        if (a.parts.empty()) return 0;
        for (const SimpleKind kind : {SimpleKind::Class, SimpleKind::Type})
            for (const SimpleSelector& x : a.parts.back().simple)
                if (x.kind == kind) return featureHash(kind == SimpleKind::Class ? 'c' : 't', kind == SimpleKind::Class ? x.name : lower(x.name));
        return 0;
    }
    std::unordered_map<std::string, std::vector<const Node*>> by_id_;
};

StyledDocument::StyledDocument(const Document& doc, css::MediaContext media, const SheetLoader& loader, const ChMeasure& measure_ch,
                               const FormState* forms, const StyledDocument* previous)
    : media_(media), measure_ch_(measure_ch), forms_(forms) {
    StyleResolver resolver(doc, *this, loader, previous);
    resolver.run();
    // What's in each element, as worked out here, for the next restyle in part: without it
    // that one worked it all out again (youtube.com, styled whole each time a script put
    // elements in, then in part: two thirds of each restyle in part, 3-4 ms).
    under_ = resolver.under_;
    under_whole_ = resolver.under_->size();
    if (previous) checkReuse(doc, loader);
}

void StyledDocument::checkReuse(const Document& doc, const SheetLoader& loader) const {
    // XWEB_CHECK_REUSE=1: everything styled afresh too, and any difference told of.
    static const bool check = std::getenv("XWEB_CHECK_REUSE") != nullptr;
    if (!check) return;
    const StyledDocument fresh(doc, media_, loader, measure_ch_, forms_, nullptr);
    static size_t told = 0, checks = 0;
    size_t differ = 0;
    for (const auto& [n, o] : fresh.styles_) {
        const ComputedStyle* k = styleOf(n);
        if (k && k->color == o->color && k->background == o->background && k->display == o->display && k->font_size == o->font_size &&
            k->font_weight == o->font_weight && k->position == o->position && k->width.px == o->width.px && k->height.px == o->height.px &&
            k->margin[0].px == o->margin[0].px && k->margin[3].px == o->margin[3].px && k->padding[0].px == o->padding[0].px &&
            k->padding[3].px == o->padding[3].px && k->opacity == o->opacity && k->z_index == o->z_index && k->hidden == o->hidden)
            continue;
        ++differ;
        if (told++ < 20)
            std::fprintf(stderr, "[reuse] differs at <%s class=\"%s\">%s\n", n->name.c_str(), n->attr("class") ? n->attr("class")->substr(0, 60).c_str() : "", k ? "" : " (not styled)");
    }
    if (++checks % 20 == 0 || differ) std::fprintf(stderr, "[reuse] check %zu: %zu of %zu differ\n", checks, differ, fresh.styles_.size());
}

bool paintsAs(const ComputedStyle& laid, const ComputedStyle& now) {
    if (&laid == &now) return true;
    ComputedStyle t = now;
    t.custom = laid.custom;
    t.transitions = laid.transitions;
    t.animations = laid.animations;
    return t == laid;
}

bool decoratesOnlyOtherwise(const ComputedStyle& laid, const ComputedStyle& now) {
    ComputedStyle t = now;
    t.custom = laid.custom;
    t.transitions = laid.transitions;
    t.animations = laid.animations;
    t.background = laid.background;
    t.background_layers = laid.background_layers;
    t.mask_layers = laid.mask_layers;
    t.mask_composite = laid.mask_composite;
    t.mask_ring = laid.mask_ring;
    t.masked = laid.masked;
    for (int i = 0; i < 4; ++i) t.border_color[i] = laid.border_color[i];
    t.box_shadow = laid.box_shadow;
    t.outline = laid.outline;
    t.outline_width = laid.outline_width;
    t.outline_offset = laid.outline_offset;
    t.outline_color_set = laid.outline_color_set;
    t.outline_color = laid.outline_color;
    return t == laid;
}

bool movesOnlyOtherwise(const ComputedStyle& laid, const ComputedStyle& now) {
    if (decoratesOnlyOtherwise(laid, now)) return true;
    ComputedStyle t = now;
    for (int i = 0; i < 4; ++i) t.transform_linear[i] = laid.transform_linear[i];
    t.transform_list = laid.transform_list;   // (as written: what's painted is transform_linear)
    t.rotate_deg = laid.rotate_deg;
    for (int i = 0; i < 2; ++i) {
        t.scale_prop[i] = laid.scale_prop[i];
        t.transform_origin[i] = laid.transform_origin[i];
    }
    t.opacity = laid.opacity;
    t.makes_stacking_context = laid.makes_stacking_context;
    return decoratesOnlyOtherwise(laid, t);
}

std::optional<BlendMode> blendModeNamed(std::string_view name) {
    static const std::pair<std::string_view, BlendMode> kNames[] = {
        {"normal", BlendMode::Normal}, {"multiply", BlendMode::Multiply}, {"screen", BlendMode::Screen}, {"overlay", BlendMode::Overlay},
        {"darken", BlendMode::Darken}, {"lighten", BlendMode::Lighten}, {"color-dodge", BlendMode::ColorDodge}, {"color-burn", BlendMode::ColorBurn},
        {"hard-light", BlendMode::HardLight}, {"soft-light", BlendMode::SoftLight}, {"difference", BlendMode::Difference},
        {"exclusion", BlendMode::Exclusion}, {"hue", BlendMode::Hue}, {"saturation", BlendMode::Saturation}, {"color", BlendMode::Color},
        {"luminosity", BlendMode::Luminosity}, {"plus-lighter", BlendMode::PlusLighter}};
    for (const auto& [n, b] : kNames)
        if (n == name) return b;
    return std::nullopt;
}

bool laysOutAs(const ComputedStyle& laid, const ComputedStyle& now) {
    if (&laid == &now) return true;
    ComputedStyle t = now;
    t.opacity = laid.opacity;
    t.custom = laid.custom;
    t.background = laid.background;
    t.background_layers = laid.background_layers;
    t.masked = laid.masked;
    t.mask_layers = laid.mask_layers;   // (painted only; made anew with each styling)
    t.mask_composite = laid.mask_composite;
    t.mask_ring = laid.mask_ring;
    for (int i = 0; i < 4; ++i) {
        t.border_color[i] = laid.border_color[i];
        t.radius[i][0] = laid.radius[i][0];
        t.radius[i][1] = laid.radius[i][1];
    }
    t.outline = laid.outline;
    t.outline_width = laid.outline_width;
    t.outline_offset = laid.outline_offset;
    t.outline_color_set = laid.outline_color_set;
    t.outline_color = laid.outline_color;
    t.z_index = laid.z_index;
    t.z_set = laid.z_set;
    for (int i = 0; i < 2; ++i) {
        t.transform_shift[i] = laid.transform_shift[i];
        t.translate_shift[i] = laid.translate_shift[i];
        t.scale_prop[i] = laid.scale_prop[i];
        t.transform_origin[i] = laid.transform_origin[i];
    }
    for (int i = 0; i < 4; ++i) t.transform_linear[i] = laid.transform_linear[i];
    t.transform_list = laid.transform_list;
    t.rotate_deg = laid.rotate_deg;
    t.makes_stacking_context = laid.makes_stacking_context;
    t.transitions = laid.transitions;
    t.animations = laid.animations;
    t.motion = laid.motion;
    t.box_shadow = laid.box_shadow;
    t.filter = laid.filter;
    t.backdrop_filter = laid.backdrop_filter;
    return t == laid;
}

bool showsAsBefore(const std::vector<const Node*>& roots, const StyledDocument& before, const StyledDocument& now) {
    size_t seen = 0;
    std::vector<const Node*> todo(roots.begin(), roots.end());
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (!n->isElement()) continue;
        if (++seen > 5000) return false;
        const ComputedStyle *a = before.styleOf(n), *b = now.styleOf(n);
        if (!a != !b) return false;
        if (a && a != b && (a->display != b->display || a->position != b->position || a->float_side != b->float_side)) return false;
        if (!before.beforeOf(n) != !now.beforeOf(n) || !before.afterOf(n) != !now.afterOf(n) || !before.markerOf(n) != !now.markerOf(n)) return false;
        if (!a) continue;   // (not shown: nor anything in it)
        todo.insert(todo.end(), n->children.begin(), n->children.end());
    }
    return true;
}

std::unique_ptr<StyledDocument> StyledDocument::withStyleAttributes(const std::vector<const Node*>& changed, const std::vector<const Node*>& attributes,
                                                                    const Document& doc, css::MediaContext media,
                                                                    const SheetLoader& loader, const ChMeasure& measure_ch, const FormState* forms,
                                                                    const StyledDocument& previous) {
    static const bool no_reuse = std::getenv("XWEB_NO_STYLE_REUSE") != nullptr;
    std::unique_ptr<StyledDocument> out(new StyledDocument(media, measure_ch, forms));
    static const bool dbg = std::getenv("XWEB_DEBUG_RESTYLE") != nullptr;
    if (no_reuse || !StyleResolver::canStyleAgain(previous, *out, true, true)) {
        if (dbg) std::fprintf(stderr, "[restyle] not in part: %s\n", StyleResolver::whyNotAgain(previous, *out, true));
        return nullptr;
    }
    StyleResolver resolver(doc, *out, loader, previous, StyleResolver::Again{});
    if (previous.under_) {
        resolver.under_ = std::static_pointer_cast<StyleResolver::UnderMap>(previous.under_);
        for (const Node* n : changed) resolver.forget(n, false);
        for (const Node* n : attributes) resolver.forget(n, true);
        // (Those of what's gone from the page.)
        // (Those of what's gone from the page, by what a page's whole came to when last made
        // afresh: against the styled elements alone, a page with a hidden part as large again
        // had them all made again at each restyle, YouTube's 11,000.)
        if (resolver.under_->size() > 2 * std::max(previous.under_whole_, previous.styles_.size()) + 5000) {
            resolver.under_->clear();
            resolver.under_cleared_ = true;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (!resolver.restyle(changed, attributes)) {
        if (dbg) std::fprintf(stderr, "[restyle] not in part: %s\n", resolver.why_not_);
        return nullptr;
    }
    if (dbg) {
        std::fprintf(stderr, "[restyle] in part: %zu + %zu changed, %zu styled, %zu kept, %zu skipped, %.1f ms\n", changed.size(), attributes.size(), resolver.dbg_visited_,
                     resolver.dbg_kept_, resolver.dbg_skipped_, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        // (Most of it styled again: what was said to have changed, to find why.)
        std::fprintf(stderr, "[restyle]   summaries: %zu forgotten, %zu made again; %zu styles dropped\n", resolver.dbg_forgot_, resolver.dbg_under_, resolver.dbg_dropped_);
        if (!resolver.dbg_names_.empty() && resolver.dbg_visited_ > 100) {
            std::vector<std::pair<int, std::string>> most;
            for (const auto& [name, count] : resolver.dbg_names_) most.emplace_back(count, name);
            std::sort(most.rbegin(), most.rend());
            for (size_t i = 0; i < most.size() && i < 8; ++i) std::fprintf(stderr, "[restyle]   styled %d <%s>\n", most[i].first, most[i].second.c_str());
        }
        if ((resolver.dbg_visited_ > 200 && resolver.dbg_kept_ * 10 < resolver.dbg_visited_) || (!resolver.dbg_names_.empty() && resolver.dbg_visited_ > 100))
            for (const auto* list : {&changed, &attributes})
                for (const Node* n : *list) {
                    std::string attrs;
                    for (const Attribute& a : n->attrs) attrs += " " + a.name + "=" + a.value.substr(0, 30);
                    std::fprintf(stderr, "[restyle]   changed (%s) <%s%s>\n", list == &changed ? "style" : "other", n->name.c_str(), attrs.substr(0, 200).c_str());
                }
    }
    out->under_ = resolver.under_;
    out->under_whole_ = resolver.under_cleared_ ? resolver.under_->size() : previous.under_whole_;
    out->anew_known_ = resolver.moving_.empty();   // (else those kept are copies, elsewhere)
    out->checkReuse(doc, loader);
    return out;
}

std::unique_ptr<StyledDocument> StyledDocument::withSheets(const std::vector<const Node*>& changed, const std::vector<const Node*>& attributes,
                                                           const Document& doc, css::MediaContext media,
                                                           const SheetLoader& loader, const ChMeasure& measure_ch, const FormState* forms,
                                                           const StyledDocument& previous) {
    static const bool no_reuse = std::getenv("XWEB_NO_STYLE_REUSE") != nullptr;
    if (no_reuse) return nullptr;
    std::unique_ptr<StyledDocument> out(new StyledDocument(media, measure_ch, forms));
    StyleResolver resolver(doc, *out, loader, &previous);
    if (!resolver.restyleForSheets(changed, attributes)) return nullptr;
    out->checkReuse(doc, loader);
    return out;
}

std::unique_ptr<StyledDocument> StyledDocument::chainOf(const Node* target, const Document& doc, css::MediaContext media,
                                                        const SheetLoader& loader, const ChMeasure& measure_ch, const FormState* forms,
                                                        const StyledDocument* previous, bool same_rules,
                                                        const std::vector<const Node*>* changed_style_attributes, bool same_sheets) {
    std::unique_ptr<StyledDocument> out(new StyledDocument(media, measure_ch, forms));
    std::optional<StyleResolver> resolver;
    // (XWEB_NO_KEPT_SHEETS=1: looked for each time, for telling whether a wrong style comes of it.)
    static const bool no_kept = std::getenv("XWEB_NO_KEPT_SHEETS") != nullptr;
    if (same_rules && previous && StyleResolver::canStyleAgain(*previous, *out)) resolver.emplace(doc, *out, loader, *previous, StyleResolver::Again{false});
    else resolver.emplace(doc, *out, loader, previous, same_sheets && !no_kept);
    if (!resolver->runChain(target, same_rules ? changed_style_attributes : nullptr)) {
        // It isn't shown: no style, as styling the whole page would give it none.
        out->styles_.erase(target);
    }
    return out;
}

namespace {
// Tokens as they'd be written; false if a var() among them has nothing to be.
bool tokensText(const Tokens& in, size_t begin, size_t end, const ComputedStyle& style, int depth, std::string& out) {
    if (depth > 32) return false;
    for (size_t i = begin; i < end; ++i) {
        const Token& t = in[i];
        char number[32];
        std::snprintf(number, sizeof number, "%.6g", t.number);
        if (out.size() > 100'000) return false;
        switch (t.type) {
            case TokenType::Function: {
                if (t.text != "var") {
                    out += t.text + "(";
                    break;
                }
                size_t j = i + 1, nesting = 1, comma = 0;
                for (; j < end; ++j) {
                    if (in[j].type == TokenType::Function || in[j].type == TokenType::LeftParen) ++nesting;
                    else if (in[j].type == TokenType::RightParen && --nesting == 0) break;
                    else if (in[j].type == TokenType::Comma && nesting == 1 && !comma) comma = j;
                }
                size_t k = i + 1;
                while (k < j && in[k].type == TokenType::Whitespace) ++k;
                if (k >= j || in[k].type != TokenType::Ident) return false;
                const Tokens* found = style.custom ? style.custom->find(in[k].text) : nullptr;
                std::string value;
                if (!found || !tokensText(*found, 0, found->size(), style, depth + 1, value)) {
                    value.clear();
                    if (!comma || !tokensText(in, comma + 1, j, style, depth + 1, value)) return false;
                }
                out += value;
                i = j;
                break;
            }
            case TokenType::AtKeyword: out += "@" + t.text; break;
            case TokenType::Hash: out += "#" + t.text; break;
            case TokenType::String: {
                out += '"';
                for (const char c : t.text) {
                    if (c == '"' || c == '\\') out += '\\';
                    out += c;
                }
                out += '"';
                break;
            }
            case TokenType::Url: out += "url(" + t.text + ")"; break;
            case TokenType::Number: out += number; break;
            case TokenType::Percentage: out += std::string(number) + "%"; break;
            case TokenType::Dimension: out += number + t.text; break;
            case TokenType::Whitespace: out += ' '; break;
            case TokenType::Colon: out += ':'; break;
            case TokenType::Semicolon: out += ';'; break;
            case TokenType::Comma: out += ','; break;
            case TokenType::LeftBracket: out += '['; break;
            case TokenType::RightBracket: out += ']'; break;
            case TokenType::LeftParen: out += '('; break;
            case TokenType::RightParen: out += ')'; break;
            case TokenType::LeftBrace: out += '{'; break;
            case TokenType::RightBrace: out += '}'; break;
            case TokenType::Ident: case TokenType::Delim: out += t.text; break;
            default: break;
        }
    }
    return true;
}
}  // namespace

std::string customPropertyText(const ComputedStyle& style, const std::string& name) {
    const Tokens* found = style.custom ? style.custom->find(name) : nullptr;
    std::string out;
    if (!found || !tokensText(*found, 0, found->size(), style, 0, out)) return {};
    const size_t a = out.find_first_not_of(' ');
    return a == std::string::npos ? std::string() : out.substr(a, out.find_last_not_of(' ') - a + 1);
}

const ComputedStyle* StyledDocument::beforeOf(const Node* element) const {
    if (!overlay_[1].empty())
        if (const auto o = overlay_[1].find(element); o != overlay_[1].end()) return o->second.get();
    const auto it = before_.find(element);
    return it == before_.end() ? nullptr : it->second;
}

const ComputedStyle* StyledDocument::markerOf(const Node* element) const {
    const auto it = marker_.find(element);
    return it == marker_.end() ? nullptr : it->second;
}

const ComputedStyle* StyledDocument::backdropOf(const Node* element) const {
    const auto it = backdrop_.find(element);
    return it == backdrop_.end() ? nullptr : it->second;
}

const ComputedStyle* StyledDocument::placeholderOf(const Node* element) const {
    const auto it = placeholder_.find(element);
    return it == placeholder_.end() ? nullptr : it->second;
}

const ComputedStyle* StyledDocument::afterOf(const Node* element) const {
    if (!overlay_[2].empty())
        if (const auto o = overlay_[2].find(element); o != overlay_[2].end()) return o->second.get();
    const auto it = after_.find(element);
    return it == after_.end() ? nullptr : it->second;
}

const ComputedStyle* StyledDocument::plainStyle(const Node* element, int pseudo) const {
    const auto& from = pseudo == 1 ? before_ : pseudo == 2 ? after_ : styles_;
    const auto it = from.find(element);
    return it == from.end() ? nullptr : it->second;
}

std::vector<StyledDocument::Moving> StyledDocument::movingElements() const {
    std::vector<Moving> out;
    for (int pseudo = 0; pseudo < 3; ++pseudo)
        for (const auto& [node, style] : pseudo == 1 ? before_ : pseudo == 2 ? after_ : styles_)
            if (style->transitions || style->animations) out.push_back({node, pseudo, style});
    return out;
}

void StyledDocument::clearOverlay() {
    for (auto& o : overlay_) o.clear();
}

void evaluateTransform(const std::vector<TransformFn>& list, Length shift[2], float linear[4]) {
    Length x, y;
    float m[4] = {1, 0, 0, 1};
    for (const TransformFn& t : list) {
        // Its move, through what came before it in the list (`scale(2) translate(10px)`
        // moves 20px). A percentage keeps to its own axis (one turned onto the other has
        // nothing to be a percentage of here; rare).
        x.px += m[0] * t.x.px + m[2] * t.y.px, y.px += m[1] * t.x.px + m[3] * t.y.px;
        x.percent += m[0] * t.x.percent, y.percent += m[3] * t.y.percent;
        // The linear part, applied after what came before it in the list.
        float f[4] = {1, 0, 0, 1};
        const auto rad = [](float deg) { return deg * M_PI / 180.0; };
        switch (t.kind) {
            case TransformFn::Kind::Translate: continue;
            case TransformFn::Kind::Rotate:
                f[0] = f[3] = static_cast<float>(std::cos(rad(t.v[0])));
                f[1] = static_cast<float>(std::sin(rad(t.v[0])));
                f[2] = -f[1];
                break;
            case TransformFn::Kind::Scale: f[0] = t.v[0], f[3] = t.v[1]; break;
            case TransformFn::Kind::Skew:
                f[2] = static_cast<float>(std::tan(rad(t.v[0])));
                f[1] = static_cast<float>(std::tan(rad(t.v[1])));
                break;
            case TransformFn::Kind::Matrix: std::copy(std::begin(t.v), std::end(t.v), f); break;
        }
        if (!std::all_of(std::begin(f), std::end(f), [](float k) { return std::isfinite(k); })) continue;
        const float r[4] = {m[0] * f[0] + m[2] * f[1], m[1] * f[0] + m[3] * f[1], m[0] * f[2] + m[2] * f[3], m[1] * f[2] + m[3] * f[3]};
        std::copy(std::begin(r), std::end(r), m);
    }
    shift[0] = x;
    shift[1] = y;
    std::copy(std::begin(m), std::end(m), linear);
}

bool StyledDocument::hasAnchorAbove(const Node* n) const {
    if (!uses_has_) return false;
    const auto* index = static_cast<const StyleResolver::Cached*>(index_kept_.get());
    if (!index || has_hosts_) return true;   // (a shadow tree's sheets have :has()s of their own)
    const Notes& notes = index->notes;
    if (notes.has_any_anchor_ || !notes.has_args_.empty() || !notes.has_host_anchors_.empty()) return true;
    // (As the restyle of what's changed finds them: up from it, and before each on the way.)
    const auto anchor = [&](const Node* e) {
        return e->isElement() && (StyleResolver::anchorInSlow(e, notes.has_anchors_) || StyleResolver::anchorInSlow(e, notes.has_context_anchors_));
    };
    for (const Node* x = n; x && x->isElement(); x = x->parent) {
        if (anchor(x)) return true;
        if (x->parent)
            for (const Node* sib : x->parent->children) {
                if (sib == x) break;
                if (anchor(sib)) return true;
            }
    }
    return false;
}

const ComputedStyle* StyledDocument::styleOf(const Node* element) const {
    if (!overlay_[0].empty())
        if (const auto o = overlay_[0].find(element); o != overlay_[0].end()) return o->second.get();
    const auto it = styles_.find(element);
    return it == styles_.end() ? nullptr : it->second;
}

}  // namespace fbx::xweb
