#pragma once

#include <cxxabi.h>
#include <typeinfo>

// A page's script world, shared by the files that bind it (script.cc: Node, Element,
// Document, window; script_dom.cc: element interfaces, custom elements, shadow roots,
// observers). Internal to xweb.

#include <algorithm>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cmath>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "xweb/css.h"
#include "xweb/html_parser.h"
#include "xweb/js.h"
#include "xweb/query.h"
#include "xweb/script.h"
#include "xweb/url.h"

namespace fbx::xweb {

struct GlCanvas;   // script_webgl.cc
// A canvas's size from its attributes (script_canvas.cc).
std::pair<uint32_t, uint32_t> canvasSize(const Node* canvas);


using js::Object;
using js::PropertyKey;
using js::Runtime;
using js::Value;
using Args = std::span<const Value>;

namespace script_detail {

inline constexpr uint8_t kNodeWrapper = 1, kStyleWrapper = 2, kClassListWrapper = 3;
inline constexpr uint8_t kOwnedSheet = 4;   // a <style>'s or <link>'s CSSStyleSheet: host is the element
inline constexpr uint64_t kTaskBudget = 50'000'000;   // steps one script, event or timer may take
inline constexpr size_t kMaxTimers = 10'000;
inline constexpr int kMaxCloneDepth = 512;

inline Value arg(Args a, size_t i) { return i < a.size() ? a[i] : Value::undefined(); }
inline Value str(const std::string& s) { return Value::string(js::utf16(s)); }

// scheme://host[:port], or "null" for what has no origin.
[[nodiscard]] std::string siteOf(const std::string& url);
[[noreturn]] inline void domError(Runtime& rt, const char* name, const std::string& message) {
    // A DOMException (the prelude's), or an Error by that name before it's there.
    const Value ctor = rt.get(Value::object(rt.global()), u"DOMException");
    if (rt.isConstructor(ctor)) {
        const Value args[2] = {str(message), str(name)};
        throw js::Thrown{rt.construct(ctor, args)};
    }
    Object* e = rt.newError("Error", message);
    rt.put(e, u"name", Value::string(js::utf16(name)), js::kWritable | js::kConfigurable);
    throw js::Thrown{Value::object(e)};
}

inline std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// "background-color" from "backgroundColor", and back.
inline std::string cssName(const std::string& camel) {
    if (camel == "cssFloat") return "float";   // float was a reserved word once
    std::string out;
    for (char c : camel) {
        if (c >= 'A' && c <= 'Z') {
            out += '-';
            out += static_cast<char>(c + 32);
        } else {
            out += c;
        }
    }
    if (out.starts_with("webkit-") || out.starts_with("moz-")) out = "-" + out;
    return out;
}

inline std::string camelName(const std::string& css) {
    std::string out;
    bool up = false;
    for (size_t i = 0; i < css.size(); ++i) {
        const char c = css[i];
        if (c == '-') {
            up = i > 0;
            continue;
        }
        out += up ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
        up = false;
    }
    return out;
}

// A style attribute as its declarations, in order.
inline std::vector<std::pair<std::string, std::string>> parseStyle(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> out;
    std::string cur;
    int depth = 0;
    char quote = 0;
    const auto flush = [&] {
        const size_t colon = cur.find(':');
        if (colon != std::string::npos) {
            auto trim = [](std::string s) {
                const size_t b = s.find_first_not_of(" \t\n\r");
                const size_t e = s.find_last_not_of(" \t\n\r");
                return b == std::string::npos ? std::string{} : s.substr(b, e - b + 1);
            };
            // Custom properties' names are case-sensitive: --AirImage-height isn't
            // --airimage-height (airbnb.com's photos lost their size on the next setProperty).
            std::string name = trim(cur.substr(0, colon));
            if (!name.starts_with("--")) name = lower(name);
            const std::string value = trim(cur.substr(colon + 1));
            if (!name.empty()) {
                const auto it = std::find_if(out.begin(), out.end(), [&](const auto& p) { return p.first == name; });
                if (it != out.end()) it->second = value;
                else out.emplace_back(name, value);
            }
        }
        cur.clear();
    };
    for (char c : text) {
        if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '(') {
            ++depth;
        } else if (c == ')') {
            depth = std::max(0, depth - 1);
        } else if (c == ';' && depth == 0) {
            flush();
            continue;
        }
        cur += c;
    }
    flush();
    return out;
}

// A declared value as a style object gives it back: numbers with their leading zero
// (".55" is "0.55", as browsers serialize it; TweenMax tells a browser without opacity
// by style.opacity not reading back as "0.55", and took the old-IE filter path).
inline std::string cssValueText(const std::string& v) {
    if (v.find('.') == std::string::npos || v.find("url(") != std::string::npos) return v;   // (a URL's dots are its own)
    std::string out;
    out.reserve(v.size() + 4);
    char quote = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        const char c = v[i];
        if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '.' && i + 1 < v.size() && v[i + 1] >= '0' && v[i + 1] <= '9') {
            const char before = i ? v[i - 1] : ' ';
            const char before2 = i > 1 ? v[i - 2] : ' ';
            const auto word = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '.' || ch == '#' || ch == '\\'; };
            // Not within a word or a number; a sign before it is the number's.
            const bool sign = before == '-' || before == '+';
            if (!word(before) && !(sign && word(before2))) out += '0';
        }
        out += c;
    }
    return out;
}

// A style's value as a page is given it back: `name`'s, as it was written, but for a colour by
// its numbers (rgb(255, 0, 0)) and a length of nothing (0px), as browsers have them.
inline std::string givenValue(std::string_view name, const std::string& value) {
    if (name.starts_with("--")) return value;
    const std::string v = cssValueText(value);
    const auto part = [&](std::string_view w) { return name.find(w) != std::string_view::npos; };
    const bool length = name == "width" || name == "height" || name == "top" || name == "right" || name == "bottom" || name == "left" || name == "gap" || name == "border" ||
                        name == "font-size" || name == "letter-spacing" || name == "text-indent" || name == "outline-width" || name == "outline-offset" ||
                        name.starts_with("margin") || name.starts_with("padding") || name.starts_with("min-") || name.starts_with("max-") || name.starts_with("inset") ||
                        name.ends_with("-gap") || name.ends_with("-radius") || (name.starts_with("border") && name.ends_with("-width"));
    const bool coloured = part("color") || part("background") || part("border") || part("shadow") || part("outline") || name == "fill" || name == "stroke" || part("decoration");
    if (!length && !coloured) return v;
    std::string out;
    out.reserve(v.size() + 16);
    const auto rgb = [&out](double r, double g, double b, double a) {
        char text[64];
        // (Two decimals, when they say the same of 255.)
        a = std::clamp(a, 0.0, 1.0);
        if (const double two = std::round(a * 100) / 100; std::lround(two * 255) == std::lround(a * 255)) a = two;
        if (a >= 1) std::snprintf(text, sizeof(text), "rgb(%d, %d, %d)", static_cast<int>(std::lround(r)), static_cast<int>(std::lround(g)), static_cast<int>(std::lround(b)));
        else std::snprintf(text, sizeof(text), "rgba(%d, %d, %d, %.3g)", static_cast<int>(std::lround(r)), static_cast<int>(std::lround(g)), static_cast<int>(std::lround(b)), a);
        out += text;
    };
    char quote = 0;
    int deep = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        const char c = v[i];
        const bool begins = i == 0 || v[i - 1] == ' ' || v[i - 1] == ',' || v[i - 1] == '(';
        if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (begins && lower(v.substr(i, 4)) == "url(") {
            const size_t end = v.find(')', i);
            out += v.substr(i, end == std::string::npos ? end : end - i);
            if (end == std::string::npos) break;
            i = end - 1;
            ++deep;
            continue;
        } else if (coloured && begins && c == '#') {
            size_t end = i + 1;
            while (end < v.size() && std::isxdigit(static_cast<unsigned char>(v[end]))) ++end;
            const size_t n = end - i - 1;
            if (n == 3 || n == 4 || n == 6 || n == 8) {
                double p[4] = {0, 0, 0, 255};
                const size_t each = n < 6 ? 1 : 2;
                for (size_t k = 0; k * each < n; ++k) {
                    const std::string h = v.substr(i + 1 + k * each, each);
                    p[k] = static_cast<double>(std::strtol((each == 1 ? h + h : h).c_str(), nullptr, 16));
                }
                rgb(p[0], p[1], p[2], p[3] / 255);
                i = end - 1;
                continue;
            }
        } else if (coloured && begins && (c == 'r' || c == 'R') && (lower(v.substr(i, 4)) == "rgb(" || lower(v.substr(i, 5)) == "rgba(")) {
            // (With plain numbers only: one worked out from another is left as it is.)
            const size_t open = v.find('(', i), end = v.find(')', i);
            if (end != std::string::npos && v.find_first_not_of("0123456789., /", open + 1) == end) {
                double p[4] = {0, 0, 0, 1};
                size_t n = 0;
                for (const char* at = v.c_str() + open + 1; n < 5;) {
                    while (*at == ' ' || *at == ',' || *at == '/') ++at;
                    char* to = nullptr;
                    const double x = std::strtod(at, &to);
                    if (to == at) break;
                    if (n < 4) p[n] = x;
                    ++n;
                    at = to;
                }
                if (n == 3 || n == 4) {
                    rgb(std::clamp(p[0], 0.0, 255.0), std::clamp(p[1], 0.0, 255.0), std::clamp(p[2], 0.0, 255.0), p[3]);
                    i = end;
                    continue;
                }
            }
        } else if (coloured && begins && (c == 'h' || c == 'H') && (lower(v.substr(i, 4)) == "hsl(" || lower(v.substr(i, 5)) == "hsla(")) {
            const size_t open = v.find('(', i), end = v.find(')', i);
            if (end != std::string::npos && v.find_first_not_of("0123456789.,% /-", open + 1) == end) {
                double p[4] = {0, 0, 0, 1};
                size_t n = 0;
                bool right = true;
                for (const char* at = v.c_str() + open + 1; n < 5;) {
                    while (*at == ' ' || *at == ',' || *at == '/') ++at;
                    char* to = nullptr;
                    const double x = std::strtod(at, &to);
                    if (to == at) break;
                    const bool percent = *to == '%';
                    if ((n == 1 || n == 2) && !percent) right = false;
                    if (n < 4) p[n] = n == 3 && percent ? x / 100 : x;
                    ++n;
                    at = to + (percent ? 1 : 0);
                }
                if (right && (n == 3 || n == 4)) {
                    const double s = std::clamp(p[1] / 100, 0.0, 1.0), l = std::clamp(p[2] / 100, 0.0, 1.0);
                    const auto of = [&](double k) {
                        k = std::fmod(k + std::fmod(p[0], 360.0) / 30 + 12, 12);
                        return 255 * (l - s * std::min(l, 1 - l) * std::max(-1.0, std::min({k - 3, 9 - k, 1.0})));
                    };
                    rgb(of(0), of(8), of(4), p[3]);
                    i = end;
                    continue;
                }
            }
        } else if (c == '(') {
            ++deep;
        } else if (c == ')') {
            --deep;
        } else if (length && deep == 0 && begins && c == '0' && (i + 1 == v.size() || v[i + 1] == ' ')) {
            out += "0px";
            continue;
        }
        out += c;
    }
    return out;
}

inline std::string serializeStyle(const std::vector<std::pair<std::string, std::string>>& decls) {
    std::string out;
    for (const auto& [n, v] : decls) {
        if (!out.empty()) out += " ";
        out += n + ": " + v + ";";
    }
    return out;
}

inline std::string escapeAttr(const std::string& v) {
    std::string out;
    for (char c : v) {
        if (c == '&') out += "&amp;";
        else if (c == '"') out += "&quot;";
        else if (static_cast<unsigned char>(c) == 0xA0 && !out.empty() && static_cast<unsigned char>(out.back()) == 0xC2) out.pop_back(), out += "&nbsp;";
        else out += c;
    }
    return out;
}

inline const char* kStyleProperties[] = {
    "cssFloat", "float", "transformOrigin", "transitionDuration", "transitionProperty", "transitionTimingFunction", "transitionDelay",
    "animationName", "animationDuration", "flexFlow", "gridTemplateAreas", "gridColumnStart", "gridColumnEnd", "gridRowStart",
    "gridRowEnd", "gridAutoFlow", "borderTopLeftRadius", "borderTopRightRadius", "borderBottomLeftRadius", "borderBottomRightRadius",
    "objectPosition", "overflowWrap", "translate", "rotate", "scale", "borderTopColor", "borderBottomColor", "borderLeftColor",
    "borderRightColor", "webkitTransform", "webkitTransition", "display", "position", "top", "right", "bottom", "left", "width", "height", "minWidth", "minHeight", "maxWidth",
    "maxHeight", "margin", "marginTop", "marginRight", "marginBottom", "marginLeft", "padding", "paddingTop",
    "paddingRight", "paddingBottom", "paddingLeft", "border", "borderTop", "borderRight", "borderBottom", "borderLeft",
    "borderWidth", "borderStyle", "borderColor", "borderRadius", "color", "background", "backgroundColor",
    "backgroundImage", "backgroundSize", "backgroundPosition", "backgroundRepeat", "font", "fontSize", "fontWeight",
    "fontFamily", "fontStyle", "lineHeight", "textAlign", "textDecoration", "textTransform", "whiteSpace", "overflow",
    "overflowX", "overflowY", "opacity", "visibility", "zIndex", "float", "clear", "verticalAlign", "boxShadow",
    "boxSizing", "flex", "flexDirection", "flexWrap", "flexGrow", "flexShrink", "flexBasis", "justifyContent",
    "alignItems", "alignSelf", "alignContent", "order", "gap", "rowGap", "columnGap", "grid", "gridTemplateColumns",
    "gridTemplateRows", "gridColumn", "gridRow", "gridArea", "transform", "transition", "animation", "cursor",
    "pointerEvents", "userSelect", "content", "listStyle", "listStyleType", "outline", "letterSpacing", "wordBreak",
    "textOverflow", "textIndent", "fill", "stroke", "filter", "inset", "aspectRatio", "objectFit", "tableLayout",
    "borderCollapse", "borderSpacing", "mask", "maskImage", "webkitMaskImage", "clipPath", "willChange",
    // Logical ones (React writes style.insetInlineStart: airbnb.co.kr's tab icons, centred by
    // inset-inline-start: -50%, kept 0 and sat on their labels), and the rest pages script.
    "insetInline", "insetBlock", "insetInlineStart", "insetInlineEnd", "insetBlockStart", "insetBlockEnd",
    "marginInline", "marginBlock", "marginInlineStart", "marginInlineEnd", "marginBlockStart", "marginBlockEnd",
    "paddingInline", "paddingBlock", "paddingInlineStart", "paddingInlineEnd", "paddingBlockStart", "paddingBlockEnd",
    "inlineSize", "blockSize", "minInlineSize", "minBlockSize", "maxInlineSize", "maxBlockSize",
    "borderInline", "borderBlock", "borderInlineStart", "borderInlineEnd", "borderBlockStart", "borderBlockEnd",
    "borderTopWidth", "borderRightWidth", "borderBottomWidth", "borderLeftWidth",
    "borderTopStyle", "borderRightStyle", "borderBottomStyle", "borderLeftStyle",
    "outlineColor", "outlineStyle", "outlineWidth", "outlineOffset", "textDecorationLine", "textDecorationColor",
    "textDecorationStyle", "textDecorationThickness", "textUnderlineOffset", "textShadow", "fontVariant", "fontStretch",
    "fontFeatureSettings", "fontVariationSettings", "wordSpacing", "wordWrap", "hyphens", "tabSize", "direction",
    "writingMode", "textAlignLast", "textWrap", "backgroundClip", "backgroundOrigin", "backgroundAttachment",
    "backgroundPositionX", "backgroundPositionY", "backgroundBlendMode", "borderImage", "backdropFilter",
    "webkitBackdropFilter", "mixBlendMode", "isolation", "contain", "containerType", "containerName", "contentVisibility",
    "columnCount", "columns", "columnWidth", "columnRule", "justifyItems", "justifySelf", "placeItems", "placeContent",
    "placeSelf", "gridAutoColumns", "gridAutoRows", "gridTemplate", "webkitLineClamp", "webkitBoxOrient", "lineClamp",
    "perspective", "perspectiveOrigin", "backfaceVisibility", "transformStyle", "animationDelay",
    "animationIterationCount", "animationDirection", "animationFillMode", "animationPlayState", "animationTimingFunction",
    "webkitTextFillColor", "webkitTextStroke", "caretColor", "accentColor", "colorScheme", "appearance",
    "webkitAppearance", "maskSize", "maskPosition", "maskRepeat", "webkitMaskSize", "webkitMaskPosition",
    "webkitMaskRepeat", "listStylePosition", "listStyleImage", "counterReset", "counterIncrement", "quotes",
    "overscrollBehavior", "overscrollBehaviorX", "overscrollBehaviorY", "scrollBehavior", "scrollSnapType",
    "scrollSnapAlign", "scrollMargin", "scrollPadding", "touchAction", "resize", "zoom", "clip", "objectViewBox",
    "imageRendering", "fontKerning", "textRendering", "webkitFontSmoothing", "unicodeBidi", "whiteSpaceCollapse",
    // SVG's (React writes style.strokeWidth: airbnb.co.kr's carousel arrows were hairlines).
    "strokeWidth", "strokeLinecap", "strokeLinejoin", "strokeDasharray", "strokeDashoffset", "strokeOpacity",
    "strokeMiterlimit", "fillOpacity", "fillRule", "clipRule", "stopColor", "stopOpacity", "vectorEffect",
    "paintOrder", "shapeRendering", "textAnchor", "dominantBaseline", "markerStart", "markerMid", "markerEnd",
    "floodColor", "floodOpacity", "lightingColor", "colorInterpolationFilters", "r", "rx", "ry", "cx", "cy", "x", "y", "d"};

}  // namespace script_detail
using namespace script_detail;

// One item of a message's wire (the prelude's wire.encode: primitives and ArrayBuffers),
// out of any engine: script_worker.cc.
struct WireItem {
    enum Kind : uint8_t { Undefined, Null, Boolean, Number, String, Buffer } kind = Undefined;
    double number = 0;
    std::u16string text;     // a String's
    std::string bytes;       // a Buffer's
};
using Wire = std::vector<WireItem>;
struct CrossMessage {
    Wire items;
    std::vector<uint64_t> ports;   // the MessagePorts that go with it: their ends (PortHub)
    CrossMessage() = default;
    ~CrossMessage();               // those that never arrived are closed
    CrossMessage(const CrossMessage&) = delete;
    CrossMessage& operator=(const CrossMessage&) = delete;
};
std::optional<Wire> wireFrom(Runtime& rt, const Value& v);
Value wireTo(Runtime& rt, const Wire& w);
void detachAll(Runtime& rt, const Value& list);

struct PageScript::Impl {
    double probe_at = 0;      // XWEB_PROBE: when (page time, ms)
    bool probe_done = false;
    Impl(Document& d, Host h) : doc(d), host(std::move(h)), start(std::chrono::steady_clock::now()) {
        // What the page holds outside the engine, for every collection (including one
        // mid-script, while an event handler or timer runs).
        rt.host_roots = [this](std::vector<Value>& roots) { hostRoots(roots); };
        rt.host_ties = [this](std::vector<Value>& more) { treeTies(more); };
        rt.host_sweep = [this] { treeSweep(); };
    }

    void hostRoots(std::vector<Value>& roots) {
        // (Between scripts, those of trees out of the page are kept only by what refers to
        // them: treeTies. An event being told, or a script running: all of them.)
        trees.reset();
        if (rt.collecting_mid_script || !dispatching.empty()) {
            for (auto& [n, w] : wrappers) roots.push_back(Value::object(w));
            for (auto& [n, w] : style_wrappers) roots.push_back(Value::object(w));
            for (auto& [n, w] : classlist_wrappers) roots.push_back(Value::object(w));
            for (auto& [n, m] : attrmaps)
                if (m.map) roots.push_back(Value::object(m.map));
            for (auto& o : observers) roots.push_back(Value::object(o->object));
        } else {
            trees.emplace();
        }
        domRoots(roots);
        for (const Task& t : tasks) roots.push_back(t.fn);
        for (const Idle& i : idles) roots.push_back(i.fn);
        for (const Timer& t : timers) {
            roots.push_back(t.fn);
            roots.insert(roots.end(), t.args.begin(), t.args.end());
        }
        for (auto& [id, fn] : frames) roots.push_back(fn);
        for (auto& [id, fn] : running_frames) roots.push_back(fn);
        for (Object* p : pending_fetches) roots.push_back(Value::object(p));
        for (const Value& v : fetch_sinks) roots.push_back(v);
        for (auto& [id, s] : sockets) roots.push_back(s.on_event);
        roots.push_back(blob_lookup);
        for (const Value* v : {&audio_listener, &audio_parts, &audio_kept}) roots.push_back(*v);
        roots.push_back(look_again);
        if (location_object) roots.push_back(Value::object(location_object));
        for (Object* p : {proto_target, proto_node, proto_element, proto_document, proto_nodelist, proto_text, proto_event, proto_rect, proto_style, proto_classlist, proto_attrmap, proto_attr,
                          proto_html_element, proto_svg_element, proto_unknown, proto_fragment, proto_shadow_root})
            if (p) roots.push_back(Value::object(p));
        for (auto& [name, p] : interface_protos) roots.push_back(Value::object(p));
        for (auto& [name, p] : event_protos) roots.push_back(Value::object(p));
        for (auto& [d, f] : frame_scopes) {
            roots.push_back(Value::object(f.window));
            roots.push_back(Value::object(f.events));
        }
    }

    Runtime rt;
    Document& doc;
    Host host;
    std::chrono::steady_clock::time_point start;
    std::unordered_map<const Node*, Object*> wrappers;

    // What scripts have of elements out of the page (their objects, with the listeners and
    // whatever else was put on them) goes once nothing refers to any of their tree: it was
    // all kept till the page went, and a page that puts new elements in the old ones' place
    // over and over grew for as long as it was open. So does what the elements hold: letGoTrees.
    struct Trees {
        bool listed = false;
        std::vector<std::pair<const Node*, Object*>> objects;    // by their tree's top; those of kept ones are taken out
        std::unordered_set<const Node*> kept;
    };
    std::optional<Trees> trees;    // for the collection going on
    // The tops of trees taken out of the page: `taken_out` till the page has been styled without
    // them (takeChanges: it looks at what they were), then `left_over`, with whether a collection
    // has seen them there. (Those never in it come with their objects' going.) One that's there
    // at a second collection, nothing referring to it at either, is emptied.
    std::unordered_set<Node*> taken_out;
    std::unordered_map<Node*, bool> left_over;
    void letGoTrees();
    // The top of the tree it's in: a shadow root's goes on to its host's, a template's contents' to the template's.
    static const Node* treeTop(const Node* n) {
        while (const Node* up = n->parent ? n->parent : n->shadow_host ? n->shadow_host : n->template_host) n = up;
        return n;
    }
    void listTrees();
    void treeTies(std::vector<Value>& more);
    void treeSweep();
    // The window's location: only native accessors hold it (window.location and the
    // page's document.location), which the collector can't see, so it's rooted here.
    Object* location_object = nullptr;
    // An element's style and classList: the same object each time it's asked for, as in a
    // browser (el.style === el.style). A framework that keeps one in its reactive state and
    // got a new one each time saw a change each time, and rendered for ever (lguplus.com).
    std::unordered_map<const Node*, Object*> style_wrappers, classlist_wrappers;
    struct AttrMap {
        Object* map = nullptr;
        std::vector<std::pair<std::string, Object*>> attrs;   // what it has now, by name
    };
    std::unordered_map<const Node*, AttrMap> attrmaps;   // el.attributes, the same each time   // how many tokens its object has as indices
    Object* proto_target = nullptr;
    Object* proto_node = nullptr;
    Object* proto_element = nullptr;
    Object* proto_document = nullptr;
    Object* proto_nodelist = nullptr;   // NodeList.prototype (and HTMLCollection's): an Array.prototype below
    Object* proto_text = nullptr;
    Object* proto_event = nullptr;
    Object* proto_rect = nullptr;   // DOMRect.prototype
    std::map<std::u16string, Object*> event_protos;   // each event type's prototype, by its name
    Object* proto_style = nullptr;
    Object* proto_classlist = nullptr;
    // NamedNodeMap.prototype (an element's attributes: an array below, item() and
    // getNamedItem() on it) and Attr.prototype (what's in one). DOMPurify checks
    // el.attributes instanceof NamedNodeMap, and threw without one (airbnb.co.kr).
    Object* proto_attrmap = nullptr;
    Object* proto_attr = nullptr;
    js::Symbol* listeners = nullptr;   // where a target keeps its listeners
    js::Symbol* stop_flag = nullptr;
    js::Symbol* stop_now_flag = nullptr;
    // Something of the page has changed; and, since the styles were last made, whether
    // anything but some elements' style attributes.
    struct Dirty {
        bool set = false, other = false;
        // A style sheet's element put in or taken out (the rules changed), with what else is
        // in the lists below: styling can work out which elements its rules could be about.
        bool sheets = false;
        uint64_t changes = 0;   // every change counted (never reset): what's built from the page is stale when it moves
        std::vector<const Node*> style_attributes;
        // XWEB_DEBUG_DIRTY=1: what marks the page changed (for finding a page that's laid out
        // again and again with nothing to show for it): a node's name, or for anything else
        // the code's address (addr2line -f -C -i -e browser ADDR).
        static bool debug() {
            static const bool on = std::getenv("XWEB_DEBUG_DIRTY") != nullptr;
            return on;
        }
        [[gnu::noinline]] Dirty& operator=(bool v) {
            if (v && debug()) std::fprintf(stderr, "[dirty] all, from %p\n", __builtin_return_address(0));
            if (v) ++changes;
            set = v;
            other = other || v;
            return *this;
        }
        operator bool() const { return set; }
        void style(const Node* n) {
            if (debug()) {
                const std::string* c = n->attr("class");
                const std::string* st = n->attr("style");
                std::fprintf(stderr, "[dirty] style of <%s class=%.40s> %.120s\n", n->name.c_str(), c ? c->c_str() : "", st ? st->c_str() : "");
            }
            ++changes;
            set = true;
            if (style_attributes.size() >= 4096) other = true;
            else if (style_attributes.empty() || style_attributes.back() != n) style_attributes.push_back(n);
        }
        // Another of its attributes, the text right in it, or which elements are in it; and
        // elements taken out (their styles dropped). Not a style sheet's.
        std::vector<const Node*> attributes;
        void attribute(const Node* n) {
            if (debug()) {
                const std::string* id = n ? n->attr("id") : nullptr;
                const std::string* cls = n ? n->attr("class") : nullptr;
                std::fprintf(stderr, "[dirty] in <%s id=%.40s class=%.60s>\n", n ? n->name.c_str() : "?", id ? id->c_str() : "", cls ? cls->c_str() : "");
            }
            ++changes;
            set = true;
            if (!n || !n->isElement() || attributes.size() >= 4096 || sheetLike(n)) other = true;
            else if (attributes.empty() || attributes.back() != n) attributes.push_back(n);
        }
        // An element put in or taken out of `parent`.
        void children(const Node* parent, const Node* child) {
            // A <style> or a sheet's <link> itself: the rules changed, and which elements are in
            // its parent (a script's CSS-in-JS, put in by the dozen, had the whole page styled
            // again each time). One taken out has its styles dropped.
            if (styles(child) && child->children.size() <= 1 && !child->template_content && !child->shadow_root &&
                (child->children.empty() || child->children[0]->type == NodeType::Text)) {
                if (debug()) std::fprintf(stderr, "[dirty] sheet <%s> in <%s>\n", child->name.c_str(), parent->name.c_str());
                sheets = true;
                ++changes;
                set = true;   // (out of the <head>, too: it was styled again only with the next change)
                // Into the <head>: nothing there's shown, so the sheet itself is what changed
                // (a :has() above it is found from it); the head's, with a selector looking
                // at siblings, had all the body after it styled again.
                const bool head = parent->name == "head" && parent->parent && parent->parent->name == "html";
                if (!head) attribute(parent);
                else if (child->parent == parent && !other) {
                    if (attributes.size() >= 4096) other = true;
                    else attributes.push_back(child);
                }
                if (child->parent != parent && !other) {
                    if (attributes.size() >= 4096) other = true;
                    else attributes.push_back(child);
                }
                return;
            }
            if (holdsSheet(child)) {
                *this = true;
                return;
            }
            attribute(parent);
            if (child->parent != parent && !other) attribute(child);   // (out: dropped)
        }
        static bool sheetLike(const Node* n) { return n->name == "style" || n->name == "link" || n->name == "base"; }
        // Whether styling looks at it: a <link> that's a style sheet's, or one's preload
        // (put in by the dozen, for scripts and fonts and to preconnect, they restyled it all).
        static bool styles(const Node* n) {
            if (!sheetLike(n)) return false;
            if (n->name != "link") return true;
            const std::string* rel = n->attr("rel");
            const std::string r = rel ? lower(*rel) : std::string();
            const std::string* as = n->attr("as");
            return r.find("stylesheet") != std::string::npos || (r.find("preload") != std::string::npos && as && lower(*as) == "style");
        }
        static bool holdsSheet(const Node* n) {
            std::vector<const Node*> todo{n};
            for (size_t k = 0; !todo.empty(); ++k) {
                const Node* e = todo.back();
                todo.pop_back();
                if (k > 20000 || (e->isElement() && styles(e)) || e->template_content || e->shadow_root) return true;
                for (const Node* c : e->children)
                    if (c->isElement()) todo.push_back(c);
            }
            return false;
        }
    } dirty;
    std::string ready_state = "loading";
    // The window's "load", once the scripts have run: waits for the pictures on their way
    // (by URL), until a time when it comes anyway.
    bool load_waits = false, load_said = false;
    std::vector<Node*> full;    // the element on the full screen, then what it's in
    bool hidden = false;        // its tab is behind another (setHidden)
    double hidden_timers_at = 0;   // while hidden: when its timers may run next
    double load_by = 0;
    std::unordered_set<std::string> load_images;
    std::unordered_set<const Node*> load_scripts;   // the page's async scripts, on their way (as the pictures)
    std::unordered_set<const Node*> in_order;       // scripts that aren't async unless they say so (see `async`)
    // The keyboard to where the page asks for it as it opens (autofocus), or a dialog does.
    void focusAsAsked();
    Node* firstToFocus(Node* in, bool asked_only);
    std::vector<std::pair<const Node*, const Node*>> dialogs_from;   // a modal dialog, and what had the keyboard before
    void sayLoaded() {
        load_waits = false;
        load_said = true;
        load_images.clear();
        load_scripts.clear();
        ready_state = "complete";
        fire(doc.root(), u"readystatechange", false, false);
        fire(nullptr, u"load", false, false);
    }
    Node* current_script = nullptr;
    std::unordered_map<const Node*, std::string> made_writes;   // documents scripts made and opened: what's written in each
    std::string write_buffer;   // what the running script has document.write()n, not yet parsed

    // document.write's HTML into the page: after `script` (if it's still there), else at the
    // end of the body.
    // While the page's scripts run in order (parsing): scripts one of them wrote run next,
    // before the page's own that follow it, and the ones with a src are waited for, as
    // browsers' parsers wait (nexon.com's ngb_head.js wrote <script src=ngb_headstart.js>,
    // which defines what its next scripts use).
    bool parsing = false;
    bool writing = false;
    std::vector<Node*> written_scripts;
    std::unordered_set<const Node*> written_while_parsing;   // the ones waited for (the page's own were fetched ahead)
    std::map<std::string, std::optional<std::string>> waited;   // by URL: a written script's text, or nullopt if it failed
    std::string waiting_for;
    double waiting_since = 0;

    void insertWritten(const std::string& html, Node* script) {
        Node* target = script && script->parent ? script->parent : doc.body();
        if (!target || html.empty()) return;
        struct Writing {
            bool& on;
            bool was;
            ~Writing() { on = was; }
        } writing_now{writing, writing};
        writing = parsing;
        // From a script in the head as the page is read: what may be there goes there, and
        // from the first thing that mayn't on it's the body, as a parser takes it (Google's
        // ad frames write the whole ad from their head: none of it showed).
        if (parsing && !late_script && script && target == doc.head() && doc.body()) {
            writeFromHead(html, script);
            return;
        }
        auto frag = parseFragmentIn(html, target);
        if (const Node* holder = frag->documentElement()) {
            Node* after = nullptr;
            if (script && script->parent == target) {
                // After what this script wrote already (each piece in order), else after it.
                const Node* from = write_tail_for == script && write_tail && write_tail->parent == target ? write_tail : script;
                auto it = std::find(target->children.begin(), target->children.end(), from);
                after = it == target->children.end() || (it + 1) == target->children.end() ? nullptr : *(it + 1);
            }
            for (const Node* c : holder->children) {
                Node* made = clone(c, true);
                insert(target, made, after);
                if (script) {
                    write_tail = made;
                    write_tail_for = script;
                }
            }
        }
    }
    void writeFromHead(const std::string& html, Node* script) {
        Node *head = doc.head(), *body = doc.body();
        const auto put = [this](Node* parent, const Node* what, Node* after) {
            Node* made = clone(what, true);
            Node* before = nullptr;
            if (after) {
                const auto it = std::find(parent->children.begin(), parent->children.end(), after);
                if (it != parent->children.end() && it + 1 != parent->children.end()) before = *(it + 1);
            } else if (!parent->children.empty()) {
                before = parent->children.front();
            }
            insert(parent, made, before);
            return made;
        };
        const auto into_body = [&](const Node* from) {
            for (const Node* c : from->children) {
                const bool follows = head_wrote_last && head_wrote_last->parent == body;
                head_wrote_last = put(body, c, follows ? head_wrote_last : nullptr);
            }
        };
        if (head_wrote_body_for == script) {
            const auto frag = parseFragmentIn(html, body);
            if (const Node* holder = frag->documentElement()) into_body(holder);
            return;
        }
        const auto parsed = parseHtml(html, ParseOptions{.scripting = true});
        if (const Node* h = parsed->head())
            for (const Node* c : h->children) {
                const bool follows = write_tail_for == script && write_tail && write_tail->parent == head;
                write_tail = put(head, c, follows ? write_tail : script);
                write_tail_for = script;
            }
        const Node* b = parsed->body();
        if (!b || (b->children.empty() && b->attrs.empty())) return;
        for (const Attribute& a : b->attrs)
            if (!body->attr(a.name)) setAttr(body, a.name, a.value);
        if (b->children.empty()) return;
        head_wrote_body_for = script;
        into_body(b);
    }
    const Node* head_wrote_body_for = nullptr;   // the head script whose writing has come to the body
    Node* head_wrote_last = nullptr;             // the last thing put in the body so: the next follows it
    bool late_script = false;                    // running one fetched on its own (the parser isn't at it)

    Node* write_tail = nullptr;       // the last thing write_tail_for wrote, which its next writing follows
    const Node* write_tail_for = nullptr;

    // Whether what's been written so far is whole: no tag cut off, nothing opened that isn't
    // closed (a script's text and comments aside). Then it can go in now, as a parser takes
    // it in as it's written: a script that writes its menu and then looks for it in the page
    // finds it (kt.com's header writes its HTML, then fills it in; it stayed empty).
    static bool writtenWhole(const std::string& h) {
        static const std::unordered_set<std::string> kVoid = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link",
                                                               "meta", "param", "source", "track", "wbr", "!doctype", "html", "head", "body"};   // (those last: often never closed)
        int depth = 0;
        size_t i = 0;
        while (i < h.size()) {
            if (h[i] != '<') { ++i; continue; }
            if (h.compare(i, 4, "<!--") == 0) {
                const size_t end = h.find("-->", i + 4);
                if (end == std::string::npos) return false;
                i = end + 3;
                continue;
            }
            // The tag, to its '>' (quotes may hold one).
            size_t j = i + 1;
            char quote = 0;
            while (j < h.size() && (quote || h[j] != '>')) {
                if (quote) { if (h[j] == quote) quote = 0; }
                else if (h[j] == '"' || h[j] == '\'') quote = h[j];
                ++j;
            }
            if (j >= h.size()) return false;
            const bool closing = i + 1 < h.size() && h[i + 1] == '/';
            size_t n = i + (closing ? 2 : 1);
            std::string name;
            while (n < j && (std::isalnum(static_cast<unsigned char>(h[n])) || h[n] == '-' || h[n] == '!')) name += static_cast<char>(std::tolower(static_cast<unsigned char>(h[n++])));
            const bool self_closing = h[j - 1] == '/';
            i = j + 1;
            if (name.empty() || kVoid.count(name)) continue;
            if (closing) {
                --depth;
                continue;
            }
            if (self_closing) continue;
            if (name == "script" || name == "style" || name == "textarea" || name == "title") {
                // Its text, to its end tag.
                size_t end = i;
                while (true) {
                    end = h.find("</", end);
                    if (end == std::string::npos) return false;
                    std::string t;
                    for (size_t k = end + 2; k < h.size() && k < end + 2 + name.size(); ++k) t += static_cast<char>(std::tolower(static_cast<unsigned char>(h[k])));
                    if (t == name) break;
                    end += 2;
                }
                const size_t close = h.find('>', end);
                if (close == std::string::npos) return false;
                i = close + 1;
                continue;
            }
            ++depth;
        }
        return depth <= 0;
    }
    // The running script is done: what it wrote goes in now, all at once.
    // `done`: the script has ended (else it's writing as it goes, and its scripts wait for its end).
    void flushWrites(Node* script, bool done = true) {
        if (!write_buffer.empty()) {
            std::string html;
            html.swap(write_buffer);   // (scripts in it may write more, after them)
            insertWritten(html, script);
        }
        if (!done) return;
        if (write_tail_for == script) write_tail = nullptr, write_tail_for = nullptr;
        // Next, in their order.
        for (auto it = written_scripts.rbegin(); it != written_scripts.rend(); ++it) {
            to_run.push_front(*it);
            if (written_while_parsing.size() < 1000) written_while_parsing.insert(*it);
        }
        written_scripts.clear();
    }
    std::deque<Node*> to_run;   // the page's scripts still to run, in order
    // The page's own places in the history: which is now, and their addresses. Their states
    // are history_object's slots: [0] the current one, [1 + entry] each.
    size_t history_at = 0, history_length = 1;
    std::vector<std::string> history_urls;
    static constexpr size_t kMaxHistory = 1000;   // (whose state is kept)
    void addHistory(const js::Value& state);
    bool traversed(size_t entry);

    struct Timer {
        int id;
        double due;
        double interval;
        bool repeat;
        Value fn;
        std::vector<Value> args;
        int level = 0;   // how many timeouts deep it was set: from five on, 4 ms at least
    };
    std::vector<Timer> timers;
    int timer_level = 0;                // of the one running
    struct Task {
        Value fn;
        double at;   // when it was posted
    };
    std::deque<Task> tasks;             // to run as soon as may be, each a task (posted messages)
    // What waits till there's nothing else to do (requestIdleCallback, a background task):
    // called with whether it couldn't wait longer, and for how many ms there's time.
    struct Idle {
        int id;
        Value fn;
        double asked, by;   // when it was asked for; when it's run however busy the page is
    };
    std::deque<Idle> idles;
    void runIdle(double began);
    Value look_again;                   // the prelude's, that looks at what's observed; and whether anything is,
    bool observing = false, looking = false;   // and whether it's among the tasks already
    double last_frames = -1000;         // when the animation frames last ran
    std::vector<std::pair<int, Value>> frames;
    // This round's animation frame callbacks, while they run (the next round's go to
    // frames): a rooted place, as a collection may run inside any of them.
    std::vector<std::pair<int, Value>> running_frames;
    std::vector<Object*> pending_fetches;   // fetch promises waiting on the browser
    std::vector<Value> fetch_sinks;         // the prelude's functions for answers still arriving (Host::fetch_pieces)
    // The page's open WebSockets (script_fetch.cc), by the ids their scripts know them by.
    struct OpenSocket {
        std::shared_ptr<Host::Socket> link;
        Value on_event;   // the prelude's, for that one: (kind, ...) as browserSocketOpen says
    };
    std::map<int, OpenSocket> sockets;
    int next_socket = 1;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    int next_timer = 1;
    double rest_at = -1;        // when rest() may collect next (-1: not asked yet)
    double rest_every = 5000;   // and how long after that again: longer while it frees little

    // document.cookie's: by origin, for this run (what scripts set; the server's own cookies
    // are the network's, which a page can't read here). A page that reads back the cookie it
    // set and finds nothing may think cookies are off (wavve.com reloaded itself for ever).
    struct PageCookie {
        std::string name, value, path;
        double expires = -1;   // ms since the epoch; -1: for the session
    };
    std::optional<std::string> net_cookie;   // host.cookie's last answer, and when (now())
    double net_cookie_at = 0;
    static std::map<std::string, std::vector<PageCookie>>& cookieJar() {
        static std::map<std::string, std::vector<PageCookie>> jar;
        return jar;
    }

    // localStorage and sessionStorage, by origin ("…#session"), for this run; localStorage is
    // also the browser's to keep (host.storage_read): read when a page first asks, and what
    // changed sent as each of its tasks ends.
    struct Stored {
        std::map<std::u16string, std::u16string> items;
        size_t units = 0;   // the keys and values together
        std::vector<Host::StorageChange> unsaved;
        size_t unsaved_units = 0;
    };
    static std::map<std::string, Stored>& storage() {
        static std::map<std::string, Stored> s;
        return s;
    }
    bool storage_asked = false, storage_kept = false;   // this page: whether it's asked the browser, and may keep it there
    int storage_failed = 0;
    std::string storage_key;

    Stored& stored(const std::string& key, bool session) {
        Stored& s = storage()[key];
        if (session || storage_asked) return s;
        storage_asked = true;
        storage_key = key;
        if (!host.storage_read || !host.storage_write) return s;
        if (!s.unsaved.empty()) {   // (another page of this address, in this process: its task isn't over)
            storage_kept = true;
            return s;
        }
        if (auto got = host.storage_read(host.url)) {
            storage_kept = true;
            s.items.clear();
            s.units = 0;
            for (auto& [k, v] : *got) {
                s.units += k.size() + v.size();
                s.items.insert_or_assign(std::move(k), std::move(v));
            }
        }
        return s;
    }

    void storageChanged(Stored& s, bool session, Host::StorageChange c) {
        if (session || !storage_kept) return;
        using C = Host::StorageChange;
        if (c.kind == C::Clear) {
            s.unsaved.clear();
            s.unsaved_units = 0;
        } else if (!s.unsaved.empty() && s.unsaved.back().kind != C::Clear && s.unsaved.back().key == c.key) {
            s.unsaved_units -= s.unsaved.back().key.size() + s.unsaved.back().value.size();   // (a counter, say)
            s.unsaved.pop_back();
        }
        s.unsaved_units += c.key.size() + c.value.size();
        s.unsaved.push_back(std::move(c));
        if (s.unsaved_units > (1u << 20) || s.unsaved.size() > 5'000) saveStorage();
    }

    void saveStorage() {
        if (!storage_kept) return;
        Stored& s = storage()[storage_key];
        if (s.unsaved.empty()) return;
        if (host.storage_write(host.url, s.unsaved)) {
            storage_failed = 0;
        } else if (++storage_failed < 3) {
            return;   // tried again with the next
        } else {
            storage_kept = false;
        }
        s.unsaved.clear();
        s.unsaved_units = 0;
    }

    double now() const { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }

    void report(const std::string& message) {
        if (host.console) host.console("error", message);
    }

    // What escaped a script: said in the log, and to the page itself (`error` at its window),
    // which may load something else in its place, or tell whoever made it. One from another
    // site's script says only that there was one, as in every browser.
    // `in`: where it was, when it doesn't say itself (one that can't be read as a script).
    void uncaught(const Value& thrown, const std::string& in = {}) {
        std::string what = "Uncaught exception", where;
        std::vector<Value> held{thrown};
        rt.temp_lists.push_back(&held);
        struct Unroot { Runtime& rt; ~Unroot() { rt.temp_lists.pop_back(); } } unroot{rt};
        try {
            what = "Uncaught " + js::describeValue(rt, thrown);
            where = js::describeWhere(rt, thrown);
        } catch (const js::Thrown&) {
        }
        if (where.empty() && !in.empty()) where = " (" + in + ")";
        report(what + where);
        if (host.worker || telling_error) return;   // (a worker's: its Worker hears; one in a listener for these: only said)
        struct Telling { bool& now; ~Telling() { now = false; } } over{telling_error = true};
        // " (address:line:column)"
        std::string file = where.size() > 3 ? where.substr(2, where.size() - 3) : std::string{};
        double at[2] = {0, 0};
        size_t numbers = 0;
        for (; numbers < 2; ++numbers) {
            const size_t colon = file.rfind(':');
            if (colon == std::string::npos || colon + 1 == file.size() || file.find_first_not_of("0123456789", colon + 1) != std::string::npos) break;
            at[1] = at[0];
            at[0] = std::strtod(file.c_str() + colon + 1, nullptr);
            file.resize(colon);
        }
        const bool of_site = file.starts_with("https://") || file.starts_with("http://");
        const bool others = of_site && siteOf(file) != siteOf(host.url);
        if (!of_site) file = host.url;
        fire(nullptr, u"error", false, true, [&](Object* e) {
            const auto put = [&](const char16_t* name, const Value& v) { rt.put(e, name, v, js::kEnumerable | js::kConfigurable); };
            put(u"message", str(others ? "Script error." : what));
            put(u"filename", str(others ? std::string{} : file));
            put(u"lineno", Value::number(others ? 0 : at[0]));
            put(u"colno", Value::number(others ? 0 : at[1]));
            put(u"error", others ? Value::null() : held[0]);
        });
    }
    bool telling_error = false;
    // A script that ended with an error, or was stopped.
    void notRun(const Runtime::Result& r, const std::string& name) {
        constexpr std::string_view kUnread = "SyntaxError: ";
        if (r.thrown.isUndefined() && r.error.starts_with(kUnread)) {   // (it couldn't be read at all)
            try {
                rt.throwError("SyntaxError", r.error.substr(kUnread.size()));
            } catch (const js::Thrown& t) {
                uncaught(t.value, name);
            }
        } else if (r.thrown.isUndefined()) report(r.error + (r.where.empty() ? " (" + name + ")" : r.where));
        else uncaught(r.thrown, name);
    }

    // Runs one task's call, reporting what escapes it.
    template <typename F>
    void task(F&& f) {
        const size_t envs = rt.env_stack.size(), calls = rt.call_depth, evals = rt.eval_depth;
        const bool outermost = envs == 0 && calls == 0;
        if (outermost) rt.resetSteps();   // a new task, not one inside another
        try {
            f();
        } catch (const js::Thrown& t) {
            uncaught(t.value);
        } catch (const js::Terminated& t) {
            report("Script stopped: " + t.why);
        } catch (...) {
            // Anything else is the engine's own mistake. A task nested in another lets it
            // through (it may be how a coroutine is being unwound); the outermost stops it
            // here, so one page's script can't take the browser down with it.
            if (!outermost) throw;
            std::string what;
            try {
                throw;
            } catch (const std::exception& e) {
                what = std::string(" (") + typeid(e).name() + ": " + e.what() + ")";
            } catch (...) {
                if (const std::type_info* t = abi::__cxa_current_exception_type()) what = std::string(" (") + t->name() + ")";
            }
            report("Script stopped: an internal error in the script engine" + what);
        }
        rt.env_stack.resize(envs);
        rt.call_depth = calls;
        rt.eval_depth = evals;
    }

    // A microtask checkpoint: promise reactions, await continuations, queueMicrotask.
    // The engine skips it while script is still running (an event a script dispatched).
    void drainMicrotasks() {
        task([&] { rt.runJobs(); });
        saveStorage();
    }

    void collect() {
        // (A page's start makes 250,000 before it's first shown, and most are kept: no time for it.)
        // (From the last collection's, mid-script ones too: measured from an older one, it
        // collected again when there was next to nothing to free, 150 ms on YouTube.)
        // (The first one later: PageScript::rest comes once the page is quiet.)
        if (rt.heapSize() < (rt.liveAfterGc() ? rt.liveAfterGc() * 2 + 500'000 : js::Runtime::firstGc())) return;
        rt.collectGarbage();   // the page's own values come from host_roots
    }

    // ── Wrappers ──

    Value wrap(const Node* n) {
        if (!n) return Value::null();
        if (const auto it = wrappers.find(n); it != wrappers.end()) return Value::object(it->second);
        Object* proto = protoFor(n);
        Object* w = rt.allocate<Object>(proto);
        w->host = const_cast<Node*>(n);
        w->host_kind = kNodeWrapper;
        wrappers[n] = w;
        return Value::object(w);
    }

    Node* node(const Value& v) {
        if (!v.isObject() || v.asObject()->host_kind != kNodeWrapper) return nullptr;
        return static_cast<Node*>(v.asObject()->host);
    }

    Node* thisNode(const Value& t) {
        Node* n = node(t);
        if (!n) rt.throwError("TypeError", "not a node");
        return n;
    }

    // The document a document method was called on: a script's own, or the page's.
    Node* docNode(const Value& t) {
        Node* n = node(t);
        return n && n->type == NodeType::Document ? n : doc.root();
    }
    static Node* documentElementOf(Node* d) {
        if (d)
            for (Node* c : d->children)
                if (c->isElement()) return c;
        return nullptr;
    }
    static Node* childElementNamed(Node* parent, std::string_view tag) {
        if (parent)
            for (Node* c : parent->children)
                if (c->isHtml(tag)) return c;
        return nullptr;
    }

    Node* thisElement(const Value& t) {
        Node* n = thisNode(t);
        if (!n->isElement()) rt.throwError("TypeError", "not an element");
        return n;
    }

    Value list(const std::vector<Node*>& nodes) {
        std::vector<Value> items;
        items.reserve(nodes.size());
        for (Node* n : nodes) items.push_back(wrap(n));
        Object* a = rt.newArray(std::move(items));
        if (proto_nodelist) a->prototype = proto_nodelist;   // instanceof NodeList; still an array (item(), namedItem() there)
        return Value::object(a);
    }

    void accessor(Object* o, const char16_t* name, js::NativeFunction get, js::NativeFunction set = nullptr) {
        js::Property p;
        p.flags = js::kConfigurable | js::kAccessor | js::kEnumerable;
        p.getter = rt.newFunction(std::u16string(u"get ") + name, 0, std::move(get));
        if (set) p.setter = rt.newFunction(std::u16string(u"set ") + name, 1, std::move(set));
        o->define(name, p);
    }

    void method(Object* o, const char16_t* name, int length, js::NativeFunction fn) { rt.method(o, name, length, std::move(fn)); }

    // ── Tree changes ──

    // Connected: in the document, or in a shadow tree whose host is (shadow-including).
    // Whether an element is drawn at all: in the page, and neither it nor an ancestor
    // display:none (nor it display:contents). getClientRects and offsetParent by it.
    bool hasBox(const Node* el) const {
        if (!el || !connected(el)) return false;
        if (!host.computed_value) return true;
        for (const Node* x = el; x && x->isElement(); x = x->parent) {
            const std::optional<std::string> d = host.computed_value(x, "display");
            if (d && (*d == "none" || (x == el && *d == "contents"))) return false;
        }
        return true;
    }
    bool inDocument(const Node* n) const {
        for (int hops = 0; hops < 10'000; ++hops) {
            while (n->parent) n = n->parent;
            if (n->type == NodeType::Fragment && n->shadow_host) {
                n = n->shadow_host;
                continue;
            }
            return n == doc.root();
        }
        return false;
    }

    void insert(Node* parent, Node* child, Node* before) {
        ++dom_version;
        if (child == parent) domError(rt, "HierarchyRequestError", "a node can't contain itself");
        for (const Node* p = parent; p; p = p->parent)
            if (p == child) domError(rt, "HierarchyRequestError", "a node can't contain its ancestor");
        if (before && before->parent != parent) rt.throwError("Error", "NotFoundError: the reference node isn't a child");
        if (child->type == NodeType::Fragment) {
            if (child->shadow_host) domError(rt, "HierarchyRequestError", "a shadow root can't be inserted");
            const std::vector<Node*> kids = child->children;
            for (Node* k : kids) insert(parent, k, before);
            return;
        }
        if (child->parent) detach(child);
        Node* prev = nullptr;
        if (before) {
            const auto it = std::find(parent->children.begin(), parent->children.end(), before);
            if (it != parent->children.begin()) prev = *(it - 1);
        } else if (!parent->children.empty()) {
            prev = parent->children.back();
        }
        parent->insertBefore(child, before);
        if (names_known && noteNames(child)) ids_found.clear();
        // (Into what's out of the page, a <template> being filled, nothing shown changes.)
        if (!inDocument(parent)) changedOutside(parent);
        else if (child->type == NodeType::Text || child->type == NodeType::Comment) dirty.attribute(parent);
        else if (child->isElement()) dirty.children(parent, child);
        else dirty = true;
        afterInsert(parent, child, prev, before);
    }

    // A field whoever's at the page has changed, or whose form was sent: :user-invalid's.
    void markAnswered(Node* control) {
        if (std::exchange(control->answered, true) || !answersMatter()) return;
        if (inDocument(control)) dirty = true;
        else changedOutside(control);
    }

    void detach(Node* child) {
        ++dom_version;
        Node* parent = child->parent;
        if (!parent) return;
        const auto it = std::find(parent->children.begin(), parent->children.end(), child);
        Node* prev = it != parent->children.begin() && it != parent->children.end() ? *(it - 1) : nullptr;
        Node* next = it != parent->children.end() && it + 1 != parent->children.end() ? *(it + 1) : nullptr;
        const bool was_connected = inDocument(parent);
        parent->remove(child);
        if (!was_connected) changedOutside(parent);
        else if (child->type == NodeType::Text || child->type == NodeType::Comment) dirty.attribute(parent);
        else if (child->isElement()) dirty.children(parent, child);
        else dirty = true;
        afterRemove(parent, child, prev, next, was_connected);
    }

    // Whether what's in `n`'s tree isn't the page's: a <template>'s contents, or another
    // document's (DOMParser's). Custom elements aren't upgraded there.
    bool inert(const Node* n) const {
        for (int hops = 0; hops < 10'000; ++hops) {
            while (n->parent) n = n->parent;
            if (n->type == NodeType::Fragment && n->shadow_host) {
                n = n->shadow_host;
                continue;
            }
            return n->template_contents || (n->type == NodeType::Document && n != doc.root());
        }
        return true;
    }

    Node* clone(const Node* src, bool deep, int depth = 0) {
        Node* n = doc.make(src->type);
        n->ns = src->ns;
        n->name = src->name;
        n->data = src->data;
        n->attrs = src->attrs;
        if (src->xml()) n->makeRare().xml = src->rare().xml;
        if (host.forms && src->type == NodeType::Element) host.forms->copy(src, n);
        if (deep && depth < kMaxCloneDepth) {
            for (const Node* c : src->children) n->append(clone(c, true, depth + 1));
            // A <template>'s contents are copied with it (the loaders of web-component
            // polyfills check exactly this).
            if (src->template_content) {
                n->template_content = doc.make(NodeType::Fragment);
                n->template_content->template_contents = true;
                n->template_content->template_host = n;
                for (const Node* c : src->template_content->children) n->template_content->append(clone(c, true, depth + 1));
            }
        }
        return n;
    }

    void setText(Node* n, const std::string& text) {
        if (!n->isElement() && n->type != NodeType::Fragment) {
            const std::string old = n->data;
            n->data = text;
            if (!inDocument(n)) changedOutside(n);
            else if (n->type == NodeType::Text || n->type == NodeType::Comment) dirty.attribute(n->parent);
            else dirty = true;
            afterCharacterData(n, old);
            return;
        }
        while (!n->children.empty()) detach(n->children.back());
        if (!text.empty()) {
            Node* t = doc.make(NodeType::Text);
            t->data = text;
            insert(n, t, nullptr);
        }
        if (inDocument(n)) dirty.set = true;   // (what changed, insert and detach have said)
    }

    // Markup parsed as if inside `context` (in its namespace: an <svg>'s innerHTML makes SVG
    // elements; it made HTML ones, which drew nothing: airbnb.co.kr's icon buttons).
    static std::unique_ptr<Document> parseFragmentIn(const std::string& html, const Node* context) {
        if (!context || !context->isElement() || context->name.empty()) return parseFragment(html, "div");
        return parseFragment(html, context->name, context->ns);
    }

    void setInnerHtml(Node* n, const std::string& html) {
        auto frag = parseFragmentIn(html, n);
        // (A <template> made by a script has its contents fragment from now: they're inert.)
        if (n->isHtml("template") && !n->template_content) {
            n->template_content = doc.make(NodeType::Fragment);
            n->template_content->template_contents = true;
            n->template_content->template_host = n;
            const std::vector<Node*> kids = n->children;
            for (Node* k : kids) n->template_content->append(k);
        }
        Node* target = n->template_content ? n->template_content : n;
        while (!target->children.empty()) detach(target->children.back());
        if (const Node* holder = frag->documentElement())
            for (const Node* c : holder->children) insert(target, clone(c, true), nullptr);
        if (!inert(target)) {
            const std::vector<Node*> made = target->children;
            for (Node* m : made) upgradeMade(m);
        }
        if (inDocument(n)) dirty.set = true;   // (as setText)
    }

    std::string outerHtml(const Node* n) {
        if (!n->isElement()) return n->type == NodeType::Text ? n->data : "";
        std::string out = "<" + n->name;
        for (const auto& a : n->attrs) out += " " + a.name + "=\"" + escapeAttr(a.value) + "\"";
        out += ">";
        static const char* kVoid[] = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr"};
        if (std::any_of(std::begin(kVoid), std::end(kVoid), [&](const char* v) { return n->name == v; })) return out;
        return out + serializeChildren(*n) + "</" + n->name + ">";
    }

    // el.attributes, brought up to date with the element's attributes.
    Object* syncAttrMap(Node* el) {
        AttrMap& m = attrmaps[el];
        if (!m.map) {
            m.map = rt.newArray({});
            if (proto_attrmap) m.map->prototype = proto_attrmap;   // item() and getNamedItem() there
            rt.put(m.map, u"_el", wrap(el), 0);
        }
        for (const auto& [name, attr] : m.attrs)
            if (name != "length") rt.deleteProperty(m.map, PropertyKey(js::utf16(name)));
        std::vector<std::pair<std::string, Object*>> now;
        for (const auto& at : el->attrs) {
            Object* o = nullptr;
            for (const auto& [name, attr] : m.attrs)
                if (name == at.name) o = attr;
            if (!o) {
                o = proto_attr ? rt.newObject(proto_attr) : rt.newObject();
                rt.put(o, u"name", Value::string(js::utf16(at.name)), js::kEnumerable);
                rt.put(o, u"localName", Value::string(js::utf16(at.name)), js::kEnumerable);
                rt.put(o, u"nodeName", Value::string(js::utf16(at.name)), js::kEnumerable);
                rt.put(o, u"nodeType", Value::number(2), js::kEnumerable);
                rt.put(o, u"specified", Value::boolean(true), js::kEnumerable);
                rt.put(o, u"namespaceURI", Value::null(), js::kEnumerable);
                rt.put(o, u"ownerElement", wrap(el), js::kEnumerable | js::kConfigurable | js::kWritable);
            }
            // (Its value property is the prelude's, on Attr.prototype: setting it sets the attribute.)
            rt.put(o, u"_v", Value::string(js::utf16(at.value)), js::kWritable | js::kConfigurable);
            now.emplace_back(at.name, o);
        }
        for (const auto& [name, attr] : m.attrs)   // (one that's gone is no element's)
            if (std::none_of(now.begin(), now.end(), [attr = attr](const auto& k) { return k.second == attr; }))
                rt.put(attr, u"ownerElement", Value::null(), js::kEnumerable | js::kConfigurable | js::kWritable);
        m.map->elements.clear();   // by index: the array's own elements
        for (const auto& [name, attr] : now) m.map->elements.push_back(Value::object(attr));
        for (const auto& [name, attr] : now) {
            const std::u16string key = js::utf16(name);
            if (!m.map->own(PropertyKey(key))) rt.put(m.map, key, Value::object(attr), js::kConfigurable);
        }
        m.attrs = std::move(now);
        return m.map;
    }
    void attrsChanged(Node* n) {
        if (const auto it = attrmaps.find(n); it != attrmaps.end() && it->second.map) syncAttrMap(n);
    }

    // DOMTokenLists (classList, relList ...): which attribute, its tokens, and those by index.
    [[nodiscard]] std::string tokensAttr(const Object* list);
    [[nodiscard]] std::vector<std::string> tokensOf(const Object* list);
    void showTokens(Object* list);
    void setAttr(Node* n, const std::string& name, const std::string& value) {
        for (auto& a : n->attrs)
            if (a.name == name) {
                const std::string old = a.value;
                a.value = value;
                // (The same value again, or out of the page: nothing to style or lay out
                // again. microsoft.com's scripts set its <html> class and a style,
                // unchanged, 20 times a second.)
                if (old != value) attributeChanged(n, name);
                if (old != value) attrsChanged(n);
                afterAttr(n, name, &old);
                return;
            }
        n->attrs.push_back({name, value});
        attributeChanged(n, name);
        attrsChanged(n);
        afterAttr(n, name, nullptr);
    }
    void attributeChanged(const Node* n, const std::string& name) {
        if (!inDocument(n)) return changedOutside(n);
        if (name == "style") dirty.style(n);
        else dirty.attribute(n);
    }

    void removeAttr(Node* n, const std::string& name) {
        const std::string* had = n->attr(name);
        if (!had) return;
        const std::string old = *had;
        const auto it = std::remove_if(n->attrs.begin(), n->attrs.end(), [&](const Attribute& a) { return a.name == name; });
        n->attrs.erase(it, n->attrs.end());
        attributeChanged(n, name);
        attrsChanged(n);
        afterAttr(n, name, &old);
    }

    std::string attr(const Node* n, const char* name) {
        const std::string* v = n->attr(name);
        return v ? *v : std::string{};
    }

    // ── Events ──

    // An event's fields are its own here, not its prototype's accessors as in browsers. A page
    // may still give an event its own (React-like frameworks do, for currentTarget:
    // daum.net's stopped at it), so they can be redefined; and what it put there stays.
    void setEvent(Object* event, const char16_t* key, Value v) {
        const js::Property* p = event->own(PropertyKey(key));
        if (!p || p->flags == js::kDefaultFlags) rt.put(event, key, std::move(v), js::kDefaultFlags);
    }
    Object* makeEvent(const std::u16string& type, bool bubbles, bool cancelable) {
        Object* e = rt.newObject(proto_event);
        rt.put(e, u"type", Value::string(type), js::kEnumerable | js::kConfigurable);
        rt.put(e, u"bubbles", Value::boolean(bubbles), js::kEnumerable | js::kConfigurable);
        rt.put(e, u"cancelable", Value::boolean(cancelable), js::kEnumerable | js::kConfigurable);
        rt.put(e, u"defaultPrevented", Value::boolean(false), js::kDefaultFlags);
        rt.put(e, u"target", Value::null(), js::kDefaultFlags);
        rt.put(e, u"currentTarget", Value::null(), js::kDefaultFlags);
        rt.put(e, u"eventPhase", Value::number(0), js::kDefaultFlags);
        rt.put(e, u"timeStamp", Value::number(now()), js::kEnumerable | js::kConfigurable);
        rt.put(e, u"isTrusted", Value::boolean(true), js::kEnumerable);
        return e;
    }

    Object* listenerList(Object* target, bool make) {
        js::Property* p = target->own(PropertyKey(listeners));
        if (p) return p->value.asObject();
        if (!make) return nullptr;
        Object* l = rt.newArray();
        target->define(PropertyKey(listeners), {Value::object(l), nullptr, nullptr, js::kWritable});
        return l;
    }

    void addListener(Object* target, const Value& type, const Value& fn, const Value& options) {
        if (fn.isNullish()) return;
        bool capture = false, once = false;
        const std::u16string t = rt.toStringValue(type);
        if (t == u"beforeunload") hears_leaving = true;
        // A passive listener can't keep the page from scrolling. What scrolls is, on the
        // window, the document, <html> and <body>, unless it says it isn't.
        bool passive = false;
        if (t == u"wheel" || t == u"mousewheel" || t == u"touchstart" || t == u"touchmove") {
            const Node* n = target->host_kind == kNodeWrapper ? static_cast<const Node*>(target->host) : nullptr;
            passive = target == rt.global() || (n && (n == doc.root() || n == doc.body() || n == doc.documentElement()));
        }
        if (options.isBoolean()) capture = options.asBoolean();
        else if (options.isObject()) {
            capture = rt.toBoolean(rt.get(options, u"capture"));
            once = rt.toBoolean(rt.get(options, u"once"));
            if (const Value v = rt.get(options, u"passive"); !v.isUndefined()) passive = rt.toBoolean(v);
        }
        // A listener with a signal goes when that's aborted.
        const Value signal = options.isObject() ? rt.get(options, u"signal") : Value::undefined();
        const auto over = [&](const Value& e) { return e.isObject() && ended(e); };
        if (signal.isObject() && rt.toBoolean(rt.get(signal, u"aborted"))) return;
        Object* l = listenerList(target, true);
        std::erase_if(l->elements, over);
        for (const Value& e : l->elements)
            if (e.isObject() && rt.toStringValue(rt.get(e, u"type")) == t && Runtime::strictEquals(rt.get(e, u"fn"), fn) &&
                rt.toBoolean(rt.get(e, u"capture")) == capture)
                return;
        Object* entry = rt.newObject();
        rt.put(entry, u"type", Value::string(t), js::kDefaultFlags);
        rt.put(entry, u"fn", fn, js::kDefaultFlags);
        rt.put(entry, u"capture", Value::boolean(capture), js::kDefaultFlags);
        rt.put(entry, u"once", Value::boolean(once), js::kDefaultFlags);
        rt.put(entry, u"passive", Value::boolean(passive), js::kDefaultFlags);
        if (hasHandler(target, t)) rt.put(entry, u"later", Value::boolean(true), js::kDefaultFlags);
        if (signal.isObject()) rt.put(entry, u"signal", signal, js::kDefaultFlags);
        if (l->elements.size() < 10'000) l->elements.push_back(Value::object(entry));
    }
    // Whether something has an on<type> now (it's called before the listeners added after it).
    bool hasHandler(Object* target, const std::u16string& type) {
        const std::u16string on = u"on" + type;
        if (const js::Property* p = target->own(PropertyKey(on)); p && !(p->flags & js::kAccessor)) return rt.isCallable(p->value);
        return target->host_kind == kNodeWrapper && static_cast<const Node*>(target->host)->attr(js::utf8(on));
    }
    // Whether a listener's signal has been aborted.
    bool ended(const Value& entry) {
        const Value signal = rt.get(entry, u"signal");
        return signal.isObject() && rt.toBoolean(rt.get(signal, u"aborted"));
    }

    void removeListener(Object* target, const Value& type, const Value& fn, const Value& options) {
        Object* l = listenerList(target, false);
        if (!l) return;
        const bool capture = options.isBoolean() ? options.asBoolean() : options.isObject() && rt.toBoolean(rt.get(options, u"capture"));
        const std::u16string t = rt.toStringValue(type);
        std::erase_if(l->elements, [&](const Value& e) {
            return e.isObject() && rt.toStringValue(rt.get(e, u"type")) == t && Runtime::strictEquals(rt.get(e, u"fn"), fn) &&
                   rt.toBoolean(rt.get(e, u"capture")) == capture;
        });
    }

    // Calls the listeners on one target for this phase; false once propagation stops.
    void invoke(Object* target, Object* event, const std::u16string& type, int phase) {
        // window.event: the one being dispatched, while its listeners run.
        struct CurrentEvent {
            Runtime& rt;
            std::vector<Value> before;   // (a list the collector sees)
            CurrentEvent(Runtime& r, Object* e) : rt(r), before{r.get(Value::object(r.global()), u"event")} {
                rt.temp_lists.push_back(&before);
                rt.put(rt.global(), u"event", Value::object(e), js::kWritable | js::kConfigurable);
            }
            ~CurrentEvent() {
                rt.put(rt.global(), u"event", before[0], js::kWritable | js::kConfigurable);
                rt.temp_lists.pop_back();
            }
            CurrentEvent(const CurrentEvent&) = delete;
            CurrentEvent& operator=(const CurrentEvent&) = delete;
        } current(rt, event);
        setEvent(event, u"currentTarget", Value::object(target));
        setEvent(event, u"eventPhase", Value::number(phase));
        Object* const l = listenerList(target, false);
        // A copy, as the list was when dispatch reached here: rooted, since a listener
        // removed meanwhile is held by nothing else (a collection mid-dispatch freed
        // it, and the next turn of the loop read freed memory: tistory.com).
        std::vector<Value> snapshot;
        if (l) snapshot = l->elements;
        rt.temp_lists.push_back(&snapshot);
        struct Unroot { Runtime& rt; ~Unroot() { rt.temp_lists.pop_back(); } } unroot{rt};
        // (on<type>'s turn is before those added after it.)
        const bool on_between = l && phase != 1 && std::ranges::any_of(snapshot, [&](const Value& e) { return e.isObject() && rt.toBoolean(rt.get(e, u"later")) && rt.toStringValue(rt.get(e, u"type")) == type; });
        const auto listen = [&](const std::u16string& type, int turn) {
            bool found = false;
            for (const Value& e : snapshot) {
                if (!e.isObject() || rt.toStringValue(rt.get(e, u"type")) != type || ended(e)) continue;
                if (on_between && rt.toBoolean(rt.get(e, u"later")) != (turn == 1)) { found = true; continue; }
                // (One an earlier one took away isn't called.)
                if (std::ranges::none_of(l->elements, [&](const Value& x) { return Runtime::strictEquals(x, e); })) continue;
                const bool capture = rt.toBoolean(rt.get(e, u"capture"));
                if ((phase == 1 && !capture) || (phase == 3 && capture)) continue;
                if (rt.toBoolean(rt.get(e, u"once"))) std::erase_if(l->elements, [&](const Value& x) { return Runtime::strictEquals(x, e); });
                found = true;
                const Value fn = rt.get(e, u"fn");
                const Value ev = Value::object(event);
                const bool was_passive = std::exchange(in_passive, rt.toBoolean(rt.get(e, u"passive")));
                struct Passive { bool& now; bool was; ~Passive() { now = was; } } passive_over{in_passive, was_passive};
                task([&] {
                    if (rt.isCallable(fn)) rt.call(fn, Value::object(target), std::span<const Value>(&ev, 1));
                    else if (fn.isObject()) rt.call(rt.get(fn, u"handleEvent"), fn, std::span<const Value>(&ev, 1));
                });
                if (event->own(PropertyKey(stop_now_flag))) break;
            }
            return found;
        };
        if (l && !listen(type, 0)) {
            // Nobody there for a browser's own event: by its older name, as browsers do
            // (Google Maps listens for mousewheel).
            static const std::unordered_map<std::u16string, std::u16string> kOlder = {
                {u"wheel", u"mousewheel"}, {u"animationstart", u"webkitAnimationStart"}, {u"animationend", u"webkitAnimationEnd"},
                {u"animationiteration", u"webkitAnimationIteration"}, {u"transitionend", u"webkitTransitionEnd"},
                {u"fullscreenchange", u"webkitfullscreenchange"}, {u"fullscreenerror", u"webkitfullscreenerror"}};
            const auto old = kOlder.find(type);
            if (js::Property* name = event->own(PropertyKey(u"type")); name && old != kOlder.end() && rt.toBoolean(rt.get(Value::object(event), u"isTrusted"))) {
                name->value = Value::string(old->second);
                (void)listen(old->second, 0);
                if (js::Property* again = event->own(PropertyKey(u"type"))) again->value = Value::string(type);
            }
        }
        if (event->own(PropertyKey(stop_now_flag))) return;
        // on<type>: a property set by script, or an attribute in the page.
        if (phase != 1) {
            const std::u16string on = u"on" + type;
            Value handler;
            if (const js::Property* p = target->own(PropertyKey(on)); p && !(p->flags & js::kAccessor)) handler = p->value;
            if (!rt.isCallable(handler) && target->host_kind == kNodeWrapper) {
                Node* n = static_cast<Node*>(target->host);
                // (The body's onload, onresize and so on are its window's.)
                if (!(n->isHtml("body") && bodysForWindow(type))) handler = attributeHandler(n, on);
            }
            if (!rt.isCallable(handler) && bodysForWindow(type))
                if (Node* body = bodyOfWindow(target)) handler = attributeHandler(body, on);
            if (rt.isCallable(handler)) {
                const Value ev = Value::object(event);
                task([&] {
                    if (type == u"error" && target == rt.global()) {
                        // (window.onerror is given what the event has, and says true to have dealt with it.)
                        const std::vector<Value> args{rt.get(ev, u"message"), rt.get(ev, u"filename"), rt.get(ev, u"lineno"), rt.get(ev, u"colno"), rt.get(ev, u"error")};
                        if (!args[2].isUndefined()) {
                            const Value r = rt.call(handler, Value::object(target), args);
                            if (r.isBoolean() && r.asBoolean()) preventDefault(event);
                            return;
                        }
                    }
                    const Value r = rt.call(handler, Value::object(target), std::span<const Value>(&ev, 1));
                    if (r.isBoolean() && !r.asBoolean()) preventDefault(event);
                    // (A beforeunload handler's answer is what it would have the user told, unless it's nothing.)
                    if (event == leaving && !r.isNullish()) {
                        preventDefault(event);
                        if (rt.toStringValue(rt.get(ev, u"returnValue")).empty()) rt.put(event, u"returnValue", Value::string(rt.toStringValue(r)), js::kDefaultFlags);
                    }
                });
            }
        }
        if (on_between && !event->own(PropertyKey(stop_now_flag))) (void)listen(type, 1);
    }

    // The events whose handler attributes on a <body> are its window's handlers.
    static bool bodysForWindow(const std::u16string& type) {
        static constexpr std::u16string_view kTypes[] = {
            u"load", u"resize", u"scroll", u"scrollend", u"focus", u"blur", u"error", u"unload", u"beforeunload", u"hashchange", u"popstate", u"message",
            u"messageerror", u"storage", u"online", u"offline", u"pageshow", u"pagehide", u"beforeprint", u"afterprint", u"languagechange",
            u"rejectionhandled", u"unhandledrejection"};
        return std::ranges::find(kTypes, std::u16string_view(type)) != std::end(kTypes);
    }
    // The body of the document in this window (the page's, or a frame's); null: no window.
    Node* bodyOfWindow(const Object* window) const {
        const Node* top = window == rt.global() ? doc.root() : nullptr;
        if (!top)
            for (const auto& [n, f] : frame_scopes)
                if (f.events == window) top = n;
        if (!top) return nullptr;
        for (Node* html : top->children)
            if (html->isHtml("html"))
                for (Node* n : html->children)
                    if (n->isHtml("body")) return n;
        return nullptr;
    }
    // What an element's on<type> attribute says to run, compiled (undefined: nothing).
    Value attributeHandler(const Node* n, const std::u16string& on) {
        // (In a document of a script's own, or a sandboxed frame's, they don't run; in a
        // blank frame's, its window is their global.)
        const Node* top = n;
        while (top->parent || top->shadow_host) top = top->parent ? top->parent : top->shadow_host;
        Object* scope = frameScopeOf(top);
        const bool runs = top->type != NodeType::Document || top == doc.root() || scope;
        Value handler;
        if (const std::string* code = runs ? n->attr(js::utf8(on)) : nullptr) {
            task([&] {
                const std::string fn = "(function (event) {\n" + *code + "\n})";
                const Runtime::Result r = scope ? rt.evaluateIn(fn, "handler", scope, true) : rt.evaluate(fn, "handler");
                if (r.ok) handler = r.value;
                else report(r.error);
            });
        }
        return handler;
    }

    bool in_passive = false;   // a passive listener is running
    void preventDefault(Object* event) {
        if (in_passive) return;
        if (rt.toBoolean(rt.get(Value::object(event), u"cancelable"))) setEvent(event, u"defaultPrevented", Value::boolean(true));
    }

    // Where an event being dispatched goes, from its target outward.
    struct EventPath {
        struct Step {
            const Node* node;       // (null: a window, or another object)
            Object* object;
            Object* target = nullptr;   // event.target there
        };
        Object* event;
        std::vector<Step> steps;
        std::vector<Value> held;    // (for the collector)
        size_t at = 0;
    };
    std::vector<EventPath*> dispatching;   // the innermost last
    const Object* leaving = nullptr;       // a beforeunload being told (asksBeforeLeaving)
    bool hears_leaving = false;            // something has listened for "beforeunload" (it may not any more)
    const Node* composing_in = nullptr;    // the field an input method is at work in (only compared), and what's there
    std::string composing;
    bool user_acted = false;               // clicked or typed in it, since it was opened

    // Dispatches through the target's ancestors and the window; true unless cancelled.
    bool dispatch(Object* target_obj, Object* event) {
        // Held until it's over: this may be on the browser's stack, which a collection
        // mid-script doesn't scan, and the microtasks at the end may start one (a
        // script's load event was freed there, then asked whether it was prevented).
        std::vector<Value> held{Value::object(target_obj), Value::object(event)};
        rt.temp_lists.push_back(&held);
        struct Unroot { Runtime& rt; ~Unroot() { rt.temp_lists.pop_back(); } } unroot{rt};
        const std::u16string type = rt.toStringValue(rt.get(Value::object(event), u"type"));
        const bool bubbles = rt.toBoolean(rt.get(Value::object(event), u"bubbles"));
        event->remove(PropertyKey(stop_flag));
        event->remove(PropertyKey(stop_now_flag));
        // From the target outward: each with the target as it's seen from there (from outside
        // a shadow tree, its host).
        EventPath path{event, {}, {}};
        path.steps.push_back({nullptr, target_obj});
        if (target_obj->host_kind == kNodeWrapper) {
            const Node* n = static_cast<Node*>(target_obj->host);
            path.steps[0].node = n;
            const Node* own_root = n->containingShadowRoot();
            const bool composed = own_root && rt.toBoolean(rt.get(Value::object(event), u"composed"));
            bool inside = false;   // it ends at the shadow tree it's in
            // Up through slots to the shadow trees they're in, and through those to their
            // hosts: a component's inner button hears a click on the text given to it.
            for (const Node* p = n; !inside;) {
                const Node* next = assignedSlot(p);
                if (!next) next = p->parent;
                if (!next) {
                    inside = p == own_root && !composed;
                    next = p->shadow_host;
                }
                if (!next || inside) break;
                p = next;
                const Node* seen = n;
                for (const Node* r; (r = seen->containingShadowRoot()) && !isOrHolds(r, p);) seen = r->shadow_host;
                path.steps.push_back({p, wrap(p).asObject(), seen == n ? target_obj : wrap(seen).asObject()});
            }
            if (type != u"load" && !inside) {
                const Node* seen = n;
                while (const Node* r = seen->containingShadowRoot()) seen = r->shadow_host;
                Object* const target = seen == n ? target_obj : wrap(seen).asObject();
                if (inDocument(n)) path.steps.push_back({nullptr, rt.global(), target});
                else if (const FrameScope* f = frameHolding(n)) path.steps.push_back({nullptr, f->events, target});
            }
        }
        // The window's load says the document is its target (the legacy target override).
        path.steps[0].target = target_obj == rt.global() && type == u"load" ? wrap(doc.root()).asObject() : target_obj;
        for (const EventPath::Step& s : path.steps) {
            path.held.push_back(Value::object(s.object));
            path.held.push_back(Value::object(s.target));
        }
        rt.temp_lists.push_back(&path.held);
        dispatching.push_back(&path);
        // (Set only as it changes: a page may have given the event a target of its own.)
        Object* told = nullptr;
        const auto aim = [&](Object* target) {
            if (std::exchange(told, target) != target) setEvent(event, u"target", Value::object(target));
        };
        const auto at = [&](size_t i, int phase) {
            aim(path.steps[i].target);
            path.at = i;
            invoke(path.steps[i].object, event, type, phase);
        };
        // (A host hears what's in its shadow tree as its own, bubbling or not.)
        const auto host = [&](size_t i) { return path.steps[i].target == path.steps[i].object; };
        const auto stopped = [&] { return event->own(PropertyKey(stop_flag)) || event->own(PropertyKey(stop_now_flag)); };
        for (size_t i = path.steps.size(); i-- > 1 && !stopped();) at(i, 1);
        if (!stopped()) at(0, 2);
        for (size_t i = 1; i < path.steps.size() && !stopped(); ++i)
            if (bubbles || host(i)) at(i, 3);
        aim(path.steps.back().target);
        dispatching.pop_back();
        rt.temp_lists.pop_back();
        setEvent(event, u"currentTarget", Value::null());
        setEvent(event, u"eventPhase", Value::number(0));
        drainMicrotasks();
        return !rt.toBoolean(rt.get(Value::object(event), u"defaultPrevented"));
    }

    // Which type of event a browser's own `type` event is.
    static const char16_t* eventInterface(const std::u16string& type, const Node* target) {
        static const std::unordered_map<std::u16string, const char16_t*> kinds = {
            {u"click", u"PointerEvent"}, {u"auxclick", u"PointerEvent"}, {u"contextmenu", u"PointerEvent"}, {u"dblclick", u"MouseEvent"},
            {u"wheel", u"WheelEvent"}, {u"focus", u"FocusEvent"}, {u"blur", u"FocusEvent"}, {u"focusin", u"FocusEvent"},
            {u"focusout", u"FocusEvent"}, {u"input", u"InputEvent"}, {u"beforeinput", u"InputEvent"}, {u"submit", u"SubmitEvent"}, {u"copy", u"ClipboardEvent"}, {u"cut", u"ClipboardEvent"}, {u"paste", u"ClipboardEvent"},
            {u"toggle", u"ToggleEvent"}, {u"beforetoggle", u"ToggleEvent"}, {u"unhandledrejection", u"PromiseRejectionEvent"},
            {u"message", u"MessageEvent"}, {u"beforeunload", u"BeforeUnloadEvent"}, {u"compositionstart", u"CompositionEvent"}, {u"compositionupdate", u"CompositionEvent"}, {u"compositionend", u"CompositionEvent"}, {u"popstate", u"PopStateEvent"}, {u"hashchange", u"HashChangeEvent"}, {u"resize", u"UIEvent"}};
        if (const auto it = kinds.find(type); it != kinds.end()) return it->second;
        if (type.starts_with(u"pointer")) return u"PointerEvent";
        if (type.starts_with(u"mouse")) return u"MouseEvent";
        if (type.starts_with(u"key")) return u"KeyboardEvent";
        if (type.starts_with(u"touch")) return u"TouchEvent";
        if (type.starts_with(u"transition")) return u"TransitionEvent";
        if (type.starts_with(u"animation")) return u"AnimationEvent";
        return type == u"error" && !target ? u"ErrorEvent" : u"Event";
    }

    bool fire(const Node* target, const std::u16string& type, bool bubbles, bool cancelable,
              const std::function<void(Object*)>& more = nullptr) {
        Object* e = makeEvent(type, bubbles, cancelable);
        if (const auto it = event_protos.find(eventInterface(type, target)); it != event_protos.end()) e->prototype = it->second;
        // What the user does is told out of shadow trees too, and is the window's.
        static const std::unordered_set<std::u16string> kNotComposed = {u"pointerenter", u"pointerleave", u"mouseenter", u"mouseleave", u"submit", u"toggle", u"beforetoggle"};
        const std::u16string_view kind = eventInterface(type, target);
        if (kind == u"PointerEvent" || kind == u"MouseEvent" || kind == u"WheelEvent" || kind == u"KeyboardEvent" || kind == u"TouchEvent" ||
            kind == u"FocusEvent" || kind == u"InputEvent") {
            if (!kNotComposed.contains(type)) rt.put(e, u"composed", Value::boolean(true), js::kEnumerable | js::kConfigurable);
            rt.put(e, u"view", Value::object(rt.global()), js::kEnumerable | js::kConfigurable);
        }
        if (more) more(e);
        return dispatch(target ? wrap(target).asObject() : rt.global(), e);
    }

    // A click, by the user or a script, told by `tell` (false: cancelled), with what it does to
    // what it's on: a box is changed before its page hears of it, and as it was if that cancels
    // it; a label's is a click on what it labels too.
    bool clicked(Node* n, const std::function<bool()>& tell);
    // A script's own: click(), or an event it sent. What it's on does what it does.
    void clickByScript(Node* n, const std::function<bool()>& tell);
    std::vector<const Node*> clicking;   // (by scripts, now: not again from inside)
    // Its fields as they were in the page, unless what hears of it says no.
    void resetForm(Node* form);
    std::vector<const Node*> resetting;
    bool firePointer(Node* target, const std::u16string& type, bool bubbles, float page_x, float page_y, int buttons, Node* related, bool cancelable);
    // The field being typed in, and what was in it before.
    struct Typing { Node* field = nullptr; std::string was; } typing;
    int pointer_button = 0;   // (event.button: 2 for a right click's contextmenu)
    // Presses of the left button near each other in place and time: which one this is
    // (event.detail), and whether it's been let go of and not clicked yet.
    struct Presses {
        int count = 0;
        bool let_go = false;
        double when = -1e9;
        float x = 0, y = 0;
    } presses;
    // The first field a form's own rules don't let be sent (a "required" one that's empty), and
    // what to say of it. None if all's well, or if its page says that itself.
    bool closesDialog(Node* form, Node* submitter);   // (method=dialog: it goes nowhere, its dialog closes)
    bool mayGo(Node* form, Node* submitter);   // (its fields right, and its page not against it)
    void tellEntries(Node* form, Node* submitter);
    // Being asked about just now: one that's sent again from there isn't (it would go on for ever).
    const Node* asking_submit = nullptr;
    const Node* asking_entries = nullptr;
    Node* refusedField(Node* form, std::string& why);
    bool refused_ = false;   // (one was, whether or not there's anything to say)
    // The pointer, as it was last told: the keys and buttons held, where, and who has it.
    struct Pointer {
        uint32_t modifiers = 0;
        int buttons = 0;               // event.buttons: 1 left, 2 right, 4 middle
        bool placed = false;
        float x = 0, y = 0;            // in the window
        float moved_x = 0, moved_y = 0;
        Node* locked = nullptr;        // requestPointerLock's: hears of everything
        Node* wanted = nullptr;        // setPointerCapture's
        Node* captured = nullptr;      // told that it has it
        bool aside = false;            // moves went elsewhere than to what's under it, since it was over `left`
        Node* left = nullptr;
    } pointer;
    std::unordered_map<int, std::pair<std::string, double>> keys_held;   // by evdev: the key it typed, when
    // (Kept as a Node*: one that's gone, or out of the page, has no pointer.)
    [[nodiscard]] bool stillThere(const Node* n) const { return n && wrappers.contains(n) && connected(n); }
    void settleCapture(float page_x, float page_y);
    Object* history_object = nullptr;   // (the global's)
    void fragmentChanged(const std::string& url, bool replace);
    void laterTask(std::function<void()> what);   // (a task of its own)
    // What's selected in a field may be another: if it is, its page is told, in a task of its own
    // (once for all that changed before it runs).
    void selectionMoved(const Node* field);
    std::unordered_map<const Node*, FormState::Selection> told_selections;
    std::vector<const Node*> selection_news;
    // (If it's all in one document, and that's `root`'s, if given.)
    std::optional<Host::PageSelection> pageSelection(const Node* root = nullptr) const;
    static const Node* rootOf(const Node* n) {
        while (n->parent || n->shadow_host) n = n->parent ? n->parent : n->shadow_host;
        return n;
    }
    std::optional<Host::PageSelection> told_page_selection;
    const Node* told_page_root = nullptr;
    std::vector<const Node*> scrolled_boxes;   // to be told
    // Scrolled lately, and when last: told once they rest (scrollend).
    std::vector<std::pair<const Node*, double>> scrolling;
    int scroll_rest = 0;   // the timer for it (0: none)
    void scrolls(const Node* n);
    void scrollRest();
    bool page_selection_news = false;
    void firePopState();
    void fireHashChange(const std::string& from, const std::string& to);
    void goTo(const std::string& url, bool replace);

    // ── Scripts ──

    static std::string trimmed(const std::string& s) {
        const size_t b = s.find_first_not_of(" \t\n\r\f");
        const size_t e = s.find_last_not_of(" \t\n\r\f");
        return b == std::string::npos ? std::string{} : s.substr(b, e - b + 1);
    }

    static bool isModule(const Node* s) {
        const std::string* type = s->attr("type");
        return type && lower(trimmed(*type)) == "module";
    }

    static bool runnable(const Node* s) {
        if (isModule(s)) return true;
        if (s->attr("nomodule")) return false;   // the fallback for browsers without modules
        const std::string* type = s->attr("type");
        if (!type) return true;
        const std::string t = lower(trimmed(*type));
        return t.empty() || t == "text/javascript" || t == "application/javascript" || t == "text/ecmascript" ||
               t == "application/x-javascript";
    }

    // Deferred: modules, and external classic scripts with defer or async. They run
    // once the document's parsed, in order.
    static bool deferred(const Node* s) {
        if (isModule(s)) return true;
        return s->attr("src") && (s->attr("defer") || s->attr("async"));
    }

    // An external classic script run whenever it comes.
    static bool isAsync(const Node* s) { return !isModule(s) && s->attr("src") && s->attr("async"); }

    std::function<std::optional<std::string>(const std::string&)> source;
    std::vector<const Node*> ran;   // each script runs once

    // Scripts a script added with `async = false`: fetched at once, run in the order they
    // were added, each document's its own (RequireJS sets it so for Naver search, whose
    // shared.js needs what the far bigger ui.js before it defines). One that fails has its
    // error event in its turn.
    struct OrderedScript {
        Node* s;
        std::string url;
        const Node* root;   // a blank frame's document; null: the page's
        bool here = false;
        std::optional<std::string> body;
    };
    std::deque<std::shared_ptr<OrderedScript>> ordered;
    std::unordered_set<const Node*> running_ordered;   // the documents runOrdered is at
    static const Node* topOf(const Node* n) {
        while (n->parent) n = n->parent;
        return n;
    }
    bool isOrdered(const Node* s) const { return !s->attr("async") && in_order.count(s); }
    bool orderedWaiting(const Node* root) const {
        return std::any_of(ordered.begin(), ordered.end(), [&](const auto& o) { return o->root == root; });
    }

    // Those of a document whose turn has come.
    void runOrdered(const Node* root) {
        if (!running_ordered.insert(root).second) return;   // (from one of them: the loop below goes on to it)
        for (;;) {
            const auto it = std::find_if(ordered.begin(), ordered.end(), [&](const auto& o) { return o->root == root; });
            if (it == ordered.end() || !(*it)->here) break;
            const std::shared_ptr<OrderedScript> o = *it;
            ordered.erase(it);
            runFetched(o->s, std::move(o->body), o->url, root);
        }
        running_ordered.erase(root);
    }

    // A script that's been fetched on its own (none: it failed). `root`: a blank frame's
    // document, if it's in one.
    void runFetched(Node* s, std::optional<std::string> body, const std::string& url, const Node* root) {
        rt.setStepBudget(kTaskBudget);
        Object* scope = root ? frameScopeOf(root) : nullptr;
        if (!body || (root && !scope)) {
            task([&] { fire(s, u"error", false, false); });
        } else if (scope) {
            runScriptCode(s, std::move(*body), url, scope);
        } else {
            const bool was = std::exchange(late_script, true);
            runScriptCode(s, std::move(*body), url);
            late_script = was;
        }
        drainMicrotasks();   // (what it changed, it's said so itself)
        if (!root) load_scripts.erase(s);
    }

    // `scope`: a blank frame's window, for a script in its document. `added`: a script put
    // it in the page, it didn't come with it.
    void runScript(Node* s, Object* scope = nullptr, bool added = false) {
        if (std::find(ran.begin(), ran.end(), s) != ran.end() || !runnable(s)) {
            load_scripts.erase(s);
            return;
        }
        ran.push_back(s);
        if (scope && isModule(s)) return;   // (not in frames yet)
        if (const std::string* src = s->attr("src")) {
            const std::string url = resolveUrl(host.base, *src);
            const bool in_turn = added && isOrdered(s);
            if (scope) {
                fetchFrameScript(s, url, {}, in_turn);
                return;
            }
            if (const auto w = waited.find(url); w != waited.end()) {
                std::optional<std::string> body = std::move(w->second);
                waited.erase(w);
                if (body) runScriptCode(s, std::move(*body), url);
                else fire(s, u"error", false, false);
                return;
            }
            std::optional<std::string> got = source ? source(url) : std::nullopt;
            if (got && in_turn && orderedWaiting(nullptr)) {
                ordered.push_back(std::make_shared<OrderedScript>(OrderedScript{s, url, nullptr, true, std::move(got)}));
                return;
            }
            if (got) {
                load_scripts.erase(s);
                runScriptCode(s, std::move(*got), url);
                return;
            }
            // Not fetched ahead (a script added later, as bundlers load their chunks):
            // fetched now, and run when it comes, as browsers run inserted scripts.
            if (host.fetch_script && pending_script_fetches < kMaxPendingScriptFetches) {
                ++pending_script_fetches;
                const std::string* cs = s->attr("charset");
                const auto turn = in_turn ? std::make_shared<OrderedScript>(OrderedScript{s, url, nullptr, false, {}}) : nullptr;
                if (turn) ordered.push_back(turn);
                host.fetch_script(url, isModule(s) ? std::string("utf-8") : cs ? *cs : std::string{}, isModule(s), [this, s, url, turn](std::optional<std::string> body) {
                    --pending_script_fetches;
                    fetched(s, std::move(body), url, nullptr, turn);
                });
                return;
            }
            load_scripts.erase(s);
            fire(s, u"error", false, false);
            return;
        }
        runScriptCode(s, s->textContent(), scope ? "inline script (frame)" : "inline script", scope);
    }

    // One's here: run now, or in its turn.
    void fetched(Node* s, std::optional<std::string> body, const std::string& url, const Node* root, const std::shared_ptr<OrderedScript>& turn) {
        if (!turn) {
            runFetched(s, std::move(body), url, root);
            return;
        }
        turn->here = true;
        turn->body = std::move(body);
        runOrdered(root);
    }

    static constexpr int kMaxPendingScriptFetches = 64;
    int pending_script_fetches = 0;

    // A blank frame's external script: fetched, run if its document still has a window by
    // then, and then `then`.
    void fetchFrameScript(Node* s, const std::string& url, std::function<void()> then, bool in_turn = false) {
        if (!host.fetch_script || pending_script_fetches >= kMaxPendingScriptFetches) {
            fire(s, u"error", false, false);
            if (then) then();
            return;
        }
        ++pending_script_fetches;
        const Node* root = topOf(s);
        const auto turn = in_turn ? std::make_shared<OrderedScript>(OrderedScript{s, url, root, false, {}}) : nullptr;
        if (turn) ordered.push_back(turn);
        const std::string* cs = s->attr("charset");
        host.fetch_script(url, cs ? *cs : std::string{}, false, [this, s, url, root, turn, then = std::move(then)](std::optional<std::string> body) {
            --pending_script_fetches;
            fetched(s, std::move(body), url, root, turn);
            if (then) then();
        });
    }

    // The scripts that came into a blank frame's document at once (a document.write), in
    // order: each after the one before it, an external one waited for (as a parser would).
    void runFrameScripts(std::shared_ptr<const std::vector<Node*>> list, size_t i, const Node* root) {
        for (; i < list->size(); ++i) {
            Node* s = (*list)[i];
            Object* scope = frameScopeOf(root);
            if (!scope) return;
            const std::string* src = s->attr("src");
            if (src && !s->attr("async") && !s->attr("defer") && !isModule(s) && runnable(s) &&
                std::find(ran.begin(), ran.end(), s) == ran.end()) {
                ran.push_back(s);
                fetchFrameScript(s, resolveUrl(host.base, *src), [this, list, i, root] { runFrameScripts(list, i + 1, root); });
                return;
            }
            runScript(s, scope);
        }
    }

    void runScriptCode(Node* s, std::string code, const std::string& name, Object* scope = nullptr) {
        // XWEB_DEBUG_PERF: each script that took a while, for finding a slow page's.
        // (When it ended, by the page clock and the system one, as the timers' lines.)
        static const bool perf = std::getenv("XWEB_DEBUG_PERF") != nullptr;
        const auto started = std::chrono::steady_clock::now();
        struct Report {
            bool on;
            std::chrono::steady_clock::time_point at;
            const std::string& name;
            size_t bytes;
            const Impl* self;
            ~Report() {
                if (!on) return;
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - at).count();
                if (ms >= 20) std::fprintf(stderr, "[perf] script %.0f ms (ends at %.0f, mono %.0f, %zu bytes) %s\n", ms, self->now(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(), bytes, name.substr(0, 160).c_str());
            }
        } report_time{perf, started, name, code.size(), this};
        Node* saved = current_script;
        rt.setStepBudget(kTaskBudget);
        if (isModule(s)) {
            // document.currentScript is null for modules. Its imports load through the
            // same fetch as scripts; it finishes when they've loaded and it's run.
            const std::string url = s->attr("src") ? name : host.url;
            const bool has_src = s->attr("src") != nullptr;
            current_script = nullptr;
            rt.evaluateModule(code, url, [this, name](Runtime::Result r) {
                if (!r.ok) notRun(r, name);
            });
            current_script = saved;
            drainMicrotasks();
            if (has_src) fire(s, u"load", false, false);
            return;
        }
        current_script = s;
        const Runtime::Result r = scope ? rt.evaluateIn(code, name, scope) : rt.evaluate(code, name, false);
        if (!r.ok && !scope) notRun(r, name);
        else if (!r.ok) report(r.error + (r.where.empty() ? " (" + name + ")" : r.where));
        // The microtask checkpoint is part of running the script, before currentScript is
        // put back: what a script's promises do next still sees it (Turbopack's runtime
        // awaits its chunks, then reads currentScript; Next.js stopped there).
        drainMicrotasks();
        if (!scope) flushWrites(s);   // (a frame's document.write is its document's own)
        current_script = saved;
        if (s->attr("src")) fire(s, u"load", false, false);
    }

    // Scripts that just came into the document (appendChild, innerHTML) run now.
    void scriptsInserted(Node* root, Object* scope = nullptr) {
        // Even during the first pass: its list was made before any script ran, so one a
        // script adds is never in it. (Each runs once whichever way it's reached.)
        std::vector<Node*> found;
        std::vector<Node*> todo{root};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("script")) {
                // (Written while parsing: queued to run next, not now; see insertWritten.)
                if (!scope && writing && !n->attr("async") && !n->attr("defer") && !isModule(n) && written_scripts.size() < 1000) written_scripts.push_back(n);
                else found.push_back(n);
            }
            else if (n->isHtml("link") && !scope) linkInserted(n);
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        if (scope && found.size() > 1) {
            const Node* top = found.front();
            while (top->parent) top = top->parent;
            runFrameScripts(std::make_shared<const std::vector<Node*>>(std::move(found)), 0, top);
            return;
        }
        for (Node* s : found) runScript(s, scope, true);
    }
    // A stylesheet's <link> (or a style's preload) put in the page for a sheet that's
    // here already: its "load" as a task, as from a cache (React waits on it).
    std::vector<std::pair<Node*, bool>> sheet_events;
    void linkInserted(Node* n) {
        if (!host.sheet_state || sheet_events.size() > 10000) return;
        const std::string* href = n->attr("href");
        const std::string* rel = n->attr("rel");
        if (!href || !rel) return;
        const std::string r = lower(*rel);
        const std::string* as = n->attr("as");
        if (r.find("stylesheet") == std::string::npos && !(r.find("preload") != std::string::npos && as && lower(*as) == "style")) return;
        if (const std::optional<bool> st = host.sheet_state(resolveUrl(host.base, *href))) sheet_events.emplace_back(n, *st);
    }

    // <details> opened or closed since ("toggle", once, as a task), and whether each was open.
    std::vector<std::pair<Node*, bool>> toggled;
    void fireToggles() {
        if (toggled.empty()) return;
        std::vector<std::pair<Node*, bool>> all;
        all.swap(toggled);
        for (const auto& [n, was] : all)
            fire(n, u"toggle", false, false, [&, was = was, n = n](Object* e) {
                rt.put(e, u"oldState", Value::string(was ? u"open" : u"closed"), js::kEnumerable | js::kConfigurable);
                rt.put(e, u"newState", Value::string(n->attr("open") ? u"open" : u"closed"), js::kEnumerable | js::kConfigurable);
            });
        drainMicrotasks();
    }

    // ── Setting up ──

    // ── The DOM's newer parts (script_dom.cc) ──

    struct CustomDefinition {
        std::string name, local_name;   // local_name differs for a customized built-in (extends)
        Object* ctor = nullptr;
        Object* proto = nullptr;
        Value connected, disconnected, adopted, attribute_changed;
        std::vector<std::string> observed;
    };
    // By name, and by constructor (an element's construction finds its definition by the
    // class being constructed: scanning all of them each time cost YouTube, with hundreds
    // defined). Never removed, and an unordered_map's elements stay put.
    std::unordered_map<std::string, CustomDefinition> custom_definitions;
    std::unordered_map<const Object*, const CustomDefinition*> definition_by_ctor;
    std::map<std::string, Object*> when_defined;   // pending customElements.whenDefined promises
    // Elements being upgraded, innermost last, with their definition's constructor: each
    // definition has its own construction stack (one element's constructor may make others).
    std::vector<std::pair<Object*, Node*>> upgrade_candidates;
    struct ObserverState {
        Object* object = nullptr;     // the MutationObserver; its callback is slots[0]
        double made = 0;              // which it was, of all made (they're told in that order)
        std::vector<Object*> records;
    };
    struct Registration {
        ObserverState* observer = nullptr;
        bool child_list = false, attributes = false, character_data = false, subtree = false;
        bool attribute_old_value = false, character_data_old_value = false;
        std::vector<std::string> attribute_filter;
        bool has_filter = false;
    };
    // Those observing something, in the order they were made. The others are the script's
    // alone, to be collected as any object. (Every one ever made was kept, with all its
    // callback refers to: pages make one for each thing they wait for.)
    std::vector<std::shared_ptr<ObserverState>> observers;
    double observers_made = 0;
    std::unordered_map<const Node*, std::vector<Registration>> registrations;
    bool mutation_delivery_queued = false;
    // slotchange: shadow roots whose slots' assignments may have changed, looked at in
    // the next microtask; and what each slot had last time it was looked at.
    std::vector<Node*> slot_roots_dirty;
    bool slot_delivery_queued = false;
    std::unordered_map<const Node*, std::vector<const Node*>> slot_last;
    void noteSlots(Node* shadow_root);
    std::vector<std::pair<Node*, Object*>> adopters;   // shadow roots (or the document) and their adoptedStyleSheets arrays
    std::map<std::string, Object*> interface_protos;  // HTMLDivElement.prototype and the rest
    Object* proto_html_element = nullptr;
    Object* proto_svg_element = nullptr;
    Object* proto_unknown = nullptr;
    Object* proto_fragment = nullptr;
    Object* proto_shadow_root = nullptr;
    Object* proto_comment = nullptr;
    Object* proto_doctype = nullptr;
    Object* proto_mutation_observer = nullptr;

    Object* protoFor(const Node* n);
    void installDom();
    // A sheet's text as styling has it, made once (the same for all that adopt it).
    std::unordered_map<Object*, SheetText> sheet_texts;
    // What a sheet's cssRules were made of, and the rules made: kept (the array, on the sheet)
    // till the sheet changes. Asked for with each rule put in (CSS-in-JS libraries: "insert
    // at cssRules.length"), making them all again took longer the more there were.
    struct SheetRules {
        size_t text_size = 0, text_hash = 0;
        bool from_text = false;
        std::vector<SheetText> adopted;
    };
    std::unordered_map<Object*, SheetRules> sheet_rules;
    void syncAdopted(Node* node, Object* arr) {
        node->makeRare().adopted_css.clear();
        for (const Value& v : arr->elements) {
            if (!v.isObject() || !v.asObject()->primitive.isString()) continue;
            SheetText& text = sheet_texts[v.asObject()];
            if (!text) text = std::make_shared<const std::string>(js::utf8(v.asObject()->primitive.asString()));
            node->makeRare().adopted_css.push_back(text);
        }
        if (node == doc.root() && font_rules) node->makeRare().adopted_css.push_back(font_rules);
    }
    SheetText font_rules;   // the faces scripts put in document.fonts, as a sheet; null: none
    void domRoots(std::vector<Value>& roots);
    void afterInsert(Node* parent, Node* child, Node* prev, Node* next);
    void afterRemove(Node* parent, Node* child, Node* prev, Node* next, bool was_connected);
    void afterAttr(Node* n, const std::string& name, const std::string* old);
    void afterCharacterData(Node* n, const std::string& old);
    const CustomDefinition* definitionFor(const Node* el) const;
    void upgrade(Node* el, const CustomDefinition& def);
    void upgradeMade(Node* root);
    void callReaction(Node* el, const Value& callback, std::vector<Value> args);
    void queueMutation(const char16_t* type, Node* target, const std::vector<Node*>& added, const std::vector<Node*>& removed,
                       Node* prev, Node* next, const std::string* attr_name, const std::string* old_value);

    Value browserFetch(Args a);   // script_fetch.cc
    Value askIdb(Args a);         // (the same: a request to IndexedDB's store)
    void askIdbStore(const std::string& request, std::function<void(std::optional<std::string>)> done);   // (this page's, or one of its workers')
    enum class Idb { Unasked, Kept, Memory } idb = Idb::Unasked;   // where that is
    Value browserSocketOpen(Args a);    // (the same, for WebSockets)
    Value browserSocketSend(Args a);
    Value browserSocketClose(Args a);
    void socketEvent(int id, Host::SocketEvent e);

    // 2D canvases (script_canvas.cc): each <canvas> a script drew on, its pixels and clip.
    struct CanvasSurface {
        std::unique_ptr<Canvas> pixels;
        GlCanvas* gl = nullptr;   // its WebGL context's, when it has one (pixels unused then)
        std::unique_ptr<Canvas> clip;   // coverage in its alpha; none: whole pixels, `clip_box`'s
        std::optional<std::array<int, 4>> clip_box;   // all it lets through is in here (x0, y0, x1, y1); none: no clip
        bool tainted = false;   // another site's picture was drawn on it: not to be read
        // Its context's globalCompositeOperation: a Porter-Duff operator, or a blend mode
        // (source over, when it's one of those).
        CompositeOp op = CompositeOp::SourceOver;
        BlendMode blend = BlendMode::Normal;
        uint64_t version = 1;
        mutable std::shared_ptr<const Raster> shown;   // pixels as a Raster, made when asked
        mutable uint64_t shown_version = 0;
    };
    std::unordered_map<const Node*, std::unique_ptr<CanvasSurface>> canvases;
    bool canvas_drawn = false;   // a canvas has new pixels (takeCanvasDrawn())
    Value blob_lookup;   // the prelude's: a blob: URL's [bytes, type], or null
    // Blank frames' documents (their nodes) and their windows: scripts that come into one
    // run with that window as their global (__xwebFrameScope), unless it was sandboxed
    // when made. And how many times each has been changed, and all of them together.
    struct FrameScope {
        Object* window;
        Object* events;   // where its window's listeners are kept
        const Node* iframe;
        bool runs;
        uint64_t changes = 0;
    };
    uint64_t frame_changes = 0;
    // The blank frame a node is in (null: none's).
    const FrameScope* frameHolding(const Node* n) const {
        if (frame_scopes.empty()) return nullptr;
        while (n && (n->parent || n->shadow_host)) n = n->parent ? n->parent : n->shadow_host;
        const auto it = frame_scopes.find(n);
        return it == frame_scopes.end() ? nullptr : &it->second;
    }
    // Something out of the page changed: if that's a blank frame's, so has what it shows.
    void changedOutside(const Node* n) {
        if (frame_scopes.empty()) return;
        if (const FrameScope* f = frameHolding(n)) {
            ++const_cast<FrameScope*>(f)->changes;
            ++frame_changes;
        }
    }
    // In the page, or in a blank frame's document that is.
    bool connected(const Node* n) const {
        for (int depth = 0; n && depth < 16; ++depth) {
            if (inDocument(n)) return true;
            const FrameScope* f = frameHolding(n);
            n = f ? f->iframe : nullptr;
        }
        return false;
    }
    // How far what's at `n` is scrolled: as the page is, or a blank frame's in it.
    struct ScrolledTo { float x = 0, y = 0; };
    ScrolledTo pageScrolled() const { return {host.scroll_x ? host.scroll_x() : 0, host.scroll_y ? host.scroll_y() : 0}; }
    ScrolledTo scrolledAt(const Node* n) const {
        const FrameScope* f = frameHolding(n);
        if (!f) return pageScrolled();
        const Node* root = n;
        while (root->parent || root->shadow_host) root = root->parent ? root->parent : root->shadow_host;
        for (const Node* el : root->children)
            if (el->isElement()) {
                const auto b = host.scrolled_box ? host.scrolled_box(el) : std::nullopt;
                return b ? ScrolledTo{b->left, b->top} : ScrolledTo{};
            }
        return {};
    }
    std::unordered_map<const Node*, FrameScope> frame_scopes;
    // Whether a frame's scripts may run as this page's: they reach all of it, so a
    // sandbox has to allow both scripts and its origin (else a page's way of showing
    // HTML it doesn't trust would run it).
    static bool sandboxRuns(const Node* iframe) {
        const std::string* sb = iframe->attr("sandbox");
        if (!sb) return true;
        bool scripts = false, origin = false;
        std::istringstream words(lower(*sb));
        for (std::string w; words >> w;) {
            scripts |= w == "allow-scripts";
            origin |= w == "allow-same-origin";
        }
        return scripts && origin;
    }
    Object* frameScopeOf(const Node* n) const {
        if (frame_scopes.empty() || !n) return nullptr;
        while (n->parent) n = n->parent;
        const auto it = frame_scopes.find(n);
        return it == frame_scopes.end() || !it->second.runs || !sandboxRuns(it->second.iframe) ? nullptr : it->second.window;
    }
    // A canvas's pixels as they'd be shown, whichever its context.
    std::shared_ptr<const Raster> canvasPixels(Node* canvas);
    // WebGL contexts (script_webgl.cc), by the prelude's number for each.
    std::unordered_map<int, std::shared_ptr<GlCanvas>> gl_contexts;
    int gl_next_id = 1;
    GlCanvas* glUse(double id);   // made current; null if there's none (or it's lost)
    void glDrew(GlCanvas& c);
    std::shared_ptr<const Raster> glFrame(GlCanvas& c);
    std::shared_ptr<const Raster> glShown(GlCanvas& c, uint64_t& version);   // for painting: a frame late, the GPU not waited on
    std::optional<PageScript::GpuFrame> glOnGpu(GlCanvas& c);
    void glResize(GlCanvas& c, uint32_t width, uint32_t height);
    std::vector<Node*> script_images;   // <img>s a script gave a src, waiting for their load event
    // The source each <img> has had its load or error event for: each gets one per source,
    // not one more every time that picture comes again (another new Image() of it, from
    // the cache). One whose onload made another of the same picture had its handlers run
    // twice as often each time round: jtbc.co.kr's page went 16 s between frames.
    std::unordered_map<const Node*, std::string> image_fired;
    // Media Source Extensions (__xwebMse): each MediaSource's streams, by the prelude's
    // number for it, and by the blob: URLs made for it; each SourceBuffer's, by its number.
    std::unordered_map<int, std::shared_ptr<MediaSourceStreams>> media_sources;
    std::unordered_map<int, std::shared_ptr<MediaStream>> media_buffers;
    std::unordered_map<std::string, std::shared_ptr<MediaSourceStreams>> media_source_urls;
    // And by the element it's attached to (its URL may be revoked once it is: dash.js's).
    std::unordered_map<const Node*, std::shared_ptr<MediaSourceStreams>> media_source_elements;
    // The keys each protected one has been given (its MediaKeys', Clear Key's).
    std::unordered_map<const Node*, std::vector<MediaKey>> media_keys;
    int media_next = 0;
    // The document's <img>s by the source each shows (in tree order), as of dirty.changes
    // and the viewport (srcset's choice): a picture coming in looked through the whole
    // document, every <img>'s source resolved, each time (Aladin's hundreds of pictures).
    std::unordered_map<std::string, std::vector<Node*>> imgs_by_source;
    uint64_t imgs_by_source_changes = ~uint64_t{0};
    float imgs_by_source_w = -1, imgs_by_source_h = -1;
    std::string imgs_by_source_base;
    std::unordered_map<std::string, Node*> ids_found;   // getElementById's answers, and what it found none of
    std::unordered_set<std::string> ids_absent;
    // Every id and name there's been on an element (once asked, kept up as they come in):
    // one that hasn't is nowhere, without looking.
    std::unordered_set<std::string> names_ever;
    bool names_known = false;
    bool noteNames(const Node* top) {
        bool ids = false;
        std::vector<const Node*> todo{top};
        while (!todo.empty()) {
            const Node* n = todo.back();
            todo.pop_back();
            for (const Attribute& a : n->attrs)
                if (a.name == "id" || a.name == "name") {
                    names_ever.insert(a.value);
                    ids = ids || a.name == "id";
                }
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return ids;
    }
    bool everNamed(const std::string& name) {
        if (!names_known) {
            names_known = true;
            noteNames(doc.root());
        }
        return names_ever.count(name) != 0;
    }
    uint64_t ids_absent_at = ~0ull;                     // (at this dom_version)
    uint64_t dom_version = 0;           // bumped by every change to the tree or an attribute: live lists recount
    CanvasSurface& surfaceOf(Node* canvas);
    void installCanvas();
    void installWebGL();

    void install();
    void installNode();
    void installElement();
    void installDocument();
    void installWindow();

    // ── Web Workers (script_worker.cc) ──
    // Jobs for this script's thread, from others: run by tick().
    struct Inbox {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::function<void(Impl&)>> jobs;
        std::atomic<size_t> count{0};
        std::function<void()> wake;     // (set before any other thread has it)
        std::atomic<bool> stop{false};  // a worker's: terminated, or ended
        void post(std::function<void(Impl&)> job);
    };
    struct WorkerThread {
        std::shared_ptr<Inbox> inbox;
        std::thread thread;
        ~WorkerThread();   // stops it, and waits for it to end
    };
    std::shared_ptr<Inbox> inbox = std::make_shared<Inbox>();
    // MessagePorts whose two ends are in different engines. An end is an engine's (its
    // inbox's), or on its way in a message (what's posted to it meanwhile waits). Which
    // engine has an end is checked here: an engine can name any id, and may use its own.
    struct PortHub {
        struct End {
            uint64_t peer = 0;   // (0: closed)
            std::weak_ptr<Inbox> owner;
            const CrossMessage* transit = nullptr;   // the message it's on its way in
            std::deque<std::shared_ptr<const CrossMessage>> pending;
        };
        std::recursive_mutex mu;   // (a message dropped closes the ends in it)
        std::unordered_map<uint64_t, End> ends;
        uint64_t last = 0;
        static PortHub& get();
        bool owns(uint64_t id, const std::shared_ptr<Inbox>& by);
        std::pair<uint64_t, uint64_t> pair(const std::shared_ptr<Inbox>& by);
        void deliver(uint64_t id, std::shared_ptr<const CrossMessage> m);
        void release(const std::vector<uint64_t>& ids, const std::shared_ptr<Inbox>& by, CrossMessage& m);
        void claim(const CrossMessage& m, const std::shared_ptr<Inbox>& by);
        void close(uint64_t id);
        static void arrive(Impl& s, uint64_t id, const std::shared_ptr<const CrossMessage>& m);
    };
    std::shared_ptr<Inbox> parent;   // a worker's: its page's
    int worker_id = 0;
    bool worker_loading = false;   // a module worker's imports are on their way
    std::vector<std::shared_ptr<const CrossMessage>> worker_waiting;   // what was sent to it meanwhile
    std::optional<std::string> blobText(const std::string& url);
    bool worker_closing = false;      // a worker's: it called close()
    void installWorkers();
    // Web Audio (script_audio.cc): what's told of its news, and its parts till they're read in.
    void installAudio();
    Value audio_listener, audio_parts, audio_kept;
    void drainInbox();
    void callGlobal(const char16_t* name, std::vector<Value> args);
    static void runWorker(std::shared_ptr<Inbox> parent, std::shared_ptr<Inbox> own, int id, std::string url, std::string source, std::string name, bool module);
    static void toWorker(Inbox& to, std::shared_ptr<const CrossMessage> m);
    std::map<int, std::vector<std::shared_ptr<const CrossMessage>>> worker_early;   // messages to workers not started yet
    // Last, so the first to go: its workers end before what they might ask of it.
    std::map<int, std::unique_ptr<WorkerThread>> workers;
};

}  // namespace fbx::xweb
